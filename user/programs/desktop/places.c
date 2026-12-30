/*
 * places.c - where the desktop's icons stand: the grid's arithmetic and
 * the saved places (K260). icons.c draws and moves the icons; everything
 * here is plain computation on cells, or the settings file, so the
 * self-test can check it without a screen.
 *
 * THE GRID
 * Cells of one icon each, `columns` x `rows` of them in the work area,
 * numbered column by column from the top left (the reading order: down
 * the first column, then the next). An icon stands in one cell.
 *
 * WHERE EACH ICON GOES (places_arrange)
 *   1. An icon with a saved place takes it - if that cell is on the
 *      screen and not taken already (two names saved on one cell: the
 *      first in name order keeps it, the other is placed as in 2).
 *   2. Every other icon takes the first free cell in reading order, in
 *      name order (folders first, as Files sorts).
 * So with nothing saved the grid is simply sorted by name, and new icons
 * fill the gaps around the ones that were put somewhere.
 * More icons than cells: the last cell (bottom right) shows "N more"
 * instead of an icon - it opens the folder in Files - and the icons left
 * over (the last in name order, among those without a cell) are not
 * shown. Nothing is hidden without saying so.
 * A smaller screen (or the other layout's work area) leaves some saved
 * cells off the grid: those icons are placed as in 2, and their saved
 * places are kept, so they come back when the screen does.
 *
 * THE SAVED PLACES
 * In the person's desktop.conf (the settings library), section [icons],
 * one entry per name:
 *
 *   [icons]
 *   p1f0c9a3be4d27781 = "3,1,Holiday photos"
 *
 * K1023: with "Align icons to grid" off (desk_icons.h), an icon put
 * somewhere stays at that pixel; its entry is then "@X,Y,NAME", X and Y
 * its logical offset from the start corner at 100 % scale (so the place
 * mirrors with the start corner and keeps its look at another scale).
 * A cell entry stands at that cell's pixel while the grid is off, and a
 * free one snaps to its nearest cell while it is on. An older desktop
 * reads a free entry as damaged and arranges that icon as in 2.
 *
 * The key is "p" and a 64-bit FNV-1a hash of the name in hex (section
 * and key names may only hold letters, digits, '_', '-' and '.', file
 * names anything); the value is "COLUMN,ROW,NAME", and the name in it
 * must match, so two names with one hash never take each other's place.
 * At most PLACES_MAX entries and about PLACES_BYTES of them: the file is
 * shared with the desktop's other settings and must stay well under the
 * library's 64 KiB. Icons past that are arranged as in 2 and not saved.
 */
#include "desktop.h"

#define PLACES_SECTION  "icons"
#define PLACES_MAX      300             /* entries kept in desktop.conf    */
#define PLACES_BYTES    (24 * 1024)     /* ... and about this much text    */
#define PLACES_FAR      999             /* columns and rows beyond: refused */
#define SEQUENCE_SECTION "icon-sequence" /* K1028: Auto arrange's own order */

/* ------------------------------------------------------------- the grid -- */

static long cell_index(int32_t column, int32_t row, int32_t rows)
{
    return (long)column * rows + row;
}

static bool on_grid(int32_t column, int32_t row, int32_t columns, int32_t rows)
{
    return column >= 0 && row >= 0 && column < columns && row < rows;
}

size_t places_arrange(const struct place_want *want, size_t count, int32_t columns,
                      int32_t rows, struct icon_cell *out, bool *more)
{
    if (columns < 1)
        columns = 1;
    if (rows < 1)
        rows = 1;
    long cells = (long)columns * rows;
    bool overflow = (long)count > cells;
    *more = overflow;
    for (size_t i = 0; i < count; i++)
        out[i] = (struct icon_cell){ .column = -1, .row = -1 };
    bool *taken = calloc((size_t)cells, sizeof *taken);
    if (overflow && taken != NULL)
        taken[cells - 1] = true;        /* the "more" cell                  */
    size_t shown = 0;
    /* 1. Saved places, first come first served. (No memory for the map:
     *    everything is arranged as in 2, which needs none.) */
    for (size_t i = 0; i < count && taken != NULL; i++) {
        if (!want[i].saved || !on_grid(want[i].column, want[i].row, columns, rows))
            continue;
        long at = cell_index(want[i].column, want[i].row, rows);
        if (taken[at])
            continue;
        taken[at] = true;
        out[i].column = (int16_t)want[i].column;
        out[i].row = (int16_t)want[i].row;
        shown++;
    }
    /* 2. The rest in the free cells, in reading order. */
    long usable = overflow ? cells - 1 : cells, cursor = 0;
    for (size_t i = 0; i < count; i++) {
        if (out[i].column >= 0)
            continue;
        while (cursor < usable && taken != NULL && taken[cursor])
            cursor++;
        if (cursor >= usable)
            break;                      /* no room: not shown (the "more") */
        if (taken != NULL)
            taken[cursor] = true;
        out[i].column = (int16_t)(cursor / rows);
        out[i].row = (int16_t)(cursor % rows);
        cursor++;
        shown++;
    }
    free(taken);
    return shown;
}

/* The free cell nearest (column, row) - the straight-line distance, the
 * earliest in reading order among equals - or false when none is free. */
static bool nearest_free(const bool *taken, int32_t columns, int32_t rows, int32_t column,
                         int32_t row, int32_t *out_column, int32_t *out_row)
{
    long best = -1, best_distance = 0;
    for (int32_t c = 0; c < columns; c++)
        for (int32_t r = 0; r < rows; r++) {
            if (taken[cell_index(c, r, rows)])
                continue;
            long dc = c - column, dr = r - row, distance = dc * dc + dr * dr;
            if (best < 0 || distance < best_distance) {
                best = cell_index(c, r, rows);
                best_distance = distance;
            }
        }
    if (best < 0)
        return false;
    *out_column = (int32_t)(best / rows);
    *out_row = (int32_t)(best % rows);
    return true;
}

bool places_move(struct icon_cell *cells, size_t count, const bool *moving, size_t first,
                 int32_t dc, int32_t dr, int32_t columns, int32_t rows, bool more)
{
    if (columns < 1 || rows < 1 || (dc == 0 && dr == 0))
        return false;
    long total = (long)columns * rows;
    bool *taken = calloc((size_t)total, sizeof *taken);
    if (taken == NULL)
        return false;
    if (more)
        taken[total - 1] = true;
    /* What stays where it is holds its cell; what moves lets go of its. */
    for (size_t i = 0; i < count; i++)
        if (!moving[i] && cells[i].column >= 0 &&
            on_grid(cells[i].column, cells[i].row, columns, rows))
            taken[cell_index(cells[i].column, cells[i].row, rows)] = true;
    /* The icon that was pressed first (it goes exactly where it was
     * dropped, if it can), then the others in their order, each to the
     * same offset or, where that is off the grid or taken, the nearest
     * free cell to it. Their own old cells are free, so there is always
     * room for every one. */
    for (size_t pass = 0; pass < count + 1; pass++) {
        size_t i = pass == 0 ? first : pass - 1;
        if (i >= count || (pass > 0 && i == first) || !moving[i] || cells[i].column < 0)
            continue;
        int32_t column = cells[i].column + dc, row = cells[i].row + dr;
        if (!on_grid(column, row, columns, rows) || taken[cell_index(column, row, rows)]) {
            int32_t want_column = column < 0 ? 0 : column >= columns ? columns - 1 : column;
            int32_t want_row = row < 0 ? 0 : row >= rows ? rows - 1 : row;
            if (!nearest_free(taken, columns, rows, want_column, want_row, &column, &row))
                continue;               /* can't happen: see above          */
        }
        taken[cell_index(column, row, rows)] = true;
        cells[i].column = (int16_t)column;
        cells[i].row = (int16_t)row;
        cells[i].free = false;          /* moved onto a cell               */
    }
    free(taken);
    return true;
}

/* ------------------------------------------------------ the saved places -- */

/* "p" and the name's 64-bit FNV-1a hash in hex: a key the settings file
 * takes, whatever the name holds. */
static void place_key(const char *name, char key[PLACE_KEY_SIZE])
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++) {
        h ^= *p;
        h *= 0x100000001B3ull;
    }
    snprintf(key, PLACE_KEY_SIZE, "p%016llx", (unsigned long long)h);
}

/* A non-negative number up to `far`, then `stop`. */
static bool parse_part(const char **text, char stop, int32_t *out, int32_t far)
{
    const char *p = *text;
    int32_t n = 0;
    if (*p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (*p++ - '0');
        if (n > far)
            return false;
    }
    if (*p++ != stop)
        return false;
    *text = p;
    *out = n;
    return true;
}

/* "COLUMN,ROW,NAME" (a cell) or "@X,Y,NAME" (K1023: a free place, each
 * number up to DESK_FREE_FAR): the numbers, and where the name starts. */
static const char *parse_place_any(const char *value, bool *is_free, int32_t *a, int32_t *b)
{
    if (value == NULL)
        return NULL;
    *is_free = value[0] == '@';
    if (*is_free)
        value++;
    int32_t far = *is_free ? DESK_FREE_FAR : PLACES_FAR;
    if (!parse_part(&value, ',', a, far) || !parse_part(&value, ',', b, far))
        return NULL;
    return value;
}

/* Either kind: the name, for pruning. */
static const char *parse_place(const char *value, int32_t *a, int32_t *b)
{
    bool is_free;
    return parse_place_any(value, &is_free, a, b);
}

bool places_get(struct settings *s, const char *name, int32_t *column, int32_t *row)
{
    struct place_want w;
    places_want(s, name, &w);
    if (!w.saved || w.free)
        return false;
    *column = w.column;
    *row = w.row;
    return true;
}

void places_want(struct settings *s, const char *name, struct place_want *want)
{
    *want = (struct place_want){ 0 };
    char key[PLACE_KEY_SIZE];
    place_key(name, key);
    bool is_free = false;
    int32_t a = 0, b = 0;
    const char *saved = parse_place_any(settings_get_string(s, PLACES_SECTION, key, NULL),
                                        &is_free, &a, &b);
    if (saved == NULL || strcmp(saved, name) != 0)
        return;
    want->saved = true;
    want->free = is_free;
    if (is_free) {
        want->x = a;
        want->y = b;
    } else {
        want->column = a;
        want->row = b;
    }
}

/* Every key in [icons], copied (they change as entries are set and
 * removed): a malloc'd array of keys, or NULL. */
struct key_list {
    char  (*keys)[PLACE_KEY_SIZE];
    size_t count, capacity;
    size_t bytes;                       /* the entries' text, about        */
    const char *section;                /* NULL: PLACES_SECTION            */
};

static void collect_key(void *context, const char *section, const char *key, const char *text,
                        enum settings_type type, enum settings_source source)
{
    struct key_list *l = context;
    const char *wanted = l->section != NULL ? l->section : PLACES_SECTION;
    if (strcmp(section, wanted) != 0 || source != SETTINGS_FROM_USER ||
        strlen(key) >= PLACE_KEY_SIZE)
        return;
    (void)type;
    if (l->count == l->capacity) {
        size_t capacity = l->capacity ? l->capacity * 2 : 32;
        void *more = realloc(l->keys, capacity * PLACE_KEY_SIZE);
        if (more == NULL)
            return;
        l->keys = more;
        l->capacity = capacity;
    }
    strlcpy(l->keys[l->count++], key, PLACE_KEY_SIZE);
    l->bytes += strlen(key) + 3 + strlen(text) + 1;
}

static bool key_known(const struct key_list *l, const char *key)
{
    for (size_t i = 0; i < l->count; i++)
        if (strcmp(l->keys[i], key) == 0)
            return true;
    return false;
}

/* About what one more entry adds to the file: the key, " = ", the quoted
 * value with every byte escaped at worst, the newline. */
static size_t entry_bytes(const char *name)
{
    return PLACE_KEY_SIZE + 3 + 2 + 14 + 2 * strlen(name) + 1;   /* "@32767,32767," */
}

static int set_place(struct settings *s, const char *key, const char *name, bool is_free,
                     int32_t a, int32_t b)
{
    char value[FILE_NAME_MAX + 32];
    if (is_free && (a < 0 || b < 0 || a > DESK_FREE_FAR || b > DESK_FREE_FAR))
        return 0;                       /* can't be read back: not saved   */
    snprintf(value, sizeof value, "%s%d,%d,%s", is_free ? "@" : "", (int)a, (int)b, name);
    const char *now = settings_get_string(s, PLACES_SECTION, key, NULL);
    if (now != NULL && strcmp(now, value) == 0)
        return 0;                       /* already so: no change to save  */
    return settings_set_string(s, PLACES_SECTION, key, value);
}

int places_store(struct settings *s, const char *const *names, const struct icon_cell *cells,
                 size_t count, bool all)
{
    if (s == NULL)
        return -EINVAL;
    struct key_list l = { 0 };
    settings_each(s, collect_key, &l);
    if (all) {
        /* The person arranged the icons: entries of names no longer in
         * the folder go (a shown icon's entry is written again below). */
        for (size_t k = 0; k < l.count; k++) {
            int32_t column, row;
            const char *name = parse_place(settings_get_string(s, PLACES_SECTION, l.keys[k],
                                                               NULL), &column, &row);
            bool present = false;
            for (size_t i = 0; name != NULL && i < count && !present; i++)
                present = strcmp(names[i], name) == 0;
            if (!present) {
                settings_remove(s, PLACES_SECTION, l.keys[k]);
                l.keys[k][0] = '\0';
            }
        }
    }
    size_t entries = 0;
    for (size_t k = 0; k < l.count; k++)
        entries += l.keys[k][0] != '\0';
    int err = 0;
    for (size_t i = 0; i < count && err >= 0; i++) {
        if (cells[i].column < 0)
            continue;                   /* not shown: its entry stays     */
        char key[PLACE_KEY_SIZE];
        place_key(names[i], key);
        bool known = key_known(&l, key) &&
                     settings_get_string(s, PLACES_SECTION, key, NULL) != NULL;
        if (known && !all)
            continue;                   /* never moved over: kept as is   */
        if (!known) {
            if (entries + 1 > PLACES_MAX || l.bytes + entry_bytes(names[i]) > PLACES_BYTES)
                continue;               /* full: arranged, not saved      */
            entries++;
            l.bytes += entry_bytes(names[i]);
        }
        err = cells[i].free ? set_place(s, key, names[i], true, cells[i].x, cells[i].y)
                            : set_place(s, key, names[i], false, cells[i].column, cells[i].row);
        if (err == -E2BIG)
            err = 0;                    /* a line too long: not saved     */
    }
    free(l.keys);
    int saved = settings_save(s);
    return err < 0 ? err : saved;
}

int places_rename(struct settings *s, const char *from, const char *to)
{
    struct place_want w;
    if (s == NULL)
        return 0;
    places_want(s, from, &w);
    if (!w.saved)
        return 0;
    char key[PLACE_KEY_SIZE];
    place_key(from, key);
    settings_remove(s, PLACES_SECTION, key);
    place_key(to, key);
    int err = w.free ? set_place(s, key, to, true, w.x, w.y)
                     : set_place(s, key, to, false, w.column, w.row);
    int saved = settings_save(s);
    return err < 0 ? err : saved;
}

int places_forget(struct settings *s)
{
    if (s == NULL)
        return -EINVAL;
    struct key_list l = { 0 };
    settings_each(s, collect_key, &l);
    for (size_t k = 0; k < l.count; k++)
        settings_remove(s, PLACES_SECTION, l.keys[k]);
    free(l.keys);
    return settings_save(s);
}

size_t places_count(struct settings *s)
{
    struct key_list l = { 0 };
    settings_each(s, collect_key, &l);
    free(l.keys);
    return l.count;
}

/* ------------------------------------------- Auto arrange's own order -- */
/*
 * K1028: with Auto arrange on, an icon dragged onto the wallpaper is not
 * refused but takes the place in the sequence nearest the drop, and the
 * rest shift along (as Windows does). The sequence the person made is
 * kept in desktop.conf beside the sort key ([icon-order] by = custom):
 *
 *   [icon-sequence]
 *   p1f0c9a3be4d27781 = "4,Holiday photos"
 *
 * The key is the name's hash, as for [icons]; the value "RANK,NAME", the
 * name matching (two names with one hash never take each other's rank).
 * Ranks are 0..PLACES_FAR; the same limits as the places (PLACES_MAX
 * entries, about PLACES_BYTES): icons past them have no rank and follow
 * the ranked ones in name order, as icons new since the drag do.
 */

/* (count, moving, first, target): the new sequence. `out` gets the
 * indexes 0..count-1 (the sequence now) in their new order: those not
 * moving keep their order; the moving ones (in their order) are put back
 * as one block placed so that `first` lands at position `target`
 * (pulled into 0..count-1), or as near it as the block allows. Returns
 * whether anything changed. Pure: the self-test checks it. */
bool places_reorder(size_t count, const bool *moving, size_t first, long target, size_t *out)
{
    if (count == 0 || first >= count)
        return false;
    if (target < 0)
        target = 0;
    if ((size_t)target >= count)
        target = (long)count - 1;
    size_t block = 0, before_first = 0;
    for (size_t i = 0; i < count; i++)
        if (moving[i] || i == first) {
            if (i < first)
                before_first++;
            block++;
        }
    size_t rest = count - block;
    long at = target - (long)before_first;  /* where the block starts in the rest */
    if (at < 0)
        at = 0;
    if ((size_t)at > rest)
        at = (long)rest;
    size_t k = 0, placed = 0;           /* placed: of the rest, so far     */
    bool block_in = false;
    for (size_t i = 0; i <= count; i++) {
        bool in_block = i < count && (moving[i] || i == first);
        if (in_block)
            continue;
        if (!block_in && (placed == (size_t)at || i == count)) {
            for (size_t j = 0; j < count; j++)
                if (moving[j] || j == first)
                    out[k++] = j;
            block_in = true;
        }
        if (i == count)
            break;
        out[k++] = i;
        placed++;
    }
    bool changed = false;
    for (size_t i = 0; i < count; i++)
        changed |= out[i] != i;
    return changed;
}

/* "RANK,NAME": the rank, and where the name starts. */
static const char *parse_rank(const char *value, int32_t *rank)
{
    if (value == NULL || !parse_part(&value, ',', rank, PLACES_FAR))
        return NULL;
    return value;
}

bool sequence_rank(struct settings *s, const char *name, int32_t *rank)
{
    char key[PLACE_KEY_SIZE];
    place_key(name, key);
    int32_t r = 0;
    const char *saved = parse_rank(settings_get_string(s, SEQUENCE_SECTION, key, NULL), &r);
    if (saved == NULL || strcmp(saved, name) != 0)
        return false;
    *rank = r;
    return true;
}

/* Every entry of [icon-sequence] removed (not saved). */
static void sequence_clear(struct settings *s)
{
    struct key_list l = { .section = SEQUENCE_SECTION };
    settings_each(s, collect_key, &l);
    for (size_t k = 0; k < l.count; k++)
        settings_remove(s, SEQUENCE_SECTION, l.keys[k]);
    free(l.keys);
}

int sequence_store(struct settings *s, const char *const *names, size_t count)
{
    if (s == NULL)
        return -EINVAL;
    sequence_clear(s);
    size_t bytes = 0;
    int err = 0;
    for (size_t i = 0; i < count && i <= PLACES_FAR && i < PLACES_MAX && err >= 0; i++) {
        size_t more = PLACE_KEY_SIZE + 3 + 2 + 5 + 2 * strlen(names[i]) + 1;
        if (bytes + more > PLACES_BYTES)
            break;                      /* full: the rest follow by name   */
        bytes += more;
        char key[PLACE_KEY_SIZE], value[FILE_NAME_MAX + 8];
        place_key(names[i], key);
        snprintf(value, sizeof value, "%d,%s", (int)i, names[i]);
        err = settings_set_string(s, SEQUENCE_SECTION, key, value);
        if (err == -E2BIG)
            err = 0;                    /* a line too long: no rank        */
    }
    int saved = settings_save(s);
    return err < 0 ? err : saved;
}

int sequence_rename(struct settings *s, const char *from, const char *to)
{
    int32_t rank;
    if (s == NULL || !sequence_rank(s, from, &rank))
        return 0;
    char key[PLACE_KEY_SIZE], value[FILE_NAME_MAX + 8];
    place_key(from, key);
    settings_remove(s, SEQUENCE_SECTION, key);
    place_key(to, key);
    snprintf(value, sizeof value, "%d,%s", (int)rank, to);
    int err = settings_set_string(s, SEQUENCE_SECTION, key, value);
    int saved = settings_save(s);
    return err < 0 && err != -E2BIG ? err : saved;
}

int sequence_forget(struct settings *s)
{
    if (s == NULL)
        return -EINVAL;
    sequence_clear(s);
    return settings_save(s);
}

size_t sequence_count(struct settings *s)
{
    struct key_list l = { .section = SEQUENCE_SECTION };
    settings_each(s, collect_key, &l);
    free(l.keys);
    return l.count;
}
