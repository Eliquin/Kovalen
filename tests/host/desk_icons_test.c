/*
 * desk_icons_test.c - host checks of the desktop icons' layout
 * (user/lib/desk_icons.c, K1023): the defaults are the grid of before,
 * hand-edited and hostile values, the uniform grid (margin + n * (cell +
 * gap)) for every column and row from each start corner, the panel at
 * each edge, the scale, the logical/screen round trips, the nearest
 * cell, and free placement (never off the work area, never two
 * overlapping, the "N more" cell kept) over a few hundred thousand
 * random layouts. Built with -Wall -Wextra -Werror and ASan/UBSan
 * (make desk-icons-host-test).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "desk_icons.h"

static int failures, checks;

#define CHECK(c)                                                              \
    do {                                                                      \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            if (failures < 40)                                                \
                printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);         \
        }                                                                     \
    } while (0)

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint64_t next(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}
static int64_t rnd(int64_t lo, int64_t hi)
{
    return lo + (int64_t)(next() % (uint64_t)(hi - lo + 1));
}

/* The defaults draw the grid icons.c drew before K1023: cells of 86 x 92
 * from 10 px in from the work area's top left, (w - 20) / 86 across. */
static void defaults_are_the_old_grid(void)
{
    struct desk_icon_prefs p;
    desk_icon_prefs_default(&p);
    CHECK(p.size == DESK_ICON_MEDIUM && p.start == DESK_START_TOP_LEFT && p.margin_x == 10 &&
          p.margin_y == 10 && p.gap_x == 0 && p.gap_y == 0 && p.arrange == DESK_ARRANGE_FREE &&
          p.snap);
    static const int32_t areas[][4] = { { 0, 28, 1280, 692 }, { 0, 0, 1920, 1040 },
                                        { 56, 0, 1224, 720 }, { 0, 0, 800, 560 },
                                        { 0, 28, 3840, 2132 } };
    for (size_t a = 0; a < sizeof areas / sizeof areas[0]; a++) {
        struct desk_grid g;
        desk_grid_make(&g, &p, areas[a][0], areas[a][1], areas[a][2], areas[a][3], 100, 0);
        CHECK(g.icon == 48 && g.cell_w == 86 && g.cell_h == 92 && g.label_top == 56 &&
              g.label_px == 13 &&
              g.pad_top == 4);
        CHECK(g.columns == (areas[a][2] - 20) / 86 && g.rows == (areas[a][3] - 20) / 92);
        for (int32_t c = 0; c < g.columns; c += 3)
            for (int32_t r = 0; r < g.rows; r += 2) {
                int32_t x, y;
                desk_grid_cell_screen(&g, c, r, &x, &y);
                CHECK(x == areas[a][0] + 10 + c * 86 && y == areas[a][1] + 10 + r * 92);
            }
    }
    /* The label room follows a bigger font only. */
    struct desk_grid g;
    desk_grid_make(&g, &p, 0, 0, 1280, 720, 100, 40);
    CHECK(g.cell_h == 96);
}

/* K1024: the names' font grows with the picture and the scale - 13 px
 * (the old cell exactly) at the defaults - and the cell's name room, its
 * floor and the label height grow with it. */
static void the_names_grow(void)
{
    CHECK(desk_label_px(DESK_ICON_SMALL, 100) == 13 && desk_label_px(DESK_ICON_MEDIUM, 100) == 13 &&
          desk_label_px(DESK_ICON_LARGE, 100) == 13 && desk_label_px(DESK_ICON_XLARGE, 100) == 16);
    CHECK(desk_label_px(DESK_ICON_MEDIUM, 125) == 16 &&
          desk_label_px(DESK_ICON_MEDIUM, 150) == 20 &&
          desk_label_px(DESK_ICON_MEDIUM, 200) == 28 && desk_label_px(DESK_ICON_XLARGE, 200) == 28);
    CHECK(desk_label_px(DESK_ICON_XLARGE, 125) == 20 && desk_label_px(DESK_ICON_LARGE, 200) == 28);
    /* nonsense in: medium, the scale pulled into range */
    CHECK(desk_label_px((enum desk_icon_size)99, 100) == 13 &&
          desk_label_px(DESK_ICON_MEDIUM, 7) == 13 && desk_label_px(DESK_ICON_SMALL, 100000) == 28);
    /* every answer a size the font file holds */
    for (int z = 0; z < DESK_ICON_SIZES; z++)
        for (uint32_t sc = 50; sc <= 450; sc += 5) {
            int32_t px = desk_label_px((enum desk_icon_size)z, sc);
            CHECK(px == 13 || px == 16 || px == 20 || px == 28);
        }
    struct desk_icon_prefs p;
    struct desk_grid g;
    /* extra large at 200 %: a 28 px name, its room and the cell grown in
     * step (38 * 28 / 13 beside the picture, 36 * 28 / 13 under it) */
    desk_icon_prefs_read(&p, "extra-large", "top-left", 10, 10, 0, 0, "free", true);
    desk_grid_make(&g, &p, 0, 0, 3840, 2160, 200, 0);
    CHECK(g.label_px == 28 && g.icon == 192 && g.cell_w == 192 + 82 &&
          g.cell_h == g.label_top + 78);
    /* small at 200 %: the floor of 80 grows too (80 * 28 / 13) */
    desk_icon_prefs_read(&p, "small", "top-left", 10, 10, 0, 0, "free", true);
    desk_grid_make(&g, &p, 0, 0, 3840, 2160, 200, 0);
    CHECK(g.label_px == 28 && g.icon == 64 && g.cell_w == 172);
    /* the caller's measured room wins */
    desk_grid_make(&g, &p, 0, 0, 3840, 2160, 200, 70);
    CHECK(g.cell_h == g.label_top + 70);
    /* large at 100 %: the cell of before (102 x 108) */
    desk_icon_prefs_read(&p, "large", "top-left", 10, 10, 0, 0, "free", true);
    desk_grid_make(&g, &p, 0, 0, 1280, 720, 100, 0);
    CHECK(g.label_px == 13 && g.cell_w == 102 && g.cell_h == 108);
    /* a grid with another name size is another layout */
    struct desk_grid a, b;
    desk_icon_prefs_default(&p);
    desk_grid_make(&a, &p, 0, 0, 1920, 1080, 100, 0);
    b = a;
    b.label_px = 16;
    CHECK(!desk_grid_same(&a, &b));
}

static void reading_is_forgiving(void)
{
    struct desk_icon_prefs p;
    desk_icon_prefs_read(&p, "extra-large", "bottom-right", 30, 40, 12, 8, "auto", false);
    CHECK(p.size == DESK_ICON_XLARGE && p.start == DESK_START_BOTTOM_RIGHT && p.margin_x == 30 &&
          p.margin_y == 40 && p.gap_x == 12 && p.gap_y == 8 && p.arrange == DESK_ARRANGE_AUTO &&
          !p.snap);
    /* Unknown words, wrong case, empty, NULL: the defaults. */
    desk_icon_prefs_read(&p, "LARGE", "middle", 10, 10, 0, 0, "", true);
    CHECK(p.size == DESK_ICON_MEDIUM && p.start == DESK_START_TOP_LEFT &&
          p.arrange == DESK_ARRANGE_FREE);
    desk_icon_prefs_read(&p, NULL, NULL, 10, 10, 0, 0, NULL, true);
    CHECK(p.size == DESK_ICON_MEDIUM && p.start == DESK_START_TOP_LEFT &&
          p.arrange == DESK_ARRANGE_FREE);
    desk_icon_prefs_read(&p, "small\n", "top-left ", 10, 10, 0, 0, "autox", true);
    CHECK(p.size == DESK_ICON_MEDIUM && p.start == DESK_START_TOP_LEFT &&
          p.arrange == DESK_ARRANGE_FREE);
    /* Numbers out of range: pulled in, whatever they are. */
    desk_icon_prefs_read(&p, "small", "top-right", -5, INT64_MAX, INT64_MIN, 101, "free", true);
    CHECK(p.margin_x == 0 && p.margin_y == DESK_MARGIN_MAX && p.gap_x == 0 &&
          p.gap_y == DESK_GAP_MAX);
    CHECK(desk_margin_clamp(200) == 200 && desk_margin_clamp(201) == 200 &&
          desk_gap_clamp(-1) == 0 && desk_gap_clamp(100) == 100);
    /* Every name read back as itself. */
    for (int s = 0; s < DESK_ICON_SIZES; s++)
        for (int c = 0; c < DESK_STARTS; c++)
            for (int a = 0; a < DESK_ARRANGES; a++) {
                desk_icon_prefs_read(&p, desk_icon_size_name((enum desk_icon_size)s),
                                     desk_icon_start_name((enum desk_icon_start)c), 1, 2, 3, 4,
                                     desk_icon_arrange_name((enum desk_icon_arrange)a), true);
                CHECK((int)p.size == s && (int)p.start == c && (int)p.arrange == a);
            }
    CHECK(strcmp(desk_icon_size_name((enum desk_icon_size)9), "?") == 0 &&
          strcmp(desk_icon_start_title((enum desk_icon_start)-1), "?") == 0 &&
          desk_icon_px((enum desk_icon_size)7) == 48);
    CHECK(desk_icon_px(DESK_ICON_SMALL) == 32 && desk_icon_px(DESK_ICON_LARGE) == 64 &&
          desk_icon_px(DESK_ICON_XLARGE) == 96);
    struct desk_icon_prefs a, b;
    desk_icon_prefs_default(&a);
    desk_icon_prefs_default(&b);
    CHECK(desk_icon_prefs_same(&a, &b));
    b.gap_y = 1;
    CHECK(!desk_icon_prefs_same(&a, &b));
}

/* The grid for any prefs, area and scale: uniform, inside the area, as
 * many columns and rows as fit, mirrored from each start corner. */
static void check_grid(const struct desk_icon_prefs *p, int32_t ax, int32_t ay, int32_t aw,
                       int32_t ah, uint32_t scale)
{
    struct desk_grid g;
    desk_grid_make(&g, p, ax, ay, aw, ah, scale, 0);
    int64_t s = scale < 100 ? 100 : scale > 400 ? 400 : scale;
    CHECK(g.scale == (uint32_t)s);
    CHECK(g.columns >= 1 && g.rows >= 1 && g.columns <= DESK_GRID_MAX &&
          g.rows <= DESK_GRID_MAX);
    int64_t pw = g.cell_w + g.gap_x, ph = g.cell_h + g.gap_y;
    int64_t far = (DESK_FAR_MARGIN * s + 50) / 100;
    int64_t far_x = g.margin_x < far ? g.margin_x : far;
    int64_t far_y = g.margin_y < far ? g.margin_y : far;
    int64_t room_w = (int64_t)aw - g.margin_x - far_x, room_h = (int64_t)ah - g.margin_y - far_y;
    /* As many as fit: the last fits, one more would not. */
    if (room_w >= g.cell_w) {
        CHECK((int64_t)g.columns * pw - g.gap_x <= room_w);
        CHECK(g.columns == DESK_GRID_MAX || (int64_t)(g.columns + 1) * pw - g.gap_x > room_w);
    } else {
        CHECK(g.columns == 1);
    }
    if (room_h >= g.cell_h) {
        CHECK((int64_t)g.rows * ph - g.gap_y <= room_h);
        CHECK(g.rows == DESK_GRID_MAX || (int64_t)(g.rows + 1) * ph - g.gap_y > room_h);
    } else {
        CHECK(g.rows == 1);
    }
    /* Every column and row the same distance on: margin + n * (cell + gap),
     * on the screen from the start side, and inside the area. */
    int32_t step_c = g.columns > 40 ? g.columns / 20 : 1, step_r = g.rows > 40 ? g.rows / 20 : 1;
    for (int32_t c = 0; c < g.columns; c += step_c)
        for (int32_t r = 0; r < g.rows; r += step_r) {
            int32_t lx, ly, x, y;
            desk_grid_cell_logical(&g, c, r, &lx, &ly);
            CHECK(lx == g.margin_x + c * pw && ly == g.margin_y + r * ph);
            CHECK(g.margin_x <= (s * DESK_MARGIN_MAX + 50) / 100 && g.margin_x >= 0 &&
                  g.margin_y >= 0);
            desk_grid_cell_screen(&g, c, r, &x, &y);
            int64_t want_x = g.right ? (int64_t)ax + aw - g.margin_x - c * pw - g.cell_w
                                     : (int64_t)ax + g.margin_x + c * pw;
            int64_t want_y = g.bottom ? (int64_t)ay + ah - g.margin_y - r * ph - g.cell_h
                                      : (int64_t)ay + g.margin_y + r * ph;
            CHECK(x == want_x && y == want_y);
            if (aw >= g.cell_w && ah >= g.cell_h)
                CHECK(x >= ax && y >= ay && x + g.cell_w <= (int64_t)ax + aw &&
                      y + g.cell_h <= (int64_t)ay + ah);
            int32_t bx, by, nc, nr;
            desk_grid_from_screen(&g, x, y, &bx, &by);
            CHECK(bx == lx && by == ly);
            desk_grid_nearest(&g, lx, ly, &nc, &nr);
            CHECK(nc == c && nr == r);
            /* a little off: still that cell */
            desk_grid_nearest(&g, lx + (int32_t)(pw / 3), ly - (int32_t)(ph / 3), &nc, &nr);
            CHECK(nc == c && nr == r);
        }
}

static void the_grid(void)
{
    struct desk_icon_prefs p;
    /* The owner's example: two, three, four columns and rows keep the same
     * margins and gaps. 1280 x 692 (panel at the top), large icons from
     * the top right, 40 px in, 30 px down, gaps 12 and 8. */
    desk_icon_prefs_read(&p, "large", "top-right", 40, 30, 12, 8, "free", true);
    struct desk_grid g;
    desk_grid_make(&g, &p, 0, 28, 1280, 692, 100, 0);
    CHECK(g.icon == 64 && g.cell_w == 102 && g.cell_h == 108);
    int32_t x, y;
    desk_grid_cell_screen(&g, 0, 0, &x, &y);
    CHECK(x == 1280 - 40 - 102 && y == 28 + 30);
    desk_grid_cell_screen(&g, 3, 2, &x, &y);
    CHECK(x == 1280 - 40 - 3 * 114 - 102 && y == 28 + 30 + 2 * 116);
    CHECK(g.columns == (1280 - 40 - 10 + 12) / 114 && g.rows == (692 - 30 - 10 + 8) / 116);
    /* From the bottom left, small icons: the first row on the bottom edge. */
    desk_icon_prefs_read(&p, "small", "bottom-left", 0, 20, 4, 4, "free", true);
    desk_grid_make(&g, &p, 0, 0, 1280, 680, 100, 0);
    desk_grid_cell_screen(&g, 0, 0, &x, &y);
    CHECK(g.icon == 32 && x == 0 && y == 680 - 20 - g.cell_h);
    CHECK(g.cell_w == DESK_NAME_MIN_W);     /* the name's floor, not 32 + 38 */
    desk_grid_cell_screen(&g, 1, 1, &x, &y);
    CHECK(x == g.cell_w + 4 && y == 680 - 20 - g.cell_h - (g.cell_h + 4));

    /* The panel at each edge: the work area the desktop gives, and the
     * grid stays in it (every start corner, every size). */
    static const int32_t panels[4][4] = {
        { 0, 28, 1920, 1052 },          /* top                              */
        { 0, 0, 1920, 1052 },           /* bottom                           */
        { 56, 0, 1864, 1080 },          /* left                             */
        { 0, 0, 1864, 1080 },           /* right                            */
    };
    for (int e = 0; e < 4; e++)
        for (int s = 0; s < DESK_ICON_SIZES; s++)
            for (int c = 0; c < DESK_STARTS; c++) {
                desk_icon_prefs_read(&p, desk_icon_size_name((enum desk_icon_size)s),
                                     desk_icon_start_name((enum desk_icon_start)c), 25, 15, 6, 3,
                                     "free", true);
                check_grid(&p, panels[e][0], panels[e][1], panels[e][2], panels[e][3], 100);
                check_grid(&p, panels[e][0], panels[e][1], panels[e][2], panels[e][3], 150);
            }
    /* The scale multiplies the picture, the margins and the gaps. */
    desk_icon_prefs_read(&p, "medium", "top-left", 10, 10, 10, 10, "free", true);
    desk_grid_make(&g, &p, 0, 0, 1920, 1080, 125, 0);
    CHECK(g.icon == 60 && g.margin_x == 13 && g.gap_x == 13 && g.label_top == 5 + 60 + 5);
    desk_grid_make(&g, &p, 0, 0, 1920, 1080, 200, 0);
    CHECK(g.icon == 96 && g.margin_x == 20 && g.gap_y == 20);
    desk_grid_make(&g, &p, 0, 0, 1920, 1080, 7, 0);         /* nonsense: 100 */
    CHECK(g.scale == 100 && g.icon == 48);
    desk_grid_make(&g, &p, 0, 0, 1920, 1080, 100000, 0);    /* nonsense: 400 */
    CHECK(g.scale == 400 && g.icon == 192);
    /* Tiny and empty areas: one cell, never zero, never negative. */
    desk_grid_make(&g, &p, 0, 0, 10, 10, 100, 0);
    CHECK(g.columns == 1 && g.rows == 1);
    desk_grid_make(&g, &p, 0, 0, -50, -1, 100, 0);
    CHECK(g.columns == 1 && g.rows == 1 && g.area_w == 0 && g.area_h == 0);
    /* An enormous screen: capped. */
    desk_icon_prefs_read(&p, "small", "top-left", 0, 0, 0, 0, "free", true);
    desk_grid_make(&g, &p, 0, 0, 1 << 30, 1 << 30, 100, 0);
    CHECK(g.columns == DESK_GRID_MAX && g.rows == DESK_GRID_MAX);
    /* Same grids compare the same; a changed margin doesn't. */
    struct desk_grid g2;
    desk_icon_prefs_default(&p);
    desk_grid_make(&g, &p, 0, 28, 1280, 692, 100, 0);
    desk_grid_make(&g2, &p, 0, 28, 1280, 692, 100, 0);
    CHECK(desk_grid_same(&g, &g2));
    p.margin_y = 11;
    desk_grid_make(&g2, &p, 0, 28, 1280, 692, 100, 0);
    CHECK(!desk_grid_same(&g, &g2));

    /* Random layouts. */
    for (int i = 0; i < 20000; i++) {
        desk_icon_prefs_read(&p, desk_icon_size_name((enum desk_icon_size)rnd(0, 3)),
                             desk_icon_start_name((enum desk_icon_start)rnd(0, 3)),
                             rnd(-10, 220), rnd(-10, 220), rnd(-10, 120), rnd(-10, 120),
                             "free", true);
        check_grid(&p, (int32_t)rnd(0, 300), (int32_t)rnd(0, 300), (int32_t)rnd(0, 4000),
                   (int32_t)rnd(0, 2500), (uint32_t)rnd(50, 450));
    }
}

static void scaling_round_trips(void)
{
    struct desk_icon_prefs p;
    desk_icon_prefs_default(&p);
    static const uint32_t scales[] = { 100, 125, 150, 175, 200, 300, 400 };
    for (size_t s = 0; s < sizeof scales / sizeof scales[0]; s++) {
        struct desk_grid g;
        desk_grid_make(&g, &p, 0, 0, 1920, 1080, scales[s], 0);
        for (int32_t v = 0; v < 5000; v += 7) {
            /* saved at 100 %, shown, saved again: the same number */
            int32_t shown = desk_grid_scale(&g, v);
            CHECK(desk_grid_unscale(&g, shown) == v || scales[s] < 100);
            /* a position on the screen saved and shown again: within a
             * pixel, and stable from then on */
            int32_t saved = desk_grid_unscale(&g, v);
            int32_t back = desk_grid_scale(&g, saved);
            CHECK(back - v <= 2 && v - back <= 2);
            CHECK(desk_grid_scale(&g, desk_grid_unscale(&g, back)) == back);
        }
    }
}

/* The free placement's promises, for any input. */
static void check_free(const struct desk_grid *g, const bool *has, const int32_t *wx,
                       const int32_t *wy, size_t n, bool reserve, const int32_t *ox,
                       const int32_t *oy, const bool *shown, size_t placed)
{
    size_t count = 0;
    int32_t more_x, more_y;
    desk_grid_cell_logical(g, g->columns - 1, g->rows - 1, &more_x, &more_y);
    int64_t max_x = g->area_w - g->cell_w, max_y = g->area_h - g->cell_h;
    for (size_t i = 0; i < n; i++) {
        if (!shown[i])
            continue;
        count++;
        /* on the work area */
        CHECK(ox[i] >= 0 && oy[i] >= 0);
        if (max_x >= 0)
            CHECK(ox[i] <= max_x);
        if (max_y >= 0)
            CHECK(oy[i] <= max_y);
        /* never on another, never on "N more" */
        for (size_t j = i + 1; j < n; j++)
            if (shown[j]) {
                int64_t dx = (int64_t)ox[i] - ox[j], dy = (int64_t)oy[i] - oy[j];
                CHECK(!((dx < 0 ? -dx : dx) < g->cell_w && (dy < 0 ? -dy : dy) < g->cell_h));
            }
        if (reserve) {
            int64_t dx = (int64_t)ox[i] - more_x, dy = (int64_t)oy[i] - more_y;
            CHECK(!((dx < 0 ? -dx : dx) < g->cell_w && (dy < 0 ? -dy : dy) < g->cell_h));
        }
        /* a wanted place on the area that clashed with nothing earlier is
         * kept exactly (checked by the caller's known cases); a moved one
         * is on a cell */
        if (has[i]) {
            int32_t lx = wx[i], ly = wy[i];
            desk_grid_clamp(g, &lx, &ly);
            if (lx != ox[i] || ly != oy[i]) {
                int32_t c, r, cx, cy;
                desk_grid_nearest(g, ox[i], oy[i], &c, &r);
                desk_grid_cell_logical(g, c, r, &cx, &cy);
                CHECK(cx == ox[i] && cy == oy[i]);
            }
        }
    }
    CHECK(count == placed);
    /* Everything shown when there are fewer icons than free cells could
     * hold at worst (each placed box blocks at most 4 cells). */
    int64_t cells = (int64_t)g->columns * g->rows - (reserve ? 1 : 0);
    if ((int64_t)n * 4 <= cells)
        CHECK(placed == n);
}

static void free_placement(void)
{
    struct desk_icon_prefs p;
    desk_icon_prefs_read(&p, "medium", "top-left", 10, 10, 0, 0, "free", false);
    struct desk_grid g;
    desk_grid_make(&g, &p, 0, 28, 1280, 692, 100, 0);   /* 14 x 7 */
    enum { N = 8 };
    bool has[N] = { false }, shown[N];
    int32_t wx[N] = { 0 }, wy[N] = { 0 }, ox[N], oy[N];
    uint8_t scratch[DESK_GRID_MAX * 8];
    /* A place anywhere is kept to the pixel. */
    has[0] = true;
    wx[0] = 333;
    wy[0] = 211;
    size_t placed = desk_place_free(&g, has, wx, wy, NULL, 3, false, scratch, ox, oy, shown);
    CHECK(placed == 3 && ox[0] == 333 && oy[0] == 211);
    /* the others in the first cells */
    CHECK(ox[1] == 10 && oy[1] == 10 && ox[2] == 10 && oy[2] == 102);
    check_free(&g, has, wx, wy, 3, false, ox, oy, shown, placed);
    /* Off the screen (a smaller screen now, or a bigger size): pulled on. */
    wx[0] = 5000;
    wy[0] = -40;
    desk_place_free(&g, has, wx, wy, NULL, 1, false, scratch, ox, oy, shown);
    CHECK(ox[0] == 1280 - 86 && oy[0] == 0);
    /* Two wanting nearly the same spot: the first keeps it, the second goes
     * to the nearest free cell. */
    has[1] = true;
    wx[0] = 300;
    wy[0] = 300;
    wx[1] = 320;
    wy[1] = 310;
    placed = desk_place_free(&g, has, wx, wy, NULL, 2, false, scratch, ox, oy, shown);
    CHECK(placed == 2 && ox[0] == 300 && oy[0] == 300);
    int32_t c, r, cx, cy;
    desk_grid_nearest(&g, ox[1], oy[1], &c, &r);
    desk_grid_cell_logical(&g, c, r, &cx, &cy);
    CHECK(cx == ox[1] && cy == oy[1]);
    check_free(&g, has, wx, wy, 2, false, ox, oy, shown, placed);
    /* The priority order decides who keeps it (a drop: the others stay,
     * the dropped one moves aside). */
    size_t order[2] = { 1, 0 };
    desk_place_free(&g, has, wx, wy, order, 2, false, scratch, ox, oy, shown);
    CHECK(ox[1] == 320 && oy[1] == 310 && !(ox[0] == 300 && oy[0] == 300));
    /* Exactly touching boxes are not overlapping: both kept. */
    wx[1] = 300 + 86;
    wy[1] = 300;
    desk_place_free(&g, has, wx, wy, NULL, 2, false, scratch, ox, oy, shown);
    CHECK(ox[1] == 386 && oy[1] == 300 && ox[0] == 300);
    /* The "N more" cell is never covered. */
    int32_t mx, my;
    desk_grid_cell_logical(&g, g.columns - 1, g.rows - 1, &mx, &my);
    wx[0] = mx + 5;
    wy[0] = my + 5;
    has[1] = false;
    placed = desk_place_free(&g, has, wx, wy, NULL, 1, true, scratch, ox, oy, shown);
    CHECK(placed == 1 && !(ox[0] == mx + 5 && oy[0] == my + 5));
    check_free(&g, has, wx, wy, 1, true, ox, oy, shown, placed);
    /* A one-cell grid with two icons and "more": none fits beside it. */
    desk_grid_make(&g, &p, 0, 0, 90, 100, 100, 0);
    memset(has, 0, sizeof has);
    placed = desk_place_free(&g, has, wx, wy, NULL, 2, true, scratch, ox, oy, shown);
    CHECK(g.columns == 1 && g.rows == 1 && placed == 0 && !shown[0] && !shown[1]);

    /* Random: any grid, any wants, any order. */
    enum { MANY = 120 };
    static bool rh[MANY], rs[MANY];
    static int32_t rx[MANY], ry[MANY], rox[MANY], roy[MANY];
    static size_t rorder[MANY];
    static uint8_t rscratch[DESK_GRID_MAX * DESK_GRID_MAX];
    for (int t = 0; t < 30000; t++) {
        desk_icon_prefs_read(&p, desk_icon_size_name((enum desk_icon_size)rnd(0, 3)),
                             desk_icon_start_name((enum desk_icon_start)rnd(0, 3)),
                             rnd(0, 200), rnd(0, 200), rnd(0, 100), rnd(0, 100), "free", false);
        desk_grid_make(&g, &p, 0, 0, (int32_t)rnd(50, 2600), (int32_t)rnd(50, 1500),
                       (uint32_t)rnd(100, 200), 0);
        size_t n = (size_t)rnd(0, MANY);
        for (size_t i = 0; i < n; i++) {
            rh[i] = rnd(0, 3) != 0;
            rx[i] = (int32_t)rnd(-200, 3000);
            ry[i] = (int32_t)rnd(-200, 1800);
            rorder[i] = i;
        }
        bool use_order = rnd(0, 1) == 1;
        for (size_t i = n; use_order && i > 1; i--) {
            size_t j = (size_t)rnd(0, (int64_t)i - 1), tmp = rorder[i - 1];
            rorder[i - 1] = rorder[j];
            rorder[j] = tmp;
        }
        bool reserve = rnd(0, 1) == 1;
        size_t got = desk_place_free(&g, rh, rx, ry, use_order ? rorder : NULL, n, reserve,
                                     rscratch, rox, roy, rs);
        check_free(&g, rh, rx, ry, n, reserve, rox, roy, rs, got);
    }
}

int main(void)
{
    defaults_are_the_old_grid();
    the_names_grow();
    reading_is_forgiving();
    the_grid();
    scaling_round_trips();
    free_placement();
    if (failures == 0)
        printf("desk_icons: all %d checks passed\n", checks);
    else
        printf("desk_icons: %d of %d checks FAILED\n", failures, checks);
    return failures == 0 ? 0 : 1;
}
