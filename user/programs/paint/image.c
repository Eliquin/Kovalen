/*
 * image.c - the picture's memory, its size limits, and the operations
 * that make a whole new picture: crop, canvas size, resize, skew, rotate
 * and flip.
 *
 * Every operation here builds the result in a NEW surface and leaves the
 * source alone. The caller then hands the new picture to the history
 * (history_replace_picture), which keeps the old one for undo. So a
 * failure (out of memory, too big) can happen only before anything was
 * changed, and the user's picture is never left half-transformed.
 *
 * Pictures are opaque (alpha 255 everywhere: see paint.h), which lets
 * these loops copy pixels as plain 32-bit numbers.
 */
#include "paint.h"

/* ------------------------------------------------------------ memory -- */

int paint_fail_after = -1;

/* Does the next allocation fail on purpose (self-test)? */
static bool fail_now(void)
{
    if (paint_fail_after < 0)
        return false;
    if (paint_fail_after == 0)
        return true;
    paint_fail_after--;
    return false;
}

void *paint_malloc(size_t size)
{
    return fail_now() ? NULL : malloc(size);
}

int paint_surface_alloc(struct gfx_surface *s, int32_t width, int32_t height)
{
    if (fail_now()) {
        memset(s, 0, sizeof *s);
        return -ENOMEM;
    }
    return gfx_surface_alloc(s, width, height);
}

/* ------------------------------------------------------------ limits -- */

int image_size_ok(int64_t width, int64_t height)
{
    if (width < 1 || height < 1)
        return -EINVAL;
    if (width > PAINT_MAX_SIDE || height > PAINT_MAX_SIDE ||
        (uint64_t)width * (uint64_t)height > PAINT_MAX_PIXELS)
        return -EFBIG;
    return 0;
}

static int alloc_checked(struct gfx_surface *out, int64_t width, int64_t height)
{
    int err = image_size_ok(width, height);
    if (err < 0)
        return err;
    return paint_surface_alloc(out, (int32_t)width, (int32_t)height);
}

int image_new(struct gfx_surface *out, int32_t width, int32_t height, uint32_t color)
{
    int err = alloc_checked(out, width, height);
    if (err < 0)
        return err;
    gfx_clear(out, color | 0xFF000000u);
    return 0;
}

/* ----------------------------------------------------- copy and size -- */

int image_copy_rect(const struct gfx_surface *src, struct gfx_rect r, struct gfx_surface *out)
{
    r = gfx_rect_intersect(r, gfx_surface_rect(src));
    if (gfx_rect_empty(r))
        return -EINVAL;
    int err = alloc_checked(out, r.w, r.h);
    if (err < 0)
        return err;
    for (int32_t y = 0; y < r.h; y++)
        memcpy(out->pixels + (size_t)y * out->stride,
               src->pixels + (size_t)(r.y + y) * src->stride + r.x, (size_t)r.w * 4);
    return 0;
}

int image_canvas_size(const struct gfx_surface *src, int32_t width, int32_t height,
                      uint32_t fill, struct gfx_surface *out)
{
    int err = image_new(out, width, height, fill);
    if (err < 0)
        return err;
    gfx_blit(out, 0, 0, src, gfx_surface_rect(src));
    return 0;
}

/*
 * Shrinking by AVERAGING: each new pixel is the mean of all the old pixels
 * it covers (a "box filter"). Plain bilinear scaling would look at only 4
 * of them and drop the rest - thin lines would break up. Every source
 * pixel is read once per output row it falls in, so this costs about one
 * pass over the source.
 */
static void shrink_average(const struct gfx_surface *src, struct gfx_surface *out)
{
    int64_t sw = src->width, sh = src->height, dw = out->width, dh = out->height;
    for (int64_t y = 0; y < dh; y++) {
        int64_t y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
        if (y1 <= y0)
            y1 = y0 + 1;
        for (int64_t x = 0; x < dw; x++) {
            int64_t x0 = x * sw / dw, x1 = (x + 1) * sw / dw;
            if (x1 <= x0)
                x1 = x0 + 1;
            uint64_t r = 0, g = 0, b = 0, n = (uint64_t)((x1 - x0) * (y1 - y0));
            for (int64_t yy = y0; yy < y1; yy++) {
                const uint32_t *row = src->pixels + yy * src->stride;
                for (int64_t xx = x0; xx < x1; xx++) {
                    uint32_t p = row[xx];
                    r += (p >> 16) & 0xFF;
                    g += (p >> 8) & 0xFF;
                    b += p & 0xFF;
                }
            }
            out->pixels[y * out->stride + x] =
                gfx_rgb((uint32_t)((r + n / 2) / n), (uint32_t)((g + n / 2) / n),
                        (uint32_t)((b + n / 2) / n));
        }
    }
}

int image_resized(const struct gfx_surface *src, int32_t width, int32_t height,
                  struct gfx_surface *out)
{
    int err = alloc_checked(out, width, height);
    if (err < 0)
        return err;
    if (width <= src->width && height <= src->height) {
        shrink_average(src, out);
    } else {
        /* Enlarging by a whole factor stays sharp (pixel art doubles
         * cleanly); anything else is smoothed. */
        bool whole = width % src->width == 0 && height % src->height == 0;
        gfx_blit_scaled(out, gfx_surface_rect(out), src, gfx_surface_rect(src),
                        whole ? 0 : GFX_SCALE_SMOOTH);
    }
    /* Smoothing may leave alpha a hair under 255 at the edges. */
    image_flatten(out);
    return 0;
}

/* tan(degrees), from the library's sine and cosine. */
static float tan_degrees(int32_t degrees)
{
    float r = (float)degrees * 3.14159265f / 180.0f;
    return gfx_sin(r) / gfx_cos(r);
}

/*
 * Skewing slides each row sideways by an amount growing from the top
 * (horizontal skew), then each column up or down (vertical skew). The
 * shift of row y is round(y * tan(angle)); a negative angle slides the
 * other way. Pixels are moved whole, so the picture stays crisp.
 */
int image_skewed(const struct gfx_surface *src, int32_t h_degrees, int32_t v_degrees,
                 uint32_t fill, struct gfx_surface *out)
{
    if (h_degrees < -89 || h_degrees > 89 || v_degrees < -89 || v_degrees > 89)
        return -EINVAL;
    float th = tan_degrees(h_degrees), tv = tan_degrees(v_degrees);
    int64_t w = src->width, h = src->height;
    /* After the horizontal skew. */
    int64_t extra_w = (int64_t)(th * (float)(h - 1) + (th >= 0 ? 0.5f : -0.5f));
    int64_t w1 = w + (extra_w < 0 ? -extra_w : extra_w);
    /* After the vertical skew of that. */
    int64_t extra_h = (int64_t)(tv * (float)(w1 - 1) + (tv >= 0 ? 0.5f : -0.5f));
    int64_t h1 = h + (extra_h < 0 ? -extra_h : extra_h);
    int err = image_size_ok(w1, h1);
    if (err < 0)
        return err;
    err = image_new(out, (int32_t)w1, (int32_t)h1, fill);
    if (err < 0)
        return err;
    fill |= 0xFF000000u;
    /* Each output pixel finds its source: undo the vertical shift of its
     * column, then the horizontal shift of that row. */
    for (int64_t x = 0; x < w1; x++) {
        int64_t shift_v = (int64_t)(tv * (float)x + (tv >= 0 ? 0.5f : -0.5f));
        if (extra_h < 0)
            shift_v -= extra_h;             /* keep everything inside */
        for (int64_t y = 0; y < h1; y++) {
            int64_t sy = y - shift_v;
            if (sy < 0 || sy >= h)
                continue;
            int64_t shift_h = (int64_t)(th * (float)sy + (th >= 0 ? 0.5f : -0.5f));
            if (extra_w < 0)
                shift_h -= extra_w;
            int64_t sx = x - shift_h;
            if (sx < 0 || sx >= w)
                continue;
            out->pixels[y * out->stride + x] = src->pixels[sy * src->stride + sx];
        }
    }
    return 0;
}

int image_transformed(const struct gfx_surface *src, enum transform t, struct gfx_surface *out)
{
    bool turn = t == XFORM_ROTATE_RIGHT || t == XFORM_ROTATE_LEFT;
    int32_t w = src->width, h = src->height;
    int err = alloc_checked(out, turn ? h : w, turn ? w : h);
    if (err < 0)
        return err;
    for (int32_t y = 0; y < h; y++) {
        const uint32_t *row = src->pixels + (size_t)y * src->stride;
        for (int32_t x = 0; x < w; x++) {
            int32_t nx, ny;
            switch (t) {
            case XFORM_ROTATE_RIGHT:    nx = h - 1 - y; ny = x;         break;
            case XFORM_ROTATE_LEFT:     nx = y;         ny = w - 1 - x; break;
            case XFORM_ROTATE_180:      nx = w - 1 - x; ny = h - 1 - y; break;
            case XFORM_FLIP_VERTICAL:   nx = x;         ny = h - 1 - y; break;
            default:                    nx = w - 1 - x; ny = y;         break;
            }
            out->pixels[(size_t)ny * out->stride + nx] = row[x];
        }
    }
    return 0;
}

void image_flatten(struct gfx_surface *s)
{
    for (int32_t y = 0; y < s->height; y++) {
        uint32_t *row = s->pixels + (size_t)y * s->stride;
        for (int32_t x = 0; x < s->width; x++) {
            uint32_t p = row[x], a = p >> 24;
            if (a == 255)
                continue;
            /* Premultiplied over white: each channel + (255 - alpha). */
            uint32_t add = 255 - a;
            row[x] = 0xFF000000u | (((p >> 16) & 0xFF) + add) << 16 |
                     (((p >> 8) & 0xFF) + add) << 8 | ((p & 0xFF) + add);
        }
    }
}
