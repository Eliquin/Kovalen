/*
 * convert.c - a camera picture into pixels the window can draw
 * (cameraapp.h).
 *
 * YUY2 (4:2:2: Y0 U Y1 V for each two pixels) and NV12 (4:2:0: a plane
 * of Y, then U and V interleaved at half the height) are converted with
 * the BT.601 matrix in the limited range webcams send (Y 16-235, U/V
 * 16-240), in integers (16.16 fixed point; ITU-R BT.601-7 table 3):
 *
 *   R = 1.164 (Y-16) + 1.596 (V-128)
 *   G = 1.164 (Y-16) - 0.392 (U-128) - 0.813 (V-128)
 *   B = 1.164 (Y-16) + 2.017 (U-128)
 *
 * straight from the kernel's slot into the surface: one pass, nothing
 * copied first. Motion JPEG goes through the system's JPEG decoder
 * (gfx_image_decode; user/gfx/jpeg.c fills in the standard Huffman tables
 * MJPEG leaves out), decoding into a new surface that replaces the old.
 *
 * The frame record comes from the kernel, but is checked here all the
 * same: sizes inside CAMERA_WIDTH_MAX x CAMERA_HEIGHT_MAX, a stride that
 * covers a row, and enough bytes for the rows it claims.
 */
#include "cameraapp.h"
#include "gfx/system.h"
#include "gfx/image.h"

static inline uint32_t clamp255(int32_t v)
{
    return v < 0 ? 0u : v > 255 ? 255u : (uint32_t)v;
}

static inline uint32_t yuv_pixel(int32_t c, int32_t d, int32_t e)
{
    /* c = 76309 (Y-16), d = U-128, e = V-128 (16.16 fixed point) */
    int32_t r = (c + 104597 * e + 32768) >> 16;
    int32_t g = (c - 25675 * d - 53279 * e + 32768) >> 16;
    int32_t b = (c + 132201 * d + 32768) >> 16;
    return 0xFF000000u | clamp255(r) << 16 | clamp255(g) << 8 | clamp255(b);
}

/* Make *out w x h (a new one only when the size changed). */
static int surface_for(struct gfx_surface *out, int32_t w, int32_t h)
{
    if (out->pixels != NULL && out->width == w && out->height == h)
        return 0;
    if (out->pixels != NULL)
        gfx_surface_free(out);
    memset(out, 0, sizeof *out);
    int r = gfx_surface_alloc(out, w, h);
    return r < 0 ? r : 0;
}

/* The decoder's allocator: the picture surface itself, made to the size
 * beforehand (surface_for), zeroed as the decoder requires. Anything else
 * (a size that isn't the one read from the header) is refused. */
static void *jpeg_pixels(void *context, size_t bytes)
{
    struct gfx_surface *out = context;
    if (out->pixels == NULL || out->stride != out->width ||
        bytes != (size_t)out->width * (size_t)out->height * 4)
        return NULL;
    memset(out->pixels, 0, bytes);
    return out->pixels;
}

static void yuy2(const uint8_t *data, uint32_t stride, struct gfx_surface *out)
{
    for (int32_t y = 0; y < out->height; y++) {
        const uint8_t *p = data + (size_t)y * stride;
        uint32_t *row = out->pixels + (size_t)y * (size_t)out->stride;
        for (int32_t x = 0; x + 1 < out->width; x += 2, p += 4) {
            int32_t d = p[1] - 128, e = p[3] - 128;
            row[x] = yuv_pixel(76309 * (p[0] - 16), d, e);
            row[x + 1] = yuv_pixel(76309 * (p[2] - 16), d, e);
        }
        if (out->width & 1)             /* an odd width: the last pixel alone */
            row[out->width - 1] = yuv_pixel(76309 * (p[0] - 16), p[1] - 128, p[3] - 128);
    }
}

static void nv12(const uint8_t *data, uint32_t stride, struct gfx_surface *out)
{
    const uint8_t *uv = data + (size_t)stride * (size_t)out->height;
    for (int32_t y = 0; y < out->height; y++) {
        const uint8_t *py = data + (size_t)y * stride;
        const uint8_t *pc = uv + (size_t)(y / 2) * stride;
        uint32_t *row = out->pixels + (size_t)y * (size_t)out->stride;
        for (int32_t x = 0; x < out->width; x++) {
            const uint8_t *c = pc + (x & ~1);
            row[x] = yuv_pixel(76309 * (py[x] - 16), c[0] - 128, c[1] - 128);
        }
    }
}

int camapp_convert(const struct camera_frame *f, const uint8_t *data, size_t bytes,
                   struct gfx_surface *out)
{
    if (f->format == CAMERA_FORMAT_MJPEG) {
        /* Decoded straight into the picture's own memory (jpeg_pixels):
         * nothing copied after. A damaged picture shows what could be
         * read until the next one, as any viewer would. */
        struct gfx_surface decoded;
        struct gfx_decode_options o = { .max_side = CAMERA_WIDTH_MAX,
                                        .max_pixels = CAMERA_WIDTH_MAX * CAMERA_HEIGHT_MAX,
                                        .keep_orientation = true,
                                        .alloc_pixels = jpeg_pixels, .alloc_context = out };
        struct gfx_image_info info;
        if (gfx_image_info(data, bytes, &info) < 0 || info.format != GFX_FORMAT_JPEG ||
            info.stored_width <= 0 || info.stored_height <= 0)
            return -EINVAL;
        int r = surface_for(out, info.stored_width, info.stored_height);
        if (r < 0)
            return r;
        if (gfx_image_decode(data, bytes, &o, &decoded, NULL) < 0)
            return -EINVAL;
        return decoded.pixels == out->pixels ? 0 : -EINVAL;
    }
    uint32_t w = f->width, h = f->height;
    if (w == 0 || h == 0 || w > CAMERA_WIDTH_MAX || h > CAMERA_HEIGHT_MAX)
        return -EINVAL;
    uint64_t need;
    if (f->format == CAMERA_FORMAT_YUY2) {
        if (f->stride < (uint64_t)((w + 1) & ~1u) * 2)
            return -EINVAL;
        need = (uint64_t)f->stride * (h - 1) + (uint64_t)((w + 1) & ~1u) * 2;
    } else if (f->format == CAMERA_FORMAT_NV12) {
        if (f->stride < w || (w & 1) || (h & 1))
            return -EINVAL;
        need = (uint64_t)f->stride * h + (uint64_t)f->stride * (h / 2);
    } else {
        return -EINVAL;
    }
    if (need > bytes)
        return -EINVAL;
    int r = surface_for(out, (int32_t)w, (int32_t)h);
    if (r < 0)
        return r;
    if (f->format == CAMERA_FORMAT_YUY2)
        yuy2(data, f->stride, out);
    else
        nv12(data, f->stride, out);
    return 0;
}

struct gfx_rect camapp_fit(int32_t w, int32_t h, struct gfx_rect r)
{
    if (w <= 0 || h <= 0 || r.w <= 0 || r.h <= 0)
        return gfx_rect_make(r.x, r.y, 0, 0);
    int32_t fw = r.w, fh = (int32_t)((int64_t)r.w * h / w);
    if (fh > r.h) {
        fh = r.h;
        fw = (int32_t)((int64_t)r.h * w / h);
    }
    return gfx_rect_make(r.x + (r.w - fw) / 2, r.y + (r.h - fh) / 2, fw, fh);
}
