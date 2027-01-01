/*
 * gfxtest - tests the graphics library and the display system calls.
 *
 *   gfxtest          run every test; exit code = number of failures
 *   gfxtest hold     own the screen and keep presenting until the user
 *                    (or the kernel test) presses Ctrl+Alt+Backspace;
 *                    exit 0 if that was noticed (-EPIPE), 1 if not
 *   gfxtest untouched present from memory never touched (each page
 *                    comes in during the present; audit 7, K962: with
 *                    the display lock dropped); exit code = failures
 *
 * The kernel's test suite runs both (src/proc/proc_test.c). The library
 * tests check results pixel by pixel - blending arithmetic, clipping,
 * text measuring and wrapping, UTF-8, BMP round trips, the font file
 * (each font pixel for pixel as it was when compiled in; the loader with
 * a missing, a damaged and a good file) - and the display
 * tests attack the system calls with bad arguments, like syscalltest.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/fontpack.h"
#include "gfx/bmp.h"
#include "gfx/damage.h"
#include "gfx/system.h"
#include "gfxtest_fonts.h"
#include "wm/cursor.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("gfxtest: FAILED line %d: %s = %ld, expected %ld\n",        \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS 0xffffffff80000000ull

/* A small surface in static memory, filled with one value. */
static uint32_t scratch[64 * 64];

static void make(struct gfx_surface *s, int32_t w, int32_t h, uint32_t fill)
{
    gfx_surface_init(s, scratch, w, h, w);
    for (int32_t i = 0; i < w * h; i++)
        scratch[i] = fill;
}

/* Count pixels of s that differ from `value`. */
static int32_t count_not(const struct gfx_surface *s, uint32_t value)
{
    int32_t n = 0;
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            if (s->pixels[y * s->stride + x] != value)
                n++;
    return n;
}

/* ------------------------------------------------------------ colours -- */

static void test_colours(void)
{
    EXPECT(gfx_rgb(1, 2, 3), 0xFF010203);
    EXPECT(gfx_premultiply(0x80FFFFFF), 0x80808080);
    EXPECT(gfx_premultiply(0x00FFFFFF), 0);
    EXPECT(gfx_premultiply(0xFF123456), 0xFF123456);
    EXPECT(gfx_unpremultiply(0x80808080), 0x80FFFFFF);
    EXPECT(gfx_unpremultiply(0), 0);
    EXPECT(gfx_mix(0xFF000000, 0xFFFFFFFF, 0), 0xFF000000);
    EXPECT(gfx_mix(0xFF000000, 0xFFFFFFFF, 255), 0xFFFFFFFF);
    /* Premultiply then unpremultiply comes back within rounding. */
    int worst = 0;
    for (uint32_t a = 1; a < 256; a += 7)
        for (uint32_t c = 0; c < 256; c += 5) {
            uint32_t back = gfx_unpremultiply(gfx_premultiply(gfx_rgba(c, c, c, a)));
            int diff = (int)(back & 0xFF) - (int)c;
            if (diff < 0)
                diff = -diff;
            int allowed = (int)(255 / a) + 1;
            if (diff > allowed || back >> 24 != a)
                worst++;
        }
    EXPECT(worst, 0);

    /* Sine and cosine against known values (to 1e-5), far angles too. */
    static const struct { float angle, sine; } known[] = {
        { 0.0f, 0.0f }, { 0.5235988f, 0.5f }, { 1.5707963f, 1.0f }, { 3.1415927f, 0.0f },
        { -1.5707963f, -1.0f }, { 4.712389f, -1.0f }, { 100.0f, -0.5063656f },
        { -1000.0f, -0.8268796f },
    };
    int wrong = 0;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        float d = gfx_sin(known[i].angle) - known[i].sine;
        if (d > 1e-4f || d < -1e-4f)
            wrong++;
    }
    float c = gfx_cos(0.0f) - 1.0f;
    EXPECT(wrong, 0);
    EXPECT(c < 1e-6f && c > -1e-6f, 1);
}

/* -------------------------------------------------------- rectangles -- */

static void test_rects(void)
{
    struct gfx_rect a = gfx_rect_make(0, 0, 10, 10), b = gfx_rect_make(5, 5, 10, 10);
    struct gfx_rect i = gfx_rect_intersect(a, b);
    EXPECT(i.x == 5 && i.y == 5 && i.w == 5 && i.h == 5, 1);
    EXPECT(gfx_rect_empty(gfx_rect_intersect(a, gfx_rect_make(20, 20, 5, 5))), 1);
    struct gfx_rect u = gfx_rect_union(a, b);
    EXPECT(u.x == 0 && u.y == 0 && u.w == 15 && u.h == 15, 1);
    EXPECT(gfx_rect_area(gfx_rect_make(0, 0, -5, 10)), 0);
    /* Huge values must not overflow into nonsense. */
    struct gfx_rect huge = gfx_rect_make(INT32_MAX - 5, INT32_MAX - 5, INT32_MAX, INT32_MAX);
    i = gfx_rect_intersect(huge, gfx_rect_make(0, 0, 100, 100));
    EXPECT(gfx_rect_empty(i), 1);
    EXPECT(gfx_rect_contains(gfx_rect_make(INT32_MAX - 1, 0, 10, 1), INT32_MAX - 1, 0), 1);
}

/* ------------------------------------------------- drawing & clipping -- */

static void test_clipping(void)
{
    struct gfx_surface s;
    make(&s, 32, 32, 0);
    /* Everything far outside: nothing changes, nothing crashes. */
    gfx_fill_rect(&s, gfx_rect_make(-1000000, -5, 10, 10), gfx_rgb(255, 0, 0));
    gfx_fill_rect(&s, gfx_rect_make(INT32_MAX - 2, 0, INT32_MAX, 5), gfx_rgb(255, 0, 0));
    gfx_draw_line(&s, -100000, -100000, -50, -50, gfx_rgb(255, 0, 0));
    gfx_draw_line_smooth(&s, -1e9f, 5, -1e8f, 5, 3, gfx_rgb(255, 0, 0));
    gfx_fill_circle(&s, 1e9f, 1e9f, 50, gfx_rgb(255, 0, 0));
    gfx_fill_round_rect(&s, gfx_rect_make(100, 100, 50, 50), 10, gfx_rgb(255, 0, 0));
    gfx_draw_shadow(&s, gfx_rect_make(200, 200, 10, 10), 4, 8, gfx_rgb(255, 0, 0));
    EXPECT(count_not(&s, 0), 0);

    /* A clip rectangle limits drawing exactly. */
    gfx_set_clip(&s, gfx_rect_make(4, 4, 8, 8));
    gfx_clear(&s, gfx_rgb(0, 255, 0));
    gfx_fill_circle(&s, 16, 16, 20, gfx_rgb(255, 0, 0));
    gfx_draw_line(&s, 0, 0, 31, 31, gfx_rgb(0, 0, 255));
    gfx_draw_text(&s, gfx_font_get(GFX_FONT_SANS, 13), -5, 0, "Clipped text", 0xFFFFFFFF);
    gfx_reset_clip(&s);
    int outside = 0;
    for (int32_t y = 0; y < 32; y++)
        for (int32_t x = 0; x < 32; x++)
            if (!gfx_rect_contains(gfx_rect_make(4, 4, 8, 8), x, y) && scratch[y * 32 + x] != 0)
                outside++;
    EXPECT(outside, 0);

    /* A sub-surface draws into its parent, at an offset, clipped to it. */
    make(&s, 32, 32, 0);
    struct gfx_surface child;
    gfx_surface_sub(&s, gfx_rect_make(10, 10, 5, 5), &child);
    EXPECT(child.width, 5);
    gfx_fill_rect(&child, gfx_rect_make(-10, -10, 100, 100), gfx_rgb(1, 2, 3));
    EXPECT(count_not(&s, 0), 25);
    EXPECT(scratch[10 * 32 + 10], 0xFF010203);
    EXPECT(scratch[9 * 32 + 10], 0);
}

static void test_blending(void)
{
    struct gfx_surface s;
    make(&s, 4, 4, 0xFF000000);
    /* Half-transparent white over black: middle grey. */
    gfx_fill_rect(&s, gfx_rect_make(0, 0, 4, 4), gfx_rgba(255, 255, 255, 128));
    EXPECT(scratch[0], 0xFF808080);
    /* Fully transparent: no change. */
    gfx_fill_rect(&s, gfx_rect_make(0, 0, 4, 4), gfx_rgba(255, 0, 0, 0));
    EXPECT(scratch[5], 0xFF808080);
    /* Opaque replaces. */
    gfx_put_pixel(&s, 1, 1, gfx_rgb(10, 20, 30));
    EXPECT(scratch[5], 0xFF0A141E);
    /* gfx_draw_rect's corners are drawn once (alpha would show doubling). */
    make(&s, 8, 8, 0xFF000000);
    gfx_draw_rect(&s, gfx_rect_make(0, 0, 8, 8), 2, gfx_rgba(255, 255, 255, 128));
    EXPECT(scratch[0], 0xFF808080);
    EXPECT(scratch[1 * 8 + 1], 0xFF808080);
    EXPECT(scratch[3 * 8 + 3], 0xFF000000);
}

static void test_smooth_shapes(void)
{
    struct gfx_surface s;
    make(&s, 64, 64, 0xFF000000);
    gfx_fill_circle(&s, 32, 32, 10, gfx_rgb(255, 255, 255));
    EXPECT(scratch[32 * 64 + 32], 0xFFFFFFFF);         /* centre: full    */
    EXPECT(scratch[32 * 64 + 50], 0xFF000000);         /* outside: none   */
    /* The edge is smooth: some pixel is neither black nor white. */
    int partial = 0;
    for (int x = 40; x < 45; x++) {
        uint32_t v = scratch[32 * 64 + x] & 0xFF;
        if (v > 0 && v < 255)
            partial++;
    }
    EXPECT(partial > 0, 1);
    /* The area is about pi r^2 (coverage summed). */
    uint64_t total = 0;
    for (int i = 0; i < 64 * 64; i++)
        total += scratch[i] & 0xFF;
    uint64_t area = total / 255;                       /* ~314 */
    EXPECT(area >= 300 && area <= 330, 1);

    /* A ring leaves its middle alone. */
    make(&s, 64, 64, 0xFF000000);
    gfx_draw_circle(&s, 32, 32, 20, 2, gfx_rgb(255, 255, 255));
    EXPECT(scratch[32 * 64 + 32], 0xFF000000);
    EXPECT(scratch[32 * 64 + 12] != 0xFF000000, 1);

    /* A rounded rectangle: corners cut, middle full. */
    make(&s, 64, 64, 0xFF000000);
    gfx_fill_round_rect(&s, gfx_rect_make(10, 10, 40, 30), 8, gfx_rgb(255, 255, 255));
    EXPECT(scratch[10 * 64 + 10], 0xFF000000);         /* the corner pixel */
    EXPECT(scratch[25 * 64 + 30], 0xFFFFFFFF);
    EXPECT(scratch[10 * 64 + 30], 0xFFFFFFFF);         /* top edge, middle */
    EXPECT(scratch[9 * 64 + 30], 0xFF000000);          /* just above it    */

    /* A smooth line covers about length x width. */
    make(&s, 64, 64, 0xFF000000);
    gfx_draw_line_smooth(&s, 10.5f, 20.5f, 50.5f, 20.5f, 3, gfx_rgb(255, 255, 255));
    total = 0;
    for (int i = 0; i < 64 * 64; i++)
        total += scratch[i] & 0xFF;
    area = total / 255;                                /* 40*3 + pi*1.5^2 ~ 127 */
    EXPECT(area >= 115 && area <= 140, 1);
}

static void test_blits(void)
{
    static uint32_t src_pixels[16 * 16];
    struct gfx_surface src, dst;
    gfx_surface_init(&src, src_pixels, 16, 16, 16);
    for (int i = 0; i < 256; i++)
        src_pixels[i] = 0xFF000000u | (uint32_t)i;
    make(&dst, 32, 32, 0);

    gfx_blit(&dst, 4, 4, &src, gfx_rect_make(0, 0, 16, 16));
    EXPECT(scratch[4 * 32 + 4], 0xFF000000);
    EXPECT(scratch[19 * 32 + 19], 0xFF0000FF);
    EXPECT(count_not(&dst, 0), 256);
    /* Partly off the edge, partly outside the source: only the overlap. */
    make(&dst, 32, 32, 0);
    gfx_blit(&dst, -8, 28, &src, gfx_rect_make(-4, 0, 30, 30));
    /* The source part that exists, (0,0)-(16,16), lands at (-4, 28): its
     * visible part is columns 0..11, rows 28..31. */
    EXPECT(count_not(&dst, 0), 12 * 4);

    /* Overlapping copy within one surface (scrolling) keeps the data. */
    for (int i = 0; i < 32 * 32; i++)
        scratch[i] = (uint32_t)i;
    gfx_surface_init(&dst, scratch, 32, 32, 32);
    gfx_blit(&dst, 0, 1, &dst, gfx_rect_make(0, 0, 32, 31));
    EXPECT(scratch[31 * 32 + 5], (uint32_t)(30 * 32 + 5));
    EXPECT(scratch[1 * 32 + 5], 5u);
    gfx_blit(&dst, 1, 0, &dst, gfx_rect_make(0, 0, 31, 32));
    EXPECT(scratch[5 * 32 + 31], (uint32_t)(4 * 32 + 30));

    /* Blend with opacity. */
    make(&dst, 4, 4, 0xFF000000);
    static uint32_t white[4] = { 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF };
    struct gfx_surface w;
    gfx_surface_init(&w, white, 2, 2, 2);
    gfx_blend(&dst, 0, 0, &w, gfx_rect_make(0, 0, 2, 2), 128);
    EXPECT(scratch[0], 0xFF808080);

    /* Scaling: 2x2 checkerboard to 8x8, nearest: blocks of 4x4. */
    static uint32_t checker[4] = { 0xFFFFFFFF, 0xFF000000, 0xFF000000, 0xFFFFFFFF };
    struct gfx_surface c;
    gfx_surface_init(&c, checker, 2, 2, 2);
    make(&dst, 8, 8, 0);
    gfx_blit_scaled(&dst, gfx_rect_make(0, 0, 8, 8), &c, gfx_rect_make(0, 0, 2, 2), 0);
    EXPECT(scratch[0], 0xFFFFFFFF);
    EXPECT(scratch[3 * 8 + 3], 0xFFFFFFFF);
    EXPECT(scratch[3 * 8 + 4], 0xFF000000);
    EXPECT(scratch[7 * 8 + 7], 0xFFFFFFFF);
    /* Smooth: corners keep their colour, the middle is in between. */
    make(&dst, 8, 8, 0);
    gfx_blit_scaled(&dst, gfx_rect_make(0, 0, 8, 8), &c, gfx_rect_make(0, 0, 2, 2),
                    GFX_SCALE_SMOOTH);
    EXPECT(scratch[0], 0xFFFFFFFF);
    uint32_t mid = scratch[3 * 8 + 4] & 0xFF;
    EXPECT(mid > 40 && mid < 215, 1);
    /* Shrinking to nothing, or from nothing: no crash. */
    gfx_blit_scaled(&dst, gfx_rect_make(0, 0, 0, 5), &c, gfx_rect_make(0, 0, 2, 2), 0);
    gfx_blit_scaled(&dst, gfx_rect_make(0, 0, 5, 5), &c, gfx_rect_make(5, 5, 2, 2), 0);
}

/* ------------------------------------------------------------- text -- */

static void test_utf8(void)
{
    const char *text = "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";   /* A é € 😀 */
    const char *p = text, *end = text + strlen(text);
    EXPECT(gfx_utf8_next(&p, end), 'A');
    EXPECT(gfx_utf8_next(&p, end), 0xE9);
    EXPECT(gfx_utf8_next(&p, end), 0x20AC);
    EXPECT(gfx_utf8_next(&p, end), 0x1F600);
    EXPECT(p == end, 1);
    /* Broken input: each bad byte gives U+FFFD and progress. */
    static const char *const bad[] = {
        "\x80", "\xC0\xAF", "\xE0\x80\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80",
        "\xC3", "\xE2\x82", "\xFF",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        p = bad[i];
        end = p + strlen(p);
        EXPECT(gfx_utf8_next(&p, end), 0xFFFD);
        EXPECT(p == bad[i] + 1, 1);
    }
    char out[4];
    EXPECT(gfx_utf8_encode(0x20AC, out), 3);
    EXPECT((uint8_t)out[0], 0xE2);
    EXPECT(gfx_utf8_encode(0xD800, out), 0);
}

static void test_fonts(void)
{
    const struct gfx_font *sans = gfx_font_get(GFX_FONT_SANS, 13);
    EXPECT(sans->size, 13);
    EXPECT(gfx_font_get(GFX_FONT_SANS, 14)->size, 13);      /* nearest */
    EXPECT(gfx_font_get(GFX_FONT_SANS, 100)->size, 28);
    EXPECT(gfx_font_get(GFX_FONT_MONO, 1)->size, 14);
    EXPECT(gfx_font_get(GFX_FONT_MONO, 15)->monospace, 1);
    EXPECT(gfx_font_has(sans, 'A'), 1);
    EXPECT(gfx_font_has(sans, 0x20AC), 1);                   /* € */
    EXPECT(gfx_font_has(sans, 0x1F600), 0);
    EXPECT(gfx_font_glyph(sans, 0x1F600)->codepoint, '?');   /* the fallback */

    /* Widths add up; proportional: 'm' wider than 'i'. */
    EXPECT(gfx_text_width(sans, ""), 0);
    EXPECT(gfx_text_width(sans, "m") > gfx_text_width(sans, "i"), 1);
    int32_t ab = gfx_text_width(sans, "ab");
    EXPECT(ab >= gfx_text_width(sans, "a") + gfx_text_width(sans, "b") - 1, 1);
    EXPECT(gfx_text_width(sans, "a\tb") > ab, 1);
    const struct gfx_font *mono = gfx_font_get(GFX_FONT_MONO, 14);
    EXPECT(gfx_text_width(mono, "iiii"), gfx_text_width(mono, "mmmm"));

    /* Fitting and wrapping. */
    const char *text = "hello wonderful world";
    size_t length = strlen(text);
    EXPECT(gfx_text_fit(sans, text, length, 100000), length);
    EXPECT(gfx_text_fit(sans, text, length, 0), 0);
    size_t next;
    int32_t width = gfx_text_width(sans, "hello wonderful") + 2;
    EXPECT(gfx_text_line(sans, text, length, width, &next), strlen("hello wonderful"));
    EXPECT(next, strlen("hello wonderful "));
    EXPECT(gfx_text_line(sans, "a\nb", 3, 1000, &next), 1);
    EXPECT(next, 2);
    /* One huge word in a tiny width: split, but always progressing. */
    EXPECT(gfx_text_line(sans, "abcdefgh", 8, 1, &next), 1);
    EXPECT(next, 1);
    EXPECT(gfx_text_wrapped_height(sans, "one two three four five six", 40) >=
           3 * sans->line_height, 1);
    EXPECT(gfx_text_wrapped_height(sans, "", 100), 0);

    /* Drawing returns the pen position = the width. */
    struct gfx_surface s;
    make(&s, 64, 32, 0xFF000000);
    EXPECT(gfx_draw_text(&s, sans, 0, 0, "Hi", 0xFFFFFFFF), gfx_text_width(sans, "Hi"));
    EXPECT(count_not(&s, 0xFF000000) > 10, 1);
    /* Text cut with an ellipsis stays inside its width. */
    make(&s, 64, 32, 0xFF000000);
    gfx_draw_text_fit(&s, sans, 0, 0, "A rather long sentence", 40, 0xFFFFFFFF);
    int beyond = 0;
    for (int32_t y = 0; y < 32; y++)
        for (int32_t x = 41; x < 64; x++)
            if (scratch[y * 64 + x] != 0xFF000000)
                beyond++;
    EXPECT(beyond, 0);
}

/* --------------------------------------------------------- font file -- */

/* Missing font file: every font is a built-in one, and text still draws.
 * Runs FIRST, before anything has asked for a font. */
static void test_font_fallback(void)
{
    gfx_font_use_path("/res/fonts/missing.kfp");
    const struct gfx_font *sans = gfx_font_get(GFX_FONT_SANS, 28);
    EXPECT(sans == gfx_font_builtin(GFX_FONT_SANS), 1);
    EXPECT(gfx_font_get(GFX_FONT_SANS_BOLD, 16) == gfx_font_builtin(GFX_FONT_SANS_BOLD), 1);
    EXPECT(gfx_font_exact(GFX_FONT_MONO, 24) == gfx_font_builtin(GFX_FONT_MONO), 1);
    EXPECT(gfx_font_builtin(GFX_FONT_MONO)->monospace, 1);
    EXPECT(gfx_font_builtin(GFX_FONT_MONO)->size, 14);
    EXPECT(gfx_font_builtin(GFX_FONT_SANS)->size, 13);
    struct gfx_font_status st;
    gfx_font_status(&st);
    EXPECT(st.tried && !st.loaded, 1);
    EXPECT(strstr(st.why, "can't open it") != NULL, 1);
    struct gfx_surface s;
    make(&s, 64, 32, 0xFF000000);
    EXPECT(gfx_draw_text(&s, sans, 0, 0, "Hi", 0xFFFFFFFF) > 0, 1);
    EXPECT(count_not(&s, 0xFF000000) > 10, 1);
    gfx_font_use_path(NULL);
}

static uint8_t *read_whole(const char *path, size_t *size)
{
    struct file_info info;
    if (file_stat(path, &info) < 0)
        return NULL;
    uint8_t *data = malloc(info.size);
    int h = file_open(path, FILE_READ);
    if (data == NULL || h < 0) {
        free(data);
        if (h >= 0)
            handle_close(h);
        return NULL;
    }
    long n = file_read(h, data, info.size);
    handle_close(h);
    if (n != (long)info.size) {
        free(data);
        return NULL;
    }
    *size = info.size;
    return data;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

#define DAMAGED_FONT "/tmp/gfxtest-font.kfp"

/* Write `size` bytes of `data` as a font file and open it with the
 * loader's own code: refused, with a reason containing `why`. */
static void expect_font_refused(const uint8_t *data, size_t size, const char *why, int line)
{
    int h = file_open(DAMAGED_FONT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0 || file_write(h, data, size) != (long)size) {
        printf("gfxtest: FAILED line %d: can't write %s\n", line, DAMAGED_FONT);
        failures++;
        if (h >= 0)
            handle_close(h);
        return;
    }
    handle_close(h);
    static struct gfx_font_pack_font out[GFX_FONT_PACK_MAX];
    void *mapping;
    size_t mapping_size;
    char reason[96];
    size_t n = gfx_font_pack_open(DAMAGED_FONT, out, GFX_FONT_PACK_MAX, &mapping, &mapping_size,
                                  reason, sizeof reason);
    if (n != 0 || strstr(reason, why) == NULL) {
        printf("gfxtest: FAILED line %d: damaged font file: %zu fonts, \"%s\" (expected \"%s\")\n",
               line, n, reason, why);
        failures++;
        gfx_font_pack_unmap(mapping, mapping_size);
    }
}

static void test_font_pack(void)
{
    /* This program's fonts came from the file: no built-in one. */
    const struct gfx_font *mono = gfx_font_get(GFX_FONT_MONO, 14);
    struct gfx_font_status st;
    gfx_font_status(&st);
    EXPECT(st.loaded, 1);
    EXPECT(st.fonts, FONT_GOLDEN_COUNT);
    EXPECT(st.fallbacks, 0);
    EXPECT(st.why[0], 0);
    EXPECT(mono != gfx_font_builtin(GFX_FONT_MONO), 1);
    EXPECT(gfx_font_exact(GFX_FONT_MONO, 20)->size, 20);
    EXPECT(gfx_font_exact(GFX_FONT_SANS, 20)->size, 20);
    EXPECT(gfx_font_exact(GFX_FONT_MONO, 18)->size, 16);      /* not in the file: nearest */

    /* Pixel for pixel what the compiled-in fonts drew (gfxtest_fonts.h):
     * without K1449's added letters as in December, whole as K1449 made. */
    uint32_t *pixels = malloc(FONT_DRAW_W * FONT_DRAW_H * sizeof *pixels);
    static struct gfx_glyph table[GFX_FONT_PACK_MAX_GLYPHS];
    EXPECT(pixels != NULL, 1);
    for (size_t i = 0; pixels != NULL && i < FONT_GOLDEN_COUNT; i++) {
        const struct font_golden *g = &font_golden[i], *whole = &font_golden_k1449[i];
        const struct gfx_font *f = gfx_font_exact((enum gfx_font_style)g->style, g->size);
        struct gfx_font before;
        if (f->size != g->size || !font_before_k1449(f, table, GFX_FONT_PACK_MAX_GLYPHS, &before) ||
            font_golden_content(&before) != g->content ||
            font_golden_drawn(&before, pixels) != g->drawn ||
            font_golden_content(f) != whole->content || font_golden_drawn(f, pixels) != whole->drawn) {
            printf("gfxtest: FAILED: font %d/%d is not the font that was compiled in\n",
                   g->style, g->size);
            failures++;
        }
    }
    /* The Display file (fontpack.h): the clock's font, from its own file,
     * as drawn; fonts.kfp itself has no Display font (older readers). */
    const struct gfx_font *clock = gfx_font_get(GFX_FONT_DISPLAY, 120);
    EXPECT(clock->size, 120);
    if (pixels != NULL && (font_golden_content(clock) != font_golden_display.content ||
                           font_golden_drawn(clock, pixels) != font_golden_display.drawn)) {
        printf("gfxtest: FAILED: the Display font is not the one drawn in December 2026\n");
        failures++;
    }
    /* The lock and welcome screens' faces (31 December 2026): found by
     * their exact size only; a size between them finds nothing, and the
     * nearest-size lookup still gives the clock of December 2026, never a
     * capitals-only face. */
    for (size_t i = 0; pixels != NULL && i < FONT_GOLDEN_FACES; i++) {
        const struct font_golden *g = &font_golden_faces[i];
        const struct gfx_font *f = gfx_font_find(GFX_FONT_DISPLAY, g->size);
        if (f == NULL || f->size != g->size || font_golden_content(f) != g->content ||
            font_golden_drawn(f, pixels) != g->drawn) {
            printf("gfxtest: FAILED: the Display face %d is missing or not as drawn\n", g->size);
            failures++;
        }
    }
    EXPECT(gfx_font_find(GFX_FONT_DISPLAY, 170) == NULL, 1);
    EXPECT(gfx_font_find((enum gfx_font_style)9, 13) == NULL, 1);
    EXPECT(gfx_font_get(GFX_FONT_DISPLAY, 168)->size, 120);
    EXPECT(gfx_font_find(GFX_FONT_SANS, 13) != NULL, 1);
    free(pixels);

    /* The loader on the real file, a missing one, a folder, damaged ones. */
    static struct gfx_font_pack_font out[GFX_FONT_PACK_MAX];
    void *mapping;
    size_t mapping_size;
    char why[96];
    /* What a program's first text costs: open, map, check it all (its
     * pages are in the page cache already, as they are for every program
     * but the first one that drew text since the boot). */
    uint64_t best = UINT64_MAX;
    for (int round = 0; round < 5; round++) {
        uint64_t start = uptime_ns();
        size_t n = gfx_font_pack_open(GFX_FONT_PACK_PATH, out, GFX_FONT_PACK_MAX, &mapping,
                                      &mapping_size, why, sizeof why);
        uint64_t took = uptime_ns() - start;
        EXPECT(n, FONT_GOLDEN_COUNT);
        gfx_font_pack_unmap(mapping, mapping_size);
        if (took < best)
            best = took;
    }
    printf("gfxtest: the font file is opened, mapped and checked in %lu us\n",
           (unsigned long)(best / 1000));
    EXPECT(gfx_font_pack_open("/res/fonts/missing.kfp", out, GFX_FONT_PACK_MAX, &mapping,
                              &mapping_size, why, sizeof why), 0);
    EXPECT(strstr(why, "can't open it") != NULL, 1);
    EXPECT(gfx_font_pack_open("/res/fonts", out, GFX_FONT_PACK_MAX, &mapping, &mapping_size,
                              why, sizeof why), 0);
    EXPECT(why[0] != 0, 1);

    size_t size = 0;
    uint8_t *good = read_whole(GFX_FONT_PACK_PATH, &size);
    EXPECT(good != NULL, 1);
    if (good == NULL)
        return;
    uint8_t *bad = malloc(size);
    EXPECT(bad != NULL, 1);
    if (bad == NULL) {
        free(good);
        return;
    }
    expect_font_refused(good, 0, "not a font file", __LINE__);
    expect_font_refused(good, size - 1, "not the size it says", __LINE__);
    memcpy(bad, good, size);
    bad[0] = 'Q';
    expect_font_refused(bad, size, "wrong magic", __LINE__);
    memcpy(bad, good, size);
    bad[8] = 9;                                              /* version 9 */
    expect_font_refused(bad, size, "version", __LINE__);
    memcpy(bad, good, size);
    uint8_t *entry = bad + 32 + 64 * 3;                       /* the fourth font */
    put32(entry + 52, 0xFFFFFF00u);                           /* bitmaps far too long */
    expect_font_refused(bad, size, "bitmaps are outside", __LINE__);
    memcpy(bad, good, size);
    uint8_t *glyph = bad + get32(entry + 40) + 16 * 40;       /* its 41st glyph */
    put32(glyph + 12, get32(entry + 52));                     /* bitmap at the very end */
    glyph[8] = 9;
    glyph[9] = 9;
    expect_font_refused(bad, size, "bitmap is outside", __LINE__);
    memcpy(bad, good, size);
    uint8_t *latin1 = bad + get32(entry + 44);
    latin1[2 * 'A'] ^= 1;                                     /* 'A' names 'B' or '@' */
    expect_font_refused(bad, size, "Latin-1", __LINE__);
    memcpy(bad, good, size);
    bad[32 + 64 * 1 + 26] = bad[32 + 26];                     /* two Sans 11 */
    bad[32 + 64 * 1 + 28] = bad[32 + 28];
    bad[32 + 64 * 1 + 30] = bad[32 + 30];
    bad[32 + 64 * 1 + 32] = bad[32 + 32];
    expect_font_refused(bad, size, "same style and size", __LINE__);

    /* A program given a damaged file draws with the built-in fonts. */
    gfx_font_use_path(DAMAGED_FONT);
    EXPECT(gfx_font_get(GFX_FONT_SANS, 13) == gfx_font_builtin(GFX_FONT_SANS), 1);
    gfx_font_status(&st);
    EXPECT(st.tried && !st.loaded && strstr(st.why, "refused") != NULL, 1);
    gfx_font_use_path(NULL);
    EXPECT(gfx_font_get(GFX_FONT_SANS, 13) != gfx_font_builtin(GFX_FONT_SANS), 1);
    file_delete(DAMAGED_FONT);
    free(bad);
    free(good);
}

/* ----------------------------------------------------------- damage -- */

static void test_damage(void)
{
    struct gfx_damage d;
    gfx_damage_init(&d, gfx_rect_make(0, 0, 1000, 1000));
    EXPECT(gfx_damage_empty(&d), 1);
    gfx_damage_add(&d, gfx_rect_make(10, 10, 10, 10));
    gfx_damage_add(&d, gfx_rect_make(12, 12, 10, 10));     /* overlaps: merged */
    EXPECT(d.count, 1);
    gfx_damage_add(&d, gfx_rect_make(500, 500, 10, 10));   /* far: separate */
    EXPECT(d.count, 2);
    gfx_damage_add(&d, gfx_rect_make(-50, -50, 10, 10));   /* outside: ignored */
    EXPECT(d.count, 2);
    /* Many scattered rectangles never overflow, never overlap. */
    for (int i = 0; i < 500; i++)
        gfx_damage_add(&d, gfx_rect_make((i * 7919) % 990, (i * 104729) % 990, 6, 6));
    EXPECT(d.count < GFX_DAMAGE_MAX, 1);
    int overlaps = 0;
    for (uint32_t i = 0; i < d.count; i++)
        for (uint32_t j = i + 1; j < d.count; j++)
            if (gfx_rect_overlaps(d.rects[i], d.rects[j]))
                overlaps++;
    EXPECT(overlaps, 0);
    EXPECT(gfx_damage_area(&d) <= 1000000, 1);
    gfx_damage_all(&d);
    EXPECT(d.count, 1);
    EXPECT(gfx_damage_area(&d), 1000000);
}

/* ----------------------------------------------------- pointer shapes -- */

/* The pointer's shapes (user/wm/cursor.c): each draws inside its own
 * rectangle; WM_CURSOR_NONE (K343, a film in full screen) has none and
 * draws nothing; an unknown shape is the arrow. */
static void test_cursors(void)
{
    struct gfx_surface s;
    for (int c = 0; c < WM_CURSOR_COUNT; c++) {
        make(&s, 64, 64, 0x00808080);
        wm_cursor_draw(&s, (enum wm_cursor)c, 30, 30);
        struct gfx_rect r = wm_cursor_rect((enum wm_cursor)c, 30, 30);
        int32_t inside = 0;
        for (int32_t y = 0; y < 64; y++)
            for (int32_t x = 0; x < 64; x++)
                if (scratch[y * 64 + x] != 0x00808080 &&
                    x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
                    inside++;
        EXPECT(count_not(&s, 0x00808080), inside);      /* never outside its rect */
        EXPECT(inside > 0, c != WM_CURSOR_NONE);
    }
    EXPECT(gfx_rect_empty(wm_cursor_rect(WM_CURSOR_NONE, 30, 30)), 1);
    struct gfx_rect arrow = wm_cursor_rect(WM_CURSOR_ARROW, 5, 6);
    struct gfx_rect unknown = wm_cursor_rect((enum wm_cursor)99, 5, 6);
    EXPECT(unknown.x == arrow.x && unknown.y == arrow.y && unknown.w == arrow.w &&
           unknown.h == arrow.h, 1);
}

/* -------------------------------------------------------------- BMP -- */

static void test_bmp(void)
{
    /* Encode a surface with transparency, decode it again. */
    static uint32_t pixels[7 * 5], back[7 * 5];
    struct gfx_surface s, t;
    gfx_surface_init(&s, pixels, 7, 5, 7);
    for (int i = 0; i < 35; i++)
        pixels[i] = gfx_premultiply(gfx_rgba((uint32_t)i * 7, 255 - (uint32_t)i, 40,
                                             i % 3 == 0 ? 255 : (uint32_t)i * 7));
    static uint8_t file[1024];
    size_t size = gfx_bmp_encoded_size(7, 5, true);
    EXPECT(size, 14 + 108 + 7 * 5 * 4);
    EXPECT(gfx_bmp_encode(&s, gfx_surface_rect(&s), true, file, sizeof file), (int64_t)size);
    struct gfx_bmp_info info;
    EXPECT(gfx_bmp_info(file, size, &info), GFX_BMP_OK);
    EXPECT(info.width == 7 && info.height == 5 && info.has_alpha, 1);
    gfx_surface_init(&t, back, 7, 5, 7);
    EXPECT(gfx_bmp_decode(file, size, &t), GFX_BMP_OK);
    int different = 0;
    for (int i = 0; i < 35; i++) {
        /* Premultiplied values survive a straight round trip within 1. */
        for (int shift = 0; shift < 32; shift += 8) {
            int a = (int)(pixels[i] >> shift & 0xFF), b = (int)(back[i] >> shift & 0xFF);
            if (a - b > 1 || b - a > 1)
                different++;
        }
    }
    EXPECT(different, 0);

    /* 24-bit: rows padded, opaque. */
    size = gfx_bmp_encoded_size(7, 5, false);
    EXPECT(size, 14 + 40 + 24 * 5);                    /* 7*3 = 21 -> 24 */
    EXPECT(gfx_bmp_encode(&s, gfx_surface_rect(&s), false, file, sizeof file), (int64_t)size);
    EXPECT(gfx_bmp_decode(file, size, &t), GFX_BMP_OK);
    EXPECT(back[0] >> 24, 255);

    /* Too little room; damaged files; a surface too small. */
    EXPECT(gfx_bmp_encode(&s, gfx_surface_rect(&s), false, file, 10), GFX_BMP_NO_ROOM);
    EXPECT(gfx_bmp_info(file, 20, &info), GFX_BMP_TRUNCATED);
    EXPECT(gfx_bmp_info("PK\3\4", 4, &info), GFX_BMP_NOT_BMP);
    /* The last row's padding (3 bytes here) may be missing - some writers
     * leave it out - but not a byte more. */
    EXPECT(gfx_bmp_info(file, size - 3, &info), GFX_BMP_OK);
    EXPECT(gfx_bmp_info(file, size - 4, &info), GFX_BMP_TRUNCATED);
    struct gfx_surface tiny;
    gfx_surface_init(&tiny, back, 3, 3, 3);
    EXPECT(gfx_bmp_decode(file, size, &tiny), GFX_BMP_NO_ROOM);
    /* Every truncation of a valid file fails cleanly, never crashes. */
    int refused = 0;
    for (size_t cut = 0; cut < size - 3; cut++)
        if (gfx_bmp_decode(file, cut, &t) != GFX_BMP_OK)
            refused++;
    EXPECT(refused, (int64_t)(size - 3));
}

/* ------------------------------------------------ files & resources -- */

static void test_files(void)
{
    struct gfx_surface icon;
    const char *detail = NULL;
    int r = gfx_image_load("/res/folder.bmp", &icon, &detail);
    EXPECT(r, 0);
    if (r == 0) {
        EXPECT(icon.width == 48 && icon.height == 48, 1);
        EXPECT(gfx_get_pixel(&icon, 0, 0) >> 24, 0);            /* transparent corner */
        EXPECT(gfx_get_pixel(&icon, 24, 30) >> 24, 255);        /* solid middle */
        /* Save it and load it back: the same pixels (within rounding). */
        EXPECT(gfx_image_save("/tmp/gfxtest.bmp", &icon, gfx_surface_rect(&icon), true), 0);
        struct gfx_surface again;
        EXPECT(gfx_image_load("/tmp/gfxtest.bmp", &again, NULL), 0);
        if (again.pixels != NULL) {
            int different = 0;
            for (int32_t y = 0; y < 48; y++)
                for (int32_t x = 0; x < 48; x++) {
                    uint32_t a = gfx_get_pixel(&icon, x, y), b = gfx_get_pixel(&again, x, y);
                    for (int shift = 0; shift < 32; shift += 8) {
                        int d = (int)(a >> shift & 0xFF) - (int)(b >> shift & 0xFF);
                        if (d > 1 || d < -1)
                            different++;
                    }
                }
            EXPECT(different, 0);
            gfx_surface_free(&again);
        }
        /* A save over it that fails half way (the disk refuses the sync)
         * leaves the old picture whole: a safe save, never written in
         * place (audit 15, r2 F5). */
        struct file_info before, after;
        EXPECT(file_stat("/tmp/gfxtest.bmp", &before), 0);
        file_save_fail_step = FILE_SAVE_FAIL_SYNC;
        EXPECT(gfx_image_save("/tmp/gfxtest.bmp", &icon, gfx_rect_make(0, 0, 8, 8), false), -EIO);
        file_save_fail_step = 0;
        EXPECT(file_stat("/tmp/gfxtest.bmp", &after), 0);
        EXPECT(after.size == before.size, 1);
        EXPECT(gfx_image_load("/tmp/gfxtest.bmp", &again, NULL), 0);
        if (again.pixels != NULL) {
            EXPECT(again.width == 48 && again.height == 48, 1);
            gfx_surface_free(&again);
        }
        file_delete("/tmp/gfxtest.bmp");
        gfx_surface_free(&icon);
    }
    EXPECT(gfx_image_load("/res/no-such.bmp", &icon, NULL), -ENOENT);
    EXPECT(icon.pixels == NULL, 1);
    /* A program is not an image. */
    EXPECT(gfx_image_load("/bin/hello", &icon, &detail), -EINVAL);
    EXPECT(detail != NULL, 1);
    EXPECT(gfx_image_load("/res", &icon, NULL), -EISDIR);
    /* Surface allocation refuses nonsense. */
    struct gfx_surface s;
    EXPECT(gfx_surface_alloc(&s, 0, 10), -EINVAL);
    EXPECT(gfx_surface_alloc(&s, 100000, 10), -EINVAL);
    EXPECT(gfx_surface_alloc(&s, 10, 10), 0);
    EXPECT(gfx_get_pixel(&s, 5, 5), 0);
    gfx_surface_free(&s);
}

/* ----------------------------------------------------------- display -- */

/* Wait until we're the foreground program (the kernel test makes us so
 * right after starting us; we may get here first). */
static int open_display(struct display_info *info)
{
    int handle = -EPERM;
    for (int tries = 0; tries < 200 && handle == -EPERM; tries++) {
        handle = display_open(info);
        if (handle == -EPERM)
            sleep_ms(10);
    }
    return handle;
}

static void test_display(void)
{
    struct display_info info;
    int r = display_info(&info);
    if (r == -ENODEV) {
        printf("gfxtest: no screen, display tests skipped\n");
        return;
    }
    EXPECT(r, 0);
    EXPECT(info.width > 0 && info.height > 0, 1);
    EXPECT(info.format, DISPLAY_FORMAT_XRGB8888);
    EXPECT(display_info((struct display_info *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall2(SYS_DISPLAY_OPEN, 2, 0), -EINVAL);          /* unknown flag */
    EXPECT(syscall2(SYS_DISPLAY_OPEN, DISPLAY_OPEN_SECURE, 0), -EPERM); /* not the secure screen */
    EXPECT(syscall2(SYS_DISPLAY_OPEN, 0, KERNEL_ADDRESS), -EFAULT);

    struct display_info got;
    int handle = open_display(&got);
    EXPECT(handle >= 0, 1);
    if (handle < 0)
        return;
    EXPECT(got.width == info.width && got.height == info.height, 1);
    EXPECT(display_open(NULL), -EBUSY);                         /* one owner */

    struct gfx_surface frame;
    EXPECT(gfx_surface_alloc(&frame, (int32_t)info.width, (int32_t)info.height), 0);
    gfx_fill_gradient(&frame, gfx_surface_rect(&frame), gfx_rgb(20, 40, 90),
                      gfx_rgb(90, 40, 120), GFX_VERTICAL);
    struct display_frame f = { frame.pixels, info.width, info.height, info.width, 0 };
    EXPECT(display_present(handle, &f, NULL, 0), 0);            /* all of it */
    struct display_rect rects[3] = {
        { 10, 10, 50, 50 },
        { -100, -100, 200, 200 },                               /* clipped */
        { (int32_t)info.width - 5, 0, 1000000, 1000000 },        /* clipped */
    };
    EXPECT(display_present(handle, &f, rects, 3), 0);
    struct display_rect odd[2] = { { 5, 5, -10, 10 }, { INT32_MAX, INT32_MAX, INT32_MAX, 1 } };
    EXPECT(display_present(handle, &f, odd, 2), 0);             /* nothing to do */

    /* Bad arguments. */
    EXPECT(display_present(handle, &f, rects, DISPLAY_PRESENT_MAX_RECTS + 1), -EINVAL);
    EXPECT(display_present(handle, &f, (struct display_rect *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(display_present(handle, (struct display_frame *)KERNEL_ADDRESS, NULL, 0), -EFAULT);
    struct display_frame bad = f;
    bad.width = info.width - 1;
    EXPECT(display_present(handle, &bad, NULL, 0), -EINVAL);    /* wrong size */
    bad = f;
    bad.stride = info.width - 1;
    EXPECT(display_present(handle, &bad, NULL, 0), -EINVAL);
    bad = f;
    bad.pixels = (const uint32_t *)KERNEL_ADDRESS;
    EXPECT(display_present(handle, &bad, NULL, 0), -EFAULT);
    bad = f;
    bad.stride = 1u << 20;              /* an absurd row length */
    EXPECT(display_present(handle, &bad, NULL, 0), -EINVAL);
    bad = f;
    bad.reserved = 1;
    EXPECT(display_present(handle, &bad, NULL, 0), -EINVAL);
    EXPECT(display_present(handle + 1, &f, NULL, 0), -EBADF);
    EXPECT(display_present(-1, &f, NULL, 0), -EBADF);

    /* Closing gives it back; then presents fail, and it can be opened again. */
    EXPECT(handle_close(handle), 0);
    EXPECT(display_present(handle, &f, NULL, 0), -EBADF);
    handle = display_open(NULL);
    EXPECT(handle >= 0, 1);
    if (handle >= 0)
        handle_close(handle);

    /* The helper used by real programs. */
    struct gfx_display d;
    EXPECT(gfx_display_open(&d), 0);
    if (d.handle >= 0) {
        EXPECT(gfx_display_present(&d), 0);
        EXPECT(d.presents, 1);
        EXPECT(gfx_display_present(&d), 0);                     /* no damage: no-op */
        EXPECT(d.presents, 1);
        gfx_damage_add(&d.damage, gfx_rect_make(0, 0, 10, 10));
        EXPECT(gfx_display_present(&d), 0);
        EXPECT(d.pixels_presented, (uint64_t)info.width * info.height + 100);
        gfx_display_close(&d);
    }
    gfx_surface_free(&frame);
}

/* Present from a fresh mapping nobody has touched: every page is
 * brought in during the present itself (the kernel test checks the
 * display lock is free meanwhile). The whole frame, then rectangles,
 * then more than 32 small ones (the many-rectangles path). */
static int untouched(void)
{
    struct display_info info;
    int handle = open_display(&info);
    if (handle < 0) {
        printf("gfxtest untouched: can't open the display: %s\n", error_name(-handle));
        return 1;
    }
    size_t bytes = (size_t)info.width * info.height * 4;
    int err = 0;
    uint32_t *pixels = memory_map(bytes, &err);
    EXPECT(pixels != NULL && err == 0, 1);
    if (pixels != NULL) {
        struct display_frame f = { pixels, info.width, info.height, info.width, 0 };
        EXPECT(display_present(handle, &f, NULL, 0), 0);
        memory_unmap(pixels);
    }
    pixels = memory_map(bytes, &err);
    EXPECT(pixels != NULL && err == 0, 1);
    if (pixels != NULL) {
        struct display_frame f = { pixels, info.width, info.height, info.width, 0 };
        struct display_rect rects[40];
        for (int i = 0; i < 40; i++)
            rects[i] = (struct display_rect){ (int32_t)(i * 7 % info.width), i * 9, 5, 5 };
        EXPECT(display_present(handle, &f, rects, 3), 0);
        EXPECT(display_present(handle, &f, rects, 40), 0);
        memory_unmap(pixels);
    }
    handle_close(handle);
    return failures;
}

/* Own the screen until the user takes it back. */
static int hold(void)
{
    struct gfx_display d;
    int r = -EPERM;
    for (int tries = 0; tries < 200 && r == -EPERM; tries++) {
        r = gfx_display_open(&d);
        if (r == -EPERM)
            sleep_ms(10);
    }
    if (r < 0) {
        printf("gfxtest hold: can't open the display: %s\n", error_name(-r));
        return 2;
    }
    gfx_clear(&d.frame, gfx_rgb(80, 20, 20));
    /* At most 10 seconds, then give up. */
    for (int i = 0; i < 1000; i++) {
        gfx_damage_all(&d.damage);
        r = gfx_display_present(&d);
        if (r == -EPIPE) {
            gfx_display_close(&d);
            return 0;
        }
        sleep_ms(10);
    }
    gfx_display_close(&d);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "hold") == 0)
        return hold();
    if (argc > 1 && strcmp(argv[1], "untouched") == 0)
        return untouched();
    test_font_fallback();               /* first: before any font is loaded */
    test_colours();
    test_rects();
    test_clipping();
    test_blending();
    test_smooth_shapes();
    test_blits();
    test_utf8();
    test_fonts();
    test_font_pack();
    test_damage();
    test_cursors();
    test_bmp();
    test_files();
    test_display();
    if (failures == 0)
        printf("gfxtest: all tests passed\n");
    return failures;
}
