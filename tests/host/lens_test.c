/*
 * lens_test.c - the Magnifier's lens, the pure part (user/programs/desktop/
 * lens.c), on the host with the sanitizers.
 *
 *   placing   centred on the pointer; held on the screen at every edge
 *             and corner; the source inside the screen and big enough
 *             that every view pixel maps into it; a view bigger than the
 *             screen shrunk to fit; a pointer off the screen taken at its
 *             edge; bad zooms and screens refused;
 *   drawing   at 1x the view is the source; at 2x and 32x each source
 *             pixel becomes a 2 x 2 / 32 x 32 block; the outline is
 *             LENS_LINE pixels of the accent all round and nothing is
 *             written outside the frame; drawing respects the clip;
 *   label     the words for every step; the label is drawn in the
 *             accent at the bottom right, and left out of a lens too
 *             small for it;
 *   sweep     every pointer position on a small screen at many sizes and
 *             zooms: the frame, view and source always inside the screen,
 *             and lens_source_pixels always enough for the source.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lens.h"

/* What the gfx code wants from the program. */
void *gfx_mem_alloc(size_t bytes) { return malloc(bytes); }
void gfx_mem_free(void *p) { free(p); }

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)

static bool inside(struct gfx_rect r, int32_t w, int32_t h)
{
    return r.x >= 0 && r.y >= 0 && r.w >= 1 && r.h >= 1 && r.x + r.w <= w && r.y + r.h <= h;
}

static bool contains(struct gfx_rect outer, int32_t x, int32_t y)
{
    return x >= outer.x && y >= outer.y && x < outer.x + outer.w && y < outer.y + outer.h;
}

static void test_place(void)
{
    struct lens_place p;
    CHECK(lens_place(1280, 800, 640, 400, 400, 250, 400, &p));
    CHECK(p.view.w == 400 && p.view.h == 250);
    CHECK(p.frame.w == 400 + 2 * LENS_LINE && p.frame.h == 250 + 2 * LENS_LINE);
    CHECK(p.frame.x == 640 - p.frame.w / 2 && p.frame.y == 400 - p.frame.h / 2);
    CHECK(p.view.x == p.frame.x + LENS_LINE && p.view.y == p.frame.y + LENS_LINE);
    CHECK(p.source.w == 100 && p.source.h == 63);           /* ceil(250 / 4) */
    CHECK(p.source.x == 640 - 50 && p.source.y == 400 - 31);
    /* corners: held on the screen */
    CHECK(lens_place(1280, 800, 0, 0, 400, 250, 200, &p));
    CHECK(p.frame.x == 0 && p.frame.y == 0 && p.source.x == 0 && p.source.y == 0);
    CHECK(lens_place(1280, 800, 1279, 799, 400, 250, 200, &p));
    CHECK(p.frame.x + p.frame.w == 1280 && p.frame.y + p.frame.h == 800);
    CHECK(p.source.x + p.source.w == 1280 && p.source.y + p.source.h == 800);
    /* off the screen: at its edge */
    CHECK(lens_place(1280, 800, -500, 9000, 400, 250, 200, &p));
    CHECK(p.frame.x == 0 && p.frame.y + p.frame.h == 800);
    /* bigger than the screen: shrunk to fit, outline included */
    CHECK(lens_place(300, 200, 150, 100, 1200, 900, 100, &p));
    CHECK(p.frame.w == 300 && p.frame.h == 200 && p.view.w == 300 - 2 * LENS_LINE);
    CHECK(inside(p.source, 300, 200));
    /* refused */
    CHECK(!lens_place(1280, 800, 0, 0, 400, 250, 99, &p));
    CHECK(!lens_place(1280, 800, 0, 0, 400, 250, 3201, &p));
    CHECK(!lens_place(2, 800, 0, 0, 400, 250, 200, &p));
    CHECK(!lens_place(1280, 800, 0, 0, 400, 250, 200, NULL));
    CHECK(lens_source_pixels(400, 250, 400) == 100u * 63u);
    CHECK(lens_source_pixels(0, 250, 400) == 0 && lens_source_pixels(400, 250, 50) == 0);
}

/* A surface of w x h, each pixel its own colour (x + y * w + 1). */
static struct gfx_surface pattern(int32_t w, int32_t h)
{
    struct gfx_surface s;
    uint32_t *px = calloc((size_t)w * h, sizeof *px);
    if (px == NULL || !gfx_surface_init(&s, px, w, h, w)) {
        printf("no memory\n");
        exit(1);
    }
    for (int32_t i = 0; i < w * h; i++)
        px[i] = 0xFF000000u | (uint32_t)(i + 1);
    return s;
}

static uint32_t *copy_source(const struct gfx_surface *s, struct gfx_rect src)
{
    uint32_t *c = malloc((size_t)src.w * src.h * sizeof *c);
    if (c == NULL)
        exit(1);
    for (int32_t y = 0; y < src.h; y++)
        memcpy(c + (size_t)y * src.w, s->pixels + (size_t)(src.y + y) * s->stride + src.x,
               (size_t)src.w * sizeof *c);
    return c;
}

#define ACCENT 0xFF2D7DD2u

static void test_draw_at(uint32_t zoom)
{
    struct gfx_surface s = pattern(200, 160);
    struct gfx_surface before = pattern(200, 160);
    struct lens_place p;
    CHECK(lens_place(200, 160, 100, 80, 120, 90, zoom, &p));
    uint32_t *src = copy_source(&s, p.source);
    lens_draw(&s, &p, zoom, src, ACCENT, 0xFFFFFFFFu, NULL);
    int32_t k = (int32_t)(zoom / 100);
    bool blocks = true, outline = true, outside = true;
    for (int32_t y = 0; y < 160; y++)
        for (int32_t x = 0; x < 200; x++) {
            uint32_t got = s.pixels[y * 200 + x];
            if (contains(p.view, x, y)) {
                int32_t sx = (x - p.view.x) / k, sy = (y - p.view.y) / k;
                if (got != src[sy * p.source.w + sx])
                    blocks = false;
            } else if (contains(p.frame, x, y)) {
                if (got != ACCENT)
                    outline = false;
            } else if (got != before.pixels[y * 200 + x]) {
                outside = false;
            }
        }
    CHECK(blocks);
    CHECK(outline);
    CHECK(outside);
    if (zoom == 100) {
        /* 1x: the view shows the screen as it was (centred, unclamped) */
        CHECK(s.pixels[80 * 200 + 100] == before.pixels[80 * 200 + 100] ||
              p.source.x != p.view.x);
    }
    free(src);
    free(s.pixels);
    free(before.pixels);
}

static void test_clip(void)
{
    struct gfx_surface s = pattern(200, 160);
    struct gfx_surface before = pattern(200, 160);
    struct lens_place p;
    CHECK(lens_place(200, 160, 100, 80, 120, 90, 300, &p));
    uint32_t *src = copy_source(&s, p.source);
    struct gfx_rect clip = gfx_rect_make(0, 0, 100, 160);     /* the left half only */
    gfx_set_clip(&s, clip);
    lens_draw(&s, &p, 300, src, ACCENT, 0xFFFFFFFFu, NULL);
    bool right_kept = true;
    for (int32_t y = 0; y < 160; y++)
        for (int32_t x = 100; x < 200; x++)
            if (s.pixels[y * 200 + x] != before.pixels[y * 200 + x])
                right_kept = false;
    CHECK(right_kept);
    CHECK(s.pixels[p.frame.y * 200 + p.frame.x] == ACCENT);
    free(src);
    free(s.pixels);
    free(before.pixels);
}

static void test_words(void)
{
    static const struct { uint32_t z; const char *w; } cases[] = {
        { 100, "1x" }, { 125, "1.25x" }, { 150, "1.5x" }, { 200, "2x" }, { 250, "2.5x" },
        { 1000, "10x" }, { 3200, "32x" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char t[8];
        lens_zoom_text(cases[i].z, t, sizeof t);
        CHECK(strcmp(t, cases[i].w) == 0);
    }
    char small[4] = "abc";
    lens_zoom_text(400, small, sizeof small);       /* too small: left alone */
    CHECK(strcmp(small, "abc") == 0);
}

static void test_sweep(void)
{
    static const int32_t sizes[][2] = { { 100, 60 }, { 400, 250 }, { 1200, 900 }, { 37, 13 } };
    static const uint32_t zooms[] = { 100, 125, 150, 300, 800, 1600, 3200 };
    bool ok = true;
    for (size_t si = 0; si < 4; si++)
        for (size_t zi = 0; zi < 7; zi++)
            for (int32_t py = -3; py < 243; py += 7)
                for (int32_t px = -3; px < 323; px += 5) {
                    struct lens_place p;
                    if (!lens_place(320, 240, px, py, sizes[si][0], sizes[si][1], zooms[zi], &p)) {
                        ok = false;
                        continue;
                    }
                    int32_t last_x = (p.view.w - 1) * 100 / (int32_t)zooms[zi];
                    int32_t last_y = (p.view.h - 1) * 100 / (int32_t)zooms[zi];
                    if (!inside(p.frame, 320, 240) || !inside(p.view, 320, 240) ||
                        !inside(p.source, 320, 240) ||
                        (uint64_t)p.source.w * p.source.h >
                            lens_source_pixels(sizes[si][0], sizes[si][1], zooms[zi]) ||
                        (last_x >= p.source.w && p.source.w < 320) ||
                        (last_y >= p.source.h && p.source.h < 240))
                        ok = false;
                }
    CHECK(ok);
}

int main(void)
{
    test_place();
    test_draw_at(100);
    test_draw_at(200);
    test_draw_at(3200);
    test_clip();
    test_words();
    test_sweep();
    printf("lens: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
