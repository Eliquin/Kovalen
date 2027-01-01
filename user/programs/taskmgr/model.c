/*
 * model.c - the Task Manager's arithmetic, apart from everything else.
 *
 * Nothing here makes a system call or draws a pixel: these functions take
 * numbers and return numbers. That is deliberate - the parts of a task
 * manager most likely to be subtly wrong are the ones that LOOK right on
 * screen: a percentage computed from counters that wrapped around, a
 * division by an interval that happened to be zero, a rate from a disk
 * that was unplugged and came back counting from zero, memory parts that
 * add up to more than the whole, a sort that reorders equal rows every
 * second so the table flickers. `taskmgr --selftest` (selftest.c) drives
 * these functions with made-up samples and checks every one of those
 * cases; the kernel test suite runs it.
 *
 * Percentages are kept in TENTHS of a percent ("permille", 0..1000) as
 * integers: the user library has no printf for floating point, and
 * integers make the rounding exact and testable. The same goes for every
 * "12.3 MB" below: tenths computed with integer division, rounded to the
 * nearest.
 */
#include "taskmgr.h"

/* -------------------------------------------------------- ring buffer -- */

void ring_clear(struct ring *r)
{
    memset(r, 0, sizeof *r);
}

void ring_push(struct ring *r, uint64_t value)
{
    /* `next` always stays inside the array (it is reduced modulo the
     * length at every step), so a corrupted count can't make us write
     * outside it. */
    r->values[r->next % HISTORY_LENGTH] = value;
    r->next = (r->next + 1) % HISTORY_LENGTH;
    if (r->count < HISTORY_LENGTH)
        r->count++;
}

uint64_t ring_get(const struct ring *r, uint32_t i)
{
    if (i >= r->count || r->count > HISTORY_LENGTH)
        return 0;
    /* The oldest valid value is `count` places behind `next`. Adding
     * HISTORY_LENGTH first keeps the subtraction from going negative. */
    uint32_t oldest = (r->next + HISTORY_LENGTH - r->count) % HISTORY_LENGTH;
    return r->values[(oldest + i) % HISTORY_LENGTH];
}

uint64_t ring_latest(const struct ring *r)
{
    return r->count > 0 ? ring_get(r, r->count - 1) : 0;
}

uint64_t ring_max(const struct ring *r)
{
    uint64_t max = 0;
    for (uint32_t i = 0; i < r->count && i < HISTORY_LENGTH; i++)
        if (ring_get(r, i) > max)
            max = ring_get(r, i);
    return max;
}

/* ------------------------------------------------------ CPU counters -- */

uint64_t cpu_max_ticks(uint64_t elapsed_ms, uint32_t per_second)
{
    if (per_second == 0)
        per_second = 1000;              /* a nonsense rate: assume the usual */
    /* Twice what the clock allows, plus a second's worth: a sample that
     * came late, or a timer a little fast, must not look like a reset.
     * Only a truly impossible jump (a counter restarted) exceeds this. */
    return elapsed_ms * per_second / 1000 * 2 + per_second;
}

enum cpu_delta_result cpu_delta(uint64_t old_total, uint64_t old_idle, uint64_t new_total,
                                uint64_t new_idle, uint64_t max_ticks, struct cpu_delta *out)
{
    /* Unsigned subtraction is modulo 2^64: if a counter wrapped from near
     * UINT64_MAX to a small number, new - old is still the right number
     * of ticks. A counter that went BACKWARDS (restarted) shows up as an
     * enormous difference instead, which max_ticks catches. */
    uint64_t total = new_total - old_total;
    uint64_t idle = new_idle - old_idle;
    if (total == 0)
        return CPU_DELTA_STALE;
    if (total > max_ticks || idle > max_ticks)
        return CPU_DELTA_RESET;
    if (idle > total)
        idle = total;                   /* can't be idle more than all the time */
    out->total = total;
    out->idle = idle;
    return CPU_DELTA_OK;
}

uint32_t cpu_busy_permille(const struct cpu_delta *d)
{
    if (d->total == 0)
        return 0;
    uint64_t idle = d->idle > d->total ? d->total : d->idle;
    /* Rounded to the nearest tenth of a percent. The operands are at most
     * max_ticks (a few thousand), so * 1000 can't overflow. */
    return (uint32_t)(((d->total - idle) * PERMILLE_MAX + d->total / 2) / d->total);
}

uint32_t process_cpu_permille(uint64_t cpu_ms_delta, uint64_t elapsed_ms, uint32_t cpus)
{
    if (elapsed_ms == 0 || cpus == 0)
        return 0;
    /* Guard the multiplication: a bogus delta (more than a day) is not a
     * measurement anyway. */
    if (cpu_ms_delta > 24ull * 3600 * 1000)
        return PERMILLE_MAX;
    uint64_t capacity = elapsed_ms * cpus;
    uint64_t permille = (cpu_ms_delta * PERMILLE_MAX + capacity / 2) / capacity;
    /* Time is counted in whole timer ticks, so a program can appear to
     * have used a few ms more than the interval: clamp. */
    return permille > PERMILLE_MAX ? PERMILLE_MAX : (uint32_t)permille;
}

void rows_compute_cpu(struct proc_row *rows, size_t count, const struct proc_row *old,
                      size_t old_count, uint64_t elapsed_ms, uint32_t cpus)
{
    /* No previous sample: no interval to measure over. Everything 0 (a
     * program's whole life is not "the last second"). */
    if (old == NULL) {
        for (size_t i = 0; i < count; i++)
            rows[i].cpu_permille = 0;
        return;
    }
    /* Both lists are sorted by pid: walk them side by side. */
    size_t j = 0;
    for (size_t i = 0; i < count; i++) {
        while (j < old_count && old[j].pid < rows[i].pid)
            j++;
        uint64_t before = 0;            /* not there before: started since */
        if (j < old_count && old[j].pid == rows[i].pid)
            before = old[j].cpu_time_ms;
        uint64_t used = rows[i].cpu_time_ms >= before ? rows[i].cpu_time_ms - before : 0;
        /* A program that has ended uses nothing any more. */
        rows[i].cpu_permille = rows[i].finished ? 0
                             : process_cpu_permille(used, elapsed_ms, cpus);
    }
}

void rows_compute_io(struct proc_row *rows, size_t count, const struct proc_row *old,
                     size_t old_count, uint64_t elapsed_ms)
{
    size_t j = 0;
    for (size_t i = 0; i < count; i++) {
        struct proc_row *r = &rows[i];
        r->io_rated = false;
        r->disk_rate = r->net_rate = 0;
        if (!r->io_known || old == NULL || elapsed_ms == 0)
            continue;
        while (j < old_count && old[j].pid < r->pid)
            j++;
        uint64_t disk_before = 0, net_before = 0;   /* started since: all of it */
        if (j < old_count && old[j].pid == r->pid) {
            if (!old[j].io_known)
                continue;                   /* no baseline yet: no rate */
            disk_before = old[j].disk_bytes;
            net_before = old[j].net_bytes;
        }
        r->disk_rate = counter_rate(disk_before, r->disk_bytes, elapsed_ms);
        r->net_rate = counter_rate(net_before, r->net_bytes, elapsed_ms);
        r->io_rated = true;
    }
}

/* ----------------------------------------------------- rates and graphs -- */

uint64_t counter_rate(uint64_t before, uint64_t now, uint64_t elapsed_ms)
{
    if (elapsed_ms == 0 || now < before)
        return 0;
    uint64_t delta = now - before;
    /* delta * 1000 overflows past ~1.8e16: divide first for such sizes
     * (then the lost fraction of a unit no longer matters). */
    if (delta > UINT64_MAX / 1000)
        return delta / elapsed_ms * 1000;
    return (delta * 1000 + elapsed_ms / 2) / elapsed_ms;
}

uint64_t graph_scale(uint64_t max, uint64_t floor)
{
    if (max < floor)
        max = floor;
    if (max == 0)
        return 1;                       /* never a division by zero later */
    /* The steps 1, 2, 5, 10, 20, 50, ... - stop at the first >= max, or
     * when the next step would overflow. */
    uint64_t base = 1;
    for (;;) {
        static const uint64_t steps[3] = { 1, 2, 5 };
        for (int i = 0; i < 3; i++)
            if (base * steps[i] >= max)
                return base * steps[i];
        if (base > UINT64_MAX / 100)
            return max;                 /* astronomical: just the value */
        base *= 10;
    }
}

int graph_index_at(int32_t x, int32_t area_x, int32_t area_w, uint32_t count)
{
    if (count == 0 || area_w < 2 || x < area_x || x >= area_x + area_w)
        return -1;
    if (count > HISTORY_LENGTH)
        count = HISTORY_LENGTH;
    /* Sample i (0 = oldest valid) sits at right - (count - 1 - i) * step,
     * with right = the last pixel and step = (w - 1) / (HISTORY - 1).
     * Solve for i in 1/1024ths of a pixel, round to the nearest. */
    int64_t right = area_x + area_w - 1;
    int64_t from_right = (right - x) * 1024 * (HISTORY_LENGTH - 1) / (area_w - 1);
    int64_t back = (from_right + 512) / 1024;          /* samples from the newest */
    if (back > (int64_t)count - 1)
        return -1;                      /* left of the oldest sample */
    return (int)((int64_t)count - 1 - back);
}

/* ---------------------------------------------------- sort and filter -- */

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

/* Compare ignoring case ("Desktop" next to "desktop"), then exactly, so
 * the order is total and doesn't depend on where rows started. */
static int compare_names(const char *a, const char *b)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (;; x++, y++) {
        int cx = lower(*x), cy = lower(*y);
        if (cx != cy)
            return cx < cy ? -1 : 1;
        if (*x == '\0')
            break;
    }
    return strcmp(a, b);
}

#define COMPARE(a, b) ((a) < (b) ? -1 : (a) > (b) ? 1 : 0)

static const char *path_of(const struct proc_row *r)
{
    return r->extra != NULL && r->extra->known ? r->extra->path : "";
}

static const char *command_of(const struct proc_row *r)
{
    return r->extra != NULL && r->extra->known ? r->extra->command_line : "";
}

int row_compare(const struct proc_row *a, const struct proc_row *b, enum column key)
{
    switch (key) {
    case COLUMN_NAME:    return compare_names(a->name, b->name);
    case COLUMN_PID:     return COMPARE(a->pid, b->pid);
    case COLUMN_STATUS:
        /* Running first; among ended ones, by exit code. */
        if (a->finished != b->finished)
            return a->finished ? 1 : -1;
        return a->finished ? COMPARE(a->exit_code, b->exit_code) : 0;
    case COLUMN_USER:
        return compare_names(a->user != NULL ? a->user : "", b->user != NULL ? b->user : "");
    case COLUMN_CPU:      return COMPARE(a->cpu_permille, b->cpu_permille);
    case COLUMN_CPU_TIME: return COMPARE(a->cpu_time_ms, b->cpu_time_ms);
    case COLUMN_MEMORY:   return COMPARE(a->memory_bytes, b->memory_bytes);
    /* Unknown traffic (another account's) sorts as the least. */
    case COLUMN_DISK:     return COMPARE(a->io_rated ? a->disk_rate + 1 : 0,
                                         b->io_rated ? b->disk_rate + 1 : 0);
    case COLUMN_NETWORK:  return COMPARE(a->io_rated ? a->net_rate + 1 : 0,
                                         b->io_rated ? b->net_rate + 1 : 0);
    case COLUMN_THREADS:  return COMPARE(a->threads, b->threads);
    case COLUMN_HANDLES:  return COMPARE(a->handles, b->handles);
    case COLUMN_PARENT:   return COMPARE(a->parent_pid, b->parent_pid);
    case COLUMN_STARTED:  return COMPARE(a->start_ms, b->start_ms);
    case COLUMN_PATH:     return compare_names(path_of(a), path_of(b));
    case COLUMN_COMMAND:  return compare_names(command_of(a), command_of(b));
    case COLUMN_PRIORITY:
        return COMPARE(PROCESS_ENTRY_PRIORITY(a->flags), PROCESS_ENTRY_PRIORITY(b->flags));
    /* In the kernel's order (System first, Background last: the order
     * programs are spared in); an unknown band sorts after them all. */
    case COLUMN_BAND:     return COMPARE(a->band_known ? a->band : 4u,
                                         b->band_known ? b->band : 4u);
    case COLUMN_COUNT:    break;
    }
    return 0;
}

/* Does `text` contain the first `flen` bytes of `filter`, ignoring case? */
static bool contains(const char *text, size_t tlen, const char *filter, size_t flen)
{
    for (size_t start = 0; start + flen <= tlen; start++) {
        size_t k = 0;
        while (k < flen && lower((unsigned char)text[start + k]) ==
                               lower((unsigned char)filter[k]))
            k++;
        if (k == flen)
            return true;
    }
    return false;
}

bool row_matches(const struct proc_row *row, const char *filter)
{
    size_t flen = strnlen(filter, FILTER_MAX);
    if (flen == 0)
        return true;
    /* The pid: "12" finds 12, 120, 1234 - the way you narrow down while
     * typing a number. */
    char pid[24];
    snprintf(pid, sizeof pid, "%ld", (long)row->pid);
    if (strncmp(pid, filter, flen) == 0)
        return true;
    /* The name, or the program's file ("/disk" finds everything started
     * from the disk), as a substring, ignoring case. */
    if (contains(row->name, strnlen(row->name, sizeof row->name), filter, flen))
        return true;
    const char *path = path_of(row);
    return contains(path, strnlen(path, PROCESS_DETAIL_TEXT_MAX), filter, flen);
}

size_t build_view(const struct proc_row *rows, size_t count, const char *filter,
                  enum column key, bool descending, uint16_t *view)
{
    if (count > PROCESS_LIST_MAX)
        count = PROCESS_LIST_MAX;
    size_t n = 0;
    for (size_t i = 0; i < count; i++)
        if (row_matches(&rows[i], filter))
            view[n++] = (uint16_t)i;
    /*
     * Insertion sort: STABLE (an element only moves past elements that
     * are strictly greater), simple, and for at most PROCESS_LIST_MAX
     * (256) rows at most ~33,000 comparisons - nothing, once a second.
     * And the usual case is cheaper still: last second's order is almost
     * this second's, and insertion sort on nearly sorted data is close to
     * one comparison per row. Descending order negates the comparison,
     * which keeps it stable: equal rows still keep their pid order.
     */
    for (size_t i = 1; i < n; i++) {
        uint16_t item = view[i];
        size_t j = i;
        while (j > 0) {
            int c = row_compare(&rows[view[j - 1]], &rows[item], key);
            if (descending)
                c = -c;
            if (c <= 0)
                break;
            view[j] = view[j - 1];
            j--;
        }
        view[j] = item;
    }
    return n;
}

/* ------------------------------------------------------------ columns -- */

const struct column_info column_info[COLUMN_COUNT] = {
    /*                  label            key        width numeric prio default */
    [COLUMN_NAME]     = { "Name",         "name",     0,   false, 255, true  },
    [COLUMN_PID]      = { "PID",          "pid",      64,  true,  60,  true  },
    [COLUMN_STATUS]   = { "Status",       "status",   130, false, 50,  true  },
    [COLUMN_USER]     = { "User",         "user",     80,  false, 45,  false },
    [COLUMN_CPU]      = { "CPU",          "cpu",      76,  true,  200, true  },
    [COLUMN_CPU_TIME] = { "CPU time",     "cputime",  86,  true,  35,  false },
    [COLUMN_MEMORY]   = { "Memory",       "memory",   92,  true,  190, true  },
    /* Off by default: they cost a system call per program per sample. */
    [COLUMN_DISK]     = { "Disk",         "disk",     92,  true,  40,  false },
    [COLUMN_NETWORK]  = { "Network",      "network",  96,  true,  38,  false },
    [COLUMN_THREADS]  = { "Threads",      "threads",  78,  true,  30,  true  },
    [COLUMN_HANDLES]  = { "Handles",      "handles",  78,  true,  25,  true  },
    [COLUMN_PARENT]   = { "Parent",       "parent",   64,  true,  20,  false },
    [COLUMN_STARTED]  = { "Started",      "started",  78,  true,  15,  false },
    [COLUMN_PATH]     = { "Path",         "path",     170, false, 10,  false },
    [COLUMN_COMMAND]  = { "Command line", "command",  220, false, 5,   false },
    [COLUMN_PRIORITY] = { "Priority",     "priority", 80,  false, 28,  true  },
    /* Off by default: a system call per program per sample, as Disk. */
    [COLUMN_BAND]     = { "Memory band",  "band",     110, false, 27,  false },
};

uint32_t columns_default(void)
{
    uint32_t shown = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        if (column_info[c].shown_by_default)
            shown |= COLUMN_BIT(c);
    return shown;
}

uint32_t columns_from_words(const char *const *words, size_t count)
{
    uint32_t shown = COLUMN_BIT(COLUMN_NAME);
    for (size_t i = 0; i < count; i++)
        for (int c = 0; c < COLUMN_COUNT; c++)
            if (words[i] != NULL && strcmp(words[i], column_info[c].key) == 0)
                shown |= COLUMN_BIT(c);
    return shown;
}

size_t columns_to_words(uint32_t shown, const char **words, size_t max)
{
    size_t n = 0;
    for (int c = 0; c < COLUMN_COUNT && n < max; c++)
        if (shown & COLUMN_BIT(c))
            words[n++] = column_info[c].key;
    return n;
}

int32_t column_width_clamp(enum column c, int64_t width)
{
    int32_t low = c == COLUMN_NAME ? NAME_MIN_WIDTH : COLUMN_MIN_WIDTH;
    if (width < low)
        return low;
    return width > COLUMN_MAX_WIDTH ? COLUMN_MAX_WIDTH : (int32_t)width;
}

size_t columns_widths_to_words(const int32_t person[COLUMN_COUNT], char words[][24], size_t max)
{
    size_t n = 0;
    for (int c = 0; c < COLUMN_COUNT && n < max; c++)
        if (person[c] > 0)
            snprintf(words[n++], 24, "%s:%d", column_info[c].key, (int)person[c]);
    return n;
}

void columns_widths_from_words(const char *const *words, size_t count,
                               int32_t person[COLUMN_COUNT])
{
    for (int c = 0; c < COLUMN_COUNT; c++)
        person[c] = 0;
    for (size_t i = 0; i < count; i++) {
        const char *colon = words[i] != NULL ? strchr(words[i], ':') : NULL;
        if (colon == NULL)
            continue;
        size_t key_length = (size_t)(colon - words[i]);
        int64_t width = 0;
        const char *d = colon + 1;
        size_t digits = 0;
        for (; *d >= '0' && *d <= '9' && digits < 6; d++, digits++)
            width = width * 10 + (*d - '0');
        if (digits == 0 || *d != '\0')
            continue;                   /* not a number, or one far too big */
        for (int c = 0; c < COLUMN_COUNT; c++)
            if (strlen(column_info[c].key) == key_length &&
                strncmp(words[i], column_info[c].key, key_length) == 0 &&
                width == column_width_clamp((enum column)c, width))
                person[c] = (int32_t)width;
    }
}

void columns_layout(uint32_t shown, const int32_t person[COLUMN_COUNT], int32_t available,
                    int32_t widths[COLUMN_COUNT])
{
    columns_layout_sized(shown, person, available, 100, widths);
}

/* A column's default width at `text_size` per cent: its text grows with
 * it (K583: 150% text cut the numbers); 100 is the width as listed. A
 * width the person dragged (K538) is theirs and is not scaled. */
static int32_t column_width(int c, uint32_t text_size)
{
    return (int32_t)(((int64_t)column_info[c].width * text_size + 50) / 100);
}

void columns_layout_sized(uint32_t shown, const int32_t person[COLUMN_COUNT], int32_t available,
                          uint32_t text_size, int32_t widths[COLUMN_COUNT])
{
    text_size = text_size < 100 ? 100 : text_size > 200 ? 200 : text_size;
    int32_t name_min = (int32_t)(NAME_MIN_WIDTH * text_size / 100);
    int32_t name_max = (int32_t)(NAME_MAX_WIDTH * text_size / 100);
    shown |= COLUMN_BIT(COLUMN_NAME);
    bool on[COLUMN_COUNT];
    int32_t base[COLUMN_COUNT];         /* the person's width, else the default */
    int32_t fixed = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        on[c] = (shown & COLUMN_BIT(c)) != 0;
        bool sized = person != NULL && person[c] > 0 && c != COLUMN_NAME;
        base[c] = sized ? column_width_clamp((enum column)c, person[c]) : column_width(c, text_size);
        if (on[c])
            fixed += base[c];
        widths[c] = 0;
    }
    int32_t name_person = person != NULL && person[COLUMN_NAME] > 0
                              ? column_width_clamp(COLUMN_NAME, person[COLUMN_NAME]) : 0;
    /* Too narrow: leave out the lowest priority column, again and again. */
    while (available - fixed < name_min) {
        int drop = -1;
        for (int c = 1; c < COLUMN_COUNT; c++)
            if (on[c] && (drop < 0 || column_info[c].priority < column_info[drop].priority))
                drop = c;
        if (drop < 0)
            break;                      /* only Name left */
        on[drop] = false;
        fixed -= base[drop];
    }
    /* Name takes what is left, up to its maximum (or the person's width
     * for it); beyond that the columns the person hasn't sized share the
     * extra in proportion to their widths, so a wide window gets a
     * balanced table instead of a vast name column - and a column the
     * person sized stays the width they gave it. */
    int32_t name_w = available - fixed;
    if (name_w < 0)
        name_w = 0;
    int32_t name_cap = name_person > 0 ? name_person : name_max;
    int32_t extra = 0;
    if (name_w > name_cap && (fixed > 0 || name_person > 0)) {
        extra = name_w - name_cap;
        name_w = name_cap;
    }
    int32_t sharing = 0;                /* the widths that share the extra */
    for (int c = 1; c < COLUMN_COUNT; c++)
        if (on[c] && !(person != NULL && person[c] > 0))
            sharing += base[c];
    if (sharing == 0 && name_person == 0) {
        name_w += extra;                /* every other column sized: Name */
        extra = 0;
    }
    int32_t given = 0;
    int last = COLUMN_NAME;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (!on[c])
            continue;
        if (c == COLUMN_NAME) {
            widths[c] = name_w;
        } else {
            bool sized = person != NULL && person[c] > 0;
            int32_t share = sharing > 0 && !sized
                                ? (int32_t)((int64_t)extra * base[c] / sharing) : 0;
            widths[c] = base[c] + share;
            given += share;
        }
        last = c;
    }
    /* Rounding leftovers (or, with every column sized, all the extra) go
     * to the last column: the table ends exactly at the right edge. */
    widths[last] += extra - given;
}

/* --------------------------------------------------------- process tree -- */

size_t process_tree(const struct proc_row *rows, size_t count, int64_t root, int64_t *out,
                    size_t max)
{
    /*
     * Depth-first, iteratively (no recursion: a long chain of programs
     * can't overflow our stack). `stack` holds the pids still to visit;
     * a pid is written out after its children (post-order) by pushing it
     * twice: once to expand, once - marked negative - to emit. `done`
     * records which rows were taken, so even a parent loop (impossible,
     * but the data comes from outside) visits each program once.
     */
    if (count > PROCESS_LIST_MAX)
        count = PROCESS_LIST_MAX;
    static bool done[PROCESS_LIST_MAX];
    static int64_t stack[2 * PROCESS_LIST_MAX + 2];
    memset(done, 0, sizeof done);
    size_t root_row = count;
    for (size_t i = 0; i < count; i++)
        if (rows[i].pid == root && !rows[i].finished)
            root_row = i;
    if (root_row == count || max == 0)
        return 0;
    size_t top = 0, written = 0;
    done[root_row] = true;
    stack[top++] = -(int64_t)root_row - 1;          /* emit last */
    stack[top++] = (int64_t)root_row;               /* expand first */
    while (top > 0 && written < max) {
        int64_t item = stack[--top];
        if (item < 0) {
            out[written++] = rows[-item - 1].pid;
            continue;
        }
        int64_t parent = rows[item].pid;
        for (size_t i = 0; i < count; i++) {
            if (done[i] || rows[i].finished || rows[i].parent_pid != parent ||
                top + 2 > sizeof stack / sizeof stack[0])
                continue;
            done[i] = true;
            stack[top++] = -(int64_t)i - 1;
            stack[top++] = (int64_t)i;
        }
    }
    return written;
}

/* ------------------------------------------------------------ actions -- */

static bool refuse(char *why, size_t size, const char *reason)
{
    if (why != NULL && size > 0)
        strlcpy(why, reason, size);
    return false;
}

bool action_allowed(enum proc_action action, const struct action_context *c, char *why,
                    size_t size)
{
    if (why != NULL && size > 0)
        why[0] = '\0';
    if (!c->has_row)
        return refuse(why, size, "Select a program first");
    switch (action) {
    case ACT_END_TASK:
    case ACT_END_TREE:
        /* The kernel's rules for ending (process_end), the ones the window
         * can tell, named (audit 17 L1, M3). */
        if (c->finished)
            return refuse(why, size, "It has already ended");
        if (c->is_init)
            return refuse(why, size, "Process 1 (initk) runs the system: it can't be ended");
        if (c->is_service)
            return refuse(why, size, "A system service: stop or restart it through initk "
                                     "(Go to service)");
        if (c->not_ours)
            return refuse(why, size, "It belongs to another user: only root may end it");
        if (action == ACT_END_TASK)
            return true;                /* ourselves too: it just closes */
        if (c->running_children == 0)
            return refuse(why, size, "It has not started any programs");
        return true;
    case ACT_OPEN_LOCATION:
        if (!c->has_path)
            return refuse(why, size, "Its file is not known (it has ended)");
        if (!c->can_launch)
            return refuse(why, size, "Files needs the desktop");
        return true;
    case ACT_COPY_PATH:
        if (!c->has_path)
            return refuse(why, size, "Its file is not known (it has ended)");
        return true;
    case ACT_COPY_COMMAND:
        if (!c->has_command_line)
            return refuse(why, size, "Its command line is not known (it has ended)");
        return true;
    case ACT_PROPERTIES:
    case ACT_COPY_PID:
    case ACT_COPY_NAME:
    case ACT_COPY_DETAILS:
        return true;
    case ACT_SUSPEND:
    case ACT_RESUME:
    case ACT_PRIORITY_IDLE:
    case ACT_PRIORITY_LOW:
    case ACT_PRIORITY_NORMAL:
    case ACT_PRIORITY_HIGH:
        /* The kernel's rules (sys_sched), so the menu offers only what
         * will work. */
        if (c->finished)
            return refuse(why, size, "It has already ended");
        if (c->not_ours)
            return refuse(why, size, "It belongs to another user");
        if (action == ACT_SUSPEND) {
            if (c->is_self)
                return refuse(why, size, "Task Manager can't suspend itself");
            if (c->is_ancestor)
                return refuse(why, size, "It started Task Manager: nothing could resume it");
            if (c->suspended)
                return refuse(why, size, "It is suspended already");
            return true;
        }
        if (action == ACT_RESUME)
            return c->suspended ? true : refuse(why, size, "It is not suspended");
        if (action == ACT_PRIORITY_HIGH && !c->we_are_root &&
            c->priority != PRIORITY_HIGH)
            return refuse(why, size, "Only root may raise a program above normal");
        return true;
    case ACT_GO_TO_SERVICE:
        if (!c->is_service)
            return refuse(why, size, "It is not a system service");
        return true;
    case ACT_SWITCH_TO:
    case ACT_CLOSE_WINDOW:
        if (c->finished)
            return refuse(why, size, "It has already ended");
        if (c->window == 0)
            return refuse(why, size, "It has no window");
        if (action == ACT_CLOSE_WINDOW && c->is_self)
            return refuse(why, size, "Use End process to close Task Manager");
        return true;
    case ACT_COUNT:
        break;
    }
    return refuse(why, size, "Not available");
}

bool action_person_only(enum proc_action action)
{
    switch (action) {
    case ACT_SUSPEND:
    case ACT_RESUME:
    case ACT_PRIORITY_IDLE:
    case ACT_PRIORITY_LOW:
    case ACT_PRIORITY_NORMAL:
    case ACT_PRIORITY_HIGH:
    case ACT_CLOSE_WINDOW:
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------- groups -- */

enum proc_group process_group(const struct proc_row *row, uint32_t our_uid)
{
    /* Process 1 and the services are the system's, whoever they run as. */
    if (row->flags & (PROCESS_ENTRY_INIT | PROCESS_ENTRY_SERVICE))
        return GROUP_SYSTEM;
    if (row->uid == our_uid)
        return GROUP_USER;
    /* root, the service accounts (100-999), nobody (the login screen). */
    if (row->uid < UID_PEOPLE_FIRST || row->uid == UID_NOBODY_ID)
        return GROUP_SYSTEM;
    return GROUP_OTHER;
}

const char *group_title(enum proc_group group)
{
    switch (group) {
    case GROUP_USER:   return "Your processes";
    case GROUP_SYSTEM: return "Kovalen processes";
    case GROUP_OTHER:  return "Other users' processes";
    default:           return "?";
    }
}

const char *group_key(enum proc_group group)
{
    switch (group) {
    case GROUP_USER:   return "yours";
    case GROUP_SYSTEM: return "kovalen";
    case GROUP_OTHER:  return "others";
    default:           return "";
    }
}

/* Does the kernel's line match the search? (As a program called
 * "Kernel" with no pid and no file would.) */
static bool kernel_matches(const char *filter)
{
    size_t flen = filter != NULL ? strlen(filter) : 0;
    if (flen == 0)
        return true;
    static const char name[] = "Kernel";
    return contains(name, sizeof name - 1, filter, flen);
}

/* ------------------------------------------------- the kernel's threads -- */

size_t kthreads_build(const struct kernel_thread_entry *in, size_t n, struct kthread_row *out,
                      size_t max)
{
    size_t count = 0;
    for (size_t i = 0; i < n && count < max; i++) {
        const struct kernel_thread_entry *e = &in[i];
        size_t length = strnlen(e->name, sizeof e->name);
        if (length == 0 || length >= sizeof e->name)
            continue;                   /* no name, or one without its end */
        struct kthread_row *r = &out[count++];
        memset(r, 0, sizeof *r);
        r->id = e->id;
        memcpy(r->name, e->name, length);
        for (size_t k = 0; k < length; k++)     /* nothing that moves the cursor */
            if ((unsigned char)r->name[k] < 0x20 || r->name[k] == 0x7f)
                r->name[k] = '?';
        r->cpu_ns = e->cpu_ns;
        r->cpu = e->state == KERNEL_THREAD_RUNNING ? e->cpu : -1;
        r->state = e->state;
        r->flags = e->flags;
    }
    return count;
}

void kthreads_compute_cpu(struct kthread_row *rows, size_t count, const struct kthread_row *old,
                          size_t old_count, uint64_t elapsed_ms, uint32_t cpus)
{
    for (size_t i = 0; i < count; i++) {
        if (old == NULL) {
            rows[i].cpu_permille = 0;   /* no interval to measure over */
            continue;
        }
        uint64_t before = 0;            /* not there before: made since */
        for (size_t j = 0; j < old_count; j++)
            if (old[j].id == rows[i].id) {
                before = old[j].cpu_ns;
                break;
            }
        uint64_t used_ns = rows[i].cpu_ns >= before ? rows[i].cpu_ns - before : 0;
        rows[i].cpu_permille = process_cpu_permille(used_ns / 1000000, elapsed_ms, cpus);
    }
}

const char *kthread_state_text(const struct kthread_row *row)
{
    switch (row->state) {
    case KERNEL_THREAD_RUNNING: return "Running";
    case KERNEL_THREAD_READY:   return "Ready";
    case KERNEL_THREAD_WAITING:
        return (row->flags & KERNEL_THREAD_IDLE_WAIT) ? "Idle" : "Waiting";
    default:                    return "?";
    }
}

static bool kthread_matches(const struct kthread_row *k, const char *filter)
{
    size_t flen = filter != NULL ? strnlen(filter, FILTER_MAX) : 0;
    return flen == 0 || contains(k->name, strnlen(k->name, sizeof k->name), filter, flen);
}

/* Is a before b in the view? (The sort's key where it means something for
 * a kernel thread; the order they were made otherwise, and on a tie.) */
static bool kthread_before(const struct kthread_row *a, const struct kthread_row *b,
                           enum column key, bool descending)
{
    int c = 0;
    if (key == COLUMN_CPU)
        c = a->cpu_permille < b->cpu_permille ? -1 : a->cpu_permille > b->cpu_permille;
    else if (key == COLUMN_CPU_TIME)
        c = a->cpu_ns < b->cpu_ns ? -1 : a->cpu_ns > b->cpu_ns;
    else if (key == COLUMN_NAME)
        c = strcmp(a->name, b->name);
    if (c != 0)
        return descending ? c > 0 : c < 0;
    return a->id < b->id;
}

size_t build_grouped_view(const struct proc_row *rows, size_t count, const char *filter,
                          enum column key, bool descending, uint32_t our_uid,
                          unsigned collapsed, bool kernel_line,
                          const struct kthread_row *kthreads, size_t kthread_count,
                          uint16_t *view, size_t counts[GROUP_COUNT])
{
    /* The sorted rows once; then each group takes its own in that order,
     * so sorting is the same within every group as without groups. */
    static uint16_t sorted[PROCESS_LIST_MAX];
    size_t n = build_view(rows, count, filter, key, descending, sorted);
    size_t in[GROUP_COUNT] = { 0 };
    for (size_t i = 0; i < n; i++)
        in[process_group(&rows[sorted[i]], our_uid)]++;

    /* The kernel's threads that show, sorted (insertion: a few dozen). */
    static uint16_t threads[KTHREAD_ROWS_MAX];
    size_t shown = 0;
    bool kernel_named = kernel_line && kernel_matches(filter);
    if (kthreads == NULL || kthread_count > KTHREAD_ROWS_MAX)
        kthread_count = kthreads == NULL ? 0 : KTHREAD_ROWS_MAX;
    for (size_t k = 0; kernel_line && k < kthread_count; k++) {
        if (!kernel_named && !kthread_matches(&kthreads[k], filter))
            continue;
        size_t at = shown++;
        while (at > 0 && kthread_before(&kthreads[k], &kthreads[threads[at - 1]], key,
                                        descending)) {
            threads[at] = threads[at - 1];
            at--;
        }
        threads[at] = (uint16_t)k;
    }
    bool kernel = kernel_named || shown > 0;

    size_t out = 0;
    for (int g = 0; g < GROUP_COUNT; g++) {
        size_t members = in[g] + (g == GROUP_SYSTEM && kernel ? 1 : 0);
        if (counts != NULL)
            counts[g] = members;
        if (members == 0)
            continue;
        view[out++] = VIEW_HEADER(g);
        if (collapsed & (1u << g))
            continue;
        if (g == GROUP_SYSTEM && kernel) {
            view[out++] = VIEW_KERNEL;
            for (size_t k = 0; k < shown; k++)
                view[out++] = VIEW_KTHREAD(threads[k]);
        }
        for (size_t i = 0; i < n; i++)
            if (process_group(&rows[sorted[i]], our_uid) == (enum proc_group)g)
                view[out++] = sorted[i];
    }
    return out;
}

void kernel_line_compute(const struct proc_row *rows, size_t count, uint32_t total_permille,
                         uint64_t all_threads, long kernel_threads,
                         const struct memory_stats *memory, struct kernel_line *out)
{
    uint32_t programs = 0;
    uint64_t threads = 0;
    for (size_t i = 0; i < count; i++) {
        if (rows[i].finished)
            continue;
        programs += rows[i].cpu_permille;
        threads += rows[i].threads;
    }
    out->cpu_permille = total_permille > programs ? total_permille - programs : 0;
    if (out->cpu_permille > PERMILLE_MAX)
        out->cpu_permille = PERMILLE_MAX;
    if (kernel_threads >= 0)
        out->threads = (uint32_t)kernel_threads;    /* as many as its rows */
    else
        out->threads = all_threads > threads ? (uint32_t)(all_threads - threads) : 0;
    out->memory_bytes = memory != NULL ? memory->kernel_heap + memory->page_tables : 0;
}

/* ----------------------------------------------------------- services -- */

/* A name initk sent: it must end inside its field and be a service name. */
static bool service_name_ok(const char name[INIT_SERVICE_NAME_SIZE])
{
    if (strnlen(name, INIT_SERVICE_NAME_SIZE) >= INIT_SERVICE_NAME_SIZE)
        return false;
    return init_service_name_valid(name);
}

static void copy_field(char *out, size_t out_size, const char *in, size_t in_size)
{
    size_t n = strnlen(in, in_size);
    if (n >= out_size)
        n = out_size - 1;
    memcpy(out, in, n);
    out[n] = '\0';
    for (size_t i = 0; i < n; i++)          /* nothing that moves the cursor */
        if ((unsigned char)out[i] < 0x20)
            out[i] = '?';
}

size_t services_build(const struct init_service_brief *briefs, size_t brief_count,
                      const struct init_service_status *statuses, const int *status_errors,
                      struct service_row *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < brief_count && n < max; i++) {
        const struct init_service_brief *b = &briefs[i];
        if (!service_name_ok(b->name))
            continue;
        bool twice = false;
        for (size_t k = 0; k < n; k++)
            if (strcmp(out[k].name, b->name) == 0)
                twice = true;
        if (twice)
            continue;
        struct service_row *r = &out[n++];
        memset(r, 0, sizeof *r);
        strlcpy(r->name, b->name, sizeof r->name);
        r->state = b->state;
        r->flags = b->flags;
        r->boot = b->boot;
        r->restarts = b->restarts;
        if (statuses == NULL || (status_errors != NULL && status_errors[i] != 0))
            continue;
        const struct init_service_status *st = &statuses[i];
        if (strncmp(st->name, b->name, INIT_SERVICE_NAME_SIZE) != 0)
            continue;                   /* an answer about another one */
        copy_field(r->description, sizeof r->description, st->description,
                   sizeof st->description);
        copy_field(r->why, sizeof r->why, st->why, sizeof st->why);
        copy_field(r->user, sizeof r->user, st->user, sizeof st->user);
        r->pid = st->pid > 0 ? st->pid : 0;
        r->since_ms = st->since_ms;
        /* The STATUS is newer than the LIST line: its state wins. */
        r->state = st->state;
        r->flags = st->flags;
        r->boot = st->boot;
        r->boot_list = st->boot_list;
        r->restarts = st->restarts;
        r->last_exit = st->last_exit;
        r->detailed = true;
    }
    return n;
}

uint32_t service_action_op(enum service_action a)
{
    switch (a) {
    case SERVICE_START:   return INIT_MSG_START;
    case SERVICE_STOP:    return INIT_MSG_STOP;
    case SERVICE_RESTART: return INIT_MSG_RESTART;
    case SERVICE_ENABLE:  return INIT_MSG_ENABLE;
    case SERVICE_DISABLE: return INIT_MSG_DISABLE;
    default:              return 0;
    }
}

const char *service_action_verb(enum service_action a)
{
    switch (a) {
    case SERVICE_START:   return "start";
    case SERVICE_STOP:    return "stop";
    case SERVICE_RESTART: return "restart";
    case SERVICE_ENABLE:  return "enable";
    case SERVICE_DISABLE: return "disable";
    default:              return "?";
    }
}

static bool service_running(uint8_t state)
{
    return state == INIT_STATE_STARTING || state == INIT_STATE_READY;
}

bool service_action_allowed(enum service_action a, const struct service_context *c, char *why,
                            size_t size)
{
    if (why != NULL && size > 0)
        why[0] = '\0';
    if (!c->init_up)
        return refuse(why, size, "initk, the service manager, is not running");
    if (!c->has_row)
        return refuse(why, size, "Select a service first");
    if (a >= SERVICE_ACTION_COUNT)
        return refuse(why, size, "Not available");
    if (a == SERVICE_ENABLE || a == SERVICE_DISABLE) {
        /* At the next boot: a service left out of this one included. */
        if (!c->we_are_root)
            return refuse(why, size, "Only root may change what starts at boot");
        if (a == SERVICE_DISABLE && c->boot == INIT_BOOT_REQUIRED)
            return refuse(why, size, "The system needs it: it can't be disabled");
        if (a == SERVICE_DISABLE && c->boot == INIT_BOOT_DISABLED)
            return refuse(why, size, "It is disabled at boot already");
        if (a == SERVICE_ENABLE && c->boot != INIT_BOOT_DISABLED)
            return refuse(why, size, "It starts at boot already");
        return true;
    }
    if (c->flags & INIT_SERVICE_LEFT_OUT)
        return refuse(why, size, "It is left out of this boot");
    if (!c->we_are_root)
        return refuse(why, size, "Only root may start, stop or restart services");
    if ((c->flags & INIT_SERVICE_PROTECTED) && a != SERVICE_START)
        return refuse(why, size, "It is protected: nobody may stop it, root included");
    if (a == SERVICE_START && (service_running(c->state) || c->state == INIT_STATE_STOPPING))
        return refuse(why, size, "It is running already");
    if (a == SERVICE_STOP && c->state == INIT_STATE_STOPPED)
        return refuse(why, size, "It is stopped already");
    if (a == SERVICE_STOP && c->state == INIT_STATE_STOPPING)
        return refuse(why, size, "It is stopping already");
    return true;
}

void service_error_text(enum service_action a, const char *name, uint8_t flags, int err,
                        char *out, size_t size)
{
    const char *verb = service_action_verb(a);
    if (a == SERVICE_ENABLE || a == SERVICE_DISABLE) {
        bool on = a == SERVICE_ENABLE;
        if (err == 0)
            snprintf(out, size, "%s %s at the next boot.", name, on ? "will start"
                                                                   : "will not start");
        else if (err == -EPERM)
            snprintf(out, size, "initk refused: only root may %s a service at boot, and never "
                     "one the system needs.", verb);
        else if (err == -ETIMEDOUT)
            snprintf(out, size, "initk did not answer in time; it may still %s %s.", verb, name);
        else if (err == -EBUSY)
            snprintf(out, size, "Root's list of services at boot is being saved by another "
                     "program; nothing changed. Try again.");
        else
            snprintf(out, size, "%s could not be %sd at boot: %s.", name, verb,
                     error_name(err));
        return;
    }
    switch (err) {
    case 0:
        snprintf(out, size, "Asked initk to %s %s.", verb, name);
        break;
    case -EPERM:
        if (a != SERVICE_START && (flags & INIT_SERVICE_PROTECTED))
            snprintf(out, size, "%s is protected: nobody may %s it, root included. initk "
                     "refused.", name, verb);
        else
            snprintf(out, size, "initk refused: only root may %s a service.", verb);
        break;
    case -EALREADY:
        snprintf(out, size, "%s is already %s; nothing to do.", name,
                 a == SERVICE_STOP ? "stopped" : "running");
        break;
    case -ENOENT:
        snprintf(out, size, "initk has no service called %s (or initk is not running).", name);
        break;
    case -EINVAL:
        snprintf(out, size, "%s is left out of this boot; initk can't %s it.", name, verb);
        break;
    case -EBUSY:
        snprintf(out, size, "The system is shutting down.");
        break;
    case -ETIMEDOUT:
        snprintf(out, size, "initk did not answer in time; it may still %s %s.", verb, name);
        break;
    default:
        snprintf(out, size, "%s could not be %s: %s.", name,
                 a == SERVICE_START ? "started" : a == SERVICE_STOP ? "stopped" : "restarted",
                 error_name(err));
        break;
    }
}

void service_state_text(const struct service_row *row, char *out, size_t size)
{
    const char *state = init_state_text(row->state);
    if ((row->state == INIT_STATE_FAILED || row->state == INIT_STATE_WAITING ||
         (row->flags & INIT_SERVICE_LEFT_OUT)) && row->why[0] != '\0')
        snprintf(out, size, "%s: %s", (row->flags & INIT_SERVICE_LEFT_OUT) ? "left out" : state,
                 row->why);
    else if (row->flags & INIT_SERVICE_LEFT_OUT)
        snprintf(out, size, "left out of this boot");
    else
        strlcpy(out, state, size);
}

/* ------------------------------------------------- memory composition -- */

void memory_composition(const struct memory_stats *m, uint64_t parts[MEM_PART_COUNT])
{
    for (int i = 0; i < MEM_PART_COUNT; i++)
        parts[i] = 0;
    uint64_t available = m->available < m->managed ? m->available : m->managed;
    uint64_t used = m->managed - available;
    /* Hand out the memory in use, part by part, never more than is left:
     * a part read a moment after another can't make the bar overflow. */
    uint64_t left = used;
    const struct { enum mem_part part; uint64_t bytes; } counted[] = {
        { MEM_PROGRAMS, m->programs },
        { MEM_SHARED, m->shared },
        { MEM_FILE_CACHE, m->file_cache + m->page_cache },
        { MEM_KERNEL_HEAP, m->kernel_heap },
        { MEM_PAGE_TABLES, m->page_tables },
    };
    for (size_t i = 0; i < sizeof counted / sizeof counted[0]; i++) {
        uint64_t take = counted[i].bytes < left ? counted[i].bytes : left;
        parts[counted[i].part] = take;
        left -= take;
    }
    parts[MEM_KERNEL_OTHER] = left;             /* stacks, drivers, ...     */
    parts[MEM_FREE] = available;
    /* What the firmware calls RAM but the kernel never hands out. */
    parts[MEM_RESERVED] = m->reported > m->managed ? m->reported - m->managed : 0;
}

/* ---------------------------------------------------------- formatting -- */

void format_bytes(uint64_t bytes, char *out, size_t size)
{
    const uint64_t kib = 1024, mib = kib * 1024;
    if (bytes < mib) {
        snprintf(out, size, "%lu KB", (unsigned long)((bytes + kib - 1) / kib));
    } else if (bytes < 1000 * mib && (bytes * 10 + mib / 2) / mib < 10000) {
        /* Tenths of a MB, rounded: 1.25 MB -> "1.3 MB". Rounded first,
         * then the unit chosen (audit 17 L3): 999.96 MB is "1.0 GB",
         * never "1000.0 MB". */
        uint64_t tenths = (bytes * 10 + mib / 2) / mib;
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(tenths / 10),
                 (unsigned long)(tenths % 10));
    } else {
        uint64_t tenths = (bytes / mib * 10 + 512) / 1024;
        snprintf(out, size, "%lu.%lu GB", (unsigned long)(tenths / 10),
                 (unsigned long)(tenths % 10));
    }
}

void format_permille(uint32_t permille, char *out, size_t size)
{
    if (permille > PERMILLE_MAX)
        permille = PERMILLE_MAX;
    if (permille == 0 || permille == PERMILLE_MAX)
        snprintf(out, size, "%u%%", permille / 10);
    else
        snprintf(out, size, "%u.%u%%", permille / 10, permille % 10);
}

void format_uptime(uint64_t ms, char *out, size_t size)
{
    uint64_t seconds = ms / 1000;
    snprintf(out, size, "%lu:%02lu:%02lu:%02lu", (unsigned long)(seconds / 86400),
             (unsigned long)(seconds / 3600 % 24), (unsigned long)(seconds / 60 % 60),
             (unsigned long)(seconds % 60));
}

const char *priority_name(unsigned priority)
{
    static const char *const names[] = { "Idle", "Low", "Normal", "High" };
    return priority < 4 ? names[priority] : "?";
}

/* ------------------------------------------------------ memory bands -- */

const char *band_name(unsigned band)
{
    switch (band) {
    case MEMORY_BAND_SYSTEM:     return "System";
    case MEMORY_BAND_FRONT:      return "In front";
    case MEMORY_BAND_APPS:       return "Apps";
    case MEMORY_BAND_BACKGROUND: return "Background";
    default:                     return "?";
    }
}

const char *band_key(unsigned band)
{
    switch (band) {
    case MEMORY_BAND_SYSTEM:     return "system";
    case MEMORY_BAND_FRONT:      return "front";
    case MEMORY_BAND_APPS:       return "apps";
    case MEMORY_BAND_BACKGROUND: return "background";
    default:                     return "";
    }
}

unsigned band_from_detail_flags(uint32_t flags)
{
    return (flags & PROCESS_DETAIL_BAND_MASK) >> PROCESS_DETAIL_BAND_SHIFT;
}

bool band_move_allowed(const struct band_context *c, unsigned target, char *why, size_t size)
{
    /* The kernel's rules (process_set_memory_band), in the order a
     * person would look for the reason: what the program is first, then
     * who asks. */
    if (target != MEMORY_BAND_APPS && target != MEMORY_BAND_BACKGROUND)
        return refuse(why, size, "Only Apps and Background can be chosen");
    if (!c->known)
        return refuse(why, size, "Its memory band is not known");
    if (c->finished)
        return refuse(why, size, "It has already ended");
    if (c->now == MEMORY_BAND_SYSTEM)
        return refuse(why, size, "It is a service: its band is System and never changes");
    if (c->now == MEMORY_BAND_FRONT)
        return refuse(why, size, "It is the app in front: the desktop sets that band "
                                 "while you use it");
    if (c->now == target)
        return refuse(why, size, target == MEMORY_BAND_APPS ? "It is in Apps already"
                                                            : "It is in Background already");
    if (c->not_ours)
        return refuse(why, size, "Only its owner or root can change this");
    if (target == MEMORY_BAND_APPS && c->by_agent)
        return refuse(why, size, "An agent can only move programs into Background; "
                                 "Apps is the person's choice");
    return true;
}

void band_error_text(int err, unsigned target, char *out, size_t size)
{
    switch (err) {
    case -EPERM:
        /* The kernel says EPERM for several rules: SIGNAL_SEND's (its
         * owner or root, and then only a program the caller started or
         * while the caller is in front; an agent only its own agent's
         * programs), and a service (whose band never changes). */
        strlcpy(out, "Only its owner or root, a program it started or while it is in "
                     "front, an agent only its own programs; a service's band never "
                     "changes", size);
        break;
    case -EACCES:
        strlcpy(out, "An agent can only move programs into Background; Apps is the "
                     "person's choice", size);
        break;
    case -ESRCH:
        strlcpy(out, "It is no longer running", size);
        break;
    case -EINVAL:
        snprintf(out, size, "%s can't be chosen: only Apps and Background can",
                 band_name(target));
        break;
    default:
        snprintf(out, size, "the kernel said %s", error_name(err < 0 ? -err : err));
        break;
    }
}

void format_status(const struct proc_row *row, char *out, size_t size)
{
    if (!row->finished) {
        snprintf(out, size, (row->flags & PROCESS_ENTRY_SUSPENDED) ? "Suspended" : "Running");
        return;
    }
    char how[64];
    describe_exit_code(row->exit_code, how, sizeof how);
    snprintf(out, size, "Ended (%s)", how);
}

/* "value unit" with one decimal below 100 units and none above ("12.3
 * Kbps", "450 Kbps"), `value` counted in units of `unit_size` (at most
 * 2^34, so nothing below can overflow for any realistic speed). */
static void format_scaled(uint64_t value, uint64_t unit_size, const char *unit, char *out,
                          size_t size)
{
    uint64_t tenths = value / unit_size * 10 + (value % unit_size * 10 + unit_size / 2) / unit_size;
    if (tenths >= 1000)
        snprintf(out, size, "%lu %s", (unsigned long)((value + unit_size / 2) / unit_size),
                 unit);
    else
        snprintf(out, size, "%lu.%lu %s", (unsigned long)(tenths / 10),
                 (unsigned long)(tenths % 10), unit);
}

/* The bigger unit starts where the smaller would round to 1000 ("999
 * Kbps", then "1.0 Mbps" - never "1000 Kbps"). */
#define NEXT_UNIT_AT(unit) ((unit) * 1000 - (unit) / 2)

void format_bits_rate(uint64_t bps, char *out, size_t size)
{
    /* Networks count in powers of 1000: 1 Mbps = 1,000,000 bits/s. */
    if (bps < 1000)
        snprintf(out, size, "%lu bps", (unsigned long)bps);
    else if (bps < NEXT_UNIT_AT(1000ull))
        format_scaled(bps, 1000, "Kbps", out, size);
    else if (bps < NEXT_UNIT_AT(1000000ull))
        format_scaled(bps, 1000000, "Mbps", out, size);
    else
        format_scaled(bps, 1000000000ull, "Gbps", out, size);
}

void format_bytes_rate(uint64_t bytes, char *out, size_t size)
{
    /* Storage, like format_bytes, counts in powers of 1024. */
    const uint64_t k = 1024, m = k * 1024, g = m * 1024;
    if (bytes < 1000)
        snprintf(out, size, "%lu B/s", (unsigned long)bytes);
    else if (bytes < NEXT_UNIT_AT(k))
        format_scaled(bytes, k, "KB/s", out, size);
    else if (bytes < NEXT_UNIT_AT(m))
        format_scaled(bytes, m, "MB/s", out, size);
    else
        format_scaled(bytes, g, "GB/s", out, size);
}

void format_count(uint64_t n, char *out, size_t size)
{
    char digits[24];
    int length = snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    char grouped[32];
    size_t g = 0;
    for (int i = 0; i < length; i++) {
        if (i > 0 && (length - i) % 3 == 0)
            grouped[g++] = ',';
        grouped[g++] = digits[i];
    }
    grouped[g] = '\0';
    strlcpy(out, grouped, size);
}

void format_duration(uint64_t seconds, char *out, size_t size)
{
    uint64_t minutes = seconds / 60, hours = minutes / 60, days = hours / 24;
    if (seconds < 60)
        snprintf(out, size, "%lu s", (unsigned long)seconds);
    else if (minutes < 60)
        snprintf(out, size, "%lu min", (unsigned long)minutes);
    else if (hours < 24)
        snprintf(out, size, "%lu h %lu min", (unsigned long)hours, (unsigned long)(minutes % 60));
    else
        snprintf(out, size, "%lu d %lu h", (unsigned long)days, (unsigned long)(hours % 24));
}

void format_cpu_time(uint64_t ms, char *out, size_t size)
{
    uint64_t seconds = ms / 1000;
    snprintf(out, size, "%lu:%02lu:%02lu", (unsigned long)(seconds / 3600),
             (unsigned long)(seconds / 60 % 60), (unsigned long)(seconds % 60));
}

void format_clock(int64_t unix_seconds, char *out, size_t size)
{
    /* The time of day: what is left over after whole days (86400 s). The
     * clock never goes before 1970 here, but a negative value must still
     * give a time of day, not "-3:-02:..". */
    int64_t day = unix_seconds % 86400;
    if (day < 0)
        day += 86400;
    snprintf(out, size, "%02d:%02d:%02d", (int)(day / 3600), (int)(day / 60 % 60),
             (int)(day % 60));
}

void format_mhz(uint32_t mhz, char *out, size_t size)
{
    if (mhz == 0)
        snprintf(out, size, "%s", "");
    else if (mhz < 1000)
        snprintf(out, size, "%u MHz", mhz);
    else                                /* hundredths of a GHz, rounded */
        snprintf(out, size, "%u.%02u GHz", (mhz + 5) / 1000, (mhz + 5) % 1000 / 10);
}

void format_ipv4(uint32_t a, char *out, size_t size)
{
    if (a == 0)
        snprintf(out, size, "-");
    else
        snprintf(out, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF,
                 a & 0xFF);
}

void format_mac(const uint8_t mac[6], char *out, size_t size)
{
    snprintf(out, size, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
}
