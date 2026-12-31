/*
 * desk_icons.h - how the desktop's icons are laid out: their size, the
 * corner they start from, the distances from the screen's edges, the
 * gaps between them, and whether they are arranged automatically or
 * placed by the person (K1023, the owner's request of 30 December 2026).
 *
 * The person chooses these in Settings > Personalisation > Desktop icons
 * (page_desktop_icons.c), and the desktop's View menu has the size and
 * the two arrangement switches; the desktop (icons.c, places.c) draws
 * what they say. Both read and write them through this file, so they
 * can't disagree on a name, a limit or what a broken value means - as
 * panel_items.h does for the panel.
 *
 * THE KEYS ([desktop-icons] in the "desktop" settings domain,
 * desktop.conf; every one optional, the defaults are the layout every
 * Kovalen before this had, so nothing changes for a person who touches
 * nothing)
 *
 *   size     = medium     small (32), medium (48), large (64) or
 *                         extra-large (96): the picture's side in pixels
 *                         at 100 % scale; the system scale multiplies it
 *   start    = top-left   the corner the icons start from: top-left,
 *                         top-right, bottom-left or bottom-right. The
 *                         first column stands at that side, the next ones
 *                         go towards the other side; each column fills
 *                         from that edge (down from the top, up from the
 *                         bottom)
 *   margin_x = 10         pixels from the start side's screen edge (the
 *                         work area's: the panel or taskbar is never
 *                         counted) to the first column, 0..200
 *   margin_y = 10         ... from the top or bottom edge to the first
 *                         row, 0..200
 *   gap_x    = 0          pixels between two columns, 0..100
 *   gap_y    = 0          pixels between two rows, 0..100
 *   arrange  = free       free: the person puts each icon where they want
 *                         (dragged onto the wallpaper, saved by name);
 *                         auto: the icons always flow into the grid in
 *                         the chosen sort order (Windows' "Auto arrange
 *                         icons")
 *   snap     = true       free only: a placed icon snaps to the nearest
 *                         cell of the grid (Windows' "Align icons to
 *                         grid"); off, it stays at the very pixel
 *
 * Margins and gaps are pixels at 100 % scale too. The grid is uniform:
 * column n starts at margin_x + n * (cell + gap_x) from the start side,
 * row n at margin_y + n * (cell + gap_y) from the start edge, for every
 * column and row; the far side keeps min(margin, 10) pixels so the last
 * column never touches the other edge.
 *
 * READING IS FORGIVING, never failing: the values are outside data (the
 * person may edit the file by hand). An unknown word is the default; a
 * number out of range is pulled into it.
 *
 * Pure: no system calls, no memory allocated (the caller gives the
 * scratch space), so the desktop, Settings and the host test
 * (tests/host/desk_icons_test.c) run the same code.
 */
#ifndef KOVALEN_DESK_ICONS_H
#define KOVALEN_DESK_ICONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DESK_ICONS_SECTION   "desktop-icons"

enum desk_icon_size { DESK_ICON_SMALL, DESK_ICON_MEDIUM, DESK_ICON_LARGE, DESK_ICON_XLARGE,
                      DESK_ICON_SIZES };
enum desk_icon_start { DESK_START_TOP_LEFT, DESK_START_TOP_RIGHT, DESK_START_BOTTOM_LEFT,
                       DESK_START_BOTTOM_RIGHT, DESK_STARTS };
enum desk_icon_arrange { DESK_ARRANGE_FREE, DESK_ARRANGE_AUTO, DESK_ARRANGES };

#define DESK_MARGIN_MAX      200
#define DESK_MARGIN_DEFAULT  10         /* GRID_MARGIN of before K1023       */
#define DESK_GAP_MAX         100
#define DESK_GAP_DEFAULT     0
#define DESK_FAR_MARGIN      10         /* the far side keeps at most this   */
#define DESK_NAME_MIN_W      80         /* a cell is never narrower (names)  */
#define DESK_LABEL_H         36         /* two lines of the name and room    */
                                        /* (both at the 13 px label font:    */
                                        /* they grow with it, K1024)         */
#define DESK_LABEL_PX        13         /* the names' font at the defaults   */
#define DESK_SCALE_MIN       100        /* the system scale, per cent        */
#define DESK_SCALE_MAX       400
#define DESK_GRID_MAX        512        /* columns or rows at most           */
#define DESK_FREE_FAR        32767      /* a saved free offset beyond: refused */

struct desk_icon_prefs {
    enum desk_icon_size    size;
    enum desk_icon_start   start;
    int32_t                margin_x, margin_y;   /* px at 100 %, in range   */
    int32_t                gap_x, gap_y;
    enum desk_icon_arrange arrange;
    bool                   snap;
};

void desk_icon_prefs_default(struct desk_icon_prefs *p);
/* From the keys' values (NULL strings: not set; numbers as read, any
 * value: pulled into range). */
void desk_icon_prefs_read(struct desk_icon_prefs *p, const char *size, const char *start,
                          int64_t margin_x, int64_t margin_y, int64_t gap_x, int64_t gap_y,
                          const char *arrange, bool snap);
bool desk_icon_prefs_same(const struct desk_icon_prefs *a, const struct desk_icon_prefs *b);
#ifndef DESK_ICONS_HOST
/* The person's choices from a "desktop" settings file (NULL: the
 * defaults), and back: every key set (not saved; 0 or the first error),
 * or every key removed so the defaults apply (not saved). */
struct settings;
void desk_icon_prefs_load(struct settings *s, struct desk_icon_prefs *p);
int  desk_icon_prefs_write(struct settings *s, const struct desk_icon_prefs *p);
int  desk_icon_prefs_reset(struct settings *s);
#endif
/* Pull a margin or a gap into its range. */
int32_t desk_margin_clamp(int64_t px);
int32_t desk_gap_clamp(int64_t px);

/* The words in the file ("medium", "top-left", "free"), and for people
 * ("Medium", "Top left", "Free"). Out of range: "?". */
const char *desk_icon_size_name(enum desk_icon_size size);
const char *desk_icon_size_title(enum desk_icon_size size);
const char *desk_icon_start_name(enum desk_icon_start start);
const char *desk_icon_start_title(enum desk_icon_start start);
const char *desk_icon_arrange_name(enum desk_icon_arrange arrange);
/* The picture's side at 100 %: 32, 48, 64, 96 (medium for out of range). */
int32_t desk_icon_px(enum desk_icon_size size);
/* K1024: the pixel size of the icons' names (the Sans font) for an icon
 * size at a system scale (per cent, pulled into DESK_SCALE_MIN..MAX).
 * The name grows with the picture and the scale: 13 px for small, medium
 * and large at 100 % (the look of before), 16 for extra large, and those
 * times the scale - always one of the Sans sizes the font file holds
 * (13, 16, 20, 28: gfx/fonts.c sans_sizes; the nearest, the smaller of
 * two as near), so the desktop draws exactly the size laid out for. */
int32_t desk_label_px(enum desk_icon_size size, uint32_t scale);
static inline bool desk_start_right(enum desk_icon_start s)
{
    return s == DESK_START_TOP_RIGHT || s == DESK_START_BOTTOM_RIGHT;
}
static inline bool desk_start_bottom(enum desk_icon_start s)
{
    return s == DESK_START_BOTTOM_LEFT || s == DESK_START_BOTTOM_RIGHT;
}

/* ----------------------------------------------------------- the grid --
 * The grid over a work area (x, y, w, h: the screen less the panel or the
 * taskbar), every length in screen pixels at the scale given.
 *
 * LOGICAL positions are measured from the start corner: lx from the
 * start side (the left, or the right with start = *-right) to the near
 * side of the cell, ly likewise from the start edge. Cells are numbered
 * in logical columns and rows: (0, 0) is the start corner's cell, the
 * reading order goes down (or up) column 0, then column 1. So a layout
 * saved in logical terms mirrors with the start corner, and the first
 * icon is always the one nearest the start corner. */
struct desk_grid {
    int32_t area_x, area_y, area_w, area_h;
    int32_t icon;                       /* the picture's side               */
    int32_t cell_w, cell_h;             /* one icon with its name           */
    int32_t label_top;                  /* the name, below the picture      */
    int32_t label_px;                   /* its font (desk_label_px, K1024)  */
    int32_t pad_top;                    /* the picture's top in its cell    */
    int32_t margin_x, margin_y;         /* scaled                           */
    int32_t gap_x, gap_y;
    int32_t columns, rows;              /* at least 1 each, at most DESK_GRID_MAX */
    bool    right, bottom;              /* the start corner                 */
    uint32_t scale;                     /* per cent, DESK_SCALE_MIN..MAX    */
};

/* The grid for `p` over the area at `scale` per cent (pulled into
 * DESK_SCALE_MIN..MAX). `label_h`: the space under the picture for two
 * lines of the name in the font of g->label_px (2 * its line height + 2,
 * as the desktop and Settings pass it; 0 or less: DESK_LABEL_H grown in
 * step with the font, label_px / 13). The cell's width (38 px beside
 * the picture, at least DESK_NAME_MIN_W) grows in that step too. */
void desk_grid_make(struct desk_grid *g, const struct desk_icon_prefs *p, int32_t area_x,
                    int32_t area_y, int32_t area_w, int32_t area_h, uint32_t scale,
                    int32_t label_h);
/* Two grids that lay out the same: same cells at the same places. */
bool desk_grid_same(const struct desk_grid *a, const struct desk_grid *b);
/* A cell's logical position (its near corner's distance from the start
 * corner). */
void desk_grid_cell_logical(const struct desk_grid *g, int32_t column, int32_t row,
                            int32_t *lx, int32_t *ly);
/* A logical position to the screen: the top left of a cell-sized box. */
void desk_grid_to_screen(const struct desk_grid *g, int32_t lx, int32_t ly, int32_t *x,
                         int32_t *y);
/* The screen's top left of a cell-sized box to a logical position. */
void desk_grid_from_screen(const struct desk_grid *g, int32_t x, int32_t y, int32_t *lx,
                           int32_t *ly);
/* A cell's top left on the screen. */
void desk_grid_cell_screen(const struct desk_grid *g, int32_t column, int32_t row, int32_t *x,
                           int32_t *y);
/* The cell nearest a box at logical (lx, ly), always on the grid. */
void desk_grid_nearest(const struct desk_grid *g, int32_t lx, int32_t ly, int32_t *column,
                       int32_t *row);
/* A box at logical (lx, ly) pulled wholly into the work area (or to its
 * start corner when the area is smaller than one cell). */
void desk_grid_clamp(const struct desk_grid *g, int32_t *lx, int32_t *ly);
/* Logical offsets at this grid's scale to and from the 100 % offsets the
 * free places are saved in (rounded to the nearest: a value saved and
 * read back at the same scale stays put). */
int32_t desk_grid_unscale(const struct desk_grid *g, int32_t px);
int32_t desk_grid_scale(const struct desk_grid *g, int32_t px);

/* --------------------------------------------------- free placement --
 * Icons placed freely (arrange = free, snap off), resolved so that none
 * is off the work area and no two overlap.
 *
 * In priority order (`order`, NULL: 0..count-1): an icon with a wanted
 * logical position (`has[i]`, `want[i]`) is pulled into the work area;
 * if its box overlaps one placed before it (or the "N more" cell), it
 * goes to the nearest cell whose box overlaps none. Then each icon with
 * no wanted position takes the first such free cell in reading order.
 * `reserve_last` keeps the last cell (bottom right in logical terms) for
 * "N more". An icon that finds no room is not shown (shown[i] false).
 * `scratch` must hold columns * rows bytes. Returns how many are shown;
 * out[i] is the logical position of each shown icon. */
size_t desk_place_free(const struct desk_grid *g, const bool *has, const int32_t *want_x,
                       const int32_t *want_y, const size_t *order, size_t count,
                       bool reserve_last, uint8_t *scratch, int32_t *out_x, int32_t *out_y,
                       bool *shown);

#endif
