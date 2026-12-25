/*
 * view.c - drawing a tab's text. See terminal.h.
 *
 * TWO TRICKS make it fast enough that a flood of output never makes the
 * window sluggish:
 *
 * 1. Only rows that changed are drawn. For every cell on the screen we
 *    remember what it showed last time - character, text colour,
 *    background colour, cursor - in `shown`. A new frame works out the
 *    same for every cell (cheap: a few numbers each), compares row by
 *    row, and draws and presents only the rows that differ. Typing a
 *    letter redraws one row, not 28; a blinking cursor one cell's row.
 *
 * 2. Drawn cells are cached. Drawing a letter means blending its 4-bit
 *    coverage mask into the pixels around it, pixel by pixel. But a
 *    terminal shows the same few dozen letters in the same few colours
 *    over and over, so the result - a cell_w x cell_h block of finished
 *    pixels for (character, text colour, background) - is kept in a
 *    table (2048 entries, direct-mapped: a hash picks the one slot a
 *    cell can be in; a different cell there is simply replaced). Drawing
 *    a cached cell is copying 9-10 pixels per line, 18-19 lines.
 *
 * Measured with `terminal --bench` (bench.c).
 */
#include "kovalen.h"
#include "gfx/font.h"
#include "terminal.h"

#define CACHE_SLOTS 2048            /* a power of two                       */

/* What one cell on the screen looks like: when this is the same as last
 * time, the cell needs no drawing. */
struct shown_cell {
    uint32_t ch;
    uint32_t fg, bg;                /* opaque colours                       */
    uint32_t decoration;            /* DECO_*                               */
};

#define DECO_BAR       1u           /* the cursor as a bar on the left      */
#define DECO_UNDERLINE 2u           /* ... as a line at the bottom          */
#define DECO_OUTLINE   4u           /* ... as a frame (window not focused)  */

struct cache_key {
    uint32_t ch, fg, bg;
    bool     used;
};

struct cell_cache {
    int32_t  w, h;
    struct cache_key keys[CACHE_SLOTS];
    uint32_t *pixels;               /* CACHE_SLOTS blocks of w * h          */
    const struct gfx_font *font;
};

/* ---------------------------------------------------------- the cache -- */

static struct cell_cache *cache_create(const struct gfx_font *font, int32_t w, int32_t h)
{
    struct cell_cache *c = calloc(1, sizeof *c);
    if (c == NULL)
        return NULL;
    c->pixels = malloc((size_t)CACHE_SLOTS * (size_t)w * (size_t)h * sizeof *c->pixels);
    if (c->pixels == NULL) {
        free(c);
        return NULL;
    }
    c->w = w;
    c->h = h;
    c->font = font;
    return c;
}

static void cache_destroy(struct cell_cache *c)
{
    if (c != NULL) {
        free(c->pixels);
        free(c);
    }
}

/* The finished pixels of a cell (drawn now if not cached). */
static const uint32_t *cache_cell(struct cell_cache *c, uint32_t ch, uint32_t fg, uint32_t bg)
{
    uint32_t slot = (ch * 2654435761u ^ fg * 40503u ^ bg * 9973u) & (CACHE_SLOTS - 1);
    uint32_t *px = c->pixels + (size_t)slot * (size_t)c->w * (size_t)c->h;
    struct cache_key *k = &c->keys[slot];
    if (k->used && k->ch == ch && k->fg == fg && k->bg == bg)
        return px;
    struct gfx_surface tmp;
    gfx_surface_init(&tmp, px, c->w, c->h, c->w);
    gfx_fill_rect(&tmp, gfx_rect_make(0, 0, c->w, c->h), bg);
    char utf8[4];
    size_t n = gfx_utf8_encode(ch, utf8);
    if (n > 0)
        gfx_draw_text_n(&tmp, c->font, 0, 0, utf8, n, fg);
    *k = (struct cache_key){ ch, fg, bg, true };
    return px;
}

/* --------------------------------------------------------- set up -- */

static void measure(struct view *v, int32_t font_size)
{
    v->font = gfx_font_get(GFX_FONT_MONO, font_size);
    const struct gfx_glyph *m = gfx_font_glyph(v->font, 'M');
    v->cell_w = (m->advance + 8) / 16;
    if (v->cell_w < 1)
        v->cell_w = 8;
    v->cell_h = v->font->line_height;
}

int view_init(struct view *v, int32_t font_size, const struct scheme *scheme)
{
    memset(v, 0, sizeof *v);
    measure(v, font_size);
    view_set_scheme(v, scheme);
    v->cursor_on = true;
    v->cache = cache_create(v->font, v->cell_w, v->cell_h);
    return v->cache != NULL ? 0 : -ENOMEM;
}

void view_free(struct view *v)
{
    cache_destroy(v->cache);
    free(v->shown);
    v->cache = NULL;
    v->shown = NULL;
}

void view_set_font(struct view *v, int32_t font_size)
{
    const struct gfx_font *old = v->font;
    int32_t old_w = v->cell_w, old_h = v->cell_h;
    measure(v, font_size);
    if (v->font == old)
        return;
    struct cell_cache *c = cache_create(v->font, v->cell_w, v->cell_h);
    if (c == NULL) {
        /* No memory for the new size: keep the old one. */
        v->font = old;
        v->cell_w = old_w;
        v->cell_h = old_h;
        return;
    }
    cache_destroy(v->cache);
    v->cache = c;
    v->shown_valid = false;
}

void view_set_scheme(struct view *v, const struct scheme *scheme)
{
    v->scheme = scheme;
    for (int i = 0; i < 16; i++)
        v->palette[i] = 0xFF000000u | scheme->colors[i];
    v->palette[GRID_DEFAULT] = 0xFF000000u | scheme->foreground;
    v->shown_valid = false;             /* (the cache keys hold the colours) */
}

struct gfx_rect view_text_area(const struct gfx_surface *s, bool find_bar)
{
    int32_t h = s->height - TAB_STRIP_H - (find_bar ? FIND_BAR_H : 0);
    return gfx_rect_make(0, TAB_STRIP_H, s->width - SCROLLBAR_W, h > 0 ? h : 0);
}

/* ---------------------------------------------------------- drawing -- */

/* The selection's columns on `line`: [*from, *to); false if none. */
static bool selected_columns(const struct tab *t, uint64_t line, int32_t cols, int32_t *from,
                             int32_t *to)
{
    if (!t->selected)
        return false;
    struct grid_pos a = t->anchor, b = t->end;
    if (grid_pos_before(b, a)) {
        struct grid_pos swap = a;
        a = b;
        b = swap;
    }
    if (line < a.line || line > b.line)
        return false;
    *from = line == a.line ? a.col : 0;
    *to = line == b.line ? b.col : cols;
    return *from < *to;
}

/* What every cell of one screen row shows now. */
static void row_look(const struct view *v, const struct tab *t, uint64_t line,
                     struct shown_cell *out)
{
    const struct grid *g = &t->grid;
    const struct scheme *sc = v->scheme;
    const struct cell *c = grid_line(g, line);
    uint32_t background = 0xFF000000u | sc->background;
    int32_t sel_from = 0, sel_to = 0;
    bool selection = selected_columns(t, line, g->cols, &sel_from, &sel_to);
    bool finding = t->find_open && t->find.count > 0;
    bool cursor_line = line == grid_top(g) + (uint64_t)g->row;
    for (int32_t col = 0; col < g->cols; col++) {
        struct shown_cell *o = &out[col];
        o->ch = c[col].ch;
        o->fg = v->palette[c[col].fg <= GRID_DEFAULT ? c[col].fg : GRID_DEFAULT];
        o->bg = background;
        o->decoration = 0;
        if (finding) {
            int hit = finder_cell(&t->find, line, col, g->cols);
            if (hit == 1) {
                o->bg = 0xFF000000u | sc->match;
            } else if (hit == 2) {
                /* The current one: dark text on a bright mark. */
                o->bg = 0xFF000000u | sc->match_current;
                o->fg = background;
            }
        }
        if (selection && col >= sel_from && col < sel_to) {
            o->bg = 0xFF000000u | sc->selection;
            if (sc->selection_text != 0)        /* high contrast: black on cyan */
                o->fg = sc->selection_text;
        }
        if (cursor_line && col == g->col && !t->ended) {
            if (!v->focused) {
                o->decoration = DECO_OUTLINE;
            } else if (v->cursor_on) {
                if (v->cursor == CURSOR_BLOCK) {
                    o->bg = 0xFF000000u | sc->cursor;
                    o->fg = background;
                } else {
                    o->decoration = v->cursor == CURSOR_BAR ? DECO_BAR : DECO_UNDERLINE;
                }
            }
        }
        if (o->ch == 0)
            o->ch = ' ';
    }
}

/* Copy a cell's finished pixels to (x, y), cut to `clip`. */
static void put_cell(struct gfx_surface *s, struct gfx_rect clip, int32_t x, int32_t y,
                     const uint32_t *px, int32_t w, int32_t h)
{
    struct gfx_rect r = gfx_rect_intersect(gfx_rect_make(x, y, w, h), clip);
    if (gfx_rect_empty(r))
        return;
    /* A plain loop, not memcpy: the library's memcpy is `rep movsb`, which
     * is slow for 40-byte pieces (and very slow under emulation). */
    for (int32_t row = r.y; row < r.y + r.h; row++) {
        uint32_t *to = s->pixels + (size_t)row * (size_t)s->stride + (size_t)r.x;
        const uint32_t *from = px + (size_t)(row - y) * (size_t)w + (size_t)(r.x - x);
        for (int32_t i = 0; i < r.w; i++)
            to[i] = from[i];
    }
}

/* `everything`: the area was just filled with the background. */
static void draw_row(struct view *v, struct gfx_surface *s, struct gfx_rect clip, int32_t x0,
                     int32_t y, const struct shown_cell *row, int32_t cols, bool everything)
{
    uint32_t cursor = 0xFF000000u | v->scheme->cursor;
    uint32_t background = 0xFF000000u | v->scheme->background;
    /* The row's background in one fill; then only the cells that differ
     * from it (letters, and blanks that are selected, found or the
     * cursor). Most of a terminal is blank. */
    if (!everything)
        gfx_fill_rect(s, gfx_rect_intersect(gfx_rect_make(clip.x, y, clip.w, v->cell_h), clip),
                      background);
    for (int32_t col = 0; col < cols; col++) {
        const struct shown_cell *c = &row[col];
        int32_t x = x0 + col * v->cell_w;
        if (c->ch == ' ') {
            if (c->bg != background)
                gfx_fill_rect(s,
                              gfx_rect_intersect(gfx_rect_make(x, y, v->cell_w, v->cell_h), clip),
                              c->bg);
        } else {
            const uint32_t *px = cache_cell(v->cache, c->ch, c->fg, c->bg);
            put_cell(s, clip, x, y, px, v->cell_w, v->cell_h);
        }
        if (c->decoration == 0)
            continue;
        gfx_set_clip(s, clip);
        if (c->decoration == DECO_BAR)
            gfx_fill_rect(s, gfx_rect_make(x, y, 2, v->cell_h), cursor);
        else if (c->decoration == DECO_UNDERLINE)
            gfx_fill_rect(s, gfx_rect_make(x, y + v->cell_h - 2, v->cell_w, 2), cursor);
        else
            gfx_draw_rect(s, gfx_rect_make(x, y, v->cell_w, v->cell_h), 1, cursor);
        gfx_reset_clip(s);
    }
}

/* (Re)make the record of what is shown when the grid's size changed.
 * False: no memory (nothing is shown until there is). */
static bool shown_fits(struct view *v, int32_t cols, int32_t rows)
{
    if (v->shown != NULL && v->shown_cols == cols && v->shown_rows == rows)
        return true;
    free(v->shown);
    v->shown = malloc((size_t)cols * (size_t)rows * sizeof *v->shown);
    v->shown_cols = cols;
    v->shown_rows = rows;
    v->shown_valid = false;
    if (v->shown == NULL) {
        v->shown_cols = v->shown_rows = 0;
        return false;
    }
    return true;
}

size_t view_update(struct view *v, struct gfx_rect area, const struct tab *t, uint64_t top,
                   struct gfx_rect *bands, size_t max, bool *all)
{
    const struct grid *g = &t->grid;
    int32_t cols = g->cols, rows = g->rows;
    *all = false;
    if (max == 0 || gfx_rect_empty(area) || v->cache == NULL || !shown_fits(v, cols, rows))
        return 0;
    bool everything = !v->shown_valid;
    *all = everything;
    size_t count = 0;
    struct shown_cell row[GRID_MAX_COLS];
    int32_t run_start = -1;             /* first row of a run of changed rows */
    for (int32_t r = 0; r <= rows; r++) {
        bool changed = false;
        if (r < rows) {
            row_look(v, t, top + (uint64_t)r, row);
            struct shown_cell *was = v->shown + (size_t)r * (size_t)cols;
            changed = everything || memcmp(was, row, (size_t)cols * sizeof *row) != 0;
            if (changed)
                memcpy(was, row, (size_t)cols * sizeof *row);
        }
        /* Changed rows next to each other make one band. */
        if (changed && run_start < 0)
            run_start = r;
        if (!changed && run_start >= 0) {
            if (!everything) {
                struct gfx_rect band = gfx_rect_make(0, PAD + run_start * v->cell_h, area.w,
                                                     (r - run_start) * v->cell_h);
                if (count < max)
                    bands[count++] = band;
                else
                    bands[max - 1] = gfx_rect_union(bands[max - 1], band);
            }
            run_start = -1;
        }
    }
    v->shown_valid = true;
    return count;
}

void view_paint(struct view *v, struct gfx_surface *s, struct gfx_rect area)
{
    struct gfx_rect clip = gfx_rect_intersect(gfx_rect_intersect(area, s->clip),
                                              gfx_surface_rect(s));
    if (gfx_rect_empty(clip))
        return;
    gfx_fill_rect(s, clip, 0xFF000000u | v->scheme->background);
    if (v->shown == NULL || !v->shown_valid || v->cache == NULL)
        return;
    int32_t x0 = area.x + PAD, y0 = area.y + PAD;
    /* only the rows the clip reaches */
    int32_t first = (clip.y - y0) / v->cell_h, last = (clip.y + clip.h - 1 - y0) / v->cell_h;
    if (first < 0)
        first = 0;
    if (last >= v->shown_rows)
        last = v->shown_rows - 1;
    for (int32_t r = first; r <= last; r++)
        draw_row(v, s, clip, x0, y0 + r * v->cell_h,
                 v->shown + (size_t)r * (size_t)v->shown_cols, v->shown_cols, true);
}

size_t view_draw_text(struct view *v, struct gfx_surface *s, struct gfx_rect area,
                      const struct tab *t, uint64_t top, struct gfx_rect *rects, size_t max)
{
    bool all;
    size_t n = view_update(v, area, t, top, rects, max, &all);
    struct gfx_rect saved = s->clip;
    if (all) {
        view_paint(v, s, area);
        if (max > 0)
            rects[0] = gfx_rect_intersect(area, gfx_surface_rect(s));
        return max > 0 ? 1 : 0;
    }
    for (size_t i = 0; i < n; i++) {
        rects[i].x += area.x;
        rects[i].y += area.y;
        rects[i] = gfx_rect_intersect(rects[i], area);
        s->clip = gfx_rect_intersect(saved, rects[i]);
        view_paint(v, s, area);
    }
    s->clip = saved;
    return n;
}
