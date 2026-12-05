/*
 * find.c - finding text in a tab's scrollback (Ctrl+Shift+F). See
 * terminal.h.
 *
 * HOW
 * A search goes through every line kept, oldest first. Lines that wrapped
 * are joined first, so a word broken over two rows by the window's width
 * is still found. The query is turned into characters (it is UTF-8) and
 * compared cell by cell - with "match case" off, both sides are lowered
 * first (ASCII and Latin-1 letters). The plain way of comparing is fast
 * enough: 10000 lines of 256 columns are 2.5 million cells, a few ms.
 *
 * Every match is remembered as a start cell and a length, numbering the
 * cells of the grid one after the other (line * columns + column), so
 * one wrapped over two rows is still one match. They come out sorted,
 * which lets the drawing find the matches on a row by binary search.
 *
 * The grid keeps changing while a program prints: the window searches
 * again when finder_stale() says so (not more than a few times a second
 * while output streams in) and the CURRENT match stays the same text.
 */
#include "kovalen.h"
#include "terminal.h"

/* The longest logical line searched (rows joined by wrapping). */
#define JOIN_MAX_ROWS 64

void finder_init(struct finder *f)
{
    memset(f, 0, sizeof *f);
    f->current = -1;
}

void finder_free(struct finder *f)
{
    free(f->matches);
    f->matches = NULL;
    f->count = f->capacity = 0;
    f->current = -1;
}

static uint32_t lower(uint32_t c)
{
    if (c >= 'A' && c <= 'Z')
        return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7)    /* Latin-1: À..Þ */
        return c + 32;
    return c;
}

/* The query as characters (lowered unless match_case). */
static size_t needle_of(const struct finder *f, uint32_t *out, size_t max)
{
    const char *p = f->query, *end = f->query + strlen(f->query);
    size_t n = 0;
    while (p < end && n < max) {
        const unsigned char *s = (const unsigned char *)p;
        uint32_t c;
        int extra;
        if (s[0] < 0x80) {
            c = s[0];
            extra = 0;
        } else if ((s[0] & 0xE0) == 0xC0) {
            c = s[0] & 0x1F;
            extra = 1;
        } else if ((s[0] & 0xF0) == 0xE0) {
            c = s[0] & 0x0F;
            extra = 2;
        } else if ((s[0] & 0xF8) == 0xF0) {
            c = s[0] & 0x07;
            extra = 3;
        } else {
            p++;                        /* a stray byte: skipped */
            continue;
        }
        p++;
        for (int i = 0; i < extra && p < end && ((unsigned char)*p & 0xC0) == 0x80; i++, p++)
            c = (c << 6) | ((unsigned char)*p & 0x3F);
        out[n++] = f->match_case ? c : lower(c);
    }
    return n;
}

static bool add_match(struct finder *f, uint64_t start, uint32_t length)
{
    if (f->count == FIND_MATCHES_MAX) {
        f->more = true;
        return false;
    }
    if (f->count == f->capacity) {
        size_t capacity = f->capacity == 0 ? 64 : f->capacity * 2;
        if (capacity > FIND_MATCHES_MAX)
            capacity = FIND_MATCHES_MAX;
        struct find_match *grown = realloc(f->matches, capacity * sizeof *grown);
        if (grown == NULL) {
            f->more = true;
            return false;
        }
        f->matches = grown;
        f->capacity = capacity;
    }
    f->matches[f->count++] = (struct find_match){ start, length };
    return true;
}

bool finder_stale(const struct finder *f, const struct grid *g)
{
    return !f->searched || f->searched_changes != g->changes || f->searched_cols != g->cols ||
           f->searched_lines != g->lines;
}

int finder_run(struct finder *f, const struct grid *g)
{
    /* Remember the current match, to find it again. */
    bool had = f->current >= 0 && (size_t)f->current < f->count;
    struct find_match was = had ? f->matches[f->current] : (struct find_match){ 0, 0 };
    int32_t old_cols = f->searched_cols;

    f->count = 0;
    f->more = false;
    f->current = -1;
    f->searched = true;
    f->searched_changes = g->changes;
    f->searched_cols = g->cols;
    f->searched_lines = g->lines;

    uint32_t needle[FIND_QUERY_MAX];
    size_t m = needle_of(f, needle, FIND_QUERY_MAX);
    if (m == 0)
        return 0;
    int32_t cols = g->cols;
    size_t room = (size_t)JOIN_MAX_ROWS * (size_t)cols;
    uint32_t *text = malloc(room * sizeof *text);
    if (text == NULL) {
        f->more = true;
        return -ENOMEM;
    }
    bool full = false;
    uint64_t line = grid_oldest(g);
    while (line < g->lines && !full) {
        /* One logical line: this row and the rows it wraps onto. */
        uint64_t first = line;
        size_t n = 0;
        do {
            const struct cell *c = grid_line(g, line);
            for (int32_t i = 0; i < cols; i++)
                text[n++] = f->match_case ? c[i].ch : lower(c[i].ch);
            line++;
        } while (grid_wrapped(g, line - 1) && line < g->lines && n + (size_t)cols <= room);
        for (size_t at = 0; at + m <= n; at++) {
            if (text[at] != needle[0])
                continue;
            size_t k = 1;
            while (k < m && text[at + k] == needle[k])
                k++;
            if (k < m)
                continue;
            if (!add_match(f, first * (uint64_t)cols + at, (uint32_t)m)) {
                full = true;
                break;
            }
            at += m - 1;                /* matches don't overlap */
        }
    }
    free(text);

    /* The same match as before (same place, same width), else the one
     * nearest above it. */
    if (had && f->count > 0) {
        if (old_cols != cols && old_cols > 0) {
            /* The width changed: renumber its start. */
            uint64_t l = was.start / (uint64_t)old_cols;
            was.start = l * (uint64_t)cols + was.start % (uint64_t)old_cols;
        }
        long pick = 0;
        for (size_t i = 0; i < f->count && f->matches[i].start <= was.start; i++)
            pick = (long)i;
        f->current = pick;
    }
    return 0;
}

void finder_pick_near(struct finder *f, uint64_t line, int32_t cols)
{
    f->current = -1;
    if (f->count == 0)
        return;
    /* The last match that starts on or before `line`; else the first. */
    uint64_t limit = (line + 1) * (uint64_t)cols;
    size_t lo = 0, hi = f->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->matches[mid].start < limit)
            lo = mid + 1;
        else
            hi = mid;
    }
    f->current = lo > 0 ? (long)lo - 1 : 0;
}

void finder_step(struct finder *f, int direction)
{
    if (f->count == 0) {
        f->current = -1;
        return;
    }
    if (f->current < 0) {
        f->current = direction > 0 ? 0 : (long)f->count - 1;
        return;
    }
    long next = f->current + (direction > 0 ? 1 : -1);
    if (next < 0)
        next = (long)f->count - 1;
    if (next >= (long)f->count)
        next = 0;
    f->current = next;
}

int finder_cell(const struct finder *f, uint64_t line, int32_t col, int32_t cols)
{
    if (f->count == 0 || cols != f->searched_cols)
        return 0;
    uint64_t cell = line * (uint64_t)cols + (uint64_t)col;
    /* The first match that ends after this cell. */
    size_t lo = 0, hi = f->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->matches[mid].start + f->matches[mid].length <= cell)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == f->count || f->matches[lo].start > cell)
        return 0;
    return (long)lo == f->current ? 2 : 1;
}

uint64_t finder_current_line(const struct finder *f, int32_t cols)
{
    if (f->current < 0 || (size_t)f->current >= f->count || cols <= 0)
        return 0;
    return f->matches[f->current].start / (uint64_t)cols;
}
