/*
 * selftest.h - what selftest.c, synth.c and testdata.c share.
 */
#ifndef PHOTOS_SELFTEST_H
#define PHOTOS_SELFTEST_H

#include "photos.h"

enum test_kind {
    TEST_EXACT,                     /* PNG, GIF: hash of the exact pixels   */
    TEST_JPEG,                      /* reference RGB, within a tolerance    */
};

struct test_picture {
    const char    *name;
    const uint8_t *data;
    size_t         size;
    int32_t        width, height;   /* as decoded (upright)                 */
    enum test_kind kind;
    uint64_t       hash;            /* TEST_EXACT: FNV-1a of the pixels     */
    const uint8_t *ref;             /* TEST_JPEG: width * height RGB        */
    const uint64_t *frames;         /* GIF animation: hash of each frame    */
    int            frame_count;
};

extern const struct test_picture test_pictures[];
extern const size_t test_picture_count;

/* synth.c: big test pictures made on the spot (for speed tests). */
void   synth_photo(struct gfx_surface *s, uint32_t seed);
/* A baseline 4:2:0 JPEG of s (quality about 90). Returns the size, 0 if
 * out_size is too small. */
size_t synth_jpeg(const struct gfx_surface *s, uint8_t *out, size_t out_size);
/* A PNG (RGB, 8-bit, Sub filter, fixed-Huffman deflate with matches). */
size_t synth_png(const struct gfx_surface *s, uint8_t *out, size_t out_size);

/* The FNV-1a hash testdata.c uses. */
uint64_t pixels_hash(const struct gfx_surface *s);

#endif
