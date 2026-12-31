/*
 * decode.h - what the picture decoders share. Internal to the library.
 *
 * Each decoder (png.c, jpeg.c, gif.c) has the same two entry points as
 * the public API in image.h - "info" (headers only) and "decode" - and
 * uses the helpers here: reading big- and little-endian numbers, memory
 * that can be made to fail on purpose (for the out-of-memory tests),
 * checking the size limits, the output surface, and premultiplying.
 */
#ifndef GFX_DECODE_H
#define GFX_DECODE_H

#include "gfx/image.h"

/* ------------------------------------------------------------- numbers -- */

static inline uint32_t dec_be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t dec_le16(const uint8_t *p) { return (uint32_t)p[1] << 8 | p[0]; }
static inline uint32_t dec_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ------------------------------------------------------------- memory -- */

/* Working memory (gfx_mem_alloc), honouring gfx_image_fail_allocation.
 * The size is checked for 0 and absurd values. */
void *dec_alloc(size_t bytes);
void  dec_free(void *p);
/* The same, zeroed. */
void *dec_zalloc(size_t bytes);

/* ------------------------------------------------------------- limits -- */

/* Is a w x h output allowed by the options' limits? */
bool dec_size_ok(const struct gfx_decode_options *o, int64_t w, int64_t h);

/* May a decode allocate `bytes` in all (working memory and the output's
 * pixels)? The options' max_memory, or GFX_IMAGE_MAX_MEMORY. Each decoder
 * adds up what it will allocate from the headers and asks this first. */
bool dec_memory_ok(const struct gfx_decode_options *o, uint64_t bytes);

/* ------------------------------------------------------ output surface -- */

/* Make the output surface (options' allocator, or gfx_pixels_alloc). */
int  dec_output(const struct gfx_decode_options *o, int32_t w, int32_t h,
                struct gfx_surface *out);
/* Free it again after a failure (only if it is ours to free). */
void dec_output_free(const struct gfx_decode_options *o, struct gfx_surface *out);

/* Ask the progress function; false = cancel. */
static inline bool dec_progress(const struct gfx_decode_options *o, uint64_t done,
                                uint64_t total)
{
    if (o == NULL || o->progress == NULL)
        return true;
    uint32_t permille = total == 0 ? 1000 : (uint32_t)(done * 1000 / total);
    return o->progress(o->progress_context, permille > 1000 ? 1000 : permille);
}

/* --------------------------------------------------------------- pixels -- */

/* x * a / 255, rounded - the same arithmetic as the drawing code. */
static inline uint32_t dec_mul255(uint32_t x, uint32_t a)
{
    uint32_t t = x * a + 128;
    return (t + (t >> 8)) >> 8;
}

/* A straight RGBA colour, premultiplied for a surface. */
static inline uint32_t dec_pixel(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    if (a == 255)
        return 0xFF000000u | r << 16 | g << 8 | b;
    if (a == 0)
        return 0;
    return a << 24 | dec_mul255(r, a) << 16 | dec_mul255(g, a) << 8 | dec_mul255(b, a);
}

/* ---------------------------------------------------------- decoders -- */

struct gfx_gif_anim;

int dec_bmp_info(const uint8_t *d, size_t n, struct gfx_image_info *info);
int dec_bmp_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info);
int dec_png_info(const uint8_t *d, size_t n, struct gfx_image_info *info);
int dec_png_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info);
int dec_jpeg_info(const uint8_t *d, size_t n, struct gfx_image_info *info);
int dec_jpeg_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                    struct gfx_surface *out, struct gfx_image_info *info);
int dec_gif_info(const uint8_t *d, size_t n, struct gfx_image_info *info);
int dec_gif_decode(const uint8_t *d, size_t n, const struct gfx_decode_options *o,
                   struct gfx_surface *out, struct gfx_image_info *info);

/* The EXIF orientation stored in a JPEG (1 if none). */
int dec_jpeg_orientation(const uint8_t *d, size_t n);

#endif
