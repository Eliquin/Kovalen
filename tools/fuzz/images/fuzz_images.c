/*
 * fuzz_images.c - the picture decoders (user/gfx: BMP, PNG with its
 * inflate, JPEG with its EXIF reader, GIF and its player) with hostile
 * files, under AddressSanitizer and UBSan. Every program that shows a
 * picture runs these on outside data - the desktop too, for the
 * wallpaper and the apps' icons - so a read past the input, an overflow
 * or a leak is a crash here (audit 15, r2 F2).
 *
 * Besides memory safety, each call must keep to its memory limit: the
 * allocator below counts working memory and pixels together, and a
 * decode or thumbnail that takes more than its max_memory aborts (the
 * decompression bomb of r2 F1 took 3 GB for a 5.7 KB file). The time a
 * file may take is the driver's -timeout.
 *
 * The pixel limits are the defaults, so a header may claim anything up to
 * them (and a JPEG at 1/8 sixteen times more); the memory limit
 * (FUZZ_MEMORY) is small, so such a claim must be refused from the
 * headers, before it costs anything - and many inputs run per second.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gfx/image.h"
#include "gfx/gif.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)
#define FUZZ_MEMORY (24u << 20)

static uint64_t live, peak;

static void *counted(size_t bytes, int zero)
{
    uint64_t *p = zero ? calloc(1, bytes + 16) : malloc(bytes + 16);
    if (p == NULL)
        return NULL;
    p[0] = bytes;
    live += bytes;
    if (live > peak)
        peak = live;
    return p + 2;
}

static void uncounted(void *q)
{
    if (q == NULL)
        return;
    uint64_t *p = (uint64_t *)q - 2;
    live -= p[0];
    free(p);
}

void *gfx_mem_alloc(size_t bytes) { return counted(bytes, 0); }
void  gfx_mem_free(void *p) { uncounted(p); }
void *gfx_pixels_alloc(size_t bytes) { return counted(bytes, 1); }
void  gfx_pixels_free(void *p) { uncounted(p); }

/* A surface must hold what it claims: every pixel readable, alpha first. */
static void check_surface(const struct gfx_surface *s)
{
    MUST(s->pixels != NULL && s->width > 0 && s->height > 0 && s->stride >= s->width);
    uint32_t sum = 0;
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++) {
            uint32_t p = s->pixels[(size_t)y * s->stride + x], a = p >> 24;
            /* premultiplied: no colour over its alpha */
            MUST((p >> 16 & 0xFF) <= a && (p >> 8 & 0xFF) <= a && (p & 0xFF) <= a);
            sum += p;
        }
    (void)sum;
}

static int cancel_after;

static bool progress(void *context, uint32_t permille)
{
    (void)context;
    MUST(permille <= 1000);
    return --cancel_after > 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* An exact-size copy: a read one past the end is a crash. */
    uint8_t *file = malloc(size > 0 ? size : 1);
    MUST(file != NULL);
    memcpy(file, data, size);
    uint8_t knob = size > 0 ? data[size - 1] : 0;

    struct gfx_image_info info;
    int r = gfx_image_info(file, size, &info);
    MUST(r <= 0 && r >= GFX_IMAGE_CANCELLED);
    MUST(gfx_image_error_name(r) != NULL);

    for (int shift = 0; shift <= 3; shift += 1 + (knob & 1)) {
        struct gfx_decode_options o = {
            .max_memory = FUZZ_MEMORY,
            .scale_shift = (uint8_t)shift, .keep_orientation = knob & 2, .strict = knob & 4,
        };
        if (knob & 8) {
            o.progress = progress;
            cancel_after = 1 + (knob >> 4);
        }
        struct gfx_surface s;
        peak = live;
        r = gfx_image_decode(file, size, &o, &s, &info);
        MUST(peak <= FUZZ_MEMORY);
        if (r == 0) {
            check_surface(&s);
            MUST(s.width <= GFX_IMAGE_MAX_SIDE && s.height <= GFX_IMAGE_MAX_SIDE);
            gfx_image_free(&s);
        } else {
            MUST(s.pixels == NULL && r >= GFX_IMAGE_CANCELLED);
        }
        MUST(live == 0);
    }

    struct gfx_decode_options t = { .max_memory = FUZZ_MEMORY };
    struct gfx_surface s;
    peak = live;
    r = gfx_image_thumbnail_with(file, size, 96, 64, &t, &s, &info);
    MUST(peak <= FUZZ_MEMORY);
    if (r == 0) {
        check_surface(&s);
        MUST(s.width <= 96 && s.height <= 64);
        gfx_image_free(&s);
    }
    MUST(live == 0);

    struct gfx_exif x;
    (void)gfx_image_exif(file, size, &x);
    const uint8_t *thumb;
    size_t thumb_len;
    if (gfx_image_exif_thumbnail(file, size, &thumb, &thumb_len))
        MUST(thumb >= file && thumb_len <= size && (size_t)(thumb - file) <= size - thumb_len);

    struct gfx_decode_options g_opt = { .max_memory = FUZZ_MEMORY };
    struct gfx_gif g;
    peak = live;
    if (gfx_gif_open(&g, file, size, &g_opt) == 0) {
        uint32_t delay;
        for (uint32_t i = 0; i < g.frame_count + 2 && i < 40; i++)
            MUST(gfx_gif_next(&g, &delay) >= 0 && delay > 0);
        MUST(peak <= FUZZ_MEMORY);
        check_surface(&g.canvas);
        gfx_gif_close(&g);
    }
    MUST(live == 0);
    free(file);
    return 0;
}
