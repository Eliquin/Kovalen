/*
 * bench.c - measuring the Terminal (see terminal.h).
 *
 *     run terminal --flood [LINES]   (typed in a Terminal window)
 *
 * prints LINES lines (20000 by default) as fast as it can, one printf
 * each, with colours - a "chatty" program - and then how long that took.
 * The shell's output ring is 64 KiB, so a program printing faster than
 * the window can show is held back: the time measured is how fast the
 * WINDOW takes text in, parses it and draws it. While it runs, the window
 * must stay usable (keys, scrolling, closing).
 *
 *     run terminal --bench
 *
 * measures the parts on their own, without a window or a shell: parsing
 * (grid_feed), drawing a whole screen (view.c, with its cell cache)
 * against drawing it the plain way (every character blended with
 * gfx_draw_text_n, as the Terminal used to), drawing after one changed
 * row, and searching the scrollback.
 */
#include "learnos.h"
#include "gfx/font.h"
#include "terminal.h"

int terminal_flood(long lines)
{
    if (lines <= 0 || lines > 10000000)
        lines = 20000;
    uint64_t start = uptime_ms();
    size_t bytes = 0;
    for (long i = 1; i <= lines; i++)
        bytes += (size_t)printf("\x1b[92m%6ld\x1b[0m  The quick brown fox jumps over the lazy "
                                "dog \x1b[94m0123456789\x1b[0m abcdefghijklmnopqrstuvwxyz\n", i);
    uint64_t ms = uptime_ms() - start;
    printf("%ld lines, %zu bytes in %lu ms (%lu lines/s)\n", lines, bytes, ms,
           ms > 0 ? (uint64_t)lines * 1000 / ms : 0);
    return 0;
}

static const char sample[] = "\x1b[92m 12345\x1b[0m  The quick brown fox jumps over the lazy "
                             "dog \x1b[94m0123456789\x1b[0m abcdefghijklmnopqrstuvwxyz\n";

/* The old way: fill the background, then each character on its own. */
static void draw_plain(const struct view *v, struct gfx_surface *s, const struct grid *g)
{
    gfx_fill_rect(s, gfx_surface_rect(s), v->palette[0]);
    char utf8[4];
    for (int32_t r = 0; r < g->rows; r++) {
        const struct cell *c = grid_line(g, grid_top(g) + (uint64_t)r);
        for (int32_t col = 0; col < g->cols; col++) {
            if (c[col].ch == ' ')
                continue;
            size_t n = gfx_utf8_encode(c[col].ch, utf8);
            gfx_draw_text_n(s, v->font, PAD + col * v->cell_w, PAD + r * v->cell_h, utf8, n,
                            v->palette[c[col].fg <= GRID_DEFAULT ? c[col].fg : GRID_DEFAULT]);
        }
    }
}

int terminal_bench(void)
{
    struct tab *t = calloc(1, sizeof *t);
    struct view v;
    if (t == NULL || grid_init(&t->grid, 90, 28, 2000) < 0) {
        printf("terminal --bench: out of memory\n");
        free(t);
        return 1;
    }
    finder_init(&t->find);
    if (view_init(&v, 16, scheme_find("pantheon")) < 0) {
        printf("terminal --bench: out of memory\n");
        grid_free(&t->grid);
        free(t);
        return 1;
    }
    v.focused = true;
    int32_t w = 90 * v.cell_w + 2 * PAD, h = 28 * v.cell_h + 2 * PAD;
    uint32_t *pixels = malloc((size_t)w * (size_t)h * sizeof *pixels);
    if (pixels == NULL) {
        printf("terminal --bench: out of memory\n");
        view_free(&v);
        grid_free(&t->grid);
        free(t);
        return 1;
    }
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, w, h, w);
    struct gfx_rect area = gfx_rect_make(0, 0, w, h);
    struct gfx_rect rects[16];

    /* 1. Parsing: 50000 lines like --flood's. */
    enum { LINES = 50000, FRAMES = 200, TYPED = 2000 };
    uint64_t start = uptime_ms();
    for (int i = 0; i < LINES; i++)
        grid_feed(&t->grid, sample, sizeof sample - 1);
    uint64_t parse_ms = uptime_ms() - start;
    size_t parsed = (size_t)LINES * (sizeof sample - 1);

    /* 2. A whole screen, the plain way and the cached way. */
    start = uptime_ms();
    for (int i = 0; i < FRAMES; i++)
        draw_plain(&v, &s, &t->grid);
    uint64_t plain_ms = uptime_ms() - start;
    start = uptime_ms();
    for (int i = 0; i < FRAMES; i++) {
        view_invalidate(&v);
        view_draw_text(&v, &s, area, t, grid_top(&t->grid), rects, 16);
    }
    uint64_t cached_ms = uptime_ms() - start;

    /* 3. Typing: one character, then a frame (only its row is drawn). */
    grid_feed(&t->grid, "\n$ ", 3);
    view_draw_text(&v, &s, area, t, grid_top(&t->grid), rects, 16);
    size_t drawn_rows = 0;
    start = uptime_ms();
    for (int i = 0; i < TYPED; i++) {
        grid_feed(&t->grid, i % 60 == 59 ? "\r\x1b[K$ " : "x", i % 60 == 59 ? 6 : 1);
        size_t n = view_draw_text(&v, &s, area, t, grid_top(&t->grid), rects, 16);
        for (size_t k = 0; k < n; k++)
            drawn_rows += (size_t)(rects[k].h / v.cell_h);
    }
    uint64_t typed_ms = uptime_ms() - start;

    /* 4. Searching 2000 lines of scrollback. */
    strlcpy(t->find.query, "LAZY", sizeof t->find.query);
    start = uptime_ms();
    for (int i = 0; i < 20; i++) {
        t->find.searched = false;
        finder_run(&t->find, &t->grid);
    }
    uint64_t find_ms = uptime_ms() - start;

    printf("terminal --bench (90 x 28 cells of %d x %d pixels)\n", v.cell_w, v.cell_h);
    printf("  parsing:         %zu KiB in %lu ms (%lu KiB/s)\n", parsed / 1024, parse_ms,
           parse_ms > 0 ? (uint64_t)(parsed / 1024) * 1000 / parse_ms : 0);
    printf("  whole screen:    %lu.%02lu ms the plain way, %lu.%02lu ms with the cell cache\n",
           plain_ms / FRAMES, plain_ms * 100 / FRAMES % 100, cached_ms / FRAMES,
           cached_ms * 100 / FRAMES % 100);
    printf("  typing:          %lu us a key (draws %zu.%02zu rows each)\n",
           typed_ms * 1000 / TYPED, drawn_rows / TYPED, drawn_rows * 100 / TYPED % 100);
    printf("  find:            %zu matches in %lu lines, %lu ms a search\n", t->find.count,
           (unsigned long)(grid_top(&t->grid) - grid_oldest(&t->grid) + 28), find_ms / 20);

    free(pixels);
    view_free(&v);
    finder_free(&t->find);
    grid_free(&t->grid);
    free(t);
    return 0;
}
