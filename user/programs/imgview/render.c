/*
 * render.c - drawing a picture through the view.
 *
 * For every screen pixel of the picture's box we ask "which picture
 * pixel is here?" (view_affine: six numbers, so the answer for the next
 * pixel is the last one plus a constant step) and fetch it. That one loop
 * handles any zoom and all 8 turns (rotations and mirrors) without ever
 * making a turned copy of the picture.
 *
 * QUALITY
 *   - Shrinking: a picture shown at 30 % would skip most of its pixels
 *     if we sampled the full size, and sparkle. So the loader keeps a
 *     "mipmap" chain - the picture at 1/2, 1/4, 1/8 ... each pixel the
 *     average of 4 of the size above (a box filter) - and we sample the
 *     level whose scale is between 1/2 and 1: then no pixel is skipped.
 *   - Within a level: bilinear filtering, the mix of the 4 nearest
 *     pixels weighted by distance - smooth edges at any zoom.
 *   - Above 300 % bilinear would make a blur of big pixels; there each
 *     picture pixel becomes a sharp square (nearest pixel), the way photo
 *     editors show it.
 *   - RENDER_FAST is nearest-pixel everywhere, for while the picture is
 *     being dragged or zoomed (redrawn properly once it stops).
 *
 * Pixels are premultiplied ARGB; mixing them is done two channels at a
 * time (red+blue, alpha+green) in one 32-bit multiply. A pixel that is
 * not fully opaque is drawn over a dark checkerboard so you see the
 * transparent parts.
 */
#include "photos.h"

#define CHECKER 8
#define CHECKER_A 0x3C
#define CHECKER_B 0x2C

/* a + (b - a) * t / 256 for both channel pairs at once. */
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t t)
{
    uint32_t u = 256 - t;
    uint32_t rb = (((a & 0x00FF00FFu) * u + (b & 0x00FF00FFu) * t) >> 8) & 0x00FF00FFu;
    uint32_t ag = (((a >> 8) & 0x00FF00FFu) * u + ((b >> 8) & 0x00FF00FFu) * t) & 0xFF00FF00u;
    return rb | ag;
}

/* A see-through pixel over the checkerboard square at (x, y). */
static inline uint32_t over_checker(uint32_t p, int32_t x, int32_t y)
{
    uint32_t a = p >> 24;
    if (a == 255)
        return p;
    uint32_t g = ((x / CHECKER) + (y / CHECKER)) & 1 ? CHECKER_A : CHECKER_B;
    uint32_t k = (g * (255 - a) + 127) / 255;
    uint32_t r = ((p >> 16) & 0xFF) + k, gg = ((p >> 8) & 0xFF) + k, b = (p & 0xFF) + k;
    return 0xFF000000u | (r > 255 ? 255 : r) << 16 | (gg > 255 ? 255 : gg) << 8 |
           (b > 255 ? 255 : b);
}

struct sampler {
    const struct level *l;
    int64_t x0, y0;             /* 16.16 source position of a row's first pixel */
    int64_t dx, dy;             /* per screen pixel along the row              */
    int64_t rdx, rdy;           /* per screen row                              */
    bool    smooth;
    bool    alpha;
};

static inline int32_t clampi(int64_t v, int32_t hi)
{
    return v < 0 ? 0 : v > hi ? hi : (int32_t)v;
}

static void row_nearest(const struct sampler *sm, int64_t fx, int64_t fy, uint32_t *out,
                        int32_t n, int32_t x, int32_t y)
{
    const struct level *l = sm->l;
    int32_t wmax = l->width - 1, hmax = l->height - 1;
    if (sm->dy == 0) {
        /* One source row for the whole screen row (no quarter turn). */
        const uint32_t *row = l->rows[clampi(fy >> 16, hmax)];
        for (int32_t i = 0; i < n; i++, fx += sm->dx)
            out[i] = row[clampi(fx >> 16, wmax)];
    } else {
        for (int32_t i = 0; i < n; i++, fx += sm->dx, fy += sm->dy)
            out[i] = l->rows[clampi(fy >> 16, hmax)][clampi(fx >> 16, wmax)];
    }
    if (sm->alpha)
        for (int32_t i = 0; i < n; i++)
            out[i] = over_checker(out[i], x + i, y);
}

static void row_smooth(const struct sampler *sm, int64_t fx, int64_t fy, uint32_t *out,
                       int32_t n, int32_t x, int32_t y)
{
    const struct level *l = sm->l;
    int32_t wmax = l->width - 1, hmax = l->height - 1;
    /* Sample positions are relative to pixel centres. */
    fx -= 1 << 15;
    fy -= 1 << 15;
    if (sm->dy == 0) {
        int64_t yi = fy >> 16;
        uint32_t ty = (uint32_t)((fy >> 8) & 0xFF);
        const uint32_t *r0 = l->rows[clampi(yi, hmax)], *r1 = l->rows[clampi(yi + 1, hmax)];
        for (int32_t i = 0; i < n; i++, fx += sm->dx) {
            int64_t xi = fx >> 16;
            uint32_t tx = (uint32_t)((fx >> 8) & 0xFF);
            int32_t x0 = clampi(xi, wmax), x1 = clampi(xi + 1, wmax);
            out[i] = mix(mix(r0[x0], r0[x1], tx), mix(r1[x0], r1[x1], tx), ty);
        }
    } else {
        for (int32_t i = 0; i < n; i++, fx += sm->dx, fy += sm->dy) {
            int64_t xi = fx >> 16, yi = fy >> 16;
            uint32_t tx = (uint32_t)((fx >> 8) & 0xFF), ty = (uint32_t)((fy >> 8) & 0xFF);
            int32_t x0 = clampi(xi, wmax), x1 = clampi(xi + 1, wmax);
            const uint32_t *r0 = l->rows[clampi(yi, hmax)], *r1 = l->rows[clampi(yi + 1, hmax)];
            out[i] = mix(mix(r0[x0], r0[x1], tx), mix(r1[x0], r1[x1], tx), ty);
        }
    }
    if (sm->alpha)
        for (int32_t i = 0; i < n; i++)
            out[i] = over_checker(out[i], x + i, y);
}

static int64_t fixed(double v)
{
    double f = v * 65536.0;
    if (f > 4e18) f = 4e18;
    if (f < -4e18) f = -4e18;
    return (int64_t)(f < 0 ? f - 0.5 : f + 0.5);
}

/*
 * Draw level `l` into area of s, where the level's pixel = (rx, ry) times
 * the picture pixel the affine map m gives.
 */
static void render_level(struct gfx_surface *s, struct gfx_rect area, const struct level *l,
                         double rx, double ry, const struct affine *m, double box_x,
                         double box_y, double box_w, double box_h, bool smooth, bool alpha)
{
    /* The screen pixels the picture covers, within the area and clip. */
    int32_t x0 = (int32_t)(box_x + 0.5), y0 = (int32_t)(box_y + 0.5);
    int32_t x1 = (int32_t)(box_x + box_w + 0.5), y1 = (int32_t)(box_y + box_h + 0.5);
    struct gfx_rect r = gfx_rect_make(area.x + x0, area.y + y0, x1 - x0, y1 - y0);
    r = gfx_rect_intersect(r, area);
    r = gfx_rect_intersect(r, s->clip);
    if (gfx_rect_empty(r) || l->width < 1 || l->height < 1)
        return;
    struct sampler sm = {
        .l = l, .smooth = smooth, .alpha = alpha,
        .dx = fixed(m->a * rx), .dy = fixed(m->d * ry),
        .rdx = fixed(m->b * rx), .rdy = fixed(m->e * ry),
    };
    /* Area coordinates of the first pixel's centre. */
    double ax = r.x - area.x + 0.5, ay = r.y - area.y + 0.5;
    int64_t fx = fixed((m->a * ax + m->b * ay + m->c) * rx);
    int64_t fy = fixed((m->d * ax + m->e * ay + m->f) * ry);
    for (int32_t y = r.y; y < r.y + r.h; y++, fx += sm.rdx, fy += sm.rdy) {
        uint32_t *out = s->pixels + (size_t)y * s->stride + r.x;
        if (smooth)
            row_smooth(&sm, fx, fy, out, r.w, r.x, y);
        else
            row_nearest(&sm, fx, fy, out, r.w, r.x, y);
    }
}

int render_level_for(const struct picture *p, double scale)
{
    int l = 0;
    while (l + 1 < p->level_count && scale * (double)(2 << l) <= 1.0 + 1e-9)
        l++;
    return l;
}

void render_picture(struct gfx_surface *s, struct gfx_rect area, const struct picture *p,
                    const struct view *v, enum render_quality quality)
{
    if (p == NULL || p->level_count < 1)
        return;
    struct affine m;
    view_affine(v, &m);
    double bx, by, bw, bh;
    view_picture_box(v, &bx, &by, &bw, &bh);
    int li = render_level_for(p, v->scale);
    const struct level *l = &p->level[li];
    double rx = (double)l->width / p->level[0].width, ry = (double)l->height / p->level[0].height;
    double level_scale = v->scale / (rx < ry ? rx : ry);
    /* At exactly 100 % with the picture on whole pixels, every screen
     * pixel is one picture pixel: nothing to filter (and faster). */
    bool exact = level_scale > 0.9999 && level_scale < 1.0001 &&
                 bx - (double)(int64_t)bx == 0 && by - (double)(int64_t)by == 0;
    bool smooth = quality == RENDER_SMOOTH && level_scale < 3.0 && !exact;
    render_level(s, area, l, rx, ry, &m, bx, by, bw, bh, smooth, p->has_alpha);
}

void picture_from_surface(struct picture *p, const struct gfx_surface *src,
                          const uint32_t **rows)
{
    memset(p, 0, sizeof *p);
    for (int32_t y = 0; y < src->height; y++)
        rows[y] = src->pixels + (size_t)y * src->stride;
    p->level_count = 1;
    p->level[0].width = src->width;
    p->level[0].height = src->height;
    p->level[0].rows = rows;
    p->row_table = rows;
}

void render_surface(struct gfx_surface *s, struct gfx_rect area, const struct gfx_surface *src,
                    const struct view *v, enum render_quality quality)
{
    if (src == NULL || src->pixels == NULL || src->width < 1 || src->height < 1)
        return;
    const uint32_t **rows = malloc((size_t)src->height * sizeof *rows);
    if (rows == NULL)
        return;
    struct picture p;
    picture_from_surface(&p, src, rows);
    struct affine m;
    view_affine(v, &m);
    double bx, by, bw, bh;
    view_picture_box(v, &bx, &by, &bw, &bh);
    /* The view is in the full picture's pixels; this surface is smaller. */
    double rx = (double)src->width / v->image_w, ry = (double)src->height / v->image_h;
    bool alpha = false;
    for (int32_t y = 0; y < src->height && !alpha; y += 7)
        for (int32_t x = 0; x < src->width; x += 7)
            if (rows[y][x] >> 24 != 255) {
                alpha = true;
                break;
            }
    render_level(s, area, &p.level[0], rx, ry, &m, bx, by, bw, bh, quality == RENDER_SMOOTH,
                 alpha);
    free(rows);
}
