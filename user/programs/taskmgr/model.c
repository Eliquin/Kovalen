/*
 * model.c - the Task Manager's arithmetic, apart from everything else.
 *
 * Nothing here makes a system call or draws a pixel: these functions take
 * numbers and return numbers. That is deliberate - the parts of a task
 * manager most likely to be subtly wrong are the ones that LOOK right on
 * screen: a percentage computed from counters that wrapped around, a
 * division by an interval that happened to be zero, a sort that reorders
 * equal rows every second so the table flickers. `taskmgr --selftest`
 * (selftest.c) drives these functions with made-up samples and checks
 * every one of those cases; the kernel test suite runs it.
 *
 * Percentages are kept in TENTHS of a percent ("permille", 0..1000) as
 * integers: the user library has no printf for floating point, and
 * integers make the rounding exact and testable.
 */
#include "taskmgr.h"

/* -------------------------------------------------------- ring buffer -- */

void ring_clear(struct ring *r)
{
    memset(r, 0, sizeof *r);
}

void ring_push(struct ring *r, uint32_t value)
{
    if (value > PERMILLE_MAX)
        value = PERMILLE_MAX;
    /* `next` always stays inside the array (it is reduced modulo the
     * length at every step), so a corrupted count can't make us write
     * outside it. */
    r->values[r->next % HISTORY_LENGTH] = (uint16_t)value;
    r->next = (r->next + 1) % HISTORY_LENGTH;
    if (r->count < HISTORY_LENGTH)
        r->count++;
}

uint16_t ring_get(const struct ring *r, uint32_t i)
{
    if (i >= r->count || r->count > HISTORY_LENGTH)
        return 0;
    /* The oldest valid value is `count` places behind `next`. Adding
     * HISTORY_LENGTH first keeps the subtraction from going negative. */
    uint32_t oldest = (r->next + HISTORY_LENGTH - r->count) % HISTORY_LENGTH;
    return r->values[(oldest + i) % HISTORY_LENGTH];
}

uint16_t ring_latest(const struct ring *r)
{
    return r->count > 0 ? ring_get(r, r->count - 1) : 0;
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
    case COLUMN_CPU:     return COMPARE(a->cpu_permille, b->cpu_permille);
    case COLUMN_MEMORY:  return COMPARE(a->memory_bytes, b->memory_bytes);
    case COLUMN_THREADS: return COMPARE(a->threads, b->threads);
    case COLUMN_HANDLES: return COMPARE(a->handles, b->handles);
    case COLUMN_COUNT:   break;
    }
    return 0;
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
    /* The name, as a substring, ignoring case. */
    size_t nlen = strnlen(row->name, sizeof row->name);
    for (size_t start = 0; start + flen <= nlen; start++) {
        size_t k = 0;
        while (k < flen && lower((unsigned char)row->name[start + k]) ==
                               lower((unsigned char)filter[k]))
            k++;
        if (k == flen)
            return true;
    }
    return false;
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
     * Descending order negates the comparison, which keeps it stable:
     * equal rows still keep their pid order.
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

/* ---------------------------------------------------------- formatting -- */

void format_bytes(uint64_t bytes, char *out, size_t size)
{
    const uint64_t kib = 1024, mib = kib * 1024;
    if (bytes < mib) {
        snprintf(out, size, "%lu KB", (unsigned long)((bytes + kib - 1) / kib));
    } else if (bytes < 1000 * mib) {
        /* Tenths of a MB, rounded: 1.25 MB -> "1.3 MB". */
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

void format_status(const struct proc_row *row, char *out, size_t size)
{
    if (!row->finished) {
        snprintf(out, size, "Running");
        return;
    }
    char how[64];
    describe_exit_code(row->exit_code, how, sizeof how);
    snprintf(out, size, "Ended (%s)", how);
}
