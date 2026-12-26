/*
 * png_write.h - pictures saved as PNG files, in memory (Snip's Save; any
 * program that keeps a picture).
 *
 *     size_t size;
 *     void *png = png_write_xrgb(pixels, width, height, stride, &size);
 *     ... write `size` bytes ... free(png);
 *
 * The colours are taken from 0xAARRGGBB pixels; the alpha is dropped (an
 * RGB PNG, 8 bits a colour): screen pictures are opaque. The work is
 * miniz's PNG writer (user/lib/kondensar/miniz, vendored unchanged;
 * kz_png.c), level 6 deflate, one IDAT chunk.
 */
#ifndef KOVALEN_PNG_WRITE_H
#define KOVALEN_PNG_WRITE_H

#include <stddef.h>
#include <stdint.h>

#define PNG_WRITE_SIDE_MAX 16384    /* pixels a side: 3 x 16384^2 < 2^31 */

/* The PNG file's bytes (malloc'ed: free() them), *size their number; NULL
 * if a side is 0 or over PNG_WRITE_SIDE_MAX, stride < width, or no
 * memory. */
void *png_write_xrgb(const uint32_t *pixels, int32_t width, int32_t height, int32_t stride,
                     size_t *size);

#endif
