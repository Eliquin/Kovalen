/*
 * lens.c - the Magnifier's lens, the pure part (lens.h has the contract).
 *
 * The lens magnifies by repeating pixels (nearest neighbour): a person
 * who magnifies text wants to see the pixels that are there, and the cost
 * stays one read per screen pixel at any zoom. Each row of the view is
 * built once from a column map and copied whole to the next rows that
 * show the same source row (at 8x, 7 of 8 rows are one memcpy), so a
 * 400 x 250 lens costs well under a millisecond.
 */
#include <string.h>

#include "lens.h"

#define ZOOM_MIN 100u
#define ZOOM_MAX 3200u

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* The source's side for a view side at zoom: ceil(side * 100 / zoom), at
 * least 1. */
static int32_t source_side(int32_t side, uint32_t zoom_pct)
{
    int64_t s = ((int64_t)side * 100 + zoom_pct - 1) / zoom_pct;
    return s < 1 ? 1 : (int32_t)s;
}

bool lens_place(int32_t screen_w, int32_t screen_h, int32_t px, int32_t py,
                int32_t w, int32_t h, uint32_t zoom_pct, struct lens_place *out)
{
    if (out == NULL || zoom_pct < ZOOM_MIN || zoom_pct > ZOOM_MAX ||
        screen_w < 2 * LENS_LINE + 1 || screen_h < 2 * LENS_LINE + 1)
        return false;
    /* The view, held so the lens with its outline fits on the screen. */
    w = clamp32(w, 1, screen_w - 2 * LENS_LINE);
    h = clamp32(h, 1, screen_h - 2 * LENS_LINE);
    int32_t fw = w + 2 * LENS_LINE, fh = h + 2 * LENS_LINE;
    /* A pointer reported off the screen is taken at its edge. */
    px = clamp32(px, 0, screen_w - 1);
    py = clamp32(py, 0, screen_h - 1);
    struct gfx_rect frame = gfx_rect_make(clamp32(px - fw / 2, 0, screen_w - fw),
                                          clamp32(py - fh / 2, 0, screen_h - fh), fw, fh);
    int32_t sw = source_side(w, zoom_pct), sh = source_side(h, zoom_pct);
    sw = sw > screen_w ? screen_w : sw;
    sh = sh > screen_h ? screen_h : sh;
    out->frame = frame;
    out->view = gfx_rect_make(frame.x + LENS_LINE, frame.y + LENS_LINE, w, h);
    out->source = gfx_rect_make(clamp32(px - sw / 2, 0, screen_w - sw),
                                clamp32(py - sh / 2, 0, screen_h - sh), sw, sh);
    return true;
}

uint64_t lens_source_pixels(int32_t w, int32_t h, uint32_t zoom_pct)
{
    if (w < 1 || h < 1 || zoom_pct < ZOOM_MIN || zoom_pct > ZOOM_MAX)
        return 0;
    return (uint64_t)source_side(w, zoom_pct) * (uint64_t)source_side(h, zoom_pct);
}

void lens_zoom_text(uint32_t zoom_pct, char *out, uint32_t size)
{
    if (out == NULL || size < 8)
        return;
    uint32_t whole = zoom_pct / 100, part = zoom_pct % 100;
    char digits[8];
    uint32_t n = 0;
    /* whole is at most 32 (the protocol's limit) and at least 0 */
    if (whole >= 10)
        digits[n++] = (char)('0' + (whole / 10) % 10);
    digits[n++] = (char)('0' + whole % 10);
    if (part != 0) {
        digits[n++] = '.';
        digits[n++] = (char)('0' + part / 10);
        if (part % 10 != 0)
            digits[n++] = (char)('0' + part % 10);
    }
    digits[n++] = 'x';
    if (n >= size)
        n = size - 1;
    memcpy(out, digits, n);
    out[n] = '\0';
}

/* The magnified picture: view pixel (x, y) shows source pixel
 * (x * 100 / zoom, y * 100 / zoom), which is always inside the source
 * (its sides are rounded up). Only the clipped part is written. */
static void magnify(struct gfx_surface *s, const struct lens_place *p, uint32_t zoom_pct,
                    const uint32_t *src)
{
    struct gfx_rect r = gfx_rect_intersect(p->view, s->clip);
    if (gfx_rect_empty(r))
        return;
    int32_t sw = p->source.w, sh = p->source.h;
    int32_t prev_sy = -1;
    uint32_t *prev_row = NULL;
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        int32_t sy = (int32_t)((int64_t)(y - p->view.y) * 100 / zoom_pct);
        if (sy >= sh)
            sy = sh - 1;
        uint32_t *row = s->pixels + (int64_t)y * s->stride + r.x;
        if (sy == prev_sy && prev_row != NULL) {
            memcpy(row, prev_row, (size_t)r.w * sizeof *row);
            continue;
        }
        const uint32_t *in = src + (int64_t)sy * sw;
        for (int32_t x = 0; x < r.w; x++) {
            int32_t sx = (int32_t)((int64_t)(r.x + x - p->view.x) * 100 / zoom_pct);
            row[x] = in[sx < sw ? sx : sw - 1];
        }
        prev_sy = sy;
        prev_row = row;
    }
}

void lens_draw(struct gfx_surface *s, const struct lens_place *p, uint32_t zoom_pct,
               const uint32_t *src, uint32_t accent, uint32_t on_accent,
               const struct gfx_font *font)
{
    if (s == NULL || p == NULL || src == NULL || zoom_pct < ZOOM_MIN || zoom_pct > ZOOM_MAX ||
        p->source.w < 1 || p->source.h < 1)
        return;
    magnify(s, p, zoom_pct, src);
    gfx_draw_rect(s, p->frame, LENS_LINE, accent);
    if (font == NULL)
        return;
    char text[8];
    lens_zoom_text(zoom_pct, text, sizeof text);
    int32_t tw = gfx_text_width(font, text);
    int32_t lw = tw + 12, lh = font->line_height + 4;
    if (p->view.w < lw + 12 || p->view.h < lh + 12)
        return;                         /* a lens too small for its label */
    struct gfx_rect pill = gfx_rect_make(p->view.x + p->view.w - lw - 6,
                                         p->view.y + p->view.h - lh - 6, lw, lh);
    gfx_fill_round_rect(s, pill, 4, accent);
    gfx_draw_text_in(s, font, pill, text, GFX_ALIGN_CENTER, on_accent);
}
