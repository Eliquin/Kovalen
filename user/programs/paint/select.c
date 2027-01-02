/*
 * select.c - the selection: an area of the picture, and the pixels lifted
 * from it while they are being moved.
 *
 * See "the selection" in paint.h. Two things are worth knowing here:
 *
 *   - The MASK (free-form and inverted selections) belongs to the pixels:
 *     it has one byte per pixel of the selection's own size. When a
 *     floating selection is stretched, both the pixels and the mask are
 *     read through the same scaling, so they stay together.
 *
 *   - Drawing a floating selection (selection_draw) first fills the HOLE
 *     it left - the area the pixels came from - and then the pixels at
 *     their new place. The caller does this on every move, after putting
 *     the picture back with history_restore_drawn (a live preview), so
 *     the picture always shows "lifted from there, put here".
 */
#include "paint.h"

void selection_free(struct selection *s)
{
    free(s->mask);
    free(s->hole_mask);
    gfx_surface_free(&s->pixels);
    memset(s, 0, sizeof *s);
}

/* The size the mask has (see above). */
static int32_t mask_w(const struct selection *s)
{
    return s->floating ? s->pixels.width : s->rect.w;
}

static int32_t mask_h(const struct selection *s)
{
    return s->floating ? s->pixels.height : s->rect.h;
}

bool selection_set_rect(struct selection *s, const struct gfx_surface *img, struct gfx_rect r)
{
    selection_free(s);
    r = gfx_rect_intersect(r, gfx_surface_rect(img));
    if (gfx_rect_empty(r))
        return false;
    s->active = true;
    s->rect = r;
    return true;
}

struct mask_fill {
    uint8_t *mask;
    struct gfx_rect r;
    size_t   count;
};

static void mask_span(void *context, int32_t a, int32_t b, int32_t y)
{
    struct mask_fill *m = context;
    if (a < m->r.x)
        a = m->r.x;
    if (b > m->r.x + m->r.w - 1)
        b = m->r.x + m->r.w - 1;
    if (a > b || y < m->r.y || y >= m->r.y + m->r.h)
        return;
    memset(m->mask + (size_t)(y - m->r.y) * m->r.w + (a - m->r.x), 1, (size_t)(b - a + 1));
    m->count += (size_t)(b - a + 1);
}

bool selection_set_lasso(struct selection *s, const struct gfx_surface *img,
                         const struct fpoint *p, int count)
{
    selection_free(s);
    if (count < 3)
        return false;
    float x0 = p[0].x, y0 = p[0].y, x1 = p[0].x, y1 = p[0].y;
    for (int i = 1; i < count; i++) {
        if (p[i].x < x0) x0 = p[i].x;
        if (p[i].x > x1) x1 = p[i].x;
        if (p[i].y < y0) y0 = p[i].y;
        if (p[i].y > y1) y1 = p[i].y;
    }
    struct gfx_rect img_r = gfx_surface_rect(img);
    /* (Clamped in float before converting: points may be far outside.) */
    x0 = x0 < -1.0f ? -1.0f : x0;
    y0 = y0 < -1.0f ? -1.0f : y0;
    x1 = x1 > (float)img->width + 1.0f ? (float)img->width + 1.0f : x1;
    y1 = y1 > (float)img->height + 1.0f ? (float)img->height + 1.0f : y1;
    struct gfx_rect box = gfx_rect_make((int32_t)x0 - 1, (int32_t)y0 - 1,
                                        (int32_t)(x1 - x0) + 3, (int32_t)(y1 - y0) + 3);
    box = gfx_rect_intersect(box, img_r);
    if (gfx_rect_empty(box))
        return false;
    uint8_t *mask = paint_malloc((size_t)box.w * box.h);
    if (mask == NULL)
        return false;
    memset(mask, 0, (size_t)box.w * box.h);
    struct mask_fill m = { mask, box, 0 };
    polygon_spans(p, count, box, mask_span, &m);
    if (m.count == 0) {
        free(mask);
        return false;
    }
    /* Shrink the rectangle to what is really selected. */
    int32_t left = box.w, right = -1, top = box.h, bottom = -1;
    for (int32_t y = 0; y < box.h; y++)
        for (int32_t x = 0; x < box.w; x++)
            if (mask[(size_t)y * box.w + x]) {
                if (x < left) left = x;
                if (x > right) right = x;
                if (y < top) top = y;
                if (y > bottom) bottom = y;
            }
    struct gfx_rect tight = gfx_rect_make(box.x + left, box.y + top, right - left + 1,
                                          bottom - top + 1);
    uint8_t *small = paint_malloc((size_t)tight.w * tight.h);
    if (small == NULL) {
        free(mask);
        return false;
    }
    for (int32_t y = 0; y < tight.h; y++)
        memcpy(small + (size_t)y * tight.w, mask + (size_t)(top + y) * box.w + left,
               (size_t)tight.w);
    free(mask);
    s->active = true;
    s->rect = tight;
    s->mask = small;
    return true;
}

bool selection_contains(const struct selection *s, int32_t x, int32_t y)
{
    if (!s->active || !gfx_rect_contains(s->rect, x, y))
        return false;
    if (s->mask == NULL)
        return true;
    int64_t mx = (int64_t)(x - s->rect.x) * mask_w(s) / s->rect.w;
    int64_t my = (int64_t)(y - s->rect.y) * mask_h(s) / s->rect.h;
    return s->mask[my * mask_w(s) + mx] != 0;
}

int selection_invert(struct selection *s, const struct gfx_surface *img)
{
    struct gfx_rect all = gfx_surface_rect(img);
    size_t n = (size_t)all.w * all.h;
    uint8_t *mask = paint_malloc(n);
    if (mask == NULL)
        return -ENOMEM;
    size_t count = 0;
    for (int32_t y = 0; y < all.h; y++)
        for (int32_t x = 0; x < all.w; x++) {
            bool in = !selection_contains(s, x, y);
            mask[(size_t)y * all.w + x] = in;
            count += in;
        }
    selection_free(s);
    if (count == 0) {
        free(mask);                         /* everything was selected */
        return 0;
    }
    s->active = true;
    s->rect = all;
    if (count == n)
        free(mask);                         /* nothing was: all of it now */
    else
        s->mask = mask;
    return 0;
}

int selection_lift(struct selection *s, const struct gfx_surface *img, bool leave_hole,
                   uint32_t hole_color)
{
    if (!s->active || s->floating)
        return 0;
    struct gfx_surface pixels;
    int err = image_copy_rect(img, s->rect, &pixels);
    if (err < 0)
        return err;
    uint8_t *hole_mask = NULL;
    if (leave_hole && s->mask != NULL) {
        size_t n = (size_t)s->rect.w * s->rect.h;
        hole_mask = paint_malloc(n);
        if (hole_mask == NULL) {
            gfx_surface_free(&pixels);
            return -ENOMEM;
        }
        memcpy(hole_mask, s->mask, n);
    }
    s->pixels = pixels;
    s->floating = true;
    s->hole = leave_hole ? s->rect : gfx_rect_make(0, 0, 0, 0);
    s->hole_mask = hole_mask;
    s->hole_color = hole_color;
    return 0;
}

/* Fill the runs of `mask` (w x h, NULL = all) placed at r. */
static void fill_masked(struct target *t, struct gfx_rect r, const uint8_t *mask)
{
    if (mask == NULL) {
        raster_fill_rect(t, r);
        return;
    }
    for (int32_t y = 0; y < r.h; y++) {
        const uint8_t *row = mask + (size_t)y * r.w;
        for (int32_t x = 0; x < r.w; x++) {
            if (!row[x])
                continue;
            int32_t end = x;
            while (end + 1 < r.w && row[end + 1])
                end++;
            raster_span(t, r.x + x, r.x + end, r.y + y);
            x = end;
        }
    }
}

void selection_fill(const struct selection *s, struct target *t)
{
    if (s->active && !s->floating)
        fill_masked(t, s->rect, s->mask);
}

void selection_draw(const struct selection *s, struct target *t)
{
    if (!s->floating)
        return;
    if (!gfx_rect_empty(s->hole)) {
        uint32_t color = t->color;
        t->color = s->hole_color;
        fill_masked(t, s->hole, s->hole_mask);
        t->color = color;
    }
    /* The pixels, stretched to rect (nearest pixel: crisp), one row at a
     * time: touch the row, then copy what is selected. */
    struct gfx_rect r = gfx_rect_intersect(s->rect, t->clip);
    int32_t pw = s->pixels.width, ph = s->pixels.height;
    uint32_t key = s->key | 0xFF000000u;
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        if (!raster_prepare(t, gfx_rect_make(r.x, y, r.w, 1)))
            continue;
        int64_t sy = (int64_t)(y - s->rect.y) * ph / s->rect.h;
        const uint32_t *src = s->pixels.pixels + sy * s->pixels.stride;
        const uint8_t *mrow = s->mask ? s->mask + sy * pw : NULL;
        uint32_t *dst = t->img->pixels + (size_t)y * t->img->stride;
        for (int32_t x = r.x; x < r.x + r.w; x++) {
            int64_t sx = (int64_t)(x - s->rect.x) * pw / s->rect.w;
            if (mrow != NULL && !mrow[sx])
                continue;
            uint32_t p = src[sx];
            if (s->transparent && p == key)
                continue;
            dst[x] = p;
        }
    }
}

void selection_redraw(const struct selection *s, struct target *t)
{
    history_restore_drawn(t->hist, t->img);
    selection_draw(s, t);
}

int selection_extract(const struct selection *s, const struct gfx_surface *img,
                      uint32_t outside, struct gfx_surface *out)
{
    if (!s->active)
        return -EINVAL;
    int err = image_new(out, s->rect.w, s->rect.h, outside);
    if (err < 0)
        return err;
    int32_t pw = mask_w(s), ph = mask_h(s);
    for (int32_t y = 0; y < s->rect.h; y++) {
        int64_t sy = (int64_t)y * ph / s->rect.h;
        for (int32_t x = 0; x < s->rect.w; x++) {
            int64_t sx = (int64_t)x * pw / s->rect.w;
            if (s->mask != NULL && !s->mask[sy * pw + sx])
                continue;
            uint32_t p = s->floating
                       ? s->pixels.pixels[sy * s->pixels.stride + sx]
                       : gfx_get_pixel(img, s->rect.x + x, s->rect.y + y);
            out->pixels[(size_t)y * out->stride + x] = p | 0xFF000000u;
        }
    }
    return 0;
}

void selection_unlift(struct selection *s)
{
    if (!s->floating)
        return;
    gfx_surface_free(&s->pixels);
    free(s->hole_mask);
    s->hole_mask = NULL;
    s->hole = gfx_rect_make(0, 0, 0, 0);
    s->floating = false;
}

void selection_replace_pixels(struct selection *s, struct gfx_surface *next, uint8_t *mask)
{
    free(s->mask);
    s->mask = mask;
    gfx_surface_free(&s->pixels);
    s->pixels = *next;
    memset(next, 0, sizeof *next);
    s->rect.w = s->pixels.width;
    s->rect.h = s->pixels.height;
}
