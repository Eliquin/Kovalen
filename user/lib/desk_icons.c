/*
 * desk_icons.c - the desktop icons' layout settings, the grid they make
 * and free placement (desk_icons.h has the format and the rules; K1023).
 *
 * Pure: no system calls, no memory allocated, so the desktop, Settings
 * and the host test (tests/host/desk_icons_test.c) run the same code.
 * Every sum is done in 64 bits and every result pulled into range: the
 * inputs come from a file the person may edit and from any screen size.
 */
#include <string.h>
#ifndef DESK_ICONS_HOST
#include "kovalen.h"
#include "settings.h"
#endif
#include "desk_icons.h"

static const char *const size_names[DESK_ICON_SIZES] = {
    "small", "medium", "large", "extra-large" };
static const char *const size_titles[DESK_ICON_SIZES] = {
    "Small", "Medium", "Large", "Extra large" };
static const int32_t size_px[DESK_ICON_SIZES] = { 32, 48, 64, 96 };
static const char *const start_names[DESK_STARTS] = {
    "top-left", "top-right", "bottom-left", "bottom-right" };
static const char *const start_titles[DESK_STARTS] = {
    "Top left", "Top right", "Bottom left", "Bottom right" };
static const char *const arrange_names[DESK_ARRANGES] = { "free", "auto" };

static int64_t clamp64(int64_t v, int64_t lo, int64_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* a * b / c rounded to the nearest (c > 0), for either sign of a * b. */
static int64_t mul_div_round(int64_t a, int64_t b, int64_t c)
{
    int64_t n = a * b;
    return n >= 0 ? (n + c / 2) / c : -((-n + c / 2) / c);
}

/* Division rounding towards minus infinity (d > 0). */
static int64_t floor_div(int64_t n, int64_t d)
{
    int64_t q = n / d;
    return (n % d != 0 && n < 0) ? q - 1 : q;
}

/* The index of `word` in `names`, or `fallback`. */
static int find_word(const char *word, const char *const *names, int count, int fallback)
{
    if (word == NULL)
        return fallback;
    for (int i = 0; i < count; i++)
        if (strcmp(word, names[i]) == 0)
            return i;
    return fallback;
}

void desk_icon_prefs_default(struct desk_icon_prefs *p)
{
    p->size = DESK_ICON_MEDIUM;
    p->start = DESK_START_TOP_LEFT;
    p->margin_x = p->margin_y = DESK_MARGIN_DEFAULT;
    p->gap_x = p->gap_y = DESK_GAP_DEFAULT;
    p->arrange = DESK_ARRANGE_FREE;
    p->snap = true;
}

#ifndef DESK_ICONS_HOST
void desk_icon_prefs_load(struct settings *s, struct desk_icon_prefs *p)
{
    const char *sec = DESK_ICONS_SECTION;
    desk_icon_prefs_read(p, settings_get_string(s, sec, "size", NULL),
                         settings_get_string(s, sec, "start", NULL),
                         settings_get_int(s, sec, "margin_x", DESK_MARGIN_DEFAULT),
                         settings_get_int(s, sec, "margin_y", DESK_MARGIN_DEFAULT),
                         settings_get_int(s, sec, "gap_x", DESK_GAP_DEFAULT),
                         settings_get_int(s, sec, "gap_y", DESK_GAP_DEFAULT),
                         settings_get_string(s, sec, "arrange", NULL),
                         settings_get_bool(s, sec, "snap", true));
}

int desk_icon_prefs_write(struct settings *s, const struct desk_icon_prefs *p)
{
    const char *sec = DESK_ICONS_SECTION;
    int e = settings_set_string(s, sec, "size", desk_icon_size_name(p->size));
    if (e >= 0)
        e = settings_set_string(s, sec, "start", desk_icon_start_name(p->start));
    if (e >= 0)
        e = settings_set_int(s, sec, "margin_x", desk_margin_clamp(p->margin_x));
    if (e >= 0)
        e = settings_set_int(s, sec, "margin_y", desk_margin_clamp(p->margin_y));
    if (e >= 0)
        e = settings_set_int(s, sec, "gap_x", desk_gap_clamp(p->gap_x));
    if (e >= 0)
        e = settings_set_int(s, sec, "gap_y", desk_gap_clamp(p->gap_y));
    if (e >= 0)
        e = settings_set_string(s, sec, "arrange", desk_icon_arrange_name(p->arrange));
    if (e >= 0)
        e = settings_set_bool(s, sec, "snap", p->snap);
    return e < 0 ? e : 0;
}

int desk_icon_prefs_reset(struct settings *s)
{
    static const char *const keys[] = { "size", "start", "margin_x", "margin_y", "gap_x",
                                        "gap_y", "arrange", "snap" };
    if (s == NULL)
        return -EINVAL;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        int e = settings_remove(s, DESK_ICONS_SECTION, keys[i]);
        if (e < 0 && e != -ENOENT)
            return e;
    }
    return 0;
}
#endif

int32_t desk_margin_clamp(int64_t px)
{
    return (int32_t)clamp64(px, 0, DESK_MARGIN_MAX);
}

int32_t desk_gap_clamp(int64_t px)
{
    return (int32_t)clamp64(px, 0, DESK_GAP_MAX);
}

void desk_icon_prefs_read(struct desk_icon_prefs *p, const char *size, const char *start,
                          int64_t margin_x, int64_t margin_y, int64_t gap_x, int64_t gap_y,
                          const char *arrange, bool snap)
{
    desk_icon_prefs_default(p);
    p->size = (enum desk_icon_size)find_word(size, size_names, DESK_ICON_SIZES,
                                             DESK_ICON_MEDIUM);
    p->start = (enum desk_icon_start)find_word(start, start_names, DESK_STARTS,
                                               DESK_START_TOP_LEFT);
    p->margin_x = desk_margin_clamp(margin_x);
    p->margin_y = desk_margin_clamp(margin_y);
    p->gap_x = desk_gap_clamp(gap_x);
    p->gap_y = desk_gap_clamp(gap_y);
    p->arrange = (enum desk_icon_arrange)find_word(arrange, arrange_names, DESK_ARRANGES,
                                                   DESK_ARRANGE_FREE);
    p->snap = snap;
}

bool desk_icon_prefs_same(const struct desk_icon_prefs *a, const struct desk_icon_prefs *b)
{
    return a->size == b->size && a->start == b->start && a->margin_x == b->margin_x &&
           a->margin_y == b->margin_y && a->gap_x == b->gap_x && a->gap_y == b->gap_y &&
           a->arrange == b->arrange && a->snap == b->snap;
}

const char *desk_icon_size_name(enum desk_icon_size size)
{
    return (unsigned)size < DESK_ICON_SIZES ? size_names[size] : "?";
}

const char *desk_icon_size_title(enum desk_icon_size size)
{
    return (unsigned)size < DESK_ICON_SIZES ? size_titles[size] : "?";
}

const char *desk_icon_start_name(enum desk_icon_start start)
{
    return (unsigned)start < DESK_STARTS ? start_names[start] : "?";
}

const char *desk_icon_start_title(enum desk_icon_start start)
{
    return (unsigned)start < DESK_STARTS ? start_titles[start] : "?";
}

const char *desk_icon_arrange_name(enum desk_icon_arrange arrange)
{
    return (unsigned)arrange < DESK_ARRANGES ? arrange_names[arrange] : "?";
}

int32_t desk_icon_px(enum desk_icon_size size)
{
    return (unsigned)size < DESK_ICON_SIZES ? size_px[size] : size_px[DESK_ICON_MEDIUM];
}

/* K1024: the names' font. The base sizes at 100 % (a large picture keeps
 * the old 13 px there: 14 rounds to it, and grows with the scale), then
 * the nearest size the Sans font file holds. */
static const int16_t label_base[DESK_ICON_SIZES] = { 13, 13, 14, 16 };
static const int16_t label_sizes[] = { 13, 16, 20, 28 };

int32_t desk_label_px(enum desk_icon_size size, uint32_t scale)
{
    int64_t s = clamp64(scale, DESK_SCALE_MIN, DESK_SCALE_MAX);
    int64_t base = (unsigned)size < DESK_ICON_SIZES ? label_base[size]
                                                   : label_base[DESK_ICON_MEDIUM];
    int64_t want = mul_div_round(base, s, 100);
    int32_t best = label_sizes[0];
    for (size_t i = 1; i < sizeof label_sizes / sizeof label_sizes[0]; i++) {
        int64_t d_best = want > best ? want - best : best - want;
        int64_t d = want > label_sizes[i] ? want - label_sizes[i] : label_sizes[i] - want;
        if (d < d_best)                 /* (equal: the smaller stays) */
            best = label_sizes[i];
    }
    return best;
}

/* ------------------------------------------------------------- the grid -- */

/* How many cells of `cell` with `gap` between fit in `room` (at least
 * one, at most DESK_GRID_MAX). */
static int32_t fit_count(int64_t room, int64_t cell, int64_t gap)
{
    if (room < cell)
        return 1;
    return (int32_t)clamp64((room + gap) / (cell + gap), 1, DESK_GRID_MAX);
}

void desk_grid_make(struct desk_grid *g, const struct desk_icon_prefs *p, int32_t area_x,
                    int32_t area_y, int32_t area_w, int32_t area_h, uint32_t scale,
                    int32_t label_h)
{
    int64_t s = (int64_t)clamp64(scale, DESK_SCALE_MIN, DESK_SCALE_MAX);
    memset(g, 0, sizeof *g);
    g->scale = (uint32_t)s;
    g->area_x = area_x;
    g->area_y = area_y;
    g->area_w = area_w < 0 ? 0 : area_w;
    g->area_h = area_h < 0 ? 0 : area_h;
    g->right = desk_start_right(p->start);
    g->bottom = desk_start_bottom(p->start);
    g->icon = (int32_t)mul_div_round(desk_icon_px(p->size), s, 100);
    g->pad_top = (int32_t)mul_div_round(4, s, 100);
    g->label_top = g->pad_top + g->icon + (int32_t)mul_div_round(4, s, 100);
    /* The name's room: as wide as two lines of it need beside the
     * picture (86 for the 48 px icon, the width of before K1023), and
     * the floor of 80 that keeps a small icon's name such as
     * "Report.pdf" on one line instead of broken in the word. Both are
     * lengths of the name's font, so they grow with it (K1024: 13 px at
     * the defaults, the old cell exactly). */
    g->label_px = desk_label_px(p->size, (uint32_t)s);
    int32_t beside = (int32_t)mul_div_round(38, g->label_px, DESK_LABEL_PX);
    int32_t floor_w = (int32_t)mul_div_round(DESK_NAME_MIN_W, g->label_px, DESK_LABEL_PX);
    g->cell_w = g->icon + beside < floor_w ? floor_w : g->icon + beside;
    g->cell_h = g->label_top +
                (label_h > 0 ? label_h
                             : (int32_t)mul_div_round(DESK_LABEL_H, g->label_px, DESK_LABEL_PX));
    g->margin_x = (int32_t)mul_div_round(desk_margin_clamp(p->margin_x), s, 100);
    g->margin_y = (int32_t)mul_div_round(desk_margin_clamp(p->margin_y), s, 100);
    g->gap_x = (int32_t)mul_div_round(desk_gap_clamp(p->gap_x), s, 100);
    g->gap_y = (int32_t)mul_div_round(desk_gap_clamp(p->gap_y), s, 100);
    int64_t far = mul_div_round(DESK_FAR_MARGIN, s, 100);
    int64_t far_x = g->margin_x < far ? g->margin_x : far;
    int64_t far_y = g->margin_y < far ? g->margin_y : far;
    g->columns = fit_count((int64_t)g->area_w - g->margin_x - far_x, g->cell_w, g->gap_x);
    g->rows = fit_count((int64_t)g->area_h - g->margin_y - far_y, g->cell_h, g->gap_y);
    /* A margin too big for the area (a small screen, a 200 px margin at
     * 200 %): the one column or row moves in until it fits, so no cell is
     * ever off the work area while the area can hold one. */
    if ((int64_t)g->margin_x + g->cell_w > g->area_w)
        g->margin_x = (int32_t)clamp64((int64_t)g->area_w - g->cell_w, 0, g->margin_x);
    if ((int64_t)g->margin_y + g->cell_h > g->area_h)
        g->margin_y = (int32_t)clamp64((int64_t)g->area_h - g->cell_h, 0, g->margin_y);
}

bool desk_grid_same(const struct desk_grid *a, const struct desk_grid *b)
{
    return a->area_x == b->area_x && a->area_y == b->area_y && a->area_w == b->area_w &&
           a->area_h == b->area_h && a->icon == b->icon && a->cell_w == b->cell_w &&
           a->cell_h == b->cell_h && a->label_top == b->label_top && a->label_px == b->label_px &&
           a->margin_x == b->margin_x && a->margin_y == b->margin_y && a->gap_x == b->gap_x &&
           a->gap_y == b->gap_y && a->columns == b->columns && a->rows == b->rows &&
           a->right == b->right && a->bottom == b->bottom && a->scale == b->scale;
}

void desk_grid_cell_logical(const struct desk_grid *g, int32_t column, int32_t row,
                            int32_t *lx, int32_t *ly)
{
    *lx = (int32_t)(g->margin_x + (int64_t)column * (g->cell_w + g->gap_x));
    *ly = (int32_t)(g->margin_y + (int64_t)row * (g->cell_h + g->gap_y));
}

void desk_grid_to_screen(const struct desk_grid *g, int32_t lx, int32_t ly, int32_t *x,
                         int32_t *y)
{
    *x = (int32_t)(g->right ? (int64_t)g->area_x + g->area_w - lx - g->cell_w
                            : (int64_t)g->area_x + lx);
    *y = (int32_t)(g->bottom ? (int64_t)g->area_y + g->area_h - ly - g->cell_h
                             : (int64_t)g->area_y + ly);
}

void desk_grid_from_screen(const struct desk_grid *g, int32_t x, int32_t y, int32_t *lx,
                           int32_t *ly)
{
    *lx = (int32_t)(g->right ? (int64_t)g->area_x + g->area_w - g->cell_w - x
                             : (int64_t)x - g->area_x);
    *ly = (int32_t)(g->bottom ? (int64_t)g->area_y + g->area_h - g->cell_h - y
                              : (int64_t)y - g->area_y);
}

void desk_grid_cell_screen(const struct desk_grid *g, int32_t column, int32_t row, int32_t *x,
                           int32_t *y)
{
    int32_t lx, ly;
    desk_grid_cell_logical(g, column, row, &lx, &ly);
    desk_grid_to_screen(g, lx, ly, x, y);
}

void desk_grid_nearest(const struct desk_grid *g, int32_t lx, int32_t ly, int32_t *column,
                       int32_t *row)
{
    int64_t pw = (int64_t)g->cell_w + g->gap_x, ph = (int64_t)g->cell_h + g->gap_y;
    *column = (int32_t)clamp64(floor_div((int64_t)lx - g->margin_x + pw / 2, pw), 0,
                               g->columns - 1);
    *row = (int32_t)clamp64(floor_div((int64_t)ly - g->margin_y + ph / 2, ph), 0, g->rows - 1);
}

void desk_grid_clamp(const struct desk_grid *g, int32_t *lx, int32_t *ly)
{
    int64_t max_x = (int64_t)g->area_w - g->cell_w, max_y = (int64_t)g->area_h - g->cell_h;
    *lx = (int32_t)clamp64(*lx, 0, max_x < 0 ? 0 : max_x);
    *ly = (int32_t)clamp64(*ly, 0, max_y < 0 ? 0 : max_y);
}

int32_t desk_grid_unscale(const struct desk_grid *g, int32_t px)
{
    return (int32_t)mul_div_round(px, 100, g->scale);
}

int32_t desk_grid_scale(const struct desk_grid *g, int32_t px)
{
    return (int32_t)clamp64(mul_div_round(px, g->scale, 100), INT32_MIN / 2, INT32_MAX / 2);
}

/* --------------------------------------------------------- free placement -- */

/* Do two cell-sized boxes at logical positions overlap? (Touching edges
 * don't.) */
static bool boxes_overlap(const struct desk_grid *g, int64_t ax, int64_t ay, int64_t bx,
                          int64_t by)
{
    int64_t dx = ax - bx, dy = ay - by;
    return (dx < 0 ? -dx : dx) < g->cell_w && (dy < 0 ? -dy : dy) < g->cell_h;
}

/* The cells a box at (lx, ly) overlaps: marked taken. */
static void mark_cells(const struct desk_grid *g, uint8_t *taken, int64_t lx, int64_t ly)
{
    int64_t pw = (int64_t)g->cell_w + g->gap_x, ph = (int64_t)g->cell_h + g->gap_y;
    /* column c spans [m + c*pw, m + c*pw + w): it overlaps [lx, lx + w)
     * when m + c*pw > lx - w and m + c*pw < lx + w. */
    int64_t c0 = floor_div(lx - g->margin_x - g->cell_w, pw) + 1;
    int64_t c1 = floor_div(lx - g->margin_x + g->cell_w - 1, pw);
    int64_t r0 = floor_div(ly - g->margin_y - g->cell_h, ph) + 1;
    int64_t r1 = floor_div(ly - g->margin_y + g->cell_h - 1, ph);
    c0 = clamp64(c0, 0, g->columns);
    c1 = clamp64(c1, -1, g->columns - 1);
    r0 = clamp64(r0, 0, g->rows);
    r1 = clamp64(r1, -1, g->rows - 1);
    for (int64_t c = c0; c <= c1; c++)
        for (int64_t r = r0; r <= r1; r++)
            taken[c * g->rows + r] = 1;
}

size_t desk_place_free(const struct desk_grid *g, const bool *has, const int32_t *want_x,
                       const int32_t *want_y, const size_t *order, size_t count,
                       bool reserve_last, uint8_t *scratch, int32_t *out_x, int32_t *out_y,
                       bool *shown)
{
    int64_t cells = (int64_t)g->columns * g->rows;
    memset(scratch, 0, (size_t)cells);
    for (size_t i = 0; i < count; i++) {
        shown[i] = false;
        out_x[i] = out_y[i] = 0;
    }
    int32_t more_x = 0, more_y = 0;
    if (reserve_last) {
        desk_grid_cell_logical(g, g->columns - 1, g->rows - 1, &more_x, &more_y);
        scratch[cells - 1] = 1;
    }
    size_t placed = 0;
    /* 1. The wanted places, in priority order: where they want to be if
     *    that is free, else the nearest free cell. */
    for (size_t k = 0; k < count; k++) {
        size_t i = order != NULL ? order[k] : k;
        if (i >= count || !has[i] || shown[i])
            continue;
        int32_t lx = want_x[i], ly = want_y[i];
        desk_grid_clamp(g, &lx, &ly);
        bool clash = reserve_last && boxes_overlap(g, lx, ly, more_x, more_y);
        for (size_t j = 0; j < count && !clash; j++)
            clash = shown[j] && boxes_overlap(g, lx, ly, out_x[j], out_y[j]);
        if (clash) {
            int64_t best = -1, best_d = 0;
            for (int64_t c = 0; c < cells; c++) {
                if (scratch[c])
                    continue;
                int32_t cx, cy;
                desk_grid_cell_logical(g, (int32_t)(c / g->rows), (int32_t)(c % g->rows),
                                       &cx, &cy);
                int64_t dx = (int64_t)cx - lx, dy = (int64_t)cy - ly, d = dx * dx + dy * dy;
                if (best < 0 || d < best_d) {
                    best = c;
                    best_d = d;
                }
            }
            if (best < 0)
                continue;               /* no room: not shown              */
            desk_grid_cell_logical(g, (int32_t)(best / g->rows), (int32_t)(best % g->rows),
                                   &lx, &ly);
        }
        out_x[i] = lx;
        out_y[i] = ly;
        shown[i] = true;
        placed++;
        mark_cells(g, scratch, lx, ly);
    }
    /* 2. The rest in the free cells, in reading order. A cell no placed
     *    box overlaps is free (mark_cells marked every one they do). */
    int64_t cursor = 0;
    for (size_t k = 0; k < count; k++) {
        size_t i = order != NULL ? order[k] : k;
        if (i >= count || has[i] || shown[i])
            continue;
        while (cursor < cells && scratch[cursor])
            cursor++;
        if (cursor >= cells)
            break;
        desk_grid_cell_logical(g, (int32_t)(cursor / g->rows), (int32_t)(cursor % g->rows),
                               &out_x[i], &out_y[i]);
        shown[i] = true;
        placed++;
        scratch[cursor++] = 1;
    }
    return placed;
}
