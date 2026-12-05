/*
 * bmp.h - reading and writing BMP images.
 *
 * BMP is the Windows bitmap format: a small header, maybe a colour table
 * ("palette"), then the pixels, usually uncompressed. It is simple enough
 * to read completely and safely, which is why Kovalen uses it for icons,
 * wallpapers and screenshots - and every image program on Windows, Linux
 * or macOS can open and save it.
 *
 * WHAT IS SUPPORTED
 *   - 1, 4 and 8 bits per pixel with a palette, also RLE4/RLE8-compressed
 *   - 16 and 32 bits with any colour masks (BI_BITFIELDS), 24 bits
 *   - transparency (alpha) from 32-bit images with an alpha mask (the V4/V5
 *     headers modern programs write); RLE images are transparent where the
 *     compression skips pixels
 *   - every header version (12-byte OS/2 core, 40-byte INFO, 52/56-byte,
 *     108-byte V4, 124-byte V5), and top-down as well as bottom-up rows
 * Not supported (rare; rejected cleanly): JPEG/PNG inside a BMP, Huffman
 * and OS/2 2.x headers, embedded colour profiles (ignored, not rejected).
 *
 * SAFETY
 * A file can contain anything: these functions treat it as hostile. Every
 * size is checked against the data actually present, arithmetic that could
 * overflow is done in 64 bits, images over GFX_BMP_MAX_SIDE pixels wide or
 * high (or GFX_BMP_MAX_PIXELS in all) are refused, and decoding never
 * writes outside the surface. A bad file gives an error, never a crash.
 *
 * MEMORY
 * Like the rest of gfx, nothing here allocates: call gfx_bmp_info for the
 * size, make a surface that big (gfx_surface_alloc in kovalen.h), then
 * gfx_bmp_decode into it. kovalen.h has gfx_image_load / gfx_image_save,
 * which do all of that with a file.
 */
#ifndef GFX_BMP_H
#define GFX_BMP_H

#include "gfx/gfx.h"

#define GFX_BMP_MAX_SIDE   16384
#define GFX_BMP_MAX_PIXELS (64u * 1024 * 1024)      /* 256 MB of pixels */

/* Errors (all negative; 0 = success). */
enum {
    GFX_BMP_OK          = 0,
    GFX_BMP_NOT_BMP     = -1,   /* doesn't start like a BMP file             */
    GFX_BMP_TRUNCATED   = -2,   /* the file ends before its data does        */
    GFX_BMP_UNSUPPORTED = -3,   /* a valid BMP, but a kind we can't read     */
    GFX_BMP_TOO_LARGE   = -4,   /* over the size limits                      */
    GFX_BMP_CORRUPT     = -5,   /* inconsistent headers or compressed data   */
    GFX_BMP_NO_ROOM     = -6,   /* the surface or buffer given is too small  */
};

/* A short description of one of the errors above ("file is truncated"). */
const char *gfx_bmp_error_name(int error);

struct gfx_bmp_info {
    int32_t  width, height;     /* in pixels (always positive)               */
    uint16_t bits_per_pixel;    /* 1, 4, 8, 16, 24 or 32                     */
    bool     has_alpha;         /* some pixels may be transparent            */
    bool     top_down;          /* rows stored top first (informational)     */
    uint32_t compression;       /* 0 none, 1 RLE8, 2 RLE4, 3/6 bit fields    */
};

/* Read the headers of the BMP in data[0..size): checks them completely, so
 * if this succeeds, gfx_bmp_decode fails only on bad compressed data. */
int gfx_bmp_info(const void *data, size_t size, struct gfx_bmp_info *info);

/* Decode the image into the top-left corner of `out` (at least as big as
 * the image; the clip is ignored). Pixels are stored premultiplied, as
 * everywhere in gfx. */
int gfx_bmp_decode(const void *data, size_t size, struct gfx_surface *out);

/*
 * Writing. `alpha` false: a 24-bit BMP (smallest, opens anywhere; any
 * transparency is dropped). `alpha` true: a 32-bit BMP with a V4 header
 * and alpha mask, keeping transparency.
 * gfx_bmp_encoded_size gives the file size (0 if too large);
 * gfx_bmp_encode writes rectangle r of s into out and returns the number
 * of bytes, or a negative error (GFX_BMP_NO_ROOM if out_size is short).
 */
size_t  gfx_bmp_encoded_size(int32_t width, int32_t height, bool alpha);
int64_t gfx_bmp_encode(const struct gfx_surface *s, struct gfx_rect r, bool alpha,
                       void *out, size_t out_size);

#endif
