/*
 * selftest.c - `login --selftest`: the randomness line's rules and its
 * golden image, without a screen (src/proc/login_selftest_test.c runs it).
 *
 *   - when the line is shown (only while the generator is not ready, and
 *     only when the kernel answered) and how far the bar fills;
 *   - the kernel's answer itself: HWINFO_RANDOM is there and, in the test
 *     kernel (seeded at boot), says ready - so the line is not shown;
 *   - THE GOLDEN IMAGE: the line drawn at 96 of 256 bits on the login
 *     screen's plain background, into a picture in memory, hashed (FNV-1a
 *     over the pixels, as gfxtest's fonts are), and compared with the hash
 *     of the picture the owner saw (tests/login-shots.sh makes the PNG).
 *     A change to the look changes the hash: then the new picture is
 *     looked at, and the number below made again (the test prints it).
 *     The same picture with a ready generator must be the background
 *     alone: nothing drawn.
 *
 * The exit code is the number of failed checks.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "login.h"

/* The picture of the line at 96/256 bits, 640 x 80, on (0x12, 0x3C, 0x6E),
 * Sans 13 (December 2026). */
#define GOLDEN_RANDOMNESS 0xb1c8af8035affc34ull

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("login selftest: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static uint64_t hash_surface(const struct gfx_surface *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int32_t y = 0; y < s->height; y++) {
        const uint32_t *row = s->pixels + (size_t)y * (size_t)s->stride;
        for (int32_t x = 0; x < s->width; x++) {
            uint32_t p = row[x];
            for (int i = 0; i < 4; i++) {
                h ^= (p >> (8 * i)) & 0xFF;
                h *= 0x100000001b3ull;
            }
        }
    }
    return h;
}

static void test_rules(void)
{
    struct login_randomness r = { .known = true, .ready = false, .bits = 96, .goal = 256 };
    CHECK(login_randomness_shown(&r));
    r.ready = true;
    CHECK(!login_randomness_shown(&r));
    r.ready = false;
    r.known = false;
    CHECK(!login_randomness_shown(&r));         /* an older kernel: nothing */

    CHECK(login_randomness_fill(0, 256, 300) == 0);
    CHECK(login_randomness_fill(128, 256, 300) == 150);
    CHECK(login_randomness_fill(255, 256, 300) == 298);
    CHECK(login_randomness_fill(256, 256, 300) == 300);
    CHECK(login_randomness_fill(5000, 256, 300) == 300);
    CHECK(login_randomness_fill(10, 0, 300) == 0);
    CHECK(login_randomness_fill(10, 256, 0) == 0);
    CHECK(login_randomness_fill(UINT32_MAX - 1, UINT32_MAX, 300) == 299);
}

static void test_kernel(void)
{
    struct login_randomness r;
    CHECK(login_randomness_read(&r));
    CHECK(r.known);
    CHECK(r.goal == 256);
    /* The test kernel is seeded at boot (the CPU or the jitter). */
    CHECK(r.ready);
    CHECK(!login_randomness_shown(&r));
}

static void test_golden(void)
{
    const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS, 13);
    CHECK(font != NULL);
    struct gfx_surface s;
    if (font == NULL || gfx_surface_alloc(&s, 640, 80) < 0) {
        CHECK(!"a picture in memory");
        return;
    }
    gfx_clear(&s, gfx_rgb(0x12, 0x3C, 0x6E));
    uint64_t plain = hash_surface(&s);
    struct login_randomness ready = { .known = true, .ready = true, .bits = 300, .goal = 256 };
    CHECK(login_draw_randomness(&s, 320, 20, 300, font, &ready) == 20);
    CHECK(hash_surface(&s) == plain);           /* ready: nothing drawn */

    struct login_randomness r = { .known = true, .ready = false, .bits = 96, .goal = 256 };
    int32_t below = login_draw_randomness(&s, 320, 20, 300, font, &r);
    CHECK(below == 20 + font->line_height + 8 + 4);
    uint64_t h = hash_surface(&s);
    if (h != GOLDEN_RANDOMNESS)
        printf("login selftest: the randomness line's picture hashes to 0x%016llx "
               "(golden 0x%016llx)\n", (unsigned long long)h,
               (unsigned long long)GOLDEN_RANDOMNESS);
    CHECK(h == GOLDEN_RANDOMNESS);
    gfx_surface_free(&s);
}

int login_selftest(void)
{
    test_rules();
    test_kernel();
    test_golden();
    printf("login selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
