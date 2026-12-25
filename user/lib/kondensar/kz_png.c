/*
 * kz_png.c - png_write_xrgb (user/include/png_write.h): 0xAARRGGBB pixels
 * turned into RGB rows, then miniz's tdefl_write_image_to_png_file_in_
 * memory_ex makes the file (it is compiled in kz_miniz.c with the rest of
 * miniz, so it lives here, next to it).
 */
#include "kz_internal.h"
#include "miniz/miniz.h"
#include "png_write.h"

void *png_write_xrgb(const uint32_t *pixels, int32_t width, int32_t height, int32_t stride,
                     size_t *size)
{
    if (size != NULL)
        *size = 0;
    if (pixels == NULL || size == NULL || width < 1 || height < 1 ||
        width > PNG_WRITE_SIDE_MAX || height > PNG_WRITE_SIDE_MAX || stride < width)
        return NULL;
    size_t row = (size_t)width * 3u;
    uint8_t *rgb = malloc(row * (size_t)height);
    if (rgb == NULL)
        return NULL;
    for (int32_t y = 0; y < height; y++) {
        const uint32_t *from = pixels + (size_t)y * (size_t)stride;
        uint8_t *to = rgb + (size_t)y * row;
        for (int32_t x = 0; x < width; x++) {
            uint32_t p = from[x];
            to[3 * x]     = (uint8_t)(p >> 16);
            to[3 * x + 1] = (uint8_t)(p >> 8);
            to[3 * x + 2] = (uint8_t)p;
        }
    }
    size_t length = 0;
    void *png = tdefl_write_image_to_png_file_in_memory_ex(rgb, width, height, 3, &length, 6,
                                                           MZ_FALSE);
    free(rgb);
    if (png == NULL)
        return NULL;
    *size = length;
    return png;
}
