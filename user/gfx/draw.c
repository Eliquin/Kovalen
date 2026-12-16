/*
 * draw.c - the simple shapes: pixels, filled rectangles, outlines and
 * crisp (not smoothed) lines. See gfx.h.
 *
 * Everything starts the same way: cut the shape down to the clip
 * rectangle FIRST, then touch only pixels that are inside it. After that,
 * the inner loops need no checks at all - which is what makes them fast.
 */
#include "gfx/gfx.h"
#include "gfx/pixel.h"

static inline uint32_t *row_at(const struct gfx_surface *s, int32_t x, int32_t y)
{
    return s->pixels + (size_t)y * (size_t)s->stride + (size_t)x;
}

/* Fill `count` pixels with one value. */
static void fill_span(uint32_t *p, int32_t count, uint32_t value)
{
    for (int32_t i = 0; i < count; i++)
        p[i] = value;
}

/* Blend one premultiplied colour over `count` pixels. */
static void blend_span(uint32_t *p, int32_t count, uint32_t premultiplied)
{
    uint32_t inverse = 255 - (premultiplied >> 24);
    for (int32_t i = 0; i < count; i++)
        p[i] = premultiplied + px_scale(p[i], inverse);
}

void gfx_clear(struct gfx_surface *s, uint32_t color)
{
    struct gfx_rect r = s->clip;
    if (s->pixels == NULL || gfx_rect_empty(r))
        return;
    uint32_t value = px_premultiply(color);
    for (int32_t y = r.y; y < r.y + r.h; y++)
        fill_span(row_at(s, r.x, y), r.w, value);
}

void gfx_put_pixel(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color)
{
    if (s->pixels == NULL || !gfx_rect_contains(s->clip, x, y))
        return;
    uint32_t *p = row_at(s, x, y);
    *p = px_over(*p, px_premultiply(color));
}

void gfx_fill_rect(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    r = gfx_rect_intersect(r, s->clip);
    uint32_t value = px_premultiply(color);
    if (s->pixels == NULL || gfx_rect_empty(r) || (value >> 24) == 0)
        return;
    bool opaque = (value >> 24) == 255;
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        if (opaque)
            fill_span(row_at(s, r.x, y), r.w, value);
        else
            blend_span(row_at(s, r.x, y), r.w, value);
    }
}

void gfx_draw_rect(struct gfx_surface *s, struct gfx_rect r, int32_t thickness,
                   uint32_t color)
{
    if (gfx_rect_empty(r) || thickness <= 0)
        return;
    /* Thicker than half the rectangle: it's all border. */
    if (thickness * 2 >= r.w || thickness * 2 >= r.h) {
        gfx_fill_rect(s, r, color);
        return;
    }
    /* Four strips that don't overlap (overlapping corners would be drawn
     * twice - visible with a transparent colour). */
    gfx_fill_rect(s, gfx_rect_make(r.x, r.y, r.w, thickness), color);
    gfx_fill_rect(s, gfx_rect_make(r.x, r.y + r.h - thickness, r.w, thickness), color);
    gfx_fill_rect(s, gfx_rect_make(r.x, r.y + thickness, thickness, r.h - 2 * thickness),
                  color);
    gfx_fill_rect(s, gfx_rect_make(r.x + r.w - thickness, r.y + thickness, thickness,
                                   r.h - 2 * thickness), color);
}

void gfx_draw_hline(struct gfx_surface *s, int32_t x, int32_t y, int32_t length,
                    uint32_t color)
{
    gfx_fill_rect(s, gfx_rect_make(x, y, length, 1), color);
}

void gfx_draw_vline(struct gfx_surface *s, int32_t x, int32_t y, int32_t length,
                    uint32_t color)
{
    gfx_fill_rect(s, gfx_rect_make(x, y, 1, length), color);
}

/*
 * Cut the line (x0,y0)-(x1,y1) to the rectangle [xmin, xmax] x [ymin, ymax]
 * (Liang-Barsky): the line is x = x0 + t*dx, y = y0 + t*dy for t in [0, 1];
 * each edge of the rectangle limits t from one side. False if nothing of
 * the line is inside.
 */
static bool clip_line(double *x0, double *y0, double *x1, double *y1,
                      double xmin, double ymin, double xmax, double ymax)
{
    double dx = *x1 - *x0, dy = *y1 - *y0;
    double p[4] = { -dx, dx, -dy, dy };
    double q[4] = { *x0 - xmin, xmax - *x0, *y0 - ymin, ymax - *y0 };
    double t0 = 0.0, t1 = 1.0;
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0) {
            if (q[i] < 0.0)
                return false;           /* parallel to this edge, outside */
            continue;
        }
        double t = q[i] / p[i];
        if (p[i] < 0.0) {
            if (t > t1)
                return false;
            if (t > t0)
                t0 = t;
        } else {
            if (t < t0)
                return false;
            if (t < t1)
                t1 = t;
        }
    }
    double ox = *x0, oy = *y0;
    *x0 = ox + t0 * dx;
    *y0 = oy + t0 * dy;
    *x1 = ox + t1 * dx;
    *y1 = oy + t1 * dy;
    return true;
}

/*
 * Bresenham's line algorithm: step one pixel at a time along the longer
 * axis, and keep an "error" that says when to also step along the shorter
 * one. Only additions - no division, no fractions.
 * The line is first cut to the clip rectangle, so a line from (-1000000,
 * 0) to (1000000, 5) takes as many steps as it has visible pixels.
 */
void gfx_draw_line(struct gfx_surface *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                   uint32_t color)
{
    struct gfx_rect c = s->clip;
    if (s->pixels == NULL || gfx_rect_empty(c))
        return;
    /* The line is cut at the SURFACE's edge, not the clip's, and the clip
     * is applied pixel by pixel below. Cutting at the clip would start the
     * stepping at a different point for each clip, so a line redrawn in
     * part (a damaged area) would not land on the pixels it had when drawn
     * whole, leaving seams (found by the kui fuzzer, December 2026). The
     * surface's edge is the same for every redraw, and a line inside the
     * surface is not cut at all: its pixels are what they always were. */
    double fx0 = x0, fy0 = y0, fx1 = x1, fy1 = y1;
    if (!clip_line(&fx0, &fy0, &fx1, &fy1, 0, 0, s->width - 1, s->height - 1))
        return;
    int32_t ax = (int32_t)(fx0 + (fx0 < 0 ? -0.5 : 0.5));
    int32_t ay = (int32_t)(fy0 + (fy0 < 0 ? -0.5 : 0.5));
    int32_t bx = (int32_t)(fx1 + (fx1 < 0 ? -0.5 : 0.5));
    int32_t by = (int32_t)(fy1 + (fy1 < 0 ? -0.5 : 0.5));

    uint32_t value = px_premultiply(color);
    int32_t dx = bx > ax ? bx - ax : ax - bx;
    int32_t dy = by > ay ? by - ay : ay - by;
    int32_t sx = ax < bx ? 1 : -1, sy = ay < by ? 1 : -1;
    int32_t error = dx - dy;
    for (;;) {
        /* Rounding can put an end pixel just outside: check each one. */
        if (gfx_rect_contains(c, ax, ay)) {
            uint32_t *p = row_at(s, ax, ay);
            *p = px_over(*p, value);
        }
        if (ax == bx && ay == by)
            break;
        int32_t e2 = 2 * error;
        if (e2 > -dy) {
            error -= dy;
            ax += sx;
        }
        if (e2 < dx) {
            error += dx;
            ay += sy;
        }
    }
}
