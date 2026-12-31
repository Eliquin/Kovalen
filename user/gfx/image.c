/*
 * image.c - one way in for every picture format. See image.h.
 *
 * gfx_image_decode looks at the first bytes, hands the data to the right
 * decoder (bmp.c, png.c, jpeg.c, gif.c), and makes sure that whatever
 * goes wrong, the caller gets an empty surface and nothing leaks.
 * Also here: making thumbnails (decode small, then shrink by averaging),
 * halving for a "mipmap" chain, turning pictures by an EXIF orientation,
 * and the memory functions every decoder uses.
 */
#include "gfx/decode.h"
#include "gfx/bmp.h"
#include "lib/string.h"

/* -------------------------------------------------------------- memory -- */

static uint32_t fail_countdown;

void gfx_image_fail_allocation(uint32_t n)
{
    fail_countdown = n;
}

/* Is this the allocation the test asked to fail? */
static bool fail_now(void)
{
    if (fail_countdown == 0)
        return false;
    return --fail_countdown == 0;
}

void *dec_alloc(size_t bytes)
{
    if (bytes == 0 || bytes > ((size_t)1 << 40) || fail_now())
        return NULL;
    return gfx_mem_alloc(bytes);
}

void *dec_zalloc(size_t bytes)
{
    void *p = dec_alloc(bytes);
    if (p != NULL)
        memset(p, 0, bytes);
    return p;
}

void dec_free(void *p)
{
    if (p != NULL)
        gfx_mem_free(p);
}

bool dec_size_ok(const struct gfx_decode_options *o, int64_t w, int64_t h)
{
    int64_t side = o != NULL && o->max_side ? o->max_side : GFX_IMAGE_MAX_SIDE;
    int64_t pixels = o != NULL && o->max_pixels ? o->max_pixels : GFX_IMAGE_MAX_PIXELS;
    return w > 0 && h > 0 && w <= side && h <= side && w * h <= pixels;
}

bool dec_memory_ok(const struct gfx_decode_options *o, uint64_t bytes)
{
    uint64_t limit = o != NULL && o->max_memory ? o->max_memory : GFX_IMAGE_MAX_MEMORY;
    return bytes <= limit;
}

int dec_output(const struct gfx_decode_options *o, int32_t w, int32_t h,
               struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    /* A surface has its own limit on a side (gfx/surface.c); options may
     * allow a bigger picture than any surface can hold. Refused here,
     * before allocating: a surface that failed to be made would leave
     * the decoder writing through a null pointer. */
    struct gfx_surface probe;
    static uint32_t one;
    if (!gfx_surface_init(&probe, &one, w, h, w))
        return GFX_IMAGE_TOO_LARGE;
    size_t bytes = (size_t)w * (size_t)h * 4;
    if (fail_now())
        return GFX_IMAGE_NO_MEMORY;
    uint32_t *pixels = o != NULL && o->alloc_pixels != NULL
                       ? o->alloc_pixels(o->alloc_context, bytes)
                       : gfx_pixels_alloc(bytes);
    if (pixels == NULL)
        return GFX_IMAGE_NO_MEMORY;
    if (!gfx_surface_init(out, pixels, w, h, w)) {
        /* (Can't happen after the probe above; never leave it half made.) */
        if (o == NULL || o->alloc_pixels == NULL)
            gfx_pixels_free(pixels);
        memset(out, 0, sizeof *out);
        return GFX_IMAGE_TOO_LARGE;
    }
    return GFX_IMAGE_OK;
}

void dec_output_free(const struct gfx_decode_options *o, struct gfx_surface *out)
{
    /* Memory from the caller's allocator is the caller's to release. */
    if (out->pixels != NULL && (o == NULL || o->alloc_pixels == NULL))
        gfx_pixels_free(out->pixels);
    memset(out, 0, sizeof *out);
}

void gfx_image_free(struct gfx_surface *s)
{
    if (s->pixels != NULL)
        gfx_pixels_free(s->pixels);
    memset(s, 0, sizeof *s);
}

/* -------------------------------------------------------------- names -- */

const char *gfx_image_error_name(int error)
{
    switch (error) {
    case GFX_IMAGE_OK:          return "no error";
    case GFX_IMAGE_UNKNOWN:     return "not a picture format Kovalen knows";
    case GFX_IMAGE_TRUNCATED:   return "the file is cut off";
    case GFX_IMAGE_UNSUPPORTED: return "a kind of picture Kovalen can't read";
    case GFX_IMAGE_TOO_LARGE:   return "the picture is too large";
    case GFX_IMAGE_CORRUPT:     return "the file is damaged";
    case GFX_IMAGE_NO_MEMORY:   return "not enough memory";
    case GFX_IMAGE_CANCELLED:   return "cancelled";
    default:                    return "unknown error";
    }
}

const char *gfx_image_format_name(enum gfx_image_format format)
{
    switch (format) {
    case GFX_FORMAT_BMP:  return "BMP";
    case GFX_FORMAT_PNG:  return "PNG";
    case GFX_FORMAT_JPEG: return "JPEG";
    case GFX_FORMAT_GIF:  return "GIF";
    default:              return "unknown";
    }
}

enum gfx_image_format gfx_image_sniff(const void *data, size_t size)
{
    const uint8_t *d = data;
    if (size >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G' &&
        d[4] == 0x0D && d[5] == 0x0A && d[6] == 0x1A && d[7] == 0x0A)
        return GFX_FORMAT_PNG;
    if (size >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF)
        return GFX_FORMAT_JPEG;
    if (size >= 6 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8' &&
        (d[4] == '7' || d[4] == '9') && d[5] == 'a')
        return GFX_FORMAT_GIF;
    if (size >= 2 && d[0] == 'B' && d[1] == 'M')
        return GFX_FORMAT_BMP;
    return GFX_FORMAT_UNKNOWN;
}

/* ---------------------------------------------------------------- BMP -- */

static int bmp_error(int e)
{
    switch (e) {
    case GFX_BMP_OK:          return GFX_IMAGE_OK;
    case GFX_BMP_NOT_BMP:     return GFX_IMAGE_UNKNOWN;
    case GFX_BMP_TRUNCATED:   return GFX_IMAGE_TRUNCATED;
    case GFX_BMP_UNSUPPORTED: return GFX_IMAGE_UNSUPPORTED;
    case GFX_BMP_TOO_LARGE:   return GFX_IMAGE_TOO_LARGE;
    default:                  return GFX_IMAGE_CORRUPT;
    }
}

int dec_bmp_info(const uint8_t *d, size_t n, struct gfx_image_info *info)
{
    struct gfx_bmp_info b;
    int r = bmp_error(gfx_bmp_info(d, n, &b));
    if (r < 0)
        return r;
    memset(info, 0, sizeof *info);
    info->format = GFX_FORMAT_BMP;
    info->width = info->stored_width = b.width;
    info->height = info->stored_height = b.height;
    info->bit_depth = (uint8_t)b.bits_per_pixel;
    info->channels = b.has_alpha ? 4 : 3;
    info->orientation = 1;
    info->has_alpha = b.has_alpha;
    info->palette = b.bits_per_pixel <= 8;
    info->frame_count = 1;
    strlcpy(info->color, b.bits_per_pixel <= 8 ? "Indexed colour" : b.has_alpha ? "RGBA" : "RGB",
            sizeof info->color);
    return GFX_IMAGE_OK;
}

int dec_bmp_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info)
{
    int r = dec_bmp_info(d, n, info);
    if (r < 0)
        return r;
    /* A BMP is decoded straight into the output: its pixels are all the
     * memory it takes. */
    if (!dec_size_ok(o, info->width, info->height) ||
        !dec_memory_ok(o, (uint64_t)info->width * (uint64_t)info->height * 4))
        return GFX_IMAGE_TOO_LARGE;
    r = dec_output(o, info->width, info->height, out);
    if (r < 0)
        return r;
    r = bmp_error(gfx_bmp_decode(d, n, out));
    if (r < 0)
        dec_output_free(o, out);
    return r;
}

/* ----------------------------------------------------------- dispatch -- */

int gfx_image_info(const void *data, size_t size, struct gfx_image_info *info)
{
    memset(info, 0, sizeof *info);
    const uint8_t *d = data;
    int r;
    switch (gfx_image_sniff(data, size)) {
    case GFX_FORMAT_BMP:  r = dec_bmp_info(d, size, info); break;
    case GFX_FORMAT_PNG:  r = dec_png_info(d, size, info); break;
    case GFX_FORMAT_JPEG: r = dec_jpeg_info(d, size, info); break;
    case GFX_FORMAT_GIF:  r = dec_gif_info(d, size, info); break;
    default:              return GFX_IMAGE_UNKNOWN;
    }
    if (r == GFX_IMAGE_OK && !dec_size_ok(NULL, info->width, info->height))
        r = GFX_IMAGE_TOO_LARGE;
    return r;
}

int gfx_image_decode(const void *data, size_t size, const struct gfx_decode_options *options,
                     struct gfx_surface *out, struct gfx_image_info *info)
{
    struct gfx_image_info local;
    if (info == NULL)
        info = &local;
    memset(info, 0, sizeof *info);
    memset(out, 0, sizeof *out);
    const uint8_t *d = data;
    int r;
    switch (gfx_image_sniff(data, size)) {
    case GFX_FORMAT_BMP:  r = dec_bmp_decode(d, size, options, out, info); break;
    case GFX_FORMAT_PNG:  r = dec_png_decode(d, size, options, out, info); break;
    case GFX_FORMAT_JPEG: r = dec_jpeg_decode(d, size, options, out, info); break;
    case GFX_FORMAT_GIF:  r = dec_gif_decode(d, size, options, out, info); break;
    default:              r = GFX_IMAGE_UNKNOWN; break;
    }
    if (r < 0)
        memset(out, 0, sizeof *out);
    return r;
}

/* ---------------------------------------------------------- shrinking -- */

/* The part of source cell [i, i+1) inside [from, to) (16.16 fixed
 * point), in 1/256. */
static uint32_t overlap(int64_t i, int64_t from, int64_t to)
{
    int64_t a = i << 16, b = (i + 1) << 16;
    if (a < from) a = from;
    if (b > to) b = to;
    return b > a ? (uint32_t)((b - a + 128) >> 8) : 0;
}

void gfx_image_shrink(struct gfx_surface *dst, const struct gfx_surface *src)
{
    int32_t sw = src->width, sh = src->height, dw = dst->width, dh = dst->height;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || dw > sw || dh > sh)
        return;
    /* One row of channel sums per source column (4 channels). */
    uint32_t *acc = dec_alloc((size_t)sw * 4 * sizeof *acc);
    if (acc == NULL) {
        gfx_blit_scaled(dst, gfx_surface_rect(dst), src, gfx_surface_rect(src),
                        GFX_SCALE_SMOOTH);      /* not as good, but something */
        return;
    }
    for (int32_t j = 0; j < dh; j++) {
        int64_t y0 = ((int64_t)j * sh << 16) / dh, y1 = ((int64_t)(j + 1) * sh << 16) / dh;
        memset(acc, 0, (size_t)sw * 4 * sizeof *acc);
        uint32_t wy_total = 0;
        for (int64_t r = y0 >> 16; r < sh && (r << 16) < y1; r++) {
            uint32_t wy = overlap(r, y0, y1);
            if (wy == 0)
                continue;
            wy_total += wy;
            const uint32_t *row = src->pixels + (size_t)r * src->stride;
            for (int32_t x = 0; x < sw; x++) {
                uint32_t p = row[x];
                acc[4 * x]     += wy * (p >> 24);
                acc[4 * x + 1] += wy * (p >> 16 & 0xFF);
                acc[4 * x + 2] += wy * (p >> 8 & 0xFF);
                acc[4 * x + 3] += wy * (p & 0xFF);
            }
        }
        uint32_t *out = dst->pixels + (size_t)j * dst->stride;
        for (int32_t i = 0; i < dw; i++) {
            int64_t x0 = ((int64_t)i * sw << 16) / dw, x1 = ((int64_t)(i + 1) * sw << 16) / dw;
            uint64_t sum[4] = { 0, 0, 0, 0 }, wx_total = 0;
            for (int64_t c = x0 >> 16; c < sw && (c << 16) < x1; c++) {
                uint32_t wx = overlap(c, x0, x1);
                wx_total += wx;
                for (int k = 0; k < 4; k++)
                    sum[k] += (uint64_t)wx * acc[4 * c + k];
            }
            uint64_t total = wx_total * wy_total;
            if (total == 0) {
                out[i] = 0;
                continue;
            }
            uint32_t ch[4];
            for (int k = 0; k < 4; k++) {
                uint64_t v = (sum[k] + total / 2) / total;
                ch[k] = v > 255 ? 255 : (uint32_t)v;
            }
            /* Premultiplied: no colour may exceed alpha. */
            for (int k = 1; k < 4; k++)
                if (ch[k] > ch[0])
                    ch[k] = ch[0];
            out[i] = ch[0] << 24 | ch[1] << 16 | ch[2] << 8 | ch[3];
        }
    }
    dec_free(acc);
}

void gfx_image_half(struct gfx_surface *dst, const struct gfx_surface *src)
{
    int32_t dw = (src->width + 1) / 2, dh = (src->height + 1) / 2;
    if (dst->width < dw || dst->height < dh)
        return;
    for (int32_t y = 0; y < dh; y++) {
        const uint32_t *a = src->pixels + (size_t)(2 * y) * src->stride;
        const uint32_t *b = 2 * y + 1 < src->height ? a + src->stride : a;
        uint32_t *out = dst->pixels + (size_t)y * dst->stride;
        for (int32_t x = 0; x < dw; x++) {
            int32_t x1 = 2 * x + 1 < src->width ? 2 * x + 1 : 2 * x;
            uint32_t p[4] = { a[2 * x], a[x1], b[2 * x], b[x1] };
            /* Two channels at a time (they can't spill: 4 x 255 < 2^10). */
            uint32_t rb = 0, ag = 0;
            for (int k = 0; k < 4; k++) {
                rb += p[k] & 0x00FF00FFu;
                ag += (p[k] >> 8) & 0x00FF00FFu;
            }
            rb = ((rb + 0x00020002u) >> 2) & 0x00FF00FFu;
            ag = ((ag + 0x00020002u) >> 2) & 0x00FF00FFu;
            out[x] = ag << 8 | rb;
        }
    }
}

void gfx_image_orient(struct gfx_surface *dst, const struct gfx_surface *src,
                      int orientation)
{
    int64_t W = src->width, H = src->height;
    bool swap = orientation >= 5 && orientation <= 8;
    if (dst->width != (swap ? H : W) || dst->height != (swap ? W : H))
        return;
    ptrdiff_t stride = dst->stride, sx = 1, sy = stride, start = 0;
    switch (orientation) {
    case 2: start = W - 1;                    sx = -1;      sy = stride;  break;
    case 3: start = (H - 1) * stride + W - 1; sx = -1;      sy = -stride; break;
    case 4: start = (H - 1) * stride;         sx = 1;       sy = -stride; break;
    case 5: start = 0;                        sx = stride;  sy = 1;       break;
    case 6: start = H - 1;                    sx = stride;  sy = -1;      break;
    case 7: start = (W - 1) * stride + H - 1; sx = -stride; sy = -1;      break;
    case 8: start = (W - 1) * stride;         sx = -stride; sy = 1;       break;
    default: break;
    }
    for (int64_t y = 0; y < H; y++) {
        const uint32_t *row = src->pixels + (size_t)y * src->stride;
        uint32_t *d = dst->pixels + start + y * sy;
        if (sx == 1) {
            memcpy(d, row, (size_t)W * 4);
            continue;
        }
        for (int64_t x = 0; x < W; x++, d += sx)
            *d = row[x];
    }
}

/* --------------------------------------------------------- thumbnails -- */

int gfx_image_thumbnail(const void *data, size_t size, int32_t max_w, int32_t max_h,
                        struct gfx_surface *out, struct gfx_image_info *info)
{
    return gfx_image_thumbnail_with(data, size, max_w, max_h, NULL, out, info);
}

int gfx_image_thumbnail_with(const void *data, size_t size, int32_t max_w, int32_t max_h,
                             const struct gfx_decode_options *options,
                             struct gfx_surface *out, struct gfx_image_info *info)
{
    struct gfx_image_info local;
    if (info == NULL)
        info = &local;
    memset(out, 0, sizeof *out);
    if (max_w <= 0 || max_h <= 0)
        return GFX_IMAGE_TOO_LARGE;
    int r = gfx_image_info(data, size, info);
    if (r < 0 && r != GFX_IMAGE_TOO_LARGE)
        return r;
    /* The thumbnail's size: fit, keeping the shape, never enlarged. */
    int64_t w = info->width, h = info->height;
    int64_t tw = w, th = h;
    if (tw > max_w) {
        th = th * max_w / tw;
        tw = max_w;
    }
    if (th > max_h) {
        tw = tw * max_h / th;
        th = max_h;
    }
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    struct gfx_decode_options o;
    memset(&o, 0, sizeof o);
    if (options != NULL) {
        o.max_side = options->max_side;
        o.max_pixels = options->max_pixels;
        o.strict = options->strict;
        o.progress = options->progress;
        o.progress_context = options->progress_context;
    }
    uint64_t budget = options != NULL && options->max_memory ? options->max_memory
                                                            : GFX_THUMBNAIL_MAX_MEMORY;
    if (info->format == GFX_FORMAT_JPEG) {
        /* The smallest decode that is still at least as big as the
         * thumbnail - a huge JPEG may be decoded this way even if its
         * full size is over the limits. */
        while (o.scale_shift < 3 && ((w + (2 << o.scale_shift) - 1) >> (o.scale_shift + 1)) >= tw &&
               ((h + (2 << o.scale_shift) - 1) >> (o.scale_shift + 1)) >= th)
            o.scale_shift++;
    } else if (r == GFX_IMAGE_TOO_LARGE) {
        return r;
    }
    /* The budget is for everything: the decode gets what is left after
     * the thumbnail's own pixels and the shrinking's row of sums (one
     * per decoded column). */
    uint64_t dw = (uint64_t)(w + (1 << o.scale_shift) - 1) >> o.scale_shift;
    uint64_t dh = (uint64_t)(h + (1 << o.scale_shift) - 1) >> o.scale_shift;
    uint64_t reserve = (uint64_t)tw * (uint64_t)th * 4 + ((dw > dh ? dw : dh) + 1) * 16;
    if (reserve >= budget)
        return GFX_IMAGE_TOO_LARGE;
    o.max_memory = budget - reserve;
    struct gfx_surface full;
    struct gfx_image_info decoded;
    r = gfx_image_decode(data, size, &o, &full, &decoded);
    if (r < 0)
        return r;
    info->partial = decoded.partial;
    if (full.width <= tw && full.height <= th) {
        *out = full;
        return GFX_IMAGE_OK;
    }
    if (tw > full.width) tw = full.width;
    if (th > full.height) th = full.height;
    r = dec_output(NULL, (int32_t)tw, (int32_t)th, out);
    if (r == GFX_IMAGE_OK)
        gfx_image_shrink(out, &full);
    gfx_image_free(&full);
    return r;
}
