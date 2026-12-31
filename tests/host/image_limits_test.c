/*
 * image_limits_test.c - the picture decoders' resource limits (user/gfx),
 * built for the host with AddressSanitizer and UBSan (make host-tests).
 *
 * The decoders read hostile files in every program that shows a picture,
 * the desktop included. Memory safety is fuzzed (tools/fuzz/images); this
 * checks the COST of a hostile file, which a fuzzer under a time limit
 * notices only by luck (audit 15, reviewer 2):
 *
 *   - F1: a 5.7 KB progressive JPEG claiming 65535 x 8192 pixels and 400
 *     empty scans made gfx_image_thumbnail allocate 3.1 GB and work for
 *     9 s. Now a scan whose data has ended is over, a 1/8 decode keeps one
 *     coefficient per block, and the memory is added up from the headers
 *     and refused over the limit before anything is allocated.
 *   - every decoder keeps to its options' max_memory (counted here, pixels
 *     included), and a thumbnail to GFX_THUMBNAIL_MAX_MEMORY;
 *   - a PNG with a few bytes of data claiming a big picture gets no room
 *     for rows its data can't fill;
 *   - F6: a long run of large JPEG DC differences no longer overflows the
 *     prediction (UBSan stops this program on signed overflow);
 *   - F8: a GIF frame asking for disposal 3 copies only what it draws on,
 *     not the whole canvas;
 *   - F7: a thumbnail can be cancelled through its progress function;
 *   - options allowing a side over a surface's own limit (16384) get
 *     GFX_IMAGE_TOO_LARGE; the output used to be left unmade and the
 *     decoder wrote through a null pointer (found by this test).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gfx/image.h"
#include "gfx/gif.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ---------------------------------------------- the counting allocator -- */

static uint64_t live, peak;

static void *counted(size_t bytes, bool zero)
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

void *gfx_mem_alloc(size_t bytes) { return counted(bytes, false); }
void  gfx_mem_free(void *p) { uncounted(p); }
void *gfx_pixels_alloc(size_t bytes) { return counted(bytes, true); }
void  gfx_pixels_free(void *p) { uncounted(p); }

static void peak_reset(void)
{
    peak = live;
}

static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ------------------------------------------------------- file builders -- */

struct buf {
    uint8_t *d;
    size_t n, cap;
};

static void put(struct buf *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 64;
        b->d = realloc(b->d, b->cap);
        if (b->d == NULL)
            abort();
    }
    if (n > 0)
        memcpy(b->d + b->n, p, n);
    b->n += n;
}

static void put8(struct buf *b, unsigned v) { uint8_t c = (uint8_t)v; put(b, &c, 1); }
static void put16be(struct buf *b, unsigned v) { put8(b, v >> 8); put8(b, v); }
static void put16le(struct buf *b, unsigned v) { put8(b, v); put8(b, v >> 8); }
static void put32be(struct buf *b, uint32_t v) { put16be(b, v >> 16); put16be(b, v & 0xFFFF); }

static void segment(struct buf *b, unsigned marker, const uint8_t *body, size_t n)
{
    put8(b, 0xFF);
    put8(b, marker);
    put16be(b, (unsigned)n + 2);
    put(b, body, n);
}

/* JPEG headers: a flat quantisation table, one-code Huffman tables (DC:
 * the code 0 is `dc_symbol`; AC: the code 0 is EOB). */
static void jpeg_head(struct buf *b, unsigned sof, unsigned w, unsigned h, int ncomp,
                      unsigned dc_symbol)
{
    put8(b, 0xFF);
    put8(b, 0xD8);
    uint8_t dqt[65] = { 0 };
    memset(dqt + 1, 1, 64);
    segment(b, 0xDB, dqt, sizeof dqt);
    uint8_t f[6 + 3 * 4] = { 8, (uint8_t)(h >> 8), (uint8_t)h, (uint8_t)(w >> 8), (uint8_t)w,
                             (uint8_t)ncomp };
    for (int i = 0; i < ncomp; i++) {
        f[6 + 3 * i] = (uint8_t)(i + 1);
        f[7 + 3 * i] = 0x11;
        f[8 + 3 * i] = 0;
    }
    segment(b, sof, f, 6 + 3 * (size_t)ncomp);
    uint8_t dht[18] = { 0x00, 1 };
    dht[17] = (uint8_t)dc_symbol;
    segment(b, 0xC4, dht, sizeof dht);
    dht[0] = 0x10;
    dht[17] = 0x00;
    segment(b, 0xC4, dht, sizeof dht);
}

/* F1: the decompression bomb. A frame of 65535 x 8192, three channels,
 * then 400 scans without a byte of data (a DC first scan, then DC
 * refinements, or baseline scans). */
static struct buf jpeg_bomb(bool progressive)
{
    struct buf b = { 0 };
    jpeg_head(&b, progressive ? 0xC2 : 0xC0, 65535, 8192, 3, 0);
    for (int s = 0; s < 400; s++) {
        uint8_t sos[10] = { 3, 1, 0, 2, 0, 3, 0, 0, 0, 0 };
        if (progressive)
            sos[9] = s == 0 ? 0x00 : 0x10;
        else
            sos[8] = 63;
        segment(&b, 0xDA, sos, sizeof sos);
    }
    put8(&b, 0xFF);
    put8(&b, 0xD9);
    return b;
}

/* Bits into JPEG entropy data (0xFF followed by a stuffed 0x00). */
struct bitw {
    struct buf *b;
    uint32_t acc;
    int n;
};

static void bits(struct bitw *w, uint32_t v, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        w->acc = w->acc << 1 | (v >> i & 1);
        if (++w->n == 8) {
            put8(w->b, w->acc);
            if ((w->acc & 0xFF) == 0xFF)
                put8(w->b, 0);
            w->acc = 0;
            w->n = 0;
        }
    }
}

/* F6: a grey baseline picture whose every block adds +2047 to the DC
 * prediction (category 11, eleven 1 bits), with more blocks than
 * 2^31 / 2047: the old sum overflowed int32. Decoded at 1/2 (the full
 * size is over the pixel limit, the scaled one isn't). */
static struct buf jpeg_dc_run(void)
{
    struct buf b = { 0 };
    const unsigned w = 16384, h = 4160;             /* 2048 x 520 blocks */
    jpeg_head(&b, 0xC0, w, h, 1, 11);
    uint8_t sos[8] = { 1, 1, 0x00, 0, 63, 0 };
    segment(&b, 0xDA, sos, 6);
    struct bitw bw = { .b = &b };
    for (uint32_t i = 0; i < (w / 8) * (h / 8); i++) {
        bits(&bw, 0, 1);                            /* DC: category 11 */
        bits(&bw, 0x7FF, 11);                       /* +2047 */
        bits(&bw, 0, 1);                            /* AC: end of block */
    }
    if (bw.n > 0)
        bits(&bw, 0xFF, 8 - bw.n);                  /* pad with 1 bits */
    put8(&b, 0xFF);
    put8(&b, 0xD9);
    return b;
}

static uint32_t crc_table[256];

static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    if (crc_table[1] == 0)
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void chunk(struct buf *b, const char *type, const uint8_t *body, size_t n)
{
    put32be(b, (uint32_t)n);
    size_t at = b->n;
    put(b, type, 4);
    put(b, body, n);
    put32be(b, crc32_of(b->d + at, n + 4));
}

/* A PNG of 8192 x 4096 16-bit RGBA (256 MB of rows) whose IDAT is one
 * stored deflate block of 64 bytes. */
static struct buf png_tiny_data(void)
{
    struct buf b = { 0 };
    put(&b, "\x89PNG\r\n\x1a\n", 8);
    uint8_t ihdr[13] = { 0, 0, 0x20, 0, 0, 0, 0x10, 0, 16, 6, 0, 0, 0 };
    chunk(&b, "IHDR", ihdr, sizeof ihdr);
    uint8_t z[2 + 5 + 64] = { 0x78, 0x01, 0x01, 64, 0, 0xBF, 0xFF };
    chunk(&b, "IDAT", z, sizeof z);
    chunk(&b, "IEND", NULL, 0);
    return b;
}

/* F8: a GIF of 8192 x 4096 with `frames` frames of 1 x 1 pixel, each
 * asking for disposal 3 (restore what was under it). */
static struct buf gif_restores(int frames)
{
    struct buf b = { 0 };
    put(&b, "GIF89a", 6);
    put16le(&b, 8192);
    put16le(&b, 4096);
    put8(&b, 0x80);                     /* global palette of 2 */
    put8(&b, 0);
    put8(&b, 0);
    put(&b, "\0\0\0\xff\xff\xff", 6);
    for (int i = 0; i < frames; i++) {
        put(&b, "\x21\xF9\x04\x0C\x02\x00\x00\x00", 8);    /* disposal 3, 20 ms */
        put8(&b, 0x2C);
        put16le(&b, (unsigned)(i % 64));
        put16le(&b, 0);
        put16le(&b, 1);
        put16le(&b, 1);
        put8(&b, 0);
        /* LZW, minimum code size 2: clear (4), index 1, end (5). */
        put(&b, "\x02\x02\x4C\x01\x00", 5);
    }
    put8(&b, 0x3B);
    return b;
}

/* ------------------------------------------------------------- tests -- */

static void test_jpeg_bomb(bool progressive)
{
    struct buf b = jpeg_bomb(progressive);
    struct gfx_surface s;
    struct gfx_image_info info;
    peak_reset();
    double t = seconds();
    int r = gfx_image_thumbnail(b.d, b.n, 256, 256, &s, &info);
    t = seconds() - t;
    printf("  bomb (%s): thumbnail %d, %.2f s, peak %llu MB\n",
           progressive ? "progressive" : "baseline", r, t, (unsigned long long)(peak >> 20));
    CHECK(peak <= GFX_THUMBNAIL_MAX_MEMORY);
    CHECK(t < 5.0);
    if (r == GFX_IMAGE_OK) {
        CHECK(info.partial);
        CHECK(s.width <= 256 && s.height <= 256);
        gfx_image_free(&s);
    } else {
        CHECK(r == GFX_IMAGE_TOO_LARGE);
    }
    /* Decoded whole it is over the limits. */
    CHECK(gfx_image_decode(b.d, b.n, NULL, &s, NULL) == GFX_IMAGE_TOO_LARGE);
    /* At 1/2 its coefficients (64 per block) are over the default memory
     * limit: refused before anything is allocated. */
    struct gfx_decode_options o = { .scale_shift = 1, .max_side = 65535,
                                    .max_pixels = 0xFFFFFFFFu };
    peak_reset();
    r = gfx_image_decode(b.d, b.n, &o, &s, &info);
    CHECK(r == GFX_IMAGE_TOO_LARGE || !progressive);
    if (r == GFX_IMAGE_OK)
        gfx_image_free(&s);
    CHECK(peak <= GFX_IMAGE_MAX_MEMORY);
    free(b.d);
}

/* Every decode keeps within its max_memory, for limits from tiny to the
 * default, and a thumbnail within its own. */
static void test_budget_kept(const char *name, const uint8_t *d, size_t n)
{
    static const uint64_t limits[] = { 1 << 16, 1 << 20, 16 << 20, 64 << 20, 0 };
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        for (int shift = 0; shift <= 3; shift++) {
            struct gfx_decode_options o = { .max_memory = limits[i], .scale_shift = (uint8_t)shift };
            struct gfx_surface s;
            peak_reset();
            uint64_t before = live;
            int r = gfx_image_decode(d, n, &o, &s, NULL);
            uint64_t used = peak - before;
            uint64_t limit = limits[i] ? limits[i] : GFX_IMAGE_MAX_MEMORY;
            if (used > limit) {
                printf("FAIL %s: decode at 1/%d took %llu bytes, limit %llu\n", name, 1 << shift,
                       (unsigned long long)used, (unsigned long long)limit);
                failures++;
            }
            if (r == GFX_IMAGE_OK)
                gfx_image_free(&s);
        }
        struct gfx_decode_options t = { .max_memory = limits[i] };
        struct gfx_surface s;
        peak_reset();
        uint64_t before = live;
        int r = gfx_image_thumbnail_with(d, n, 200, 150, &t, &s, NULL);
        uint64_t used = peak - before;
        uint64_t limit = limits[i] ? limits[i] : GFX_THUMBNAIL_MAX_MEMORY;
        if (used > limit) {
            printf("FAIL %s: thumbnail took %llu bytes, limit %llu\n", name,
                   (unsigned long long)used, (unsigned long long)limit);
            failures++;
        }
        if (r == GFX_IMAGE_OK)
            gfx_image_free(&s);
    }
}

static void test_png_tiny_data(void)
{
    struct buf b = png_tiny_data();
    struct gfx_surface s;
    struct gfx_image_info info;
    peak_reset();
    uint64_t before = live;
    int r = gfx_image_decode(b.d, b.n, NULL, &s, &info);
    uint64_t working = peak - before - (r == GFX_IMAGE_OK ? (uint64_t)8192 * 4096 * 4 : 0);
    printf("  png with 64 bytes of data: %d, working memory %llu KB\n", r,
           (unsigned long long)(working >> 10));
    CHECK(r == GFX_IMAGE_OK && info.partial);
    CHECK(working < (4u << 20));        /* the rows were 256 MB */
    if (r == GFX_IMAGE_OK)
        gfx_image_free(&s);
    test_budget_kept("png", b.d, b.n);
    free(b.d);
}

static void test_dc_run(void)
{
    struct buf b = jpeg_dc_run();
    struct gfx_decode_options o = { .scale_shift = 1 };
    struct gfx_surface s;
    struct gfx_image_info info;
    int r = gfx_image_decode(b.d, b.n, &o, &s, &info);
    printf("  DC run (%zu bytes): %d, partial %d\n", b.n, r, info.partial);
    CHECK(r == GFX_IMAGE_OK);
    CHECK(info.partial);                /* past +-32767 the data is corrupt */
    if (r == GFX_IMAGE_OK)
        gfx_image_free(&s);
    free(b.d);
}

static void test_gif_restores(void)
{
    const int frames = 400;
    struct buf b = gif_restores(frames);
    struct gfx_gif g;
    CHECK(gfx_gif_open(&g, b.d, b.n, NULL) == GFX_IMAGE_OK);
    CHECK(g.frame_count == (uint32_t)frames);
    double t = seconds();
    uint32_t delay;
    for (int i = 0; i < frames; i++) {
        CHECK(gfx_gif_next(&g, &delay) >= 0);
        /* Only the 1 x 1 it drew on was kept. */
        CHECK(g.saved_rect.w * g.saved_rect.h <= 1);
    }
    t = seconds() - t;
    printf("  gif, %d frames restoring on 8192 x 4096: %.2f s\n", frames, t);
    CHECK(t < 2.0);                     /* a whole-canvas copy per frame: ~10 s */
    /* What the last frame changed was put back: the canvas is as before
     * it, the pixel of frame 399 (x = 15) white, the rest transparent. */
    CHECK(g.canvas.pixels[15] == 0xFFFFFFFFu);
    CHECK(g.canvas.pixels[14] == 0);
    gfx_gif_close(&g);
    free(b.d);
}

static bool stop_at_once(void *context, uint32_t permille)
{
    (void)permille;
    ++*(int *)context;
    return false;
}

static void test_cancel(void)
{
    struct buf b = jpeg_bomb(true);
    int asked = 0;
    struct gfx_decode_options o = { .progress = stop_at_once, .progress_context = &asked };
    struct gfx_surface s;
    int r = gfx_image_thumbnail_with(b.d, b.n, 256, 256, &o, &s, NULL);
    CHECK(r == GFX_IMAGE_CANCELLED);
    CHECK(asked == 1);
    CHECK(s.pixels == NULL);
    CHECK(live == 0);
    free(b.d);
}

static void test_surface_limit(void)
{
    struct buf b = { 0 };
    jpeg_head(&b, 0xC0, 20000, 8, 1, 0);
    uint8_t sos[6] = { 1, 1, 0x00, 0, 63, 0 };
    segment(&b, 0xDA, sos, sizeof sos);
    put8(&b, 0xFF);
    put8(&b, 0xD9);
    struct gfx_decode_options o = { .max_side = 65535, .max_pixels = 0xFFFFFFFFu };
    struct gfx_surface s;
    CHECK(gfx_image_decode(b.d, b.n, &o, &s, NULL) == GFX_IMAGE_TOO_LARGE);
    CHECK(s.pixels == NULL);
    CHECK(live == 0);
    free(b.d);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);   /* each line out before a sanitizer stops us */
    test_jpeg_bomb(true);
    test_jpeg_bomb(false);
    struct buf bomb = jpeg_bomb(true);
    test_budget_kept("progressive bomb", bomb.d, bomb.n);
    free(bomb.d);
    bomb = jpeg_bomb(false);
    test_budget_kept("baseline bomb", bomb.d, bomb.n);
    free(bomb.d);
    struct buf gif = gif_restores(3);
    test_budget_kept("gif", gif.d, gif.n);
    free(gif.d);
    test_png_tiny_data();
    test_dc_run();
    test_gif_restores();
    test_cancel();
    test_surface_limit();
    CHECK(live == 0);                   /* nothing leaked */
    if (failures != 0) {
        printf("image limits: %d failures\n", failures);
        return 1;
    }
    printf("image limits: all checks passed\n");
    return 0;
}
