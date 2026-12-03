/*
 * blit.c - copying one surface onto another: straight copies, blending
 * with transparency, and scaling. See gfx.h.
 *
 * ("Blit" is old graphics slang - "block image transfer" - for copying a
 * rectangle of pixels from one place to another.)
 *
 * Every function first works out exactly which destination pixels are
 * touched: the destination rectangle cut to dst's clip, with the source
 * rectangle cut to src's size and moved along. After that the loops run
 * without any checks.
 */
#include "gfx/gfx.h"
#include "lib/string.h"
#include "gfx/pixel.h"

static inline uint32_t *row_at(const struct gfx_surface *s, int32_t x, int32_t y)
{
    return s->pixels + (size_t)y * (size_t)s->stride + (size_t)x;
}

/*
 * For an unscaled copy of src_rect to (x, y): the destination rectangle
 * actually drawn, and in *sx, *sy where its top-left comes from in src.
 * False if nothing is drawn.
 */
static bool plan_copy(const struct gfx_surface *dst, int32_t x, int32_t y,
                      const struct gfx_surface *src, struct gfx_rect src_rect,
                      struct gfx_rect *out, int32_t *sx, int32_t *sy)
{
    if (dst->pixels == NULL || src->pixels == NULL)
        return false;
    /* The part of src_rect that exists in src... */
    struct gfx_rect from = gfx_rect_intersect(src_rect, gfx_surface_rect(src));
    if (gfx_rect_empty(from))
        return false;
    /* ...lands here in dst (64-bit: x + offset might overflow)... */
    int64_t tx = (int64_t)x + (from.x - src_rect.x);
    int64_t ty = (int64_t)y + (from.y - src_rect.y);
    if (tx > INT32_MAX || ty > INT32_MAX || tx < INT32_MIN || ty < INT32_MIN)
        return false;
    struct gfx_rect to = gfx_rect_make((int32_t)tx, (int32_t)ty, from.w, from.h);
    /* ...and only the part inside dst's clip is drawn. */
    *out = gfx_rect_intersect(to, dst->clip);
    if (gfx_rect_empty(*out))
        return false;
    *sx = from.x + (out->x - to.x);
    *sy = from.y + (out->y - to.y);
    return true;
}

/* Copy `count` pixels; the two ranges may overlap (same surface). */
static void move_pixels(uint32_t *to, const uint32_t *from, int32_t count)
{
    if (to == from || count <= 0)
        return;
    /* memmove: "rep movsb" streams whole cache lines (ERMS), several times
     * faster than a pixel loop for the long rows blits copy; it also
     * handles an overlapping (scrolling) copy in the right direction. */
    memmove(to, from, (size_t)count * sizeof *to);
}

void gfx_blit(struct gfx_surface *dst, int32_t x, int32_t y,
              const struct gfx_surface *src, struct gfx_rect src_rect)
{
    struct gfx_rect r;
    int32_t sx, sy;
    if (!plan_copy(dst, x, y, src, src_rect, &r, &sx, &sy))
        return;
    /* Copying within one buffer downwards (scrolling) must go bottom-up,
     * or rows would be overwritten before they are read. */
    bool bottom_up = dst->pixels == src->pixels && r.y > sy;
    for (int32_t i = 0; i < r.h; i++) {
        int32_t row = bottom_up ? r.h - 1 - i : i;
        move_pixels(row_at(dst, r.x, r.y + row), row_at(src, sx, sy + row), r.w);
    }
}

void gfx_blend(struct gfx_surface *dst, int32_t x, int32_t y,
               const struct gfx_surface *src, struct gfx_rect src_rect, uint32_t opacity)
{
    if (opacity == 0)
        return;
    if (opacity > 255)
        opacity = 255;
    struct gfx_rect r;
    int32_t sx, sy;
    if (!plan_copy(dst, x, y, src, src_rect, &r, &sx, &sy))
        return;
    for (int32_t i = 0; i < r.h; i++) {
        uint32_t *d = row_at(dst, r.x, r.y + i);
        const uint32_t *s = row_at(src, sx, sy + i);
        if (opacity == 255) {
            for (int32_t j = 0; j < r.w; j++)
                d[j] = px_over(d[j], s[j]);
        } else {
            for (int32_t j = 0; j < r.w; j++)
                d[j] = px_over_coverage(d[j], s[j], opacity);
        }
    }
}

/*
 * SCALING
 * For destination pixel column dx (0-based within dst_rect), the matching
 * source position is src_rect.x + (dx + 0.5) * src_w / dst_w - 0.5, kept as
 * a 16.16 fixed-point number (16 bits of fraction): integers only, and one
 * addition per pixel. "Nearest" takes the pixel that position falls in;
 * "smooth" (bilinear) mixes the 2x2 pixels around it by how close it is.
 */
#define FIX_ONE 65536

/* Mix two premultiplied pixels: t (0-256) of the way from a to b. */
static inline uint32_t lerp_pixel(uint32_t a, uint32_t b, uint32_t t)
{
    uint32_t rb_a = a & 0x00FF00FFu, rb_b = b & 0x00FF00FFu;
    uint32_t ag_a = (a >> 8) & 0x00FF00FFu, ag_b = (b >> 8) & 0x00FF00FFu;
    uint32_t rb = ((rb_a * (256 - t) + rb_b * t) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((ag_a * (256 - t) + ag_b * t)) & 0xFF00FF00u;
    return rb | ag;
}

void gfx_blit_scaled(struct gfx_surface *dst, struct gfx_rect dst_rect,
                     const struct gfx_surface *src, struct gfx_rect src_rect,
                     unsigned flags)
{
    if (dst->pixels == NULL || src->pixels == NULL || gfx_rect_empty(dst_rect))
        return;
    /* The source rectangle must lie inside src: scaling a part that
     * doesn't exist has no sensible meaning, so cut it. */
    src_rect = gfx_rect_intersect(src_rect, gfx_surface_rect(src));
    if (gfx_rect_empty(src_rect))
        return;
    /* Same size: an ordinary copy is faster and exact. */
    if (dst_rect.w == src_rect.w && dst_rect.h == src_rect.h) {
        if (flags & GFX_SCALE_BLEND)
            gfx_blend(dst, dst_rect.x, dst_rect.y, src, src_rect, 255);
        else
            gfx_blit(dst, dst_rect.x, dst_rect.y, src, src_rect);
        return;
    }
    struct gfx_rect area = gfx_rect_intersect(dst_rect, dst->clip);
    if (gfx_rect_empty(area))
        return;
    bool smooth = (flags & GFX_SCALE_SMOOTH) != 0;
    bool blend = (flags & GFX_SCALE_BLEND) != 0;

    /* Step per destination pixel, and the source position of the centre
     * of the first one, in 16.16 (64-bit: no overflow even for huge sizes). */
    int64_t step_x = ((int64_t)src_rect.w << 16) / dst_rect.w;
    int64_t step_y = ((int64_t)src_rect.h << 16) / dst_rect.h;
    int64_t start_x = ((int64_t)src_rect.x << 16) + step_x / 2 - (smooth ? FIX_ONE / 2 : 0)
                      + step_x * (area.x - dst_rect.x);
    int64_t start_y = ((int64_t)src_rect.y << 16) + step_y / 2 - (smooth ? FIX_ONE / 2 : 0)
                      + step_y * (area.y - dst_rect.y);
    int32_t last_x = src_rect.x + src_rect.w - 1, last_y = src_rect.y + src_rect.h - 1;

    int64_t fy = start_y;
    for (int32_t y = area.y; y < area.y + area.h; y++, fy += step_y) {
        uint32_t *d = row_at(dst, area.x, y);
        int64_t fx = start_x;
        if (!smooth) {
            int32_t row = (int32_t)(fy >> 16);
            if (row > last_y)
                row = last_y;
            const uint32_t *s = row_at(src, 0, row);
            for (int32_t i = 0; i < area.w; i++, fx += step_x) {
                int32_t col = (int32_t)(fx >> 16);
                if (col > last_x)
                    col = last_x;
                d[i] = blend ? px_over(d[i], s[col]) : s[col];
            }
            continue;
        }
        /* Bilinear: two rows, two columns, edges repeated at the border. */
        int32_t row0 = fy < ((int64_t)src_rect.y << 16) ? src_rect.y : (int32_t)(fy >> 16);
        uint32_t ty = fy < ((int64_t)src_rect.y << 16) ? 0 : (uint32_t)((fy >> 8) & 0xFF);
        if (row0 >= last_y) {
            row0 = last_y;
            ty = 0;
        }
        int32_t row1 = row0 < last_y ? row0 + 1 : row0;
        const uint32_t *s0 = row_at(src, 0, row0), *s1 = row_at(src, 0, row1);
        for (int32_t i = 0; i < area.w; i++, fx += step_x) {
            int32_t col0;
            uint32_t tx;
            if (fx < ((int64_t)src_rect.x << 16)) {
                col0 = src_rect.x;
                tx = 0;
            } else {
                col0 = (int32_t)(fx >> 16);
                tx = (uint32_t)((fx >> 8) & 0xFF);
            }
            if (col0 >= last_x) {
                col0 = last_x;
                tx = 0;
            }
            int32_t col1 = col0 < last_x ? col0 + 1 : col0;
            uint32_t top = lerp_pixel(s0[col0], s0[col1], tx);
            uint32_t bottom = lerp_pixel(s1[col0], s1[col1], tx);
            uint32_t value = lerp_pixel(top, bottom, ty);
            d[i] = blend ? px_over(d[i], value) : value;
        }
    }
}
