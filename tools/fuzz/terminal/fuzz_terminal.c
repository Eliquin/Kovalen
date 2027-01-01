/*
 * fuzz_terminal.c - the Terminal's models with hostile input (audit 17
 * L5): the text grid's escape-code and UTF-8 decoder (user/programs/
 * terminal/grid.c) fed what any program in the shell may print, between
 * resizes, history changes, clears and searches (find.c); the tab label
 * made from the titles programs set (tabs.c); and pasted text made safe
 * (paste.c). Every step checks what the Terminal relies on:
 *
 *   - the grid: the cursor on the screen, the screen inside the kept
 *     lines, every cell a Unicode scalar value (never a surrogate, never
 *     past U+10FFFF, never a control character), the title and folder
 *     ended inside their arrays, grid_text's output valid UTF-8 ending in
 *     its buffer;
 *   - the label: valid UTF-8, no control or bidi character, in its buffer;
 *   - a paste: cleaning never grows the text, leaves valid UTF-8 with no
 *     control character but tab and new line and no bidi control, and
 *     cleaning it again changes nothing; the preview fits its buffer.
 *
 * Input: byte 0 the columns, 1 the rows, 2 the history; then steps, each
 * an operation byte and, for a feed, a length byte and that many bytes.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "kovalen.h"
#include "terminal.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

/* The length of the valid UTF-8 sequence at s (RFC 3629), or 0. */
static size_t utf8_valid(const unsigned char *s, size_t left, uint32_t *cp)
{
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }
    size_t n = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    if (s[0] < 0xC2 || s[0] > 0xF4 || left < n)
        return 0;
    uint32_t c = s[0] & (0x7F >> n);
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        c = c << 6 | (s[i] & 0x3F);
    }
    if ((n == 3 && c < 0x800) || (n == 4 && c < 0x10000) || c > 0x10FFFF ||
        (c >= 0xD800 && c <= 0xDFFF))
        return 0;
    *cp = c;
    return n;
}

static bool bidi(uint32_t c)
{
    return c == 0x061C || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) ||
           (c >= 0x2066 && c <= 0x2069);
}

/* s[0..n) valid UTF-8; `controls`: which C0 bytes may appear (a bit
 * each); C1, DEL and (with no_bidi) bidi controls never. */
static void check_text(const char *s, size_t n, uint32_t controls, bool no_bidi)
{
    const unsigned char *u = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        size_t k = utf8_valid(u + i, n - i, &c);
        MUST(k != 0);
        if (c < 0x20)
            MUST(controls & (1u << c));
        MUST(c != 0x7F && !(c >= 0x80 && c <= 0x9F));
        if (no_bidi)
            MUST(!bidi(c));
        i += k;
    }
}

static void check_grid(const struct grid *g)
{
    MUST(g->cols >= 1 && g->cols <= GRID_MAX_COLS && g->rows >= 1 && g->rows <= GRID_MAX_ROWS);
    MUST(g->row >= 0 && g->row < g->rows && g->col >= 0 && g->col <= g->cols);
    MUST(g->lines >= (uint64_t)g->rows && (uint64_t)g->rows <= g->history);
    MUST(memchr(g->title, '\0', sizeof g->title) != NULL);
    MUST(memchr(g->cwd, '\0', sizeof g->cwd) != NULL);
    for (uint64_t l = grid_top(g); l < g->lines; l++) {
        const struct cell *c = grid_line(g, l);
        for (int32_t x = 0; x < g->cols; x++) {
            uint32_t ch = c[x].ch;
            MUST(ch >= 0x20 && ch != 0x7F && !(ch >= 0x80 && ch <= 0x9F));
            MUST(ch <= 0x10FFFF && !(ch >= 0xD800 && ch <= 0xDFFF));
            MUST(c[x].fg <= GRID_DEFAULT);
        }
    }
    /* The whole history as text, into a buffer too small and one large. */
    static char text[GRID_MAX_COLS * GRID_MAX_ROWS * 4 + 64];
    size_t sizes[2] = { 7, sizeof text };
    for (int i = 0; i < 2; i++) {
        size_t n = grid_text(g, grid_oldest(g), 0, g->lines, 0, text, sizes[i]);
        size_t kept = n < sizes[i] ? n : sizes[i] - 1;
        MUST(text[kept] == '\0');
        if (i == 1)             /* the large one is never cut: whole characters */
            check_text(text, kept, 1u << '\n', false);
    }
}

static void check_label(const struct tab *t)
{
    char out[64];
    tab_label(t, out, sizeof out);
    size_t n = strnlen(out, sizeof out);
    MUST(n < sizeof out);
    check_text(out, n, 0, true);
}

static void check_paste(const uint8_t *data, size_t size)
{
    static char text[256 + 1], again[256 + 1], preview[PASTE_PREVIEW_LINES *
                                                        (PASTE_PREVIEW_COLUMNS + 8) + 64];
    memcpy(text, data, size);
    text[size] = '\0';
    size_t n = paste_clean(text, size);
    MUST(n <= size);
    check_text(text, n, 1u << '\t' | 1u << '\n', true);
    memcpy(again, text, n);
    MUST(paste_clean(again, n) == n && memcmp(again, text, n) == 0);
    (void)paste_lines(text, n);
    (void)paste_should_ask(text, n);
    size_t p = paste_preview(text, n, preview, sizeof preview);
    MUST(p < sizeof preview && preview[p] == '\0');
    check_text(preview, p, 1u << '\t' | 1u << '\n', true);
    size_t q = paste_preview(text, n, preview, 5);
    MUST(q < 5 && preview[q] == '\0');
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 3)
        return 0;
    static struct tab t;
    memset(&t, 0, sizeof t);
    int32_t cols = 1 + data[0] % GRID_MAX_COLS, rows = 1 + data[1] % 40;
    if (grid_init(&t.grid, cols, rows, GRID_HISTORY_MIN + data[2] * 8u) != 0)
        return 0;
    struct finder f;
    finder_init(&f);
    check_grid(&t.grid);
    size_t at = 3;
    while (at < size) {
        uint8_t op = data[at++];
        switch (op % 8) {
        case 0: case 1: case 2: case 3: {          /* bytes from the shell */
            size_t n = at < size ? data[at++] : 0;
            if (n > size - at)
                n = size - at;
            grid_feed(&t.grid, (const char *)data + at, n);
            check_paste(data + at, n);
            at += n;
            break;
        }
        case 4:                                     /* the window resized */
            if (at + 1 < size) {
                grid_resize(&t.grid, data[at] % 300 - 20, data[at + 1] % 220 - 10);
                at += 2;
            }
            break;
        case 5:
            if (at < size)
                (void)grid_set_history(&t.grid, data[at++] * 50u);
            break;
        case 6:
            grid_clear(&t.grid);
            break;
        case 7: {                                   /* find */
            size_t n = at < size ? data[at++] % 8 : 0;
            if (n > size - at)
                n = size - at;
            memset(f.query, 0, sizeof f.query);
            memcpy(f.query, data + at, n);
            f.match_case = (op & 8) != 0;
            at += n;
            (void)finder_run(&f, &t.grid);
            if (f.count > 0) {
                finder_step(&f, (op & 16) ? 1 : -1);
                MUST(f.current >= 0 && (size_t)f.current < f.count);
            }
            break;
        }
        }
        check_grid(&t.grid);
        check_label(&t);
    }
    finder_free(&f);
    grid_free(&t.grid);
    return 0;
}
