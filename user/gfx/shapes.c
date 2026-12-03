/*
 * shapes.c - smooth (anti-aliased) shapes: lines, circles, rounded
 * rectangles, shadows; and gradients and coverage masks. See gfx.h.
 *
 * HOW THE SMOOTHING WORKS
 * A pixel is a little square. A shape's edge usually cuts right through
 * some of them. Drawing those pixels fully (or not at all) gives the
 * familiar "staircase" edge. Instead we estimate how much of each edge
 * pixel the shape COVERS, 0% to 100%, and blend the colour in by that
 * much. A good, cheap estimate: measure the distance d from the pixel's
 * CENTRE to the shape's edge (negative = inside), then
 *
 *     coverage = 0.5 - d     (clamped to 0..1)
 *
 * A pixel whose centre is right on the edge is half covered; one whose
 * centre is half a pixel inside is fully covered. So every shape here is
 * described by a DISTANCE function, evaluated only for pixels near an
 * edge - inside, whole runs are filled at full speed.
 *
 * Positions use the "pixel centre" convention: pixel (10, 10) covers
 * 10.0 <= x < 11.0, so its centre is (10.5, 10.5).
 */
#include "gfx/gfx.h"
#include "gfx/pixel.h"

static inline uint32_t *row_at(const struct gfx_surface *s, int32_t x, int32_t y)
{
    return s->pixels + (size_t)y * (size_t)s->stride + (size_t)x;
}

/* Blend `color` at `coverage` over one pixel (inside the clip!). */
static inline void plot(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color,
                        uint32_t coverage)
{
    uint32_t *p = row_at(s, x, y);
    *p = px_over_coverage(*p, color, coverage);
}

/* Fill pixels [x0, x1) of row y fully (inside the clip!). */
static void full_span(struct gfx_surface *s, int32_t x0, int32_t x1, int32_t y, uint32_t color)
{
    if (x1 <= x0)
        return;
    uint32_t *p = row_at(s, x0, y);
    if ((color >> 24) == 255) {
        for (int32_t x = x0; x < x1; x++)
            *p++ = color;
    } else {
        uint32_t inverse = 255 - (color >> 24);
        for (int32_t x = x0; x < x1; x++, p++)
            *p = color + px_scale(*p, inverse);
    }
}

/*
 * The pixel range [*lo, *hi) of the box from x0 to x1 (floats), cut to
 * the clip range [clip_lo, clip_hi). Done in float first, so huge values
 * never overflow an int. False if empty.
 */
static bool pixel_range(float x0, float x1, int32_t clip_lo, int32_t clip_hi,
                        int32_t *lo, int32_t *hi)
{
    if (!(x0 <= x1))                        /* also catches NaN */
        return false;
    if (x0 < (float)clip_lo)
        x0 = (float)clip_lo;
    if (x1 > (float)clip_hi)
        x1 = (float)clip_hi;
    if (x0 >= x1)
        return false;
    *lo = px_floor(x0);
    *hi = px_ceil(x1);
    if (*lo < clip_lo)
        *lo = clip_lo;
    if (*hi > clip_hi)
        *hi = clip_hi;
    return *lo < *hi;
}

/* ---------------------------------------------------------- lines -- */

/*
 * A line of width w is a "capsule": every point within w/2 of the segment
 * from P0 to P1. For each row we work out which pixels can be near it
 * (the capsule is convex, so that's one run), then measure each one's
 * distance to the segment.
 */
void gfx_draw_line_smooth(struct gfx_surface *s, float x0, float y0, float x1, float y1,
                          float width, uint32_t color)
{
    if (s->pixels == NULL || gfx_rect_empty(s->clip) || !(width > 0.0f) || width > 4096.0f)
        return;
    /* A line thinner than a pixel is drawn one pixel wide, but fainter. */
    float fade = width < 1.0f ? width : 1.0f;
    float half = width < 1.0f ? 0.5f : width * 0.5f;
    float reach = half + 0.5f;                  /* where coverage reaches 0 */
    uint32_t value = px_premultiply(color);
    struct gfx_rect c = s->clip;

    int32_t row_lo, row_hi;
    if (!pixel_range((y0 < y1 ? y0 : y1) - reach, (y0 > y1 ? y0 : y1) + reach,
                     c.y, c.y + c.h, &row_lo, &row_hi))
        return;
    float dx = x1 - x0, dy = y1 - y0;
    float length = px_sqrtf(dx * dx + dy * dy);
    float ux = length > 0.0f ? dx / length : 1.0f;     /* along the line */
    float uy = length > 0.0f ? dy / length : 0.0f;

    for (int32_t y = row_lo; y < row_hi; y++) {
        float yc = (float)y + 0.5f;
        /* The run of x where the capsule meets this row: the union of
         * the two end circles and the band along the segment. */
        float lo = 1e30f, hi = -1e30f;
        for (int end = 0; end < 2; end++) {
            float ex = end ? x1 : x0, ey = end ? y1 : y0;
            float h = reach * reach - (yc - ey) * (yc - ey);
            if (h >= 0.0f) {
                float w = px_sqrtf(h);
                if (ex - w < lo) lo = ex - w;
                if (ex + w > hi) hi = ex + w;
            }
        }
        if (length > 0.0f) {
            /* Along: t(x) = (x - x0)*ux + (yc - y0)*uy must be in [0, length].
             * Across: n(x) = -(x - x0)*uy + (yc - y0)*ux in [-reach, reach]. */
            float a_lo = -1e30f, a_hi = 1e30f;
            float bt = (yc - y0) * uy, bn = (yc - y0) * ux;
            bool ok = true;
            if (ux != 0.0f) {
                float p = x0 - bt / ux, q = x0 + (length - bt) / ux;
                a_lo = p < q ? p : q;
                a_hi = p < q ? q : p;
            } else if (bt < 0.0f || bt > length) {
                ok = false;
            }
            if (ok && uy != 0.0f) {
                float p = x0 + (bn - reach) / uy, q = x0 + (bn + reach) / uy;
                float b_lo = p < q ? p : q, b_hi = p < q ? q : p;
                if (b_lo > a_lo) a_lo = b_lo;
                if (b_hi < a_hi) a_hi = b_hi;
            } else if (ok && (bn < -reach || bn > reach)) {
                ok = false;
            }
            if (ok && a_lo <= a_hi) {
                if (a_lo < lo) lo = a_lo;
                if (a_hi > hi) hi = a_hi;
            }
        }
        int32_t x_lo, x_hi;
        /* Pixel x has its centre at x + 0.5. */
        if (!pixel_range(lo - 0.5f, hi + 0.5f, c.x, c.x + c.w, &x_lo, &x_hi))
            continue;
        float length2 = length * length;
        for (int32_t x = x_lo; x < x_hi; x++) {
            float px = (float)x + 0.5f - x0, py = yc - y0;
            float t = length2 > 0.0f ? (px * dx + py * dy) / length2 : 0.0f;
            t = px_clampf(t, 0.0f, 1.0f);
            float ex = px - t * dx, ey = py - t * dy;
            float d = px_sqrtf(ex * ex + ey * ey);
            uint32_t coverage = px_coverage((half + 0.5f - d) * fade);
            if (coverage > 0)
                plot(s, x, y, value, coverage);
        }
    }
}

/* -------------------------------------------------------- circles -- */

/*
 * A ring between radius `inner` and `outer` (inner < 0: a filled disc).
 * Per row: the run where the outer circle reaches, minus the run deep
 * inside the inner one (the hole); pixels between get a distance check,
 * pixels well inside the ring are filled at full speed.
 */
static void draw_ring(struct gfx_surface *s, float cx, float cy, float inner, float outer,
                      uint32_t color)
{
    if (s->pixels == NULL || gfx_rect_empty(s->clip) || !(outer > 0.0f) || outer > 1e6f)
        return;
    uint32_t value = px_premultiply(color);
    struct gfx_rect c = s->clip;
    float reach = outer + 0.5f;
    int32_t row_lo, row_hi;
    if (!pixel_range(cy - reach, cy + reach, c.y, c.y + c.h, &row_lo, &row_hi))
        return;

    for (int32_t y = row_lo; y < row_hi; y++) {
        float dy = (float)y + 0.5f - cy;
        float h = reach * reach - dy * dy;
        if (h < 0.0f)
            continue;
        float w = px_sqrtf(h);
        int32_t x_lo, x_hi;
        if (!pixel_range(cx - w - 0.5f, cx + w + 0.5f, c.x, c.x + c.w, &x_lo, &x_hi))
            continue;
        /* Pixels whose centre is within (outer - 0.5) and outside
         * (inner + 0.5) are fully covered: find that run on each side. */
        float solid_outer = outer - 0.5f, solid_inner = inner + 0.5f;
        float so = solid_outer > 0.0f && solid_outer * solid_outer > dy * dy
                   ? px_sqrtf(solid_outer * solid_outer - dy * dy) : -1.0f;
        float si = solid_inner > 0.0f && solid_inner * solid_inner > dy * dy
                   ? px_sqrtf(solid_inner * solid_inner - dy * dy) : -1.0f;
        for (int32_t x = x_lo; x < x_hi; x++) {
            float dx = (float)x + 0.5f - cx;
            float adx = dx < 0.0f ? -dx : dx;
            if (so >= 0.0f && adx <= so && (si < 0.0f || adx >= si)) {
                /* Fully inside the ring: fill the whole solid run at once. */
                int32_t run_end = x;
                while (run_end < x_hi) {
                    float ddx = (float)run_end + 0.5f - cx;
                    float a = ddx < 0.0f ? -ddx : ddx;
                    if (!(a <= so && (si < 0.0f || a >= si)))
                        break;
                    run_end++;
                }
                full_span(s, x, run_end, y, value);
                x = run_end - 1;
                continue;
            }
            float d = px_sqrtf(dx * dx + dy * dy);
            float cover = px_clampf(outer + 0.5f - d, 0.0f, 1.0f);
            if (inner > -0.5f)
                cover -= px_clampf(inner + 0.5f - d, 0.0f, 1.0f);
            uint32_t coverage = px_coverage(cover);
            if (coverage > 0)
                plot(s, x, y, value, coverage);
        }
    }
}

void gfx_fill_circle(struct gfx_surface *s, float cx, float cy, float radius, uint32_t color)
{
    draw_ring(s, cx, cy, -1.0f, radius, color);
}

void gfx_draw_circle(struct gfx_surface *s, float cx, float cy, float radius, float width,
                     uint32_t color)
{
    if (!(width > 0.0f))
        return;
    draw_ring(s, cx, cy, radius - width * 0.5f, radius + width * 0.5f, color);
}

/* ------------------------------------------------ rounded rectangles -- */

/*
 * The signed distance from point (px, py) to a rounded rectangle with
 * centre (cx, cy), half-size (hw, hh) and corner radius `radius`:
 * negative inside, positive outside. (The well-known formula: fold the
 * point into one quarter, then it's the distance to a quarter circle or
 * to a straight edge.)
 */
static float round_rect_distance(float px, float py, float cx, float cy, float hw, float hh,
                                 float radius)
{
    float qx = (px < cx ? cx - px : px - cx) - (hw - radius);
    float qy = (py < cy ? cy - py : py - cy) - (hh - radius);
    float ox = qx > 0.0f ? qx : 0.0f, oy = qy > 0.0f ? qy : 0.0f;
    float outside = px_sqrtf(ox * ox + oy * oy);
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f)
        inside = 0.0f;
    return outside + inside - radius;
}

static int32_t clamp_radius(struct gfx_rect r, int32_t radius)
{
    int32_t limit = (r.w < r.h ? r.w : r.h) / 2;
    if (radius > limit)
        radius = limit;
    return radius < 0 ? 0 : radius;
}

/*
 * The shared engine: for each pixel of r, coverage = 0.5 - d(outer)
 * minus (if thickness > 0) the same for the shape shrunk by `thickness`.
 * Only the corner squares (size `corner`) need distances; the rest of
 * each row is either fully covered or, for an outline, the hole.
 */
static void round_rect(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                       int32_t thickness, uint32_t color)
{
    struct gfx_rect area = gfx_rect_intersect(r, s->clip);
    if (s->pixels == NULL || gfx_rect_empty(area))
        return;
    uint32_t value = px_premultiply(color);
    if ((value >> 24) == 0)
        return;
    radius = clamp_radius(r, radius);
    bool outline = thickness > 0;
    if (outline && (thickness * 2 >= r.w || thickness * 2 >= r.h))
        outline = false;                        /* no hole left: fill */
    /* Rows/columns closer than this to an edge may need distances. */
    int32_t corner = radius;
    if (outline && thickness > corner)
        corner = thickness;
    float cx = (float)r.x + (float)r.w * 0.5f, cy = (float)r.y + (float)r.h * 0.5f;
    float hw = (float)r.w * 0.5f, hh = (float)r.h * 0.5f;
    float t = (float)thickness;

    for (int32_t y = area.y; y < area.y + area.h; y++) {
        bool edge_row = y < r.y + corner || y >= r.y + r.h - corner;
        bool border_row = outline && (y < r.y + thickness || y >= r.y + r.h - thickness);
        for (int32_t x = area.x; x < area.x + area.w; x++) {
            bool edge_col = x < r.x + corner || x >= r.x + r.w - corner;
            if (!edge_row && !edge_col) {
                /* The middle: full, or for an outline the hole - except
                 * the straight border strips. */
                if (outline && !border_row) {
                    /* Jump over the hole to the right-hand border. */
                    int32_t next = r.x + r.w - corner;
                    if (next > x)
                        x = next - 1;
                    continue;
                }
                int32_t end = r.x + r.w - corner;
                if (end > area.x + area.w)
                    end = area.x + area.w;
                full_span(s, x, end, y, value);
                x = end - 1;
                continue;
            }
            if (!edge_row || !edge_col) {
                /* Along a straight edge, away from the corners: covered
                 * if within the border (or always, when filling). */
                bool in_border = !outline ||
                    (edge_row ? (y < r.y + thickness || y >= r.y + r.h - thickness)
                              : (x < r.x + thickness || x >= r.x + r.w - thickness));
                if (in_border)
                    plot(s, x, y, value, 255);
                continue;
            }
            /* A corner square: measure. */
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float d = round_rect_distance(px, py, cx, cy, hw, hh, (float)radius);
            float cover = px_clampf(0.5f - d, 0.0f, 1.0f);
            if (outline)
                cover -= px_clampf(0.5f - (d + t), 0.0f, 1.0f);
            uint32_t coverage = px_coverage(cover);
            if (coverage > 0)
                plot(s, x, y, value, coverage);
        }
    }
}

void gfx_fill_round_rect(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t color)
{
    round_rect(s, r, radius, 0, color);
}

void gfx_draw_round_rect(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         int32_t thickness, uint32_t color)
{
    if (thickness <= 0)
        return;
    round_rect(s, r, radius, thickness, color);
}

/* --------------------------------------------------------- shadows -- */

void gfx_draw_shadow(struct gfx_surface *s, struct gfx_rect r, int32_t radius, int32_t blur,
                     uint32_t color)
{
    if (s->pixels == NULL || gfx_rect_empty(r) || blur <= 0)
        return;
    if (blur > 512)
        blur = 512;
    radius = clamp_radius(r, radius);
    struct gfx_rect outer = gfx_rect_intersect(gfx_rect_inset(r, blur), s->clip);
    if (gfx_rect_empty(outer))
        return;
    uint32_t value = px_premultiply(color);
    float cx = (float)r.x + (float)r.w * 0.5f, cy = (float)r.y + (float)r.h * 0.5f;
    float hw = (float)r.w * 0.5f, hh = (float)r.h * 0.5f;
    float inverse_blur = 1.0f / (float)blur;
    /* Inside r, more than `radius` from its edges, the window will cover
     * everything: skip that part. */
    struct gfx_rect hidden = gfx_rect_inset(r, -radius);

    /*
     * round_rect_distance(), unrolled: the vertical part of the distance
     * depends only on the row, so it is computed once per row; and the
     * square root is needed only where the pixel lies diagonally off a
     * rounded corner (both offsets positive). Along the straight edges -
     * nearly all of a window's shadow - the distance is a subtraction.
     * Shadows are drawn under every window on every repaint, so this
     * inner loop is among the hottest in the desktop.
     */
    float fr = (float)radius, fblur = (float)blur;
    for (int32_t y = outer.y; y < outer.y + outer.h; y++) {
        float py = (float)y + 0.5f;
        float qy = (py < cy ? cy - py : py - cy) - (hh - fr);
        float oy = qy > 0.0f ? qy : 0.0f;
        for (int32_t x = outer.x; x < outer.x + outer.w; x++) {
            if (gfx_rect_contains(hidden, x, y)) {
                x = hidden.x + hidden.w - 1;    /* jump over the hidden part */
                continue;
            }
            float px = (float)x + 0.5f;
            float qx = (px < cx ? cx - px : px - cx) - (hw - fr);
            float ox = qx > 0.0f ? qx : 0.0f;
            float outside = ox == 0.0f ? oy : oy == 0.0f ? ox : px_sqrtf(ox * ox + oy * oy);
            float inside = qx > qy ? qx : qy;
            if (inside > 0.0f)
                inside = 0.0f;
            float d = outside + inside - fr;
            if (d >= fblur)
                continue;
            /* Fades from full at the edge to nothing at `blur`, faster at
             * first (squared) - which looks like a real soft shadow. */
            float f = d <= 0.0f ? 1.0f : 1.0f - d * inverse_blur;
            uint32_t coverage = px_coverage(f * f);
            if (coverage > 0)
                plot(s, x, y, value, coverage);
        }
    }
}

/* ------------------------------------------------------- gradients -- */

void gfx_fill_gradient(struct gfx_surface *s, struct gfx_rect r, uint32_t from, uint32_t to,
                       enum gfx_direction direction)
{
    struct gfx_rect area = gfx_rect_intersect(r, s->clip);
    if (s->pixels == NULL || gfx_rect_empty(area))
        return;
    int64_t span = direction == GFX_VERTICAL ? r.h - 1 : r.w - 1;
    for (int32_t y = area.y; y < area.y + area.h; y++) {
        if (direction == GFX_VERTICAL) {
            uint32_t t = span > 0 ? (uint32_t)(((int64_t)(y - r.y) * 255 + span / 2) / span) : 0;
            full_span(s, area.x, area.x + area.w, y, px_premultiply(gfx_mix(from, to, t)));
            continue;
        }
        uint32_t *p = row_at(s, area.x, y);
        for (int32_t x = area.x; x < area.x + area.w; x++, p++) {
            uint32_t t = span > 0 ? (uint32_t)(((int64_t)(x - r.x) * 255 + span / 2) / span) : 0;
            *p = px_over(*p, px_premultiply(gfx_mix(from, to, t)));
        }
    }
}

/* ----------------------------------------------------------- masks -- */

void gfx_fill_mask(struct gfx_surface *s, int32_t x, int32_t y, const uint8_t *mask,
                   int32_t width, int32_t height, int32_t stride, uint32_t color)
{
    if (s->pixels == NULL || mask == NULL || width <= 0 || height <= 0 || stride < width)
        return;
    struct gfx_rect area = gfx_rect_intersect(gfx_rect_make(x, y, width, height), s->clip);
    if (gfx_rect_empty(area))
        return;
    uint32_t value = px_premultiply(color);
    for (int32_t py = area.y; py < area.y + area.h; py++) {
        const uint8_t *m = mask + (size_t)(py - y) * (size_t)stride + (size_t)(area.x - x);
        uint32_t *p = row_at(s, area.x, py);
        for (int32_t px = 0; px < area.w; px++)
            p[px] = px_over_coverage(p[px], value, m[px]);
    }
}
