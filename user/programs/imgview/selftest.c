/*
 * selftest.c - `imgview --selftest [big]` and `imgview --bench`.
 *
 * What is checked (each CHECK counts; the first failure in a test stops
 * that test and says where):
 *   - the decoders against pictures whose right answer was worked out by
 *     other decoders (testdata.c, made by tools/imagecheck): PNG and GIF
 *     bit for bit, JPEG within a rounding tolerance, every GIF frame,
 *     JPEG's reduced-size decoding against a shrunk reference;
 *   - damaged files: thousands of mutated copies through every decoding
 *     path - always an answer, never a crash or a leak;
 *   - out of memory at every allocation of every decode;
 *   - drawing: exact at 100 %, the 8 orientations three ways (render,
 *     the turned copy that Copy and Save use, gfx_image_orient), smooth
 *     filtering in between, mipmaps against shimmering;
 *   - the zoom and pan arithmetic, the zoom slider and steps, turns;
 *   - the folder: Files' order, picture filter, find, remove, insert;
 *     navigation with and without wrapping;
 *   - the cache plan (what to keep around the shown picture) and the
 *     shared memory layout of a decoded picture;
 *   - the real thing: helper processes decoding a test folder through
 *     loader.c - pixels equal to a direct decode, mipmaps, errors for
 *     junk and missing files, thumbnails, preloading within the budget,
 *     no memory left behind at the end;
 *   - speed: a 1-megapixel JPEG and PNG (`big`: 12-megapixel JPEG, 6-
 *     megapixel PNG), made on the spot by synth.c.
 * `imgview --bench` runs only the big speed measurements.
 */
#include "selftest.h"
#include "golden.h"
#include "fileops/fileops.h"
#include "transfer/client.h"

#define TEST_DIR "/tmp/photos-selftest"

static bool write_file(const char *path, const void *data, size_t size);
static bool trash_checks(void);

static unsigned checks;

#define CHECK(condition)                                                        \
    do {                                                                        \
        checks++;                                                               \
        if (!(condition)) {                                                     \
            printf("imgview selftest: FAILED at selftest.c:%d: %s\n", __LINE__,   \
                   #condition);                                                 \
            return false;                                                       \
        }                                                                       \
    } while (0)

/* ------------------------------------------------------------- helpers -- */

static uint32_t seed = 20261205;

static uint32_t next_random(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

uint64_t pixels_hash(const struct gfx_surface *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int32_t y = 0; y < s->height; y++) {
        const uint32_t *row = s->pixels + (size_t)y * s->stride;
        for (int32_t x = 0; x < s->width; x++)
            for (int k = 0; k < 4; k++) {
                h ^= (row[x] >> (8 * k)) & 0xFF;
                h *= 0x100000001b3ull;
            }
    }
    return h;
}

static size_t heap_blocks(void)
{
    struct malloc_stats st;
    malloc_get_stats(&st);
    return st.blocks_in_use;
}

static int channel_diff(uint32_t p, const uint8_t *rgb, int k)
{
    int a = (int)(p >> (16 - 8 * k) & 0xFF), b = rgb[k];
    return a > b ? a - b : b - a;
}

/* Compare decoded pixels with RGB reference pixels: the largest and the
 * mean difference (in 1/100) of any channel. */
static void compare_rgb(const struct gfx_surface *s, const uint8_t *ref, int *max,
                        int *mean_x100)
{
    uint64_t sum = 0;
    *max = 0;
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++) {
            uint32_t p = s->pixels[(size_t)y * s->stride + x];
            const uint8_t *r = ref + ((size_t)y * s->width + x) * 3;
            for (int k = 0; k < 3; k++) {
                int d = channel_diff(p, r, k);
                sum += (uint64_t)d;
                if (d > *max)
                    *max = d;
            }
        }
    uint64_t n = (uint64_t)s->width * s->height * 3;
    *mean_x100 = n ? (int)(sum * 100 / n) : 0;
}

static bool write_file(const char *path, const void *data, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return false;
    bool ok = file_write(h, data, size) == (long)size;
    handle_close(h);
    return ok;
}

/* ----------------------------------------------------------- decoders -- */

/* The worst differences seen (printed at the end of the decoder test). */
static int worst_max, worst_mean, worst_scaled_max, worst_scaled_mean;

static bool check_jpeg_scaled(const struct test_picture *t)
{
    /* A turned photo's 8 x 8 blocks don't line up with boxes counted from
     * the shown top left: only its size is compared. */
    struct gfx_image_info info;
    CHECK(gfx_image_info(t->data, t->size, &info) == GFX_IMAGE_OK);
    bool compare = info.orientation <= 1;
    for (uint8_t shift = 1; shift <= 3; shift++) {
        struct gfx_decode_options o = { .scale_shift = shift };
        struct gfx_surface s;
        CHECK(gfx_image_decode(t->data, t->size, &o, &s, NULL) == GFX_IMAGE_OK);
        int32_t step = 1 << shift;
        CHECK(s.width == (t->width + step - 1) / step);
        CHECK(s.height == (t->height + step - 1) / step);
        /* The brightness against the reference's, averaged over step x step
         * boxes. (Brightness: colour is stored at half resolution, and a
         * reduced decode approximates it more coarsely than libjpeg.) */
        int max = 0;
        uint64_t sum = 0;
        for (int32_t y = 0; y < s.height; y++)
            for (int32_t x = 0; x < s.width; x++) {
                int total = 0, n = 0;
                for (int32_t yy = y * step; yy < (y + 1) * step && yy < t->height; yy++)
                    for (int32_t xx = x * step; xx < (x + 1) * step && xx < t->width; xx++) {
                        const uint8_t *r = t->ref + ((size_t)yy * t->width + xx) * 3;
                        total += (77 * r[0] + 150 * r[1] + 29 * r[2]) >> 8;
                        n++;
                    }
                int want = (total + n / 2) / n;
                uint32_t p = s.pixels[(size_t)y * s.stride + x];
                int got = (int)((77 * (p >> 16 & 0xFF) + 150 * (p >> 8 & 0xFF) + 29 * (p & 0xFF)) >> 8);
                int d = got > want ? got - want : want - got;
                sum += (uint64_t)d;
                if (d > max)
                    max = d;
            }
        int mean = (int)(sum * 100 / ((uint64_t)s.width * s.height));
        gfx_image_free(&s);
        if (compare && max > worst_scaled_max)
            worst_scaled_max = max;
        if (compare && mean > worst_scaled_mean)
            worst_scaled_mean = mean;
        /* A reduced decode keeps the low frequencies of each block, which
         * is close to a box average but not the same (the test pictures
         * are full of fine detail): this catches wrong sizes and shifts. */
        if (compare && (max > 48 || mean > 600)) {
            printf("imgview selftest: %s at 1/%d: max %d, mean %d.%02d\n", t->name, step, max,
                   mean / 100, mean % 100);
            CHECK(false);
        }
    }
    return true;
}

static bool check_gif_frames(const struct test_picture *t)
{
    struct gfx_gif g;
    CHECK(gfx_gif_open(&g, t->data, t->size, NULL) == GFX_IMAGE_OK);
    CHECK(g.frame_count == (uint32_t)t->frame_count);
    for (int k = 0; k < t->frame_count; k++) {
        uint32_t delay = 0;
        CHECK(gfx_gif_next(&g, &delay) == 0);
        CHECK(delay >= 20);
        CHECK(pixels_hash(&g.canvas) == t->frames[k]);
    }
    uint32_t delay;
    CHECK(gfx_gif_next(&g, &delay) == 1);   /* back to the first frame */
    CHECK(pixels_hash(&g.canvas) == t->frames[0]);
    gfx_gif_close(&g);
    return true;
}

static bool check_picture(const struct test_picture *t)
{
    struct gfx_image_info info;
    CHECK(gfx_image_info(t->data, t->size, &info) == GFX_IMAGE_OK);
    CHECK(info.width == t->width && info.height == t->height);
    struct gfx_surface s;
    CHECK(gfx_image_decode(t->data, t->size, NULL, &s, &info) == GFX_IMAGE_OK);
    CHECK(s.width == t->width && s.height == t->height);
    CHECK(!info.partial);
    if (t->kind == TEST_EXACT) {
        uint64_t h = pixels_hash(&s);
        if (h != t->hash)
            printf("imgview selftest: %s: pixels differ from the reference\n", t->name);
        CHECK(h == t->hash);
    } else {
        int max, mean;
        compare_rgb(&s, t->ref, &max, &mean);
        worst_max = max > worst_max ? max : worst_max;
        worst_mean = mean > worst_mean ? mean : worst_mean;
        if (max > 8 || mean > 100)
            printf("imgview selftest: %s: max difference %d, mean %d.%02d\n", t->name, max,
                   mean / 100, mean % 100);
        CHECK(max <= 8 && mean <= 100);
    }
    gfx_image_free(&s);
    /* A strict decode of a good file is the same success. */
    struct gfx_decode_options strict = { .strict = true };
    CHECK(gfx_image_decode(t->data, t->size, &strict, &s, NULL) == GFX_IMAGE_OK);
    gfx_image_free(&s);
    /* A thumbnail keeps the shape and the limits. */
    CHECK(gfx_image_thumbnail(t->data, t->size, 8, 8, &s, &info) == GFX_IMAGE_OK);
    CHECK(s.width <= 8 && s.height <= 8 && s.width >= 1 && s.height >= 1);
    CHECK(info.width == t->width && info.height == t->height);
    int64_t want_w = t->width >= t->height ? 8 : (t->width * 8 + t->height / 2) / t->height;
    CHECK(t->width < 8 || t->height < 8 || (s.width - want_w <= 1 && want_w - s.width <= 1));
    gfx_image_free(&s);
    if (t->frame_count > 0 && !check_gif_frames(t))
        return false;
    if (t->kind == TEST_JPEG && !check_jpeg_scaled(t))
        return false;
    return true;
}

static bool test_decoders(void)
{
    size_t before = heap_blocks();
    for (size_t i = 0; i < test_picture_count; i++)
        if (!check_picture(&test_pictures[i])) {
            printf("imgview selftest: picture \"%s\"\n", test_pictures[i].name);
            return false;
        }
    CHECK(heap_blocks() == before);
    printf("imgview selftest: %u pictures as the references say; JPEG within %d (mean %d.%02d), "
           "reduced sizes within %d (mean %d.%02d) of a shrunk reference\n",
           (unsigned)test_picture_count, worst_max, worst_mean / 100, worst_mean % 100,
           worst_scaled_max, worst_scaled_mean / 100, worst_scaled_mean % 100);
    /* Not pictures. */
    struct gfx_surface s;
    CHECK(gfx_image_decode("hello", 5, NULL, &s, NULL) == GFX_IMAGE_UNKNOWN);
    CHECK(s.pixels == NULL);
    CHECK(gfx_image_decode("", 0, NULL, &s, NULL) == GFX_IMAGE_UNKNOWN);
    CHECK(gfx_image_sniff("\x89PNG\r\n\x1a\n", 8) == GFX_FORMAT_PNG);
    CHECK(gfx_image_sniff("\xFF\xD8\xFF", 3) == GFX_FORMAT_JPEG);
    CHECK(gfx_image_sniff("GIF89a", 6) == GFX_FORMAT_GIF);
    return true;
}

/* -------------------------------------------------------- damaged files -- */

static void mutate(uint8_t *data, size_t *size, size_t original)
{
    switch (next_random() % 5) {
    case 0:                             /* cut short */
        *size = next_random() % original;
        break;
    case 1:                             /* a few random bytes */
        for (int k = 0; k < 1 + (int)(next_random() % 4); k++)
            data[next_random() % original] = (uint8_t)next_random();
        break;
    case 2:                             /* a run of junk */
        for (size_t k = next_random() % original, n = 0; k < original && n < 16; k++, n++)
            data[k] = (uint8_t)next_random();
        break;
    case 3:                             /* bit flips in the first bytes (headers) */
        for (int k = 0; k < 3; k++)
            data[next_random() % (original < 64 ? original : 64)] ^= (uint8_t)(1u << (next_random() % 8));
        break;
    default:                            /* huge or odd numbers in a header */
        for (int k = 0; k < 2; k++) {
            size_t at = next_random() % (original < 48 ? original : 48);
            data[at] = (next_random() & 1) ? 0xFF : 0x00;
        }
        break;
    }
}

static void decode_every_way(const uint8_t *data, size_t size, bool *any_ok)
{
    struct gfx_surface s;
    struct gfx_image_info info;
    if (gfx_image_info(data, size, &info) == GFX_IMAGE_OK)
        *any_ok = true;
    if (gfx_image_decode(data, size, NULL, &s, &info) == GFX_IMAGE_OK)
        gfx_image_free(&s);
    struct gfx_decode_options strict = { .strict = true };
    if (gfx_image_decode(data, size, &strict, &s, NULL) == GFX_IMAGE_OK)
        gfx_image_free(&s);
    struct gfx_decode_options scaled = { .scale_shift = 2 };
    if (gfx_image_decode(data, size, &scaled, &s, NULL) == GFX_IMAGE_OK)
        gfx_image_free(&s);
    if (gfx_image_thumbnail(data, size, 16, 16, &s, NULL) == GFX_IMAGE_OK)
        gfx_image_free(&s);
    struct gfx_exif exif;
    gfx_image_exif(data, size, &exif);
    struct gfx_gif g;
    if (gfx_gif_open(&g, data, size, NULL) == GFX_IMAGE_OK) {
        uint32_t delay;
        for (int k = 0; k < 8 && gfx_gif_next(&g, &delay) >= 0; k++)
            ;
        gfx_gif_close(&g);
    }
}

static bool test_damaged(void)
{
    size_t before = heap_blocks();
    uint8_t *copy = malloc(64 * 1024);
    CHECK(copy != NULL);
    unsigned tried = 0;
    for (size_t i = 0; i < test_picture_count; i++) {
        const struct test_picture *t = &test_pictures[i];
        if (t->size > 64 * 1024)
            continue;
        for (int m = 0; m < 40; m++) {
            memcpy(copy, t->data, t->size);
            size_t size = t->size;
            mutate(copy, &size, t->size);
            bool ok = false;
            decode_every_way(copy, size, &ok);
            tried++;
        }
    }
    /* Junk of every length. */
    for (size_t n = 0; n < 200; n++) {
        for (size_t k = 0; k < n; k++)
            copy[k] = (uint8_t)next_random();
        if (n >= 3 && (n % 4) == 0)
            memcpy(copy, "\xFF\xD8\xFF", 3);
        if (n >= 8 && (n % 4) == 1)
            memcpy(copy, "\x89PNG\r\n\x1a\n", 8);
        if (n >= 6 && (n % 4) == 2)
            memcpy(copy, "GIF89a", 6);
        bool ok = false;
        decode_every_way(copy, n, &ok);
        tried++;
    }
    free(copy);
    CHECK(heap_blocks() == before);
    printf("imgview selftest: %u damaged files decoded every way, nothing broke\n", tried);
    return true;
}

static bool test_out_of_memory(void)
{
    size_t before = heap_blocks();
    unsigned failures = 0;
    for (size_t i = 0; i < test_picture_count; i++) {
        const struct test_picture *t = &test_pictures[i];
        int r = GFX_IMAGE_NO_MEMORY;
        for (uint32_t n = 1; n < 400 && r == GFX_IMAGE_NO_MEMORY; n++) {
            struct gfx_surface s;
            gfx_image_fail_allocation(n);
            r = gfx_image_decode(t->data, t->size, NULL, &s, NULL);
            if (r == GFX_IMAGE_OK)
                gfx_image_free(&s);
            else
                failures++;
            CHECK(r == GFX_IMAGE_OK || r == GFX_IMAGE_NO_MEMORY);
            CHECK(r == GFX_IMAGE_OK || s.pixels == NULL);
        }
        gfx_image_fail_allocation(0);
        CHECK(r == GFX_IMAGE_OK);
        if (t->frame_count > 0) {
            for (uint32_t n = 1; n < 50; n++) {
                struct gfx_gif g;
                gfx_image_fail_allocation(n);
                if (gfx_gif_open(&g, t->data, t->size, NULL) == GFX_IMAGE_OK) {
                    uint32_t delay;
                    for (int k = 0; k < 4; k++)
                        gfx_gif_next(&g, &delay);
                    gfx_gif_close(&g);
                }
            }
            gfx_image_fail_allocation(0);
        }
    }
    CHECK(heap_blocks() == before);
    CHECK(failures >= test_picture_count);
    return true;
}

/* ------------------------------------------------------------ drawing -- */

static void fill_random(struct gfx_surface *s)
{
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            s->pixels[(size_t)y * s->stride + x] = 0xFF000000u | (next_random() & 0xFFFFFF);
}

#define MARK 0x12345678u

static void fill(struct gfx_surface *s, uint32_t c)
{
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            s->pixels[(size_t)y * s->stride + x] = c;
}

static bool check_turns(struct picture *p, const struct gfx_surface *src)
{
    struct gfx_surface screen, copy, oriented;
    CHECK(gfx_surface_alloc(&screen, 64, 64) == 0);
    for (int q = 0; q < 4; q++)
        for (int m = 0; m < 2; m++) {
            struct turn t = { (uint8_t)q, m != 0 };
            struct view v;
            view_init(&v, src->width, src->height, 64, 64);
            view_turn(&v, q, false);
            if (m) {
                /* Mirror first, then the quarters: start again that way. */
                view_init(&v, src->width, src->height, 64, 64);
                view_turn(&v, 0, true);
                view_turn(&v, q, false);
            }
            CHECK(v.turn.quarter == t.quarter && v.turn.mirror == t.mirror);
            CHECK(v.scale == 1.0);
            fill(&screen, MARK);
            render_picture(&screen, gfx_rect_make(0, 0, 64, 64), p, &v, RENDER_SMOOTH);
            double bx, by, bw, bh;
            view_picture_box(&v, &bx, &by, &bw, &bh);
            CHECK(picture_turned_copy(p, 0, t, &copy) == 0);
            CHECK(copy.width == (int32_t)bw && copy.height == (int32_t)bh);
            int32_t ow = (q & 1) ? src->height : src->width, oh = (q & 1) ? src->width : src->height;
            CHECK(gfx_surface_alloc(&oriented, ow, oh) == 0);
            gfx_image_orient(&oriented, src, turn_orientation(t));
            for (int32_t y = 0; y < copy.height; y++)
                for (int32_t x = 0; x < copy.width; x++) {
                    uint32_t a = copy.pixels[(size_t)y * copy.stride + x];
                    uint32_t b = oriented.pixels[(size_t)y * oriented.stride + x];
                    uint32_t c = screen.pixels[(size_t)(y + (int32_t)by) * screen.stride +
                                               x + (int32_t)bx];
                    if (a != b || a != c)
                        printf("imgview selftest: turn %d%s differs at %d,%d\n", q,
                               m ? " mirrored" : "", (int)x, (int)y);
                    CHECK(a == b && a == c);
                }
            gfx_surface_free(&copy);
            gfx_surface_free(&oriented);
        }
    gfx_surface_free(&screen);
    return true;
}

static bool test_exact_and_turns(void)
{
    struct gfx_surface src, screen;
    CHECK(gfx_surface_alloc(&src, 40, 30) == 0);
    fill_random(&src);
    const uint32_t *rows[30];
    struct picture p;
    picture_from_surface(&p, &src, rows);
    /* 100 %, in a window just as big: every pixel exactly. */
    struct view v;
    view_init(&v, 40, 30, 40, 30);
    CHECK(v.fitted && v.scale == 1.0);
    CHECK(gfx_surface_alloc(&screen, 40, 30) == 0);
    render_picture(&screen, gfx_rect_make(0, 0, 40, 30), &p, &v, RENDER_SMOOTH);
    for (int32_t y = 0; y < 30; y++)
        CHECK(memcmp(screen.pixels + (size_t)y * screen.stride,
                     src.pixels + (size_t)y * src.stride, 40 * 4) == 0);
    gfx_surface_free(&screen);
    bool ok = check_turns(&p, &src);
    gfx_surface_free(&src);
    return ok;
}

static bool test_filtering(void)
{
    /* A solid colour stays that colour at any zoom. */
    struct gfx_surface src, screen;
    CHECK(gfx_surface_alloc(&src, 37, 23) == 0);
    fill(&src, 0xFF336699u);
    const uint32_t *rows[256];
    struct picture p;
    picture_from_surface(&p, &src, rows);
    CHECK(gfx_surface_alloc(&screen, 100, 80) == 0);
    static const double scales[] = { 0.37, 0.8, 1.6, 2.37, 5.0 };
    for (size_t k = 0; k < sizeof scales / sizeof scales[0]; k++) {
        struct view v;
        view_init(&v, 37, 23, 100, 80);
        view_zoom_at(&v, scales[k], 50, 40);
        fill(&screen, MARK);
        render_picture(&screen, gfx_rect_make(0, 0, 100, 80), &p, &v, RENDER_SMOOTH);
        double bx, by, bw, bh;
        view_picture_box(&v, &bx, &by, &bw, &bh);
        for (int32_t y = (int32_t)by + 1; y < (int32_t)(by + bh) - 1; y++)
            for (int32_t x = (int32_t)bx + 1; x < (int32_t)(bx + bw) - 1; x++)
                if (x >= 0 && x < 100 && y >= 0 && y < 80)
                    CHECK(screen.pixels[(size_t)y * screen.stride + x] == 0xFF336699u);
    }
    gfx_surface_free(&src);
    /* Black | white: smooth in between below 300 %, hard edges above. */
    CHECK(gfx_surface_alloc(&src, 2, 1) == 0);
    src.pixels[0] = 0xFF000000u;
    src.pixels[1] = 0xFFFFFFFFu;
    picture_from_surface(&p, &src, rows);
    for (int pass = 0; pass < 2; pass++) {
        struct view v;
        view_init(&v, 2, 1, 100, 80);
        view_zoom_at(&v, pass == 0 ? 20.0 : 2.5, 50, 40);
        double s = v.scale;
        CHECK(pass == 1 || s == 20.0);
        fill(&screen, MARK);
        render_picture(&screen, gfx_rect_make(0, 0, 100, 80), &p, &v, RENDER_SMOOTH);
        int greys = 0;
        for (int32_t x = 0; x < 100; x++) {
            uint32_t c = screen.pixels[(size_t)40 * screen.stride + x];
            if (c != MARK && c != 0xFF000000u && c != 0xFFFFFFFFu)
                greys++;
        }
        CHECK(pass == 0 ? greys == 0 : greys >= 1);
    }
    gfx_surface_free(&src);
    gfx_surface_free(&screen);
    return true;
}

static bool test_mipmaps(void)
{
    /* A 1-pixel black and white checkerboard at 25 %: should be even grey
     * (the mipmap averages it), not a shimmering pattern of samples. */
    struct gfx_surface level[8], screen;
    const uint32_t **rows = malloc(512 * sizeof *rows);
    CHECK(rows != NULL);
    CHECK(gfx_surface_alloc(&level[0], 256, 256) == 0);
    for (int32_t y = 0; y < 256; y++)
        for (int32_t x = 0; x < 256; x++)
            level[0].pixels[(size_t)y * level[0].stride + x] = ((x ^ y) & 1) ? 0xFFFFFFFFu : 0xFF000000u;
    struct picture p;
    memset(&p, 0, sizeof p);
    int n = 1, used = 0;
    while (n < 8 && level[n - 1].width > 32) {
        CHECK(gfx_surface_alloc(&level[n], (level[n - 1].width + 1) / 2,
                                (level[n - 1].height + 1) / 2) == 0);
        gfx_image_half(&level[n], &level[n - 1]);
        n++;
    }
    for (int l = 0; l < n; l++) {
        p.level[l].width = level[l].width;
        p.level[l].height = level[l].height;
        p.level[l].rows = rows + used;
        for (int32_t y = 0; y < level[l].height; y++)
            rows[used++] = level[l].pixels + (size_t)y * level[l].stride;
    }
    p.level_count = n;
    CHECK(render_level_for(&p, 1.0) == 0);
    CHECK(render_level_for(&p, 0.5) == 1);
    CHECK(render_level_for(&p, 0.3) == 1);
    CHECK(render_level_for(&p, 0.25) == 2);
    CHECK(render_level_for(&p, 0.001) == n - 1);
    CHECK(gfx_surface_alloc(&screen, 64, 64) == 0);
    struct view v;
    view_init(&v, 256, 256, 64, 64);
    CHECK(v.scale == 0.25);
    render_picture(&screen, gfx_rect_make(0, 0, 64, 64), &p, &v, RENDER_SMOOTH);
    for (int32_t y = 2; y < 62; y++)
        for (int32_t x = 2; x < 62; x++) {
            uint32_t g = screen.pixels[(size_t)y * screen.stride + x] & 0xFF;
            CHECK(g >= 0x70 && g <= 0x90);
        }
    for (int l = 0; l < n; l++)
        gfx_surface_free(&level[l]);
    gfx_surface_free(&screen);
    free(rows);
    return true;
}

/* --------------------------------------------------------------- view -- */

static bool near(double a, double b)
{
    return a - b < 1e-6 && b - a < 1e-6;
}

static bool test_view(void)
{
    struct view v;
    view_init(&v, 4000, 3000, 800, 600);
    CHECK(v.fitted && near(v.scale, 0.2) && near(view_fit_scale(&v), 0.2));
    CHECK(view_all_visible(&v));
    view_init(&v, 100, 50, 800, 600);
    CHECK(near(v.scale, 1.0));              /* small pictures aren't enlarged */
    /* Zooming keeps the point under the mouse in place. */
    view_init(&v, 4000, 3000, 800, 600);
    view_zoom_at(&v, 0.8, 400, 300);
    double ax, ay, bx2, by2;
    view_to_picture(&v, 300, 250, &ax, &ay);
    view_zoom_at(&v, 1.6, 300, 250);
    view_to_picture(&v, 300, 250, &bx2, &by2);
    CHECK(near(ax, bx2) && near(ay, by2));
    CHECK(!v.fitted && !view_all_visible(&v));
    /* Panning stops at the edges: the picture always covers the area. */
    view_pan(&v, 1e7, 1e7);
    double x, y, w, h;
    view_picture_box(&v, &x, &y, &w, &h);
    CHECK(x <= 0.0001 && y <= 0.0001 && x + w >= 799.999 && y + h >= 599.999);
    view_pan(&v, -1e7, -1e7);
    view_picture_box(&v, &x, &y, &w, &h);
    CHECK(x <= 0.0001 && y <= 0.0001 && x + w >= 799.999 && y + h >= 599.999);
    /* Limits; back to the fit is "fitted" again. */
    view_zoom_at(&v, 1000.0, 10, 10);
    CHECK(near(v.scale, VIEW_SCALE_MAX));
    view_zoom_at(&v, 0.00001, 10, 10);
    CHECK(near(v.scale, view_min_scale(&v)));
    view_zoom_at(&v, view_fit_scale(&v), 123, 45);
    CHECK(v.fitted);
    view_resize(&v, 400, 300);
    CHECK(v.fitted && near(v.scale, 0.1));
    /* Turning a quarter swaps the shown size and refits. */
    view_turn(&v, 1, false);
    view_shown_size(&v, &w, &h);
    CHECK(near(w, 3000) && near(h, 4000) && near(v.scale, 0.075));
    view_turn(&v, 3, false);
    CHECK(turn_is_none(v.turn));
    view_turn(&v, 0, true);
    view_turn(&v, 0, true);
    CHECK(turn_is_none(v.turn));
    /* Turns compose, and all eight are different orientations. */
    bool seen[9] = { false };
    for (int q = 0; q < 4; q++)
        for (int m = 0; m < 2; m++) {
            struct turn t = { (uint8_t)q, m != 0 };
            int o = turn_orientation(t);
            CHECK(o >= 1 && o <= 8 && !seen[o]);
            seen[o] = true;
            struct turn back = t.mirror ? t : (struct turn){ (uint8_t)((4 - q) & 3), false };
            CHECK(turn_is_none(turn_then(t, back)));
        }
    struct turn a = { 1, false }, b = { 0, true }, c = turn_then(a, b);
    CHECK(c.mirror && c.quarter == 3);      /* turn then mirror = mirror then turn back */
    /* The slider: there and back. */
    view_init(&v, 4000, 3000, 800, 600);
    for (uint32_t pm = 0; pm <= 1000; pm += 50) {
        uint32_t back = view_scale_to_permille(&v, view_permille_to_scale(&v, pm));
        CHECK(back + 1 >= pm && back <= pm + 1);
    }
    CHECK(view_permille_to_scale(&v, 1000) <= VIEW_SCALE_MAX + 1e-9);
    /* Zoom steps land on 100 % exactly. */
    bool hit = false;
    for (int k = 0; k < 20 && !hit; k++) {
        double next = view_step_scale(&v, 1);
        CHECK(next > v.scale);
        view_zoom_at(&v, next, 400, 300);
        hit = v.scale == 1.0;
    }
    CHECK(hit);
    for (int k = 0; k < 40; k++)
        view_zoom_at(&v, view_step_scale(&v, -1), 400, 300);
    CHECK(near(v.scale, view_min_scale(&v)));
    return true;
}

/* ------------------------------------------------------------- folder -- */

static const char *const folder_files[] = {
    "IMG 10.jpg", "img 2.PNG", "notes.txt", "a.gif", "Z.Gif", "b.bmp", "c.jpeg", "IMG 9.jpg",
    "noext",
};

static bool test_folder(void)
{
    for (size_t i = 0; i < sizeof folder_files / sizeof folder_files[0]; i++) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, TEST_DIR "/f/%s", folder_files[i]);
        CHECK(write_file(path, "x", 1));
    }
    CHECK(photo_extension("a.JPG") && photo_extension("b.jpeg") && photo_extension("c.Gif"));
    CHECK(!photo_extension("notes.txt") && !photo_extension("png") && !photo_extension(".png.txt"));
    CHECK(photo_name_compare("IMG 9.jpg", "IMG 10.jpg") < 0);
    CHECK(photo_name_compare("a", "a") == 0);
    struct folder f = { 0 };
    CHECK(folder_read(&f, TEST_DIR "/f") == 0);
    CHECK(f.count == 7);
    for (int i = 1; i < f.count; i++)
        CHECK(photo_name_compare(f.names[i - 1], f.names[i]) < 0);
    int i9 = folder_find(&f, "IMG 9.jpg"), i10 = folder_find(&f, "IMG 10.jpg");
    CHECK(i9 >= 0 && i10 == i9 + 1);
    CHECK(folder_find(&f, "notes.txt") < 0);
    char path[FILE_PATH_MAX];
    folder_path(&f, i9, path, sizeof path);
    CHECK(strcmp(path, TEST_DIR "/f/IMG 9.jpg") == 0);
    CHECK(strcmp(path_name(path), "IMG 9.jpg") == 0);
    char dir[FILE_PATH_MAX];
    const char *name;
    CHECK(path_split(path, dir, sizeof dir, &name) && strcmp(dir, TEST_DIR "/f") == 0 &&
          strcmp(name, "IMG 9.jpg") == 0);
    folder_remove(&f, i9);
    CHECK(f.count == 6 && folder_find(&f, "IMG 9.jpg") < 0);
    int at = folder_insert(&f, "IMG 9.jpg");
    CHECK(at == i9 && f.count == 7);
    for (int i = 1; i < f.count; i++)
        CHECK(photo_name_compare(f.names[i - 1], f.names[i]) < 0);
    CHECK(!f.truncated && f.read_error == 0);
    /* The re-scan (audit 18 M7, K1886): nothing changed says 0 and keeps
     * nothing; a new picture, one gone or one rewritten says 1. */
    struct folder fresh;
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 0 && fresh.count == 0);
    CHECK(write_file(TEST_DIR "/f/new one.png", "xy", 2));
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 1 && fresh.count == 8 &&
          folder_find(&fresh, "new one.png") >= 0);
    folder_free(&f);
    f = fresh;
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 0);
    CHECK(write_file(TEST_DIR "/f/new one.png", "xyz", 3));      /* rewritten */
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 1 && fresh.count == 8);
    folder_free(&fresh);
    file_delete(TEST_DIR "/f/new one.png");
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 1 && fresh.count == 7);
    folder_free(&fresh);
    /* More pictures than are listed (audit 18 L6, K1887): the first ones
     * and the mark that says so; a re-scan sees the same cut list. */
    folder_max_files = 4;
    CHECK(folder_read(&f, TEST_DIR "/f") == 0 && f.count == 4 && f.truncated);
    CHECK(folder_rescan(&f, &fresh, PHOTO_SORT_NAME, false) == 0);
    folder_max_files = 7;
    CHECK(folder_read(&f, TEST_DIR "/f") == 0 && f.count == 7 && !f.truncated);
    folder_max_files = FOLDER_MAX_FILES;
    folder_free(&f);
    CHECK(folder_read(&f, TEST_DIR "/no such folder") < 0);
    CHECK(folder_rescan(&(struct folder){ .path = TEST_DIR "/no such folder" }, &fresh,
                        PHOTO_SORT_NAME, false) < 0 && fresh.count == 0);
    for (size_t i = 0; i < sizeof folder_files / sizeof folder_files[0]; i++) {
        snprintf(path, sizeof path, TEST_DIR "/f/%s", folder_files[i]);
        file_delete(path);
    }
    dir_delete(TEST_DIR "/f");
    /* Navigation. */
    CHECK(nav_step(0, 5, 1, false) == 1);
    CHECK(nav_step(4, 5, 1, false) == -1);
    CHECK(nav_step(4, 5, 1, true) == 0);
    CHECK(nav_step(0, 5, -1, true) == 4);
    CHECK(nav_step(0, 5, -1, false) == -1);
    CHECK(nav_step(2, 5, -12, true) == 0);
    CHECK(nav_step(0, 0, 1, true) == -1);
    CHECK(nav_step(0, 1, 1, true) == 0);
    return true;
}

/* -------------------------------------------------------------- cache -- */

static uint64_t ten_bytes(void *ctx, int index)
{
    (void)ctx;
    (void)index;
    return 10;
}

static uint64_t index_bytes(void *ctx, int index)
{
    (void)ctx;
    return (uint64_t)(index + 1) * 100;
}

static bool same_list(const int *a, int n, const int *b, int m)
{
    if (n != m)
        return false;
    for (int i = 0; i < n; i++)
        if (a[i] != b[i])
            return false;
    return true;
}

static bool test_cache_plan(void)
{
    int out[8];
    int n = cache_plan(0, 10, true, 100, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 0, 1, 9, 2, 8 }, 5));
    n = cache_plan(0, 10, false, 100, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 0, 1, 2 }, 3));
    n = cache_plan(5, 10, false, 25, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 5, 6 }, 2));
    n = cache_plan(5, 10, false, 5, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 5 }, 1));     /* the shown one always */
    n = cache_plan(0, 1, true, 100, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 0 }, 1));
    n = cache_plan(0, 2, true, 100, ten_bytes, NULL, out, 8);
    CHECK(same_list(out, n, (int[]){ 0, 1 }, 2));   /* +1 and -1 are the same */
    n = cache_plan(3, 10, true, 100, ten_bytes, NULL, out, 2);
    CHECK(n == 2);
    CHECK(cache_plan(-1, 10, true, 100, ten_bytes, NULL, out, 8) == 0);
    CHECK(cache_plan(0, 0, true, 100, ten_bytes, NULL, out, 8) == 0);
    /* Never over the budget (beyond the shown picture). */
    for (int cur = 0; cur < 10; cur++)
        for (uint64_t budget = 0; budget < 4000; budget += 150) {
            n = cache_plan(cur, 10, cur & 1, budget, index_bytes, NULL, out, 8);
            CHECK(n >= 1 && out[0] == cur);
            uint64_t sum = 0;
            for (int i = 0; i < n; i++)
                sum += index_bytes(NULL, out[i]);
            CHECK(n == 1 || sum <= budget);
        }
    return true;
}

static bool check_layout(int32_t w, int32_t h)
{
    struct layout lay;
    CHECK(layout_make(w, h, true, &lay));
    CHECK(lay.level_count >= 1 && lay.level_count <= PICTURE_LEVELS);
    CHECK(lay.block_count >= 1 && lay.block_count <= LAYOUT_MAX_BLOCKS);
    uint64_t total = 0;
    for (int b = 0; b < lay.block_count; b++) {
        CHECK(lay.block_bytes[b] <= (64ull << 20));
        total += lay.block_bytes[b];
    }
    CHECK(total == lay.total);
    CHECK(lay.block_bytes[0] >= RESULT_HEADER_BYTES);
    /* Fake block addresses far apart: every row must lie inside its block,
     * and rows of all levels must not overlap. */
    void *blocks[LAYOUT_MAX_BLOCKS];
    for (int b = 0; b < LAYOUT_MAX_BLOCKS; b++)
        blocks[b] = (void *)((uintptr_t)(b + 1) << 36);
    uint64_t pixels = 0;
    for (int l = 0; l < lay.level_count; l++) {
        const struct layout_level *lv = &lay.level[l];
        if (l > 0)
            CHECK(lv->width == (lay.level[l - 1].width + 1) / 2 &&
                  lv->height == (lay.level[l - 1].height + 1) / 2);
        pixels += (uint64_t)lv->width * lv->height;
        int32_t probe[3] = { 0, lv->height / 2, lv->height - 1 };
        for (int k = 0; k < 3; k++) {
            uintptr_t row = (uintptr_t)layout_row(&lay, blocks, l, probe[k]);
            int b = (int)(row >> 36) - 1;
            CHECK(b >= 0 && b < lay.block_count);
            uint64_t offset = row - (uintptr_t)blocks[b];
            CHECK(offset + (uint64_t)lv->width * 4 <= lay.block_bytes[b]);
            CHECK(b != 0 || offset >= RESULT_HEADER_BYTES);
            CHECK(offset % 4 == 0);
        }
    }
    CHECK(pixels * 4 + RESULT_HEADER_BYTES == lay.total);
    CHECK(lay.level[lay.level_count - 1].width <= 32 ||
          lay.level[lay.level_count - 1].height <= 32 || lay.level_count == PICTURE_LEVELS);
    return true;
}

static bool test_layout(void)
{
    static const int32_t sizes[][2] = { { 1, 1 }, { 33, 1 }, { 100, 100 }, { 640, 480 },
                                        { 4000, 3000 }, { 8192, 4096 }, { 1, 8192 },
                                        { 8192, 1 }, { 5792, 5792 } };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        if (!check_layout(sizes[i][0], sizes[i][1])) {
            printf("imgview selftest: layout %dx%d\n", (int)sizes[i][0], (int)sizes[i][1]);
            return false;
        }
    struct layout lay;
    CHECK(!layout_make(0, 10, true, &lay));
    CHECK(!layout_make(8193, 10, true, &lay));
    CHECK(!layout_make(8192, 8192, true, &lay));    /* over 32 megapixels */
    CHECK(!layout_make(-5, -5, true, &lay));
    CHECK(layout_make(100, 100, false, &lay) && lay.level_count == 1 &&
          lay.total == RESULT_HEADER_BYTES + 100 * 100 * 4);
    return true;
}

/* ------------------------------------------------- the helpers, for real -- */

static int find_test(const char *name)
{
    for (size_t i = 0; i < test_picture_count; i++)
        if (strcmp(test_pictures[i].name, name) == 0)
            return (int)i;
    return -1;
}

/* Run the loader until `done` says so (or `ms` pass). */
static bool pump(bool (*done)(void *), void *ctx, uint64_t ms)
{
    uint64_t end = uptime_ms() + ms;
    while (!done(ctx)) {
        uint64_t now = uptime_ms();
        if (now >= end)
            return false;
        loader_poll();
        if (done(ctx))
            return true;
        int handles[8];
        size_t n = loader_wait_handles(handles, 8);
        struct handle_wait w[8];
        for (size_t i = 0; i < n; i++) {
            w[i].handle = handles[i];
            w[i].wanted = HANDLE_READABLE;
            w[i].ready = 0;
            w[i].reserved = 0;
        }
        uint64_t tick = loader_tick(), wait = end - now;
        if (wait > 50)
            wait = 50;
        if (tick < wait)
            wait = tick;
        if (n > 0)
            handle_wait(w, n, wait);
    }
    return true;
}

static bool entry_settled(void *ctx)
{
    const struct cache_entry *e = loader_entry(*(int *)ctx);
    return e != NULL && (e->state == ENTRY_READY || e->state == ENTRY_FAILED);
}

static bool thumbs_settled(void *ctx)
{
    int count = *(int *)ctx;
    for (int i = 0; i < count; i++)
        if (loader_thumb(i, 0) == NULL && !loader_thumb_failed(i))
            return false;
    return true;
}

static bool show(struct folder *f, int index)
{
    loader_set_current(index, 800, 600);
    if (!pump(entry_settled, &index, 30000)) {
        printf("imgview selftest: %s did not load in time\n", f->names[index]);
        return false;
    }
    return true;
}

/* The ready picture's level 0 equals a direct decode of the same data. */
static bool same_as_direct(const struct cache_entry *e, const uint8_t *data, size_t size)
{
    struct gfx_surface s;
    CHECK(gfx_image_decode(data, size, NULL, &s, NULL) == GFX_IMAGE_OK);
    CHECK(e->picture.level[0].width == s.width && e->picture.level[0].height == s.height);
    for (int32_t y = 0; y < s.height; y++)
        CHECK(memcmp(e->picture.level[0].rows[y], s.pixels + (size_t)y * s.stride,
                     (size_t)s.width * 4) == 0);
    gfx_image_free(&s);
    return true;
}

struct helper_files {
    uint8_t *big;
    size_t   big_size;
};

static bool write_helper_files(struct helper_files *hf)
{
    int png = find_test("png rgba 8-bit"), jpg = find_test("jpeg EXIF orientation 6"),
        gif = find_test("gif animation");
    CHECK(png >= 0 && jpg >= 0 && gif >= 0);
    CHECK(write_file(TEST_DIR "/h/1 small.png", test_pictures[png].data, test_pictures[png].size));
    CHECK(write_file(TEST_DIR "/h/2 turned.jpg", test_pictures[jpg].data, test_pictures[jpg].size));
    CHECK(write_file(TEST_DIR "/h/3 moving.gif", test_pictures[gif].data, test_pictures[gif].size));
    CHECK(write_file(TEST_DIR "/h/4 junk.png", "this is not a picture at all", 28));
    CHECK(write_file(TEST_DIR "/h/5 gone.jpg", "x", 1));
    /* A photo big enough for mipmaps (and for a preview). */
    struct gfx_surface photo;
    CHECK(gfx_surface_alloc(&photo, 1200, 900) == 0);
    synth_photo(&photo, 7);
    size_t cap = (size_t)photo.width * photo.height * 3;
    hf->big = memory_map(cap, NULL);
    CHECK(hf->big != NULL);
    hf->big_size = synth_jpeg(&photo, hf->big, cap);
    gfx_surface_free(&photo);
    CHECK(hf->big_size > 0);
    CHECK(write_file(TEST_DIR "/h/6 photo.jpg", hf->big, hf->big_size));
    return true;
}

static bool check_helper_pictures(struct folder *f, const struct helper_files *hf)
{
    /* Ready, and the same pixels as decoding here. */
    CHECK(show(f, 0));
    const struct cache_entry *e = loader_entry(0);
    int png = find_test("png rgba 8-bit");
    CHECK(e->state == ENTRY_READY && e->picture.has_alpha);
    CHECK(same_as_direct(e, test_pictures[png].data, test_pictures[png].size));
    CHECK(show(f, 1));
    e = loader_entry(1);
    int jpg = find_test("jpeg EXIF orientation 6");
    CHECK(e->state == ENTRY_READY && e->picture.info.orientation == 6);
    CHECK(e->picture.level[0].width == 20 && e->picture.level[0].height == 30);
    CHECK(same_as_direct(e, test_pictures[jpg].data, test_pictures[jpg].size));
    CHECK(show(f, 5));
    e = loader_entry(5);
    CHECK(e->state == ENTRY_READY && e->picture.level_count >= 5 && !e->picture.has_alpha);
    CHECK(same_as_direct(e, hf->big, hf->big_size));
    /* Each mipmap level is half the one before (and averages it). */
    for (int l = 1; l < e->picture.level_count; l++) {
        const struct level *a = &e->picture.level[l - 1], *b = &e->picture.level[l];
        CHECK(b->width == (a->width + 1) / 2 && b->height == (a->height + 1) / 2);
        uint32_t p = b->rows[b->height / 2][b->width / 2], q = a->rows[b->height / 2 * 2][b->width / 2 * 2];
        int d = (int)(p >> 8 & 0xFF) - (int)(q >> 8 & 0xFF);
        CHECK(d > -64 && d < 64);
    }
    /* Junk and a vanished file: failures that say why. */
    CHECK(show(f, 3));
    CHECK(loader_entry(3)->state == ENTRY_FAILED && loader_entry(3)->status == GFX_IMAGE_UNKNOWN);
    CHECK(show(f, 4));
    CHECK(loader_entry(4)->state == ENTRY_FAILED && STATUS_IS_FILE(loader_entry(4)->status));
    char sentence[200];
    describe_failure("5 gone.jpg", loader_entry(4)->status, 0, sentence, sizeof sentence);
    CHECK(strlen(sentence) > 10);
    return true;
}

/* A helper that dies in the middle of a picture (its process ended from
 * outside, as a crash would): the loader notices without being told, the
 * picture either says it can't be shown or is decoded again by a new
 * helper, and the next picture loads as usual. */
static bool dying_helper(struct folder *f)
{
    int photo = 5, small = 0;
    int spawns = loader_spawn_count();
    loader_forget(photo);
    loader_set_current(photo, 800, 600);
    CHECK(loader_kill_helpers() >= 1);
    CHECK(pump(entry_settled, &photo, 30000));
    const struct cache_entry *e = loader_entry(photo);
    CHECK(e->state == ENTRY_READY || (e->state == ENTRY_FAILED && loader_status_crashed(e->status)));
    char text[400];
    if (e->state == ENTRY_FAILED) {
        describe_failure(f->names[photo], e->status, e->format, text, sizeof text);
        CHECK(text[0] != '\0');
    }
    loader_forget(small);
    CHECK(show(f, small));
    CHECK(loader_entry(small)->state == ENTRY_READY);
    CHECK(loader_spawn_count() > spawns);
    return true;
}

/* A decode still wanted but past its deadline (audit 18 M3, K1882): the
 * picture fails with "took too long" and its helper is replaced; then the
 * next picture loads as usual. (The self-test's deadline is 1 ms, so the
 * big photo can't make it; a real one comes from the file and pixels.) */
static bool too_slow_helper(struct folder *f)
{
    int photo = 5, small = 0;
    int spawns = loader_spawn_count();
    loader_forget(photo);
    loader_test_deadline_ms = 1;
    loader_set_current(photo, 800, 600);
    bool settled = pump(entry_settled, &photo, 30000);
    loader_test_deadline_ms = 0;
    CHECK(settled);
    const struct cache_entry *e = loader_entry(photo);
    CHECK(e->state == ENTRY_FAILED && loader_status_too_slow(e->status));
    char text[400];
    describe_failure(f->names[photo], e->status, e->format, text, sizeof text);
    CHECK(strstr(text, "too long") != NULL);
    loader_forget(small);
    CHECK(show(f, small));
    CHECK(loader_entry(small)->state == ENTRY_READY);
    CHECK(loader_spawn_count() > spawns);
    return true;
}

/* A camera's JPEG: a w x h photo of one colour with, in its EXIF, an
 * orientation and a small sw x sh JPEG of another colour in IFD1 (the
 * preview cameras embed). The bytes into out (memory_map'd); the size. */
static size_t camera_jpeg(int32_t w, int32_t h, uint32_t colour, int32_t sw, int32_t sh,
                          uint32_t small_colour, int orientation, uint8_t **out)
{
    struct gfx_surface big, small;
    if (gfx_surface_alloc(&big, w, h) != 0)
        return 0;
    if (gfx_surface_alloc(&small, sw, sh) != 0) {
        gfx_surface_free(&big);
        return 0;
    }
    fill(&big, colour);
    fill(&small, small_colour);
    size_t cap = (size_t)w * h * 3 + (size_t)sw * sh * 3 + 4096;
    uint8_t *main_jpeg = memory_map(cap, NULL), *small_jpeg = memory_map(cap, NULL);
    *out = memory_map(cap * 2, NULL);
    size_t main_size = main_jpeg ? synth_jpeg(&big, main_jpeg, cap) : 0;
    size_t small_size = small_jpeg ? synth_jpeg(&small, small_jpeg, cap) : 0;
    gfx_surface_free(&big);
    gfx_surface_free(&small);
    size_t n = 0;
    if (*out != NULL && main_size > 2 && small_size > 0 && small_size < 60000) {
        /* TIFF, little-endian: IFD0 at 8 (orientation), IFD1 at 26
         * (where and how long), the small JPEG at 56. */
        uint8_t tiff[56] = { 'I', 'I', 42, 0, 8, 0, 0, 0,
                             1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, (uint8_t)orientation, 0, 0, 0,
                             26, 0, 0, 0,
                             2, 0, 0x01, 0x02, 4, 0, 1, 0, 0, 0, 56, 0, 0, 0,
                             0x02, 0x02, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0,
                             0, 0, 0, 0 };
        tiff[48] = (uint8_t)small_size;
        tiff[49] = (uint8_t)(small_size >> 8);
        size_t app1 = 2 + 6 + sizeof tiff + small_size;
        uint8_t *o = *out;
        o[n++] = 0xFF; o[n++] = 0xD8; o[n++] = 0xFF; o[n++] = 0xE1;
        o[n++] = (uint8_t)(app1 >> 8); o[n++] = (uint8_t)app1;
        memcpy(o + n, "Exif\0\0", 6); n += 6;
        memcpy(o + n, tiff, sizeof tiff); n += sizeof tiff;
        memcpy(o + n, small_jpeg, small_size); n += small_size;
        memcpy(o + n, main_jpeg + 2, main_size - 2); n += main_size - 2;
    }
    if (main_jpeg) memory_unmap(main_jpeg);
    if (small_jpeg) memory_unmap(small_jpeg);
    return n;
}

static bool blue_in_the_middle(const struct gfx_surface *t)
{
    uint32_t p = t->pixels[(size_t)(t->height / 2) * t->stride + t->width / 2];
    return (p & 0xFF) > 200 && ((p >> 16) & 0xFF) < 60;
}

/* Thumbnails come from the camera's embedded preview when it is big
 * enough and has the photo's shape (audit 18 M7, K1885): blue here means
 * it was used, red that the photo itself was decoded. */
static bool test_embedded_thumbnails(void)
{
    static const struct {
        const char *name;
        int32_t sw, sh;
        int orientation;
        bool embedded;
        int32_t tw, th;
    } cases[] = {
        { "1 camera.jpg", 160, 120, 1, true, 160, 120 },
        { "2 tiny preview.jpg", 40, 30, 1, false, 160, 120 },
        { "3 turned.jpg", 160, 120, 6, true, 120, 160 },
        { "4 padded.jpg", 160, 160, 1, false, 160, 120 },
    };
    enum { CASES = sizeof cases / sizeof cases[0] };
    dir_create(TEST_DIR "/e");
    for (int i = 0; i < CASES; i++) {
        uint8_t *bytes = NULL;
        size_t n = camera_jpeg(800, 600, 0xFFFF0000u, cases[i].sw, cases[i].sh, 0xFF0000FFu,
                               cases[i].orientation, &bytes);
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, TEST_DIR "/e/%s", cases[i].name);
        bool written = n > 0 && write_file(path, bytes, n);
        if (bytes != NULL)
            memory_unmap(bytes);
        CHECK(written);
    }
    size_t before = heap_blocks();
    struct folder f = { 0 };
    CHECK(folder_read(&f, TEST_DIR "/e") == 0 && f.count == CASES);
    loader_init("imgview-selftest");
    loader_set_folder(&f);
    loader_thumbs_visible(0, f.count - 1);
    int count = f.count;
    bool ok = pump(thumbs_settled, &count, 30000);
    for (int i = 0; ok && i < CASES; i++) {
        const struct gfx_surface *t = loader_thumb(i, 0);
        ok = t != NULL && t->width == cases[i].tw && t->height == cases[i].th &&
             blue_in_the_middle(t) == cases[i].embedded;
        if (!ok)
            printf("imgview selftest: thumbnail of \"%s\" %dx%d, %s\n", cases[i].name,
                   t ? t->width : 0, t ? t->height : 0,
                   t && blue_in_the_middle(t) ? "the embedded one" : "not the embedded one");
    }
    loader_shutdown();
    folder_free(&f);
    for (int i = 0; i < CASES; i++) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, TEST_DIR "/e/%s", cases[i].name);
        file_delete(path);
    }
    dir_delete(TEST_DIR "/e");
    CHECK(ok);
    CHECK(heap_blocks() == before);
    return true;
}

static bool test_helpers(void)
{
    struct helper_files hf = { 0 };
    bool ok = write_helper_files(&hf);
    if (!ok)
        return false;
    size_t before = heap_blocks();
    struct folder f = { 0 };
    CHECK(folder_read(&f, TEST_DIR "/h") == 0);
    CHECK(f.count == 6);
    file_delete(TEST_DIR "/h/5 gone.jpg");   /* listed, then gone */
    prefs.wrap = true;
    loader_init("imgview-selftest");
    loader_set_folder(&f);
    ok = check_helper_pictures(&f, &hf);
    if (ok) {
        /* Neighbours are preloaded (the shown one is 5: 4 failed, 0 next). */
        uint64_t pictures, thumbs, budget;
        int zero = 0;
        ok = pump(entry_settled, &zero, 20000);
        loader_memory(&pictures, &thumbs, &budget);
        if (ok)
            ok = pictures <= budget && budget >= (24ull << 20);
        /* Thumbnails for everything visible. */
        loader_thumbs_visible(0, f.count - 1);
        int count = f.count;
        if (ok)
            ok = pump(thumbs_settled, &count, 30000);
        for (int i = 0; ok && i < f.count; i++) {
            const struct gfx_surface *t = loader_thumb(i, 0);
            bool should_fail = i == 3 || i == 4;
            ok = should_fail ? loader_thumb_failed(i)
                             : t != NULL && t->width >= 1 && t->height >= 1 &&
                                   t->width <= THUMB_SIZE && t->height <= THUMB_SIZE;
        }
        if (!ok)
            printf("imgview selftest: preloading or thumbnails went wrong\n");
        int spawns = loader_spawn_count();
        ok = ok && spawns >= 1 && spawns <= 2;
        if (ok)
            ok = dying_helper(&f);
        if (ok)
            ok = too_slow_helper(&f);
    }
    loader_shutdown();
    folder_free(&f);
    memory_unmap(hf.big);
    for (int i = 1; i <= 6; i++) {
        static const char *const names[] = { "", "1 small.png", "2 turned.jpg", "3 moving.gif",
                                             "4 junk.png", "5 gone.jpg", "6 photo.jpg" };
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, TEST_DIR "/h/%s", names[i]);
        file_delete(path);
    }
    dir_delete(TEST_DIR "/h");
    CHECK(ok);
    CHECK(heap_blocks() == before);
    return true;
}

/* -------------------------------------------------------------- odds -- */

static bool test_words(void)
{
    char text[200];
    format_bytes(512, text, sizeof text);
    CHECK(strcmp(text, "512 bytes") == 0);
    format_bytes(1536, text, sizeof text);
    CHECK(strcmp(text, "1.5 KB") == 0);
    format_bytes(3u << 19, text, sizeof text);
    CHECK(strcmp(text, "1.5 MB") == 0);
    static const int32_t errors[] = { GFX_IMAGE_UNKNOWN, GFX_IMAGE_TRUNCATED,
                                      GFX_IMAGE_UNSUPPORTED, GFX_IMAGE_TOO_LARGE,
                                      GFX_IMAGE_CORRUPT, GFX_IMAGE_NO_MEMORY,
                                      STATUS_FILE_ERROR(-ENOENT), STATUS_FILE_ERROR(-EACCES) };
    for (size_t i = 0; i < sizeof errors / sizeof errors[0]; i++) {
        describe_failure("a.png", errors[i], GFX_FORMAT_PNG, text, sizeof text);
        CHECK(strlen(text) > 10 && strlen(text) < sizeof text - 1);
    }
    return true;
}

/* -------------------------------------------------------------- speed -- */

static uint64_t time_decode(const uint8_t *data, size_t size, uint8_t shift,
                            struct gfx_surface *out)
{
    struct gfx_decode_options o = { .scale_shift = shift };
    uint64_t start = uptime_ms();
    int r = gfx_image_decode(data, size, &o, out, NULL);
    uint64_t ms = uptime_ms() - start;
    return r == GFX_IMAGE_OK ? ms : UINT64_MAX;
}

static bool speed_jpeg(int32_t w, int32_t h, bool scaled)
{
    struct gfx_surface photo, s;
    CHECK(gfx_surface_alloc(&photo, w, h) == 0);
    synth_photo(&photo, 99);
    size_t cap = (size_t)w * h * 3 + 4096;
    uint8_t *file = memory_map(cap, NULL);
    CHECK(file != NULL);
    size_t size = synth_jpeg(&photo, file, cap);
    CHECK(size > 0);
    uint64_t ms = time_decode(file, size, 0, &s);
    CHECK(ms != UINT64_MAX);
    CHECK(s.width == w && s.height == h);
    /* Lossy, but close to what was encoded. */
    uint64_t sum = 0;
    for (int32_t y = 0; y < h; y += 7)
        for (int32_t x = 0; x < w; x += 7) {
            uint32_t a = photo.pixels[(size_t)y * photo.stride + x], b = s.pixels[(size_t)y * s.stride + x];
            int d = (int)(a >> 8 & 0xFF) - (int)(b >> 8 & 0xFF);
            sum += (uint64_t)(d < 0 ? -d : d);
        }
    uint64_t samples = (uint64_t)((w + 6) / 7) * ((h + 6) / 7);
    CHECK(sum / samples <= 4);
    gfx_image_free(&s);
    printf("imgview selftest: JPEG %dx%d (%lu KB): %lu ms", (int)w, (int)h,
           (unsigned long)(size >> 10), (unsigned long)ms);
    if (scaled) {
        uint64_t eighth = time_decode(file, size, 3, &s);
        CHECK(eighth != UINT64_MAX);
        gfx_image_free(&s);
        printf(", at 1/8 size %lu ms", (unsigned long)eighth);
    }
    printf("\n");
    memory_unmap(file);
    gfx_surface_free(&photo);
    CHECK(ms < (uint64_t)w * h / 100);      /* generous: catches the quadratic */
    return true;
}

static bool speed_png(int32_t w, int32_t h)
{
    struct gfx_surface photo, s;
    CHECK(gfx_surface_alloc(&photo, w, h) == 0);
    synth_photo(&photo, 42);
    size_t cap = (size_t)w * h * 4 + 4096;
    uint8_t *file = memory_map(cap, NULL);
    CHECK(file != NULL);
    size_t size = synth_png(&photo, file, cap);
    CHECK(size > 0);
    uint64_t ms = time_decode(file, size, 0, &s);
    CHECK(ms != UINT64_MAX);
    CHECK(s.width == w && s.height == h);
    /* Lossless: exactly what was encoded. */
    for (int32_t y = 0; y < h; y++)
        CHECK(memcmp(s.pixels + (size_t)y * s.stride, photo.pixels + (size_t)y * photo.stride,
                     (size_t)w * 4) == 0);
    gfx_image_free(&s);
    printf("imgview selftest: PNG %dx%d (%lu KB): %lu ms\n", (int)w, (int)h,
           (unsigned long)(size >> 10), (unsigned long)ms);
    memory_unmap(file);
    gfx_surface_free(&photo);
    CHECK(ms < (uint64_t)w * h / 100);
    return true;
}

static bool speed_render(void)
{
    /* One frame of a 1-megapixel picture into a 960 x 640 window. */
    struct gfx_surface src, screen;
    CHECK(gfx_surface_alloc(&src, 1200, 900) == 0);
    synth_photo(&src, 3);
    const uint32_t **rows = malloc(900 * sizeof *rows);
    CHECK(rows != NULL);
    struct picture p;
    picture_from_surface(&p, &src, rows);
    CHECK(gfx_surface_alloc(&screen, 960, 640) == 0);
    struct view v;
    view_init(&v, 1200, 900, 960, 640);
    uint64_t start = uptime_ms();
    render_picture(&screen, gfx_rect_make(0, 0, 960, 640), &p, &v, RENDER_SMOOTH);
    uint64_t fit_ms = uptime_ms() - start;
    view_zoom_at(&v, 2.0, 480, 320);
    start = uptime_ms();
    render_picture(&screen, gfx_rect_make(0, 0, 960, 640), &p, &v, RENDER_SMOOTH);
    uint64_t zoom_ms = uptime_ms() - start;
    start = uptime_ms();
    render_picture(&screen, gfx_rect_make(0, 0, 960, 640), &p, &v, RENDER_FAST);
    uint64_t fast_ms = uptime_ms() - start;
    printf("imgview selftest: drawing 960x640: fitted %lu ms, 200%% smooth %lu ms, fast %lu ms\n",
           (unsigned long)fit_ms, (unsigned long)zoom_ms, (unsigned long)fast_ms);
    free(rows);
    gfx_surface_free(&src);
    gfx_surface_free(&screen);
    CHECK(fit_ms < 3000 && zoom_ms < 3000 && fast_ms < 3000);
    return true;
}

static bool test_speed(void)
{
    return speed_jpeg(1200, 900, true) && speed_png(1200, 900) && speed_render();
}

static bool test_speed_big(void)
{
    return speed_jpeg(4000, 3000, true) && speed_png(3000, 2000);
}

/* ---------------------------------------------------------------- run -- */

/* ------------------------------------------------------ saving a turn -- */

/* A random picture made from `number`, turned a quarter and saved to
 * `path` as a BMP by action_save_turn. */
static bool save_turned(const char *path, uint32_t number, char *message, size_t size)
{
    seed = 20261205u + number * 7919u;
    struct gfx_surface src;
    if (gfx_surface_alloc(&src, 150 + (int32_t)(number % 50), 100) < 0)
        return false;
    fill_random(&src);
    const uint32_t **rows = malloc((size_t)src.height * sizeof *rows);
    bool ok = rows != NULL;
    if (ok) {
        struct picture p;
        picture_from_surface(&p, &src, rows);
        p.info.format = GFX_FORMAT_BMP;
        struct turn t = { 1, false };
        char saved[FILE_PATH_MAX];
        ok = action_save_turn(path, &p, t, saved, sizeof saved, message, size);
    }
    free(rows);
    gfx_surface_free(&src);
    return ok;
}

static long file_bytes(const char *path, uint8_t *out, size_t size)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    long n = file_read(h, out, size);
    handle_close(h);
    return n;
}

static int entries_in(const char *dir)
{
    int h = file_open(dir, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return h;
    struct file_entry e;
    int n = 0;
    while (dir_read(h, &e) > 0)
        if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0)
            n++;
    handle_close(h);
    return n;
}

/* A turn saved over a BMP: replaced whole; failing at the sync of the new
 * file or at its rename, the old picture is left as it was and nothing
 * else (no temporary file, no old copy). */
static bool test_save_turn(void)
{
    static uint8_t first[64 * 1024], now[64 * 1024];
    char message[300];
    const char *path = TEST_DIR "/s/turn.bmp";
    dir_create(TEST_DIR "/s");
    CHECK(save_turned(path, 1, message, sizeof message));
    long size = file_bytes(path, first, sizeof first);
    CHECK(size > 1000 && size < (long)sizeof first);
    static const int steps[] = { FILE_SAVE_FAIL_SYNC, FILE_SAVE_FAIL_REPLACE };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        file_save_fail_step = steps[i];
        CHECK(!save_turned(path, 2, message, sizeof message));
        file_save_fail_step = 0;
        CHECK(message[0] != '\0');
        CHECK(file_bytes(path, now, sizeof now) == size && memcmp(now, first, size) == 0);
        CHECK(entries_in(TEST_DIR "/s") == 1);
    }
    CHECK(save_turned(path, 2, message, sizeof message));
    long other = file_bytes(path, now, sizeof now);
    CHECK(other > 1000 && (other != size || memcmp(now, first, size) != 0));
    CHECK(entries_in(TEST_DIR "/s") == 1);

    /* A private picture stays private, and a file named "turn.bmp.photos~"
     * is nobody's business but its own (audit 18 M2, K1881): the save
     * used to write that name and rename it over the picture, 0644. */
    const char *bystander = TEST_DIR "/s/turn.bmp.photos~";
    CHECK(write_file(bystander, "keep me", 7));
    CHECK(file_chmod(path, 0600) == 0);
    CHECK(save_turned(path, 3, message, sizeof message));
    struct file_info info;
    CHECK(file_stat(path, &info) == 0 && (info.mode & 0777) == 0600);
    char kept[16] = "";
    CHECK(file_bytes(bystander, (uint8_t *)kept, sizeof kept - 1) == 7 &&
          memcmp(kept, "keep me", 7) == 0);
    file_chmod(path, 0600);
    file_delete(bystander);
    CHECK(entries_in(TEST_DIR "/s") == 1);
    file_delete(path);
    dir_delete(TEST_DIR "/s");
    return true;
}

/* An animated GIF is read and opened on a thread of its own (audit 18
 * M4, K1883): anim_start returns at once with the load running, the
 * window's tick takes the animation when it is there, frames then play;
 * a load given up halfway (the person moved on) frees itself; a file
 * that isn't an animation ends the load and stays still. Nothing leaks. */
static bool anim_plays_when(struct anim *a, uint64_t ms)
{
    uint64_t end = uptime_ms() + ms;
    while (!a->active && anim_loading(a) && uptime_ms() < end) {
        anim_tick(a, uptime_ms());
        sleep_ms(5);
    }
    return a->active;
}

static bool test_anim(void)
{
    int gif = find_test("gif animation"), png = find_test("png rgba 8-bit");
    CHECK(gif >= 0 && png >= 0);
    dir_create(TEST_DIR "/a");
    const char *moving = TEST_DIR "/a/moving.gif", *still = TEST_DIR "/a/still.png";
    CHECK(write_file(moving, test_pictures[gif].data, test_pictures[gif].size));
    CHECK(write_file(still, test_pictures[png].data, test_pictures[png].size));
    size_t before = heap_blocks();
    struct anim a;
    memset(&a, 0, sizeof a);
    a.index = -1;
    CHECK(anim_start(&a, 3, moving));
    CHECK(!a.active && anim_loading(&a) && a.index == 3);   /* not on this thread */
    CHECK(anim_wait(&a, uptime_ms()) <= 20);
    CHECK(anim_plays_when(&a, 5000));
    CHECK(!anim_loading(&a) && a.gif.frame_count >= 2 && a.gif.frame == 0);
    uint64_t now = a.next_ms;
    CHECK(anim_tick(&a, now) && a.gif.frame == 1);
    anim_stop(&a);
    /* Given up at once: the thread frees what it read. */
    CHECK(anim_start(&a, 3, moving));
    anim_stop(&a);
    CHECK(!anim_loading(&a) && !a.active);
    /* Not an animation: the load ends, nothing plays. */
    CHECK(anim_start(&a, 4, still));
    CHECK(!anim_plays_when(&a, 5000) && !anim_loading(&a));
    anim_stop(&a);
    /* The abandoned load's thread ends on its own; then nothing is left. */
    for (int i = 0; i < 200 && heap_blocks() != before; i++)
        sleep_ms(10);
    CHECK(heap_blocks() == before);
    file_delete(moving);
    file_delete(still);
    dir_delete(TEST_DIR "/a");
    return true;
}

/* `imgview --selftest save PATH N`: save_turned to PATH and exit 0 or 1.
 * The kernel's power-cut test (src/proc/safe_save_test.c) runs it with
 * the disk's writes cut at many places. */
int photos_save_only(const char *path, const char *number)
{
    char message[300];
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    if (save_turned(path, n, message, sizeof message))
        return 0;
    printf("imgview: %s\n", message);
    return 1;
}

/* --------------------------------------------------------- the order -- */

/* The grid's orders: by name, by date, by size, each either way, stable
 * (ties by name), and nothing leaked. */
static bool test_sort(void)
{
    static const struct { const char *name; size_t size; } files[] = {
        { "b.png", 30 }, { "A.png", 10 }, { "c 10.png", 20 }, { "c 9.png", 20 },
    };
    dir_create(TEST_DIR "/s");
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char path[FILE_PATH_MAX], data[32];
        memset(data, 'x', sizeof data);
        snprintf(path, sizeof path, TEST_DIR "/s/%s", files[i].name);
        CHECK(write_file(path, data, files[i].size));
    }
    size_t before = heap_blocks();
    struct folder f = { 0 };
    CHECK(folder_read(&f, TEST_DIR "/s") == 0 && f.count == 4);
    /* by name (the folder's own order): natural, any case */
    CHECK(strcmp(f.names[0], "A.png") == 0 && strcmp(f.names[1], "b.png") == 0 &&
          strcmp(f.names[2], "c 9.png") == 0 && strcmp(f.names[3], "c 10.png") == 0);
    CHECK(f.bytes[0] == 10 && f.bytes[1] == 30);
    CHECK(folder_sort(&f, PHOTO_SORT_SIZE, false) == 0);
    CHECK(strcmp(f.names[0], "A.png") == 0 && strcmp(f.names[1], "c 9.png") == 0 &&
          strcmp(f.names[2], "c 10.png") == 0 && strcmp(f.names[3], "b.png") == 0);
    CHECK(folder_sort(&f, PHOTO_SORT_SIZE, true) == 0);
    /* (equal sizes stay A to Z) */
    CHECK(strcmp(f.names[0], "b.png") == 0 && strcmp(f.names[1], "c 9.png") == 0 &&
          strcmp(f.names[2], "c 10.png") == 0 && strcmp(f.names[3], "A.png") == 0);
    CHECK(folder_sort(&f, PHOTO_SORT_DATE, false) == 0);
    for (int i = 1; i < f.count; i++)
        CHECK(f.modified[i - 1] <= f.modified[i]);
    CHECK(folder_sort(&f, PHOTO_SORT_NAME, true) == 0);
    CHECK(strcmp(f.names[0], "c 10.png") == 0 && strcmp(f.names[3], "A.png") == 0);
    CHECK(folder_sort(&f, PHOTO_SORT_COUNT, false) == -EINVAL);
    /* each name kept its own size and time */
    for (int i = 0; i < f.count; i++)
        for (size_t k = 0; k < sizeof files / sizeof files[0]; k++)
            if (strcmp(f.names[i], files[k].name) == 0)
                CHECK(f.bytes[i] == files[k].size);
    /* an insert keeps the order it is put in by name */
    CHECK(folder_sort(&f, PHOTO_SORT_NAME, false) == 0);
    int at = folder_insert(&f, "B 2.png");
    CHECK(at >= 0 && f.count == 5 && f.bytes[at] == 0 && strcmp(f.names[at], "B 2.png") == 0);
    for (int i = 1; i < f.count; i++)
        CHECK(photo_name_compare(f.names[i - 1], f.names[i]) < 0);
    folder_free(&f);
    CHECK(heap_blocks() == before);
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, TEST_DIR "/s/%s", files[i].name);
        file_delete(path);
    }
    dir_delete(TEST_DIR "/s");
    /* the actions' refusals say why */
    char message[300];
    CHECK(!action_delete(TEST_DIR "/no such picture.png", message, sizeof message));
    CHECK(strstr(message, "no longer exists") != NULL);
    return trash_checks();
}

/* -------------------------------------------------------------- window -- */

static void win_step(kui_app *a)
{
    photos_scene_step(a, app.scene_now);
}

static int win_act(kui_app *a, kui_id id, enum kui_action what, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, what, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    win_step(a);
    return r;
}

static void win_key(kui_app *a, uint32_t key, uint32_t modifiers)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = modifiers, .time_ms = app.scene_now };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_type(kui_app *a, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text), .time_ms = app.scene_now };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_deliver(kui_app *a, uint32_t msg, int64_t value, enum kui_source source)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .value = value, .source = source,
                         .agent = source == KUI_SOURCE_AGENT ? 7 : 0 };
    kui_app_deliver(a, &m);
    win_step(a);
}

static bool win_meaning_has(kui_app *a, const char *what)
{
    static char meaning[128 * 1024];
    size_t n = kui_meaning(kui_app_ui(a), meaning, sizeof meaning);
    if (n == 0 || n >= sizeof meaning)
        return false;
    meaning[n] = '\0';
    return strstr(meaning, what) != NULL;
}

static bool window_checks(kui_app *a)
{
    kui_ui *ui = kui_app_ui(a);
    CHECK(app.current == 7 && strcmp(kui_app_title(a), "Lighthouse.jpg - Photos") == 0);
    /* Everything has a name an agent or a screen reader can find. */
    CHECK(win_meaning_has(a, "Next picture") && win_meaning_has(a, "Rotate right") &&
          win_meaning_has(a, "Lighthouse.jpg, 1200 x 800"));

    /* An agent may look around: the next picture, a turn, the info pane. */
    CHECK(win_act(a, ui_command_id(CMD_NEXT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.current == 8);
    CHECK(win_act(a, ui_command_id(CMD_PREV), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.current == 7);
    CHECK(win_act(a, ui_command_id(CMD_ROTATE_RIGHT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.turn.quarter == 1);
    CHECK(win_act(a, ui_command_id(CMD_INFO), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.info_open && win_meaning_has(a, "Dimensions"));

    /* ... but never delete, overwrite or change the desktop: refused by
     * kui with the rule's words, and nothing happens. */
    CHECK(win_act(a, ui_command_id(CMD_DELETE), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(kui_refusal(ui) != NULL && kui_refusal(ui)[0] != '\0');
    CHECK(app.dialog == DIALOG_NONE);
    CHECK(win_act(a, ui_command_id(CMD_SAVE_TURN), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_command_id(CMD_BACKGROUND), KUI_ACT_PRESS, KUI_SOURCE_AGENT) ==
          -EACCES);
    CHECK(app.turn.quarter == 1 && app.toast[0] == '\0');
    /* the second lock: an agent's message that got past kui does nothing */
    win_deliver(a, PM_COMMAND, CMD_DELETE, KUI_SOURCE_AGENT);
    CHECK(app.dialog == DIALOG_NONE);

    /* The person's Delete asks first; an agent's yes does not delete;
     * Esc says no. */
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK(app.dialog == DIALOG_DELETE && win_meaning_has(a, "Move to the Trash?") == action_trash_available());
    win_deliver(a, PM_DIALOG, 1, KUI_SOURCE_AGENT);
    CHECK(app.dialog == DIALOG_NONE && app.folder.count == 12);
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK(app.dialog == DIALOG_DELETE);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(app.dialog == DIALOG_NONE && app.folder.count == 12);

    /* The dialog's yes deletes the picture it named, or nothing (audit 18
     * M1, K1880): a slideshow pauses under it, and when the shown picture
     * changes anyway, the yes deletes nothing and says why. */
    int named = app.current;
    app_command(CMD_SLIDESHOW);
    CHECK(app.slideshow);
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK(app.dialog == DIALOG_DELETE && app.delete_index == named);
    app.scene_now += (uint64_t)prefs.slideshow_seconds * 3000;
    win_deliver(a, PM_TICK, 0, KUI_SOURCE_PROGRAM);
    CHECK(app.current == named && app.dialog == DIALOG_DELETE);
    app_command(CMD_NEXT);              /* as a change of the folder would */
    CHECK(app.current != named && app.dialog == DIALOG_DELETE);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK(app.dialog == DIALOG_MESSAGE && app.folder.count == 12);
    CHECK(win_meaning_has(a, "Nothing was deleted"));
    win_key(a, KUI_KEY_ESCAPE, 0);
    /* With no dialog the slideshow does move on (the pause was the
     * dialog's). */
    int shown_now = app.current;
    app.scene_now += (uint64_t)prefs.slideshow_seconds * 1000 + 1;
    win_deliver(a, PM_TICK, 0, KUI_SOURCE_PROGRAM);
    CHECK(app.current != shown_now);
    win_key(a, KUI_KEY_ESCAPE, 0);      /* the slideshow ends */
    CHECK(!app.slideshow);
    for (int i = 0; i < 12 && app.current != named; i++)
        app_command(app.current > named ? CMD_PREV : CMD_NEXT);
    CHECK(app.current == named);

    /* The zoom moves with the screen (kui_frames, 1.2): while it moves
     * the window asks for frames, each frame is one step, and when it
     * is there it asks for none (a still window costs nothing). */
    CHECK(kui_app_frames(a) == 0 && !app.zoom_anim);
    double from = app.view.scale;
    win_type(a, "+");
    CHECK(app.zoom_anim && app.zoom_paced && kui_app_frames(a) == PM_FRAME);
    double to = app.zoom_to;
    CHECK(to > from);
    struct kui_msg frame = { .size = sizeof frame, .msg = PM_FRAME, .what = KUI_WHAT_FRAME,
                             .source = KUI_SOURCE_PROGRAM };
    app.scene_now += 16;
    frame.value = (int64_t)app.scene_now * 1000000;
    kui_app_deliver(a, &frame);
    win_step(a);
    CHECK(app.zoom_anim && app.view.scale > from && app.view.scale < to);   /* a step */
    /* a frame an agent made up moves nothing */
    double at = app.view.scale;
    struct kui_msg fake = frame;
    fake.source = KUI_SOURCE_AGENT;
    app.scene_now += 16;
    kui_app_deliver(a, &fake);
    win_step(a);
    CHECK(app.view.scale == at);
    for (int i = 0; i < 40 && app.zoom_anim; i++) {
        app.scene_now += 16;
        frame.value = (int64_t)app.scene_now * 1000000;
        kui_app_deliver(a, &frame);
        win_step(a);
    }
    CHECK(!app.zoom_anim && near(app.view.scale, to));
    CHECK(kui_app_frames(a) == 0 && !app.zoom_paced);
    /* a zoom cut short (Fit) stops the frames too */
    win_type(a, "+");
    CHECK(kui_app_frames(a) == PM_FRAME);
    win_deliver(a, PM_COMMAND, CMD_FIT, KUI_SOURCE_PERSON);
    CHECK(!app.zoom_anim && app.view.fitted && kui_app_frames(a) == 0);

    /* Keys: H flips, Ctrl+R turns, 0 fits, F11 and Esc. */
    win_type(a, "h");
    CHECK(app.turn.mirror);
    struct turn before = app.turn;
    win_key(a, 'r', KUI_MOD_CTRL);
    CHECK(app.turn.quarter != before.quarter || app.turn.mirror != before.mirror);
    win_key(a, KUI_KEY_F11, 0);
    CHECK(app.immersive);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(!app.immersive);
    win_key(a, KUI_KEY_RIGHT, 0);
    CHECK(app.current == 8);
    win_key(a, KUI_KEY_HOME, 0);
    CHECK(app.current == 0);

    /* The grid: G, a search that leaves one, an agent opening it. */
    win_type(a, "g");
    CHECK(app.mode == MODE_GRID);
    CHECK(kui_act_text(ui, ui_filter_id(), "LIGHT", 5, KUI_SOURCE_AGENT, 7) == 0);
    win_step(a);
    CHECK(app.shown_count == 1 && strcmp(app.folder.names[app.shown[0]], "Lighthouse.jpg") == 0);
    CHECK(win_meaning_has(a, "1 of 12 pictures"));
    CHECK(kui_act_choose(ui, ui_grid_id(), KUI_WHAT_ACTIVATE, 0, 0, KUI_SOURCE_AGENT, 7) == 0);
    win_step(a);
    CHECK(app.mode == MODE_PHOTO && app.current == 7);

    /* A new order keeps the same picture shown. */
    win_deliver(a, PM_SORT_PICK, PHOTO_SORT_NAME * 2 + 1, KUI_SOURCE_PERSON);
    CHECK(prefs.descending && strcmp(app.folder.names[app.current], "Lighthouse.jpg") == 0);
    CHECK(strcmp(app.folder.names[0], "Waves.gif") == 0);

    /* Esc with nothing open closes Photos. */
    int code = -1;
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(kui_app_done(a, &code) && code == 0);
    return true;
}

static bool test_window(void)
{
    kui_app *a = NULL;
    CHECK(photos_scene_open(&a, true) == 0);
    bool ok = window_checks(a);
    photos_scene_close(a);
    return ok;
}

/* ------------------------------------------------------------ pictures -- */

/* The window drawn headless in fixed scenes (main.c's photos_scene), its
 * pixels hashed: the golden pictures (golden.h). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here changes. */
static bool test_golden(void)
{
    static const char *const names[PHOTOS_SCENE_COUNT] = {
        [PHOTOS_SCENE_PHOTO] = "photo", [PHOTOS_SCENE_INFO] = "info",
        [PHOTOS_SCENE_GRID] = "grid", [PHOTOS_SCENE_MENU] = "menu",
        [PHOTOS_SCENE_DELETE] = "delete", [PHOTOS_SCENE_MENUBAR] = "menubar",
        [PHOTOS_SCENE_SLIDESHOW] = "slideshow", [PHOTOS_SCENE_TEXT_150] = "photo-text-150",
    };
    /* [dark][scene]: the light theme's (row 0), then the dark one's */
    static const uint64_t expected[2][PHOTOS_SCENE_COUNT] = {
        { 0x46d22759f5a842b9, 0x63e03b23537eee77, 0x04c952ceaa72d487, 0xed5e35032be21c94,
          0xb522aaea918046c4, 0xe2c6431d4b245c3d, 0xff10c64a20ae30d9, 0x39508e5b96d416e6 },
        { 0x170c0fbf544eb66a, 0x05bf19402e969722, 0x57064f64d7114360, 0xe7584d631896cfdb,
          0x26576a611ca9fd0a, 0xe6f82b26b3d27cd5, 0x72997071beaf4d2b, 0x53a111a387d99e7c },
    };
    bool ok = true;
    for (int dark = 1; dark >= 0; dark--)
        for (int i = 0; i < PHOTOS_SCENE_COUNT; i++) {
            char name[32];
            snprintf(name, sizeof name, "%s%s", names[i], dark ? "" : "-light");
            struct gfx_surface s;
            int r = photos_scene(i, dark != 0, &s);
            checks++;
            if (r < 0) {
                printf("imgview selftest: scene %s: %s\n", name, error_name(r));
                ok = false;
                continue;
            }
            checks++;
            if (golden_check("photos", name, &s, expected[dark][i]) < 0)
                ok = false;
            gfx_surface_free(&s);
        }
    return ok;
}

int photos_selftest(bool big)
{
    dir_create(TEST_DIR);
    dir_create(TEST_DIR "/f");
    dir_create(TEST_DIR "/h");
    struct {
        const char *name;
        bool (*run)(void);
    } tests[] = {
        { "decoders", test_decoders },
        { "damaged files", test_damaged },
        { "out of memory", test_out_of_memory },
        { "exact drawing and turns", test_exact_and_turns },
        { "filtering", test_filtering },
        { "mipmaps", test_mipmaps },
        { "zoom and pan", test_view },
        { "folder and navigation", test_folder },
        { "cache plan", test_cache_plan },
        { "memory layout", test_layout },
        { "helpers", test_helpers },
        { "embedded thumbnails", test_embedded_thumbnails },
        { "words", test_words },
        { "saving a turn", test_save_turn },
        { "animation load", test_anim },
        { "order", test_sort },
        { "window, keys and agents", test_window },
        { "golden pictures", test_golden },
        { "speed", test_speed },
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
        if (!tests[i].run()) {
            printf("imgview selftest: test \"%s\" failed\n", tests[i].name);
            failed++;
        }
    if (big && !test_speed_big()) {
        printf("imgview selftest: test \"big speed\" failed\n");
        failed++;
    }
    dir_delete(TEST_DIR "/f");
    dir_delete(TEST_DIR "/h");
    dir_delete(TEST_DIR);
    printf("imgview selftest: %u checks, %s\n", checks, failed ? "FAILED" : "all passed");
    return failed ? 1 : 0;
}

int photos_bench(void)
{
    bool ok = test_speed_big() && speed_render();
    return ok ? 0 : 1;
}

/* Delete goes to the Trash by transferk, the Trash's only writer (TR4
 * review): through a transferk of the test's own, with its Trash in the
 * test's folder. Without transferk nothing moves, and the message says
 * why. (Only with a home: without one Photos deletes after asking.) */
static bool trash_checks(void)
{
    if (!action_trash_available()) {
        printf("photos selftest: no home, so no Trash to check\n");
        return true;
    }
    char message[300];
    CHECK(dir_create(TEST_DIR "/t") == 0);
    CHECK(write_file(TEST_DIR "/t/gone.png", "x", 1));
    photos_transfer_service = "photos-selftest-nobody";
    CHECK(!action_delete(TEST_DIR "/t/gone.png", message, sizeof message) &&
          strstr(message, "transfer service") != NULL);
    struct file_info info;
    CHECK(file_stat(TEST_DIR "/t/gone.png", &info) == 0);   /* still there */
    char name[48];
    snprintf(name, sizeof name, "photos-selftest-%lld", (long long)getpid());
    const char *argv[] = { "/bin/transferk", "--test-port", name, "--config",
                           TEST_DIR "/tk", "--trash", TEST_DIR "/tk-trash" };
    int64_t pid = spawn("/bin/transferk", argv, 7);
    CHECK(pid > 0);
    bool up = false;
    for (uint64_t until = uptime_ms() + 5000; pid > 0 && !up && uptime_ms() < until;) {
        struct tc_client c;
        if (tc_connect_name(&c, name) == 0) {
            tc_close(&c);
            up = true;
        } else {
            sleep_ms(10);
        }
    }
    CHECK(up);
    if (up) {
        photos_transfer_service = name;
        CHECK(action_delete(TEST_DIR "/t/gone.png", message, sizeof message) &&
              strstr(message, "moved to the Trash") != NULL);
        CHECK(file_stat(TEST_DIR "/t/gone.png", &info) == -ENOENT);
        CHECK(file_stat(TEST_DIR "/tk-trash/files/gone.png", &info) == 0);
    }
    photos_transfer_service = NULL;
    if (pid > 0) {
        (void)kill(pid);
        int code;
        (void)wait_child(pid, &code);
    }
    (void)file_delete(TEST_DIR "/t/gone.png");
    (void)dir_delete(TEST_DIR "/t");
    struct op_report r;                 /* the test transferk's folders */
    report_init(&r);
    (void)delete_tree(TEST_DIR "/tk", &r, NULL);
    (void)delete_tree(TEST_DIR "/tk-trash", &r, NULL);
    return true;
}
