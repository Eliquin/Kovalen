/*
 * login_test.c - the login and lock screens' shared drawing on the host
 * (user/programs/login/backdrop.c): the code the system builds, drawn into
 * pictures in memory and checked by hash.
 *
 *   login_test FONTS.kfp DISPLAY.kfp WALLPAPER.png [--out DIR]
 *
 *   - THE FIRST STAGE (owner, 25 December 2026; welcome.c): the face, the
 *     Log in button and the corner row on the gradient backdrop at 800 x 600,
 *     plain, with its focus ring and in high contrast, hash to
 *     LOGIN_GOLDEN_FIRST / _RING / _HC - the same numbers `login
 *     --selftest` checks for the real screen in Kovalen (selftest.c), so
 *     host and system draw the same pixels. At every size from 640 x 480
 *     to 3840 x 2160 and every text size the button sits centred and low,
 *     the row's items right to left under it, each menu inside the screen
 *     above its item, and every item and menu row is found where it is
 *     drawn. The names and the meaning text, with hostile quoting.
 *   - THE FACE (face.c, 31 December 2026): the day, the clock and the
 *     calendar both screens show. At 9 screen sizes from 640 x 480 to
 *     3840 x 2160, 3 text sizes, both clocks and every date order and
 *     week start, every part is inside the screen, above the curtain's
 *     hint and the Log in button (the same bottom for both screens),
 *     apart from the others; the calendar is there in full or not at all
 *     (the smallest screens leave it out); the large screens get the
 *     large faces. The day word's spacing and the clock's box don't move
 *     from day to day; the texts in both clocks and the three orders; the
 *     week start moves today's cell; no time, a bad time or a tiny screen
 *     shows no face; the ink stays inside the parts; a new minute changes
 *     only the clock's box; without the Display faces the fallback fonts.
 *     The kernel look's mapping (login_face_look_from_lock) and the tick.
 *   - THE CURTAIN: login_curtain_golden_view at 800 x 600 hashes to
 *     LOGIN_GOLDEN_CURTAIN, in high contrast _HC, at 150 % text (1920 x
 *     1080) _150, 12-hour with weeks from Sunday _12H, at 640 x 480
 *     _SMALL - the numbers `login --selftest` checks; its meaning text.
 *   - THE BLUR: a fixed test picture made sharp and blurred hashes to
 *     LOGIN_GOLDEN_BLUR - the lock screen's sign-in backdrop exactly as
 *     secure.c made it before the blur moved to backdrop.c. The blur is
 *     made once: a second call changes nothing. A sharp backdrop without
 *     a picture is the gradient; a blurred one is drawn when asked, the
 *     sharp one otherwise.
 *   - The real wallpaper (WALLPAPER.png, decoded by Kovalen's own decoder)
 *     covers screens of other shapes without failing.
 *   - THE ROOT PROMPT (K1400; rootprompt.c): root's password on the
 *     secure screen, at 800 x 600 on the gradient, in the dark theme, the
 *     light theme (res/themes/light.theme) and High contrast black, hashes
 *     to LOGIN_GOLDEN_ROOT_DARK / _LIGHT / _HC - the numbers `login
 *     --selftest` checks in Kovalen. At every size and text size the card
 *     is inside the screen, its parts in order, each control found where
 *     it is drawn; a not-system program and an agent's are marked; a long
 *     job wraps whole; the meaning text names every control.
 *   - WHAT A KEY TYPES (keys.c, audit 16 R2-1): events made by the
 *     kernel's own layouts (src/input/keymap.c) for German, French and
 *     Spanish: AltGr characters ('@', '€', '{', '\\', '|', '~') are typed,
 *     a dead accent that didn't combine comes first, Ctrl and left Alt
 *     type nothing, right Alt on the US layout types the plain letter -
 *     kui's rules, so a password set in Settings unlocks the screen.
 *
 * With --out DIR it also writes, as BMPs (tools/golden_png.py makes PNGs),
 * the curtain's golden pictures, the curtain on the real wallpaper
 * (normal, high contrast, 150 %, 12-hour), and the first stage on the
 * real wallpaper at 1920 x 1080 (the Legion; also 640 x 480, 1280 x 720,
 * 1366 x 768 and 3840 x 2160) in
 * the normal look and high contrast at 100 % and 150 % text, its focus
 * ring, each corner menu open (also Wi-Fi and a refused layout switch),
 * and the blurred sign-in backdrop; and the root prompt on the real
 * wallpaper in dark, light and high contrast, at 100 % and 150 %, a
 * not-system program's and an agent's, a wrong password.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/bmp.h"
#include "gfx/image.h"
#include "kui/theme.h"
#include "programs/login/login.h"
#include "abi/syscall.h"            /* LOGIN_SECURE_ROOT_WHAT_ROWS ... */
#include "abi/input.h"
#include "input/keymap.h"

bool kui_host_fonts(const char *path);
void kui_host_fonts_forget_display(bool forget);

/* What user/gfx/system.c gives a Kovalen program, from malloc here. */
int gfx_surface_alloc(struct gfx_surface *s, int32_t width, int32_t height)
{
    struct gfx_surface empty = { 0 };
    *s = empty;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
        return -1;
    uint32_t *pixels = calloc((size_t)width * (size_t)height, 4);
    if (pixels == NULL)
        return -1;
    if (!gfx_surface_init(s, pixels, width, height, width)) {
        free(pixels);
        *s = empty;
        return -1;
    }
    return 0;
}

void gfx_surface_free(struct gfx_surface *s)
{
    free(s->pixels);
    struct gfx_surface empty = { 0 };
    *s = empty;
}

void *gfx_mem_alloc(size_t bytes)
{
    return malloc(bytes);
}

void gfx_mem_free(void *p)
{
    free(p);
}

void *gfx_pixels_alloc(size_t bytes)
{
    return calloc(1, bytes);
}

void gfx_pixels_free(void *p)
{
    free(p);
}

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("login host test: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

/* FNV-1a over the pixels: selftest.c's hash. */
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

static void check_hash(const struct gfx_surface *s, uint64_t golden, const char *what)
{
    uint64_t h = hash_surface(s);
    if (h != golden)
        printf("login host test: %s hashes to 0x%016llx (golden 0x%016llx)\n", what,
               (unsigned long long)h, (unsigned long long)golden);
    CHECK(h == golden);
}

static const char *out_dir;

static void save(const struct gfx_surface *s, const char *name)
{
    if (out_dir == NULL)
        return;
    size_t size = gfx_bmp_encoded_size(s->width, s->height, false);
    uint8_t *data = malloc(size);
    int64_t n = data != NULL ? gfx_bmp_encode(s, gfx_surface_rect(s), false, data, size) : -1;
    char path[512];
    snprintf(path, sizeof path, "%s/%s.bmp", out_dir, name);
    FILE *f = fopen(path, "wb");
    CHECK(n > 0 && f != NULL && fwrite(data, 1, (size_t)n, f) == (size_t)n);
    if (f != NULL)
        fclose(f);
    free(data);
}

/* ------------------------------------------------------- first stage -- */

static size_t count_newlines(const char *text)
{
    size_t n = 0;
    for (; *text != '\0'; text++)
        n += *text == '\n';
    return n;
}

static void test_first_stage(void)
{
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    CHECK(gfx_surface_alloc(&s, 800, 600) == 0);
    CHECK(login_backdrop_set(&b, NULL, 800, 600));
    struct login_welcome v;
    login_welcome_golden_view(&v, 800, 600);
    login_draw_welcome(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_FIRST, "the first stage");
    v.ring = true;
    login_draw_welcome(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_FIRST_RING, "the first stage with its focus ring");
    v.ring = false;
    v.high_contrast = true;
    login_draw_welcome(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_FIRST_HC, "the first stage in high contrast");
    v.high_contrast = false;
    /* Hot (the pointer over it) is another picture. */
    v.hover = LOGIN_ITEM_LOG_IN;
    login_draw_welcome(&s, &b, &v);
    CHECK(hash_surface(&s) != LOGIN_GOLDEN_FIRST);
    login_backdrop_free(&b);
    gfx_surface_free(&s);

    /* Every size a screen has, at every text size: the button centred
     * low, the row's items in the bottom-right corner, in order, apart,
     * inside the screen, under the button; each menu inside the screen,
     * above its item; each item found where it is drawn. */
    static const int32_t sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1280, 720 },
                                        { 1280, 800 }, { 1920, 1080 }, { 2560, 1440 },
                                        { 3840, 2160 } };
    static const uint32_t texts[] = { 100, 125, 150 };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        for (size_t t = 0; t < 3; t++) {
            int32_t w = sizes[i][0], h = sizes[i][1];
            login_welcome_golden_view(&v, w, h);
            v.text_size = texts[t];
            struct gfx_rect k = login_item_rect(&v, LOGIN_ITEM_LOG_IN);
            CHECK(k.w == login_px(texts[t], LOGIN_BUTTON_W));
            CHECK(k.x + k.w / 2 == w / 2 || k.x + k.w / 2 == w / 2 - 1);
            CHECK(k.y - LOGIN_RING_GAP >= h / 2);
            int32_t right = w;
            for (int item = LOGIN_ITEMS - 1; item >= LOGIN_ITEM_KEYBOARD; item--) {
                struct gfx_rect r = login_item_rect(&v, item);
                CHECK(r.w > 0 && r.h > 0);
                CHECK(r.x + r.w < right);               /* right to left, apart */
                CHECK(r.y > k.y + k.h + LOGIN_RING_GAP);  /* under the button */
                CHECK(r.y + r.h <= h && r.x >= 0);
                CHECK(login_item_at(&v, r.x + r.w / 2, r.y + r.h / 2) == item);
                right = r.x;
                v.menu = item == LOGIN_ITEM_KEYBOARD ? LOGIN_MENU_KEYBOARD
                       : item == LOGIN_ITEM_NETWORK  ? LOGIN_MENU_NETWORK
                       : item == LOGIN_ITEM_ACCESS   ? LOGIN_MENU_ACCESS : LOGIN_MENU_POWER;
                struct gfx_rect m = login_menu_rect(&v);
                CHECK(m.x >= 0 && m.y >= 0 && m.x + m.w <= w && m.y + m.h <= r.y);
                for (int row = 0; row < login_menu_rows(&v); row++) {
                    struct gfx_rect rr = login_menu_row_rect(&v, row);
                    CHECK(login_menu_row_at(&v, rr.x + rr.w / 2, rr.y + rr.h / 2) == row);
                }
                CHECK(login_menu_row_at(&v, 0, 0) == -2 || (m.x == 0 && m.y == 0));
                v.menu = LOGIN_MENU_NONE;
            }
            CHECK(login_item_at(&v, w / 2, 4) == -1);
        }
    }

    /* The names a reader hears, and the meaning text. */
    login_welcome_golden_view(&v, 800, 600);
    char name[160];
    login_item_name(&v, LOGIN_ITEM_KEYBOARD, name, sizeof name);
    CHECK(strcmp(name, "Keyboard layout: US, English (United States)") == 0);
    login_item_name(&v, LOGIN_ITEM_NETWORK, name, sizeof name);
    CHECK(strcmp(name, "Network: Connected (wired)") == 0);
    static char tree[4096];
    size_t n = login_welcome_meaning(&v, tree, sizeof tree);
    CHECK(n == strlen(tree));
    /* The six controls and the face's day, time and date (800 x 600 has
     * no room for the calendar); at 1920 x 1080 the calendar and today
     * too. */
    CHECK(strncmp(tree, "kui-meaning 1 elements=9 width=800 height=600 scale=100\n", 56) == 0);
    CHECK(strstr(tree, "  text name=\"Thursday\" at=") != NULL);
    CHECK(strstr(tree, "  text name=\"15:42\" at=") != NULL);
    CHECK(strstr(tree, "  text name=\"Thursday 31 December\" at=") != NULL);
    CHECK(strstr(tree, "calendar") == NULL);
    {
        struct login_welcome big;
        login_welcome_golden_view(&big, 1920, 1080);
        login_welcome_meaning(&big, tree, sizeof tree);
        CHECK(strncmp(tree, "kui-meaning 1 elements=11 width=1920 height=1080 ", 49) == 0);
        CHECK(strstr(tree, "  calendar name=\"December 2026, weeks from Monday\" at=") != NULL);
        CHECK(strstr(tree, "    day name=\"31 December 2026, today\" at=") != NULL);
        /* No clock (it couldn't be read): the controls only. */
        big.time_known = false;
        login_welcome_meaning(&big, tree, sizeof tree);
        CHECK(strncmp(tree, "kui-meaning 1 elements=6 ", 25) == 0 && strstr(tree, "Thursday") == NULL);
        login_welcome_meaning(&v, tree, sizeof tree);
    }
    CHECK(strstr(tree, "  button name=\"Log in\" state=focused actions=press,focus at=") != NULL);
    /* A network name with quotes and a control byte, quoted as meaning.c
     * does; a short buffer is cut and still ends. */
    v.net.kind = LOGIN_NET_WIFI;
    v.net.wifi_connected = true;
    strcpy(v.net.ssid, "a\"b\\c\x01");
    v.menu = LOGIN_MENU_NETWORK;
    login_welcome_meaning(&v, tree, sizeof tree);
    /* The control byte is shown as U+FFFD (K777), the quotes quoted. */
    CHECK(strstr(tree, "name=\"Network: Connected to a\\\"b\\\\c\xEF\xBF\xBD (Wi-Fi)\"") != NULL);
    /* A hostile name: bidi overrides and isolates, zero-width characters,
     * a BOM, a C1 control, bad UTF-8 (a stray continuation, an overlong
     * '/', a cut-off lead byte at the end). None of them reaches the
     * screen's words or the meaning tree; each is a visible U+FFFD. */
    static const char hostile[] = "\xE2\x80\xAE" "evil\xE2\x81\xA6x\xE2\x80\x8By\xEF\xBB\xBF"
                                  "\xC2\x85\x80\xC0\xAFz\xE2\x80";
    memset(v.net.ssid, 0, sizeof v.net.ssid);
    memcpy(v.net.ssid, hostile, sizeof hostile);
    char state[LOGIN_WORDS_MAX], detail[LOGIN_WORDS_MAX];
    login_network_words(&v, state, sizeof state, detail, sizeof detail);
    login_welcome_meaning(&v, tree, sizeof tree);
    static const char *const banned[] = { "\xE2\x80\xAE", "\xE2\x81\xA6", "\xE2\x80\x8B",
                                          "\xEF\xBB\xBF", "\xC2\x85", "\xC0\xAF" };
    for (size_t i = 0; i < sizeof banned / sizeof banned[0]; i++) {
        CHECK(strstr(state, banned[i]) == NULL);
        CHECK(strstr(tree, banned[i]) == NULL);
    }
    CHECK(strstr(state, "Connected to \xEF\xBF\xBD" "evil\xEF\xBF\xBDx\xEF\xBF\xBDy\xEF\xBF\xBD"
                        "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz") != NULL);
    /* The whole tree is valid UTF-8 (every bad byte became U+FFFD). */
    {
        char check[sizeof tree];
        CHECK(gfx_text_safe(tree, strlen(tree), check, sizeof check) ==
              (size_t)0 + count_newlines(tree));
    }
    /* gfx_text_safe itself: never cuts a character, always ends; a real
     * U+FFFD is kept and not counted; the empty and short cases. */
    char small_out[5];
    CHECK(gfx_text_safe("a\xE2\x82\xAC", 4, small_out, sizeof small_out) == 0);
    CHECK(strcmp(small_out, "a\xE2\x82\xAC") == 0);        /* just fits */
    CHECK(gfx_text_safe("abc\xE2\x82\xAC", 6, small_out, sizeof small_out) == 0);
    CHECK(strcmp(small_out, "abc") == 0);               /* the euro sign didn't fit */
    CHECK(gfx_text_safe("\xEF\xBF\xBD", 3, small_out, sizeof small_out) == 0);
    CHECK(gfx_text_safe("\xFF", 1, small_out, sizeof small_out) == 1);
    CHECK(strcmp(small_out, "\xEF\xBF\xBD") == 0);
    CHECK(gfx_text_safe("abc", 3, small_out, 1) == 0 && small_out[0] == '\0');
    CHECK(gfx_text_safe("", 0, small_out, sizeof small_out) == 0 && small_out[0] == '\0');
    v.menu = LOGIN_MENU_NETWORK;
    strcpy(v.net.ssid, "a\"b\\c\x01");
    char small[10];
    CHECK(login_welcome_meaning(&v, small, sizeof small) > sizeof small);
    CHECK(small[9] == '\0');
}

/* ------------------------------------------------------------ the face -- */

static bool apart(struct gfx_rect a, struct gfx_rect b)
{
    return a.w <= 0 || b.w <= 0 || a.x + a.w <= b.x || b.x + b.w <= a.x ||
           a.y + a.h <= b.y || b.y + b.h <= a.y;
}

static bool inside(struct gfx_rect r, int32_t w, int32_t bottom)
{
    return r.x >= 0 && r.y >= 0 && r.x + r.w <= w && r.y + r.h <= bottom;
}

/* The face's parts on one screen: inside it, above the hint and the Log
 * in button (login_face_bottom, the same on both screens), apart from
 * each other; the clock's tick area holds the clock; the calendar either
 * fully there or not at all. */
static void check_face_layout(const struct login_face *f, int32_t w, int32_t h,
                              uint32_t text_size)
{
    int32_t bottom = login_face_bottom(w, h, text_size);
    struct gfx_rect hint = login_curtain_hint(w, h);
    struct gfx_rect button = login_welcome_button(w, h, text_size);
    CHECK(bottom <= hint.y && bottom <= button.y - LOGIN_RING_GAP);
    CHECK(f->shown);
    CHECK(inside(f->day, w, bottom) && inside(f->clock, w, bottom) && inside(f->date, w, bottom));
    CHECK(apart(f->day, f->clock) && apart(f->day, f->date) && apart(f->clock, f->date));
    CHECK(f->clock.y > f->day.y + f->day.h && f->date.y >= f->clock.y + f->clock.h);
    CHECK(f->clock_area.x <= f->clock.x && f->clock_area.y <= f->clock.y &&
          f->clock_area.x + f->clock_area.w >= f->clock.x + f->clock.w &&
          f->clock_area.y + f->clock_area.h >= f->clock.y + f->clock.h);
    CHECK(apart(f->clock_area, f->date) && apart(f->clock_area, f->day));
    if (f->calendar) {
        CHECK(inside(f->cal, w, bottom));
        CHECK(apart(f->cal, f->day) && apart(f->cal, f->clock_area) && apart(f->cal, f->date));
        CHECK(f->cal.w == 7 * f->cell_w);
        CHECK(f->cell_w == login_px(text_size, 58) && f->cell_h == login_px(text_size, 50));
    } else {
        CHECK(f->cal.w == 0 && f->cal.h == 0);
    }
}

/* The ink of the face only: a screen drawn with and without it differ
 * only inside its parts' boxes (the shadows a few pixels out). */
static bool ink_only_in(const struct gfx_surface *with, const struct gfx_surface *without,
                        const struct login_face *f)
{
    struct gfx_rect parts[4] = { f->day, f->clock_area, f->date, f->cal };
    for (int32_t y = 0; y < with->height; y++)
        for (int32_t x = 0; x < with->width; x++) {
            size_t i = (size_t)y * (size_t)with->stride + (size_t)x;
            if (with->pixels[i] == without->pixels[i])
                continue;
            bool ok = false;
            for (int p = 0; p < 4 && !ok; p++)
                ok = parts[p].w > 0 && gfx_rect_contains(gfx_rect_inset(parts[p], 4), x, y);
            if (!ok) {
                printf("login host test: the face drew at %d,%d outside its parts\n", (int)x,
                       (int)y);
                return false;
            }
        }
    return true;
}

static void test_face(void)
{
    struct login_face_look l;
    struct login_face f;
    struct date_time t;
    login_face_golden_time(&t);

    /* Every screen at every text size, both clocks, every week start and
     * date order, the longest day (Wednesday) and month (September). */
    static const int32_t sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 },
                                        { 1280, 720 }, { 1280, 800 }, { 1366, 768 },
                                        { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
    static const uint32_t texts[] = { 100, 125, 150 };
    struct date_time long_day = t;
    long_day.month = 9;
    long_day.day = 30;
    long_day.weekday = 3;               /* Wednesday 30 September 2026 */
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        for (size_t k = 0; k < 3; k++)
            for (int h12 = 0; h12 < 2; h12++)
                for (unsigned fmt = 0; fmt <= 2; fmt++) {
                    int32_t w = sizes[i][0], h = sizes[i][1];
                    login_face_look_default(&l, false, texts[k]);
                    l.clock_24h = h12 == 0;
                    l.date_format = (uint8_t)fmt;
                    l.week_start = fmt == 1 ? 7 : fmt == 2 ? 6 : 1;
                    login_face_layout(&l, &long_day, w, h, &f);
                    check_face_layout(&f, w, h, texts[k]);
                    login_face_layout(&l, &t, w, h, &f);
                    check_face_layout(&f, w, h, texts[k]);
                    /* The large screens get the large faces and the
                     * calendar; the smallest drops the calendar. */
                    if (w >= 1920 && h >= 1080 && texts[k] == 100)
                        CHECK(f.faces == LOGIN_FACES_LARGE && f.calendar);
                    if (w == 640)
                        CHECK(!f.calendar);
                    /* From 1280 x 720 at 100 % (at 125 % and 150 %
                     * the larger calendar's six rows need about 800
                     * and 900 pixels' height). */
                    if (w >= 1280 && h >= 720 && texts[k] == 100)
                        CHECK(f.calendar);
                    if (w >= 1920 && h >= 1080)
                        CHECK(f.calendar);
                }

    /* The day word's place and spacing are the same every day of the
     * week (chosen from the widest name), and centred. */
    login_face_look_default(&l, false, 100);
    login_face_layout(&l, &t, 1920, 1080, &f);
    int32_t track = f.track, top = f.day.y;
    struct gfx_rect clock = f.clock;
    CHECK(track == 168 * 34 / 100);     /* the owner's spacing fits here */
    for (int d = 0; d < 7; d++) {
        struct date_time other = t;
        other.day = (uint8_t)(27 + d);  /* 27-31 December, 1-2 January */
        if (other.day > 31) {
            other.year = 2027;
            other.month = 1;
            other.day = (uint8_t)(other.day - 31);
        }
        login_face_layout(&l, &other, 1920, 1080, &f);
        CHECK(f.shown && f.track == track && f.day.y == top);
        CHECK(f.day.x + f.day.w / 2 >= 959 && f.day.x + f.day.w / 2 <= 961);
        CHECK(f.clock.w == clock.w && f.clock.h == clock.h);
    }
    /* The texts: capitals, the clock in both forms, the date's orders. */
    login_face_layout(&l, &t, 1920, 1080, &f);
    CHECK(strcmp(f.day_text, "THURSDAY") == 0 && strcmp(f.clock_text, "15:42") == 0 &&
          f.ampm_text[0] == '\0' && strcmp(f.date_text, "Thursday 31 December") == 0 &&
          strcmp(f.month_text, "December 2026") == 0);
    l.clock_24h = false;
    l.date_format = 1;
    login_face_layout(&l, &t, 1920, 1080, &f);
    CHECK(strcmp(f.clock_text, "3:42") == 0 && strcmp(f.ampm_text, "PM") == 0);
    CHECK(strcmp(f.date_text, "Thursday, December 31") == 0);
    struct date_time midnight = t;
    midnight.hour = 0;
    midnight.minute = 5;
    login_face_layout(&l, &midnight, 1920, 1080, &f);
    CHECK(strcmp(f.clock_text, "12:05") == 0 && strcmp(f.ampm_text, "AM") == 0);
    l.date_format = 2;
    login_face_layout(&l, &t, 1920, 1080, &f);
    CHECK(strstr(f.date_text, "2026") == NULL);         /* no year: the calendar has it */

    /* The week start moves the calendar: today's cell (Thursday 31
     * December) is in column 3 from Monday, 4 from Sunday, 5 from
     * Saturday - read back from the meaning tree's day element. */
    static const struct { uint8_t start; int column; const char *from; } starts[] = {
        { 1, 3, "Monday" }, { 7, 4, "Sunday" }, { 6, 5, "Saturday" } };
    for (size_t i = 0; i < 3; i++) {
        login_face_look_default(&l, false, 100);
        l.week_start = starts[i].start;
        login_face_layout(&l, &t, 1920, 1080, &f);
        char tree[1024], want[96];
        login_face_meaning(&f, &l, &t, "", tree, sizeof tree);
        snprintf(want, sizeof want, "calendar name=\"December 2026, weeks from %s\"",
                 starts[i].from);
        CHECK(strstr(tree, want) != NULL);
        snprintf(want, sizeof want, "  day name=\"31 December 2026, today\" at=%d,",
                 (int)(f.cal.x + starts[i].column * f.cell_w));
        CHECK(strstr(tree, want) != NULL);
    }
    /* A week start that isn't one: Monday. */
    l.week_start = 3;
    login_face_layout(&l, &t, 1920, 1080, &f);
    {
        char tree[1024];
        login_face_meaning(&f, &l, &t, "", tree, sizeof tree);
        CHECK(strstr(tree, "weeks from Monday") != NULL);
    }

    /* The curtain's look from the kernel's: the person's clock, week
     * start, order and contrast; anything not valid is the default. */
    {
        struct login_lock_look given = { LOGIN_LOCK_LOOK_VERSION, LOGIN_LOCK_LOOK_HIGH_CONTRAST,
                                         7, 1, 0 };
        CHECK(login_face_look_from_lock(&given, &l));
        CHECK(!l.clock_24h && l.high_contrast && l.week_start == 7 && l.date_format == 1 &&
              l.text_size == 100);
        given.flags = LOGIN_LOCK_LOOK_24H;
        given.week_start = 6;
        given.date_format = 2;
        CHECK(login_face_look_from_lock(&given, &l));
        CHECK(l.clock_24h && !l.high_contrast && l.week_start == 6 && l.date_format == 2);
        static const struct login_lock_look refused[] = {
            { 0, 0, 1, 0, 0 }, { 2, 0, 1, 0, 0 }, { 1, 4, 1, 0, 0 }, { 1, 0, 2, 0, 0 },
            { 1, 0, 0, 0, 0 }, { 1, 0, 1, 3, 0 } };
        for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
            CHECK(!login_face_look_from_lock(&refused[i], &l));
            CHECK(l.clock_24h && !l.high_contrast && l.week_start == 1 && l.date_format == 0);
        }
        CHECK(!login_face_look_from_lock(NULL, &l) && l.clock_24h && l.week_start == 1);
    }
    /* The tick: just past the next minute, never more than a second's
     * wait past it, looking again each quarter second at :59. */
    CHECK(login_face_tick_ms(0) == 59250 && login_face_tick_ms(30) == 29250);
    CHECK(login_face_tick_ms(58) == 1250 && login_face_tick_ms(59) == 250);
    CHECK(login_face_tick_ms(60) == 250);   /* a leap second's reading */

    /* No time, or a time that isn't one: no face, nothing drawn, nothing
     * in the meaning tree. */
    struct date_time bad = t;
    bad.month = 13;
    login_face_layout(&l, &bad, 1920, 1080, &f);
    CHECK(!f.shown && login_face_elements(&f) == 0);
    bad = t;
    bad.day = 32;
    login_face_layout(&l, &bad, 1920, 1080, &f);
    CHECK(!f.shown);
    bad = t;
    bad.hour = 24;
    login_face_layout(&l, &bad, 1920, 1080, &f);
    CHECK(!f.shown);
    login_face_layout(&l, NULL, 1920, 1080, &f);
    CHECK(!f.shown);
    {
        char tree[64];
        CHECK(login_face_meaning(&f, &l, &t, "", tree, sizeof tree) == 0 && tree[0] == '\0');
    }
    /* A screen too small for anything: no face rather than overlap. */
    login_face_layout(&l, &t, 200, 150, &f);
    CHECK(!f.shown);

    /* What is drawn stays in the parts' boxes, in both looks. */
    struct gfx_surface a, b;
    struct login_backdrop back = { 0 };
    CHECK(gfx_surface_alloc(&a, 1280, 720) == 0 && gfx_surface_alloc(&b, 1280, 720) == 0);
    CHECK(login_backdrop_set(&back, NULL, 1280, 720));
    for (int hc = 0; hc < 2; hc++) {
        login_face_look_default(&l, hc != 0, 100);
        l.clock_24h = false;
        login_face_layout(&l, &t, 1280, 720, &f);
        struct login_palette p;
        login_palette_get(&p, hc != 0);
        login_draw_ground(&a, &back, &p, true);
        login_draw_ground(&b, &back, &p, true);
        login_draw_face(&a, &f, &l, &t);
        CHECK(hash_surface(&a) != hash_surface(&b));
        CHECK(ink_only_in(&a, &b, &f));
    }
    /* A minute's redraw: the next minute differs only in the tick area. */
    login_face_look_default(&l, false, 100);
    login_face_layout(&l, &t, 1280, 720, &f);
    struct login_face next_f;
    struct date_time next = t;
    next.minute = 43;
    login_face_layout(&l, &next, 1280, 720, &next_f);
    CHECK(memcmp(&next_f.clock_area, &f.clock_area, sizeof f.clock_area) == 0);
    {
        struct login_palette p;
        login_palette_get(&p, false);
        login_draw_ground(&a, &back, &p, true);
        login_draw_face(&a, &f, &l, &t);
        login_draw_ground(&b, &back, &p, true);
        login_draw_face(&b, &next_f, &l, &next);
        bool only_clock = true;
        for (int32_t y = 0; y < a.height && only_clock; y++)
            for (int32_t x = 0; x < a.width; x++) {
                size_t i = (size_t)y * (size_t)a.stride + (size_t)x;
                if (a.pixels[i] != b.pixels[i] && !gfx_rect_contains(f.clock_area, x, y)) {
                    only_clock = false;
                    break;
                }
            }
        CHECK(only_clock);
        CHECK(hash_surface(&a) != hash_surface(&b));
    }

    /* Without the Display faces (a damaged /res): the fallback fonts,
     * no calendar, still whole and above everything. */
    kui_host_fonts_forget_display(true);
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        login_face_look_default(&l, false, 100);
        login_face_layout(&l, &t, sizes[i][0], sizes[i][1], &f);
        check_face_layout(&f, sizes[i][0], sizes[i][1], 100);
        CHECK(f.faces == LOGIN_FACES_FALLBACK && !f.calendar);
    }
    login_draw_face(&a, &f, &l, &t);
    kui_host_fonts_forget_display(false);
    login_backdrop_free(&back);
    gfx_surface_free(&a);
    gfx_surface_free(&b);
}

/* ---------------------------------------------------------- the curtain -- */

static void test_curtain(void)
{
    static const struct { int32_t w, h; bool hc; uint32_t text; bool h12; uint64_t golden;
                          const char *what; } goldens[] = {
        { 800, 600, false, 100, false, LOGIN_GOLDEN_CURTAIN, "the curtain" },
        { 800, 600, true, 100, false, LOGIN_GOLDEN_CURTAIN_HC, "the curtain in high contrast" },
        { 1920, 1080, false, 150, false, LOGIN_GOLDEN_CURTAIN_150, "the curtain at 150 %" },
        { 800, 600, false, 100, true, LOGIN_GOLDEN_CURTAIN_12H, "the curtain, 12-hour" },
        { 640, 480, false, 100, false, LOGIN_GOLDEN_CURTAIN_SMALL, "the curtain at 640 x 480" },
    };
    for (size_t i = 0; i < sizeof goldens / sizeof goldens[0]; i++) {
        struct gfx_surface s;
        struct login_backdrop b = { 0 };
        CHECK(gfx_surface_alloc(&s, goldens[i].w, goldens[i].h) == 0);
        CHECK(login_backdrop_set(&b, NULL, goldens[i].w, goldens[i].h));
        struct login_curtain v;
        login_curtain_golden_view(&v, goldens[i].w, goldens[i].h);
        v.look.high_contrast = goldens[i].hc;
        v.look.text_size = goldens[i].text;
        if (goldens[i].h12) {
            v.look.clock_24h = false;
            v.look.week_start = 7;
            v.look.date_format = 1;
        }
        struct login_face f;
        login_face_layout(&v.look, &v.time, v.width, v.height, &f);
        login_draw_curtain(&s, &b, &v, &f);
        check_hash(&s, goldens[i].golden, goldens[i].what);
        char name[64];
        snprintf(name, sizeof name, "login-curtain-golden-%zu", i);
        save(&s, name);
        login_backdrop_free(&b);
        gfx_surface_free(&s);
    }

    /* The meaning text: the face and the hint, nothing about the person
     * but what the screen shows. */
    struct login_curtain v;
    struct login_face f;
    login_curtain_golden_view(&v, 1920, 1080);
    login_face_layout(&v.look, &v.time, v.width, v.height, &f);
    static char tree[2048];
    size_t n = login_curtain_meaning(&v, &f, tree, sizeof tree);
    CHECK(n == strlen(tree));
    CHECK(strncmp(tree, "kui-meaning 1 elements=7 width=1920 height=1080 scale=100\n", 58) == 0);
    CHECK(strstr(tree, "group name=\"Locked\" at=0,0,1920,1080\n") != NULL);
    CHECK(strstr(tree, "  text name=\"Thursday\" at=") != NULL);
    CHECK(strstr(tree, "  text name=\"15:42\" at=") != NULL);
    CHECK(strstr(tree, "  text name=\"Press Ctrl+Alt+Del to unlock\" at=0,1000,1920,28\n") != NULL);
    /* K1375 (decided, 1 January 2027): the locked screen shows no media
     * controls and no track title - a locked screen doesn't show what the
     * person is doing. The curtain is only what it reads out: every
     * element after the header line is its group, a text, or the month's
     * calendar and today - nothing can be pressed, and the lines are exactly the header's count. (The
     * secure screen runs as nobody on its own display; what it knows of
     * the person is struct login_lock_look, asserted in face.c.) */
    {
        int lines = 0, others = 0;
        for (const char *p = strchr(tree, '\n'); p != NULL && p[1] != '\0'; p = strchr(p + 1, '\n')) {
            const char *q = p + 1;
            while (*q == ' ')
                q++;
            lines++;
            if (strncmp(q, "group ", 6) != 0 && strncmp(q, "text ", 5) != 0 &&
                strncmp(q, "calendar ", 9) != 0 && strncmp(q, "day ", 4) != 0)
                others++;
        }
        CHECK(lines == 7 && others == 0);
        CHECK(strstr(tree, "Play") == NULL && strstr(tree, "Pause") == NULL &&
              strstr(tree, "Next") == NULL && strstr(tree, "button") == NULL);
    }
    v.look.high_contrast = true;
    login_curtain_meaning(&v, &f, tree, sizeof tree);
    CHECK(strstr(tree, " contrast=high\n") != NULL);
    /* No clock: only the hint. */
    v.time_known = false;
    login_curtain_meaning(&v, &f, tree, sizeof tree);
    CHECK(strncmp(tree, "kui-meaning 1 elements=2 ", 25) == 0 && strstr(tree, "15:42") == NULL);
    /* A short buffer is cut and still ends. */
    v.time_known = true;
    char small[12];
    CHECK(login_curtain_meaning(&v, &f, small, sizeof small) > sizeof small);
    CHECK(small[11] == '\0');
}

/* -------------------------------------------------------------- blur -- */

/* A fixed picture with edges for the blur to soften: bands of colour and
 * a white square. */
static void test_picture(struct gfx_surface *p)
{
    for (int32_t y = 0; y < p->height; y++)
        for (int32_t x = 0; x < p->width; x++)
            p->pixels[(size_t)y * (size_t)p->stride + (size_t)x] =
                gfx_rgb((uint32_t)(x * 255 / p->width), (uint32_t)((y / 20) % 2 ? 200 : 40),
                        (uint32_t)((x / 32 + y / 32) % 2 ? 230 : 90));
    gfx_fill_rect(p, gfx_rect_make(120, 60, 60, 60), gfx_rgb(255, 255, 255));
}

static void test_blur(void)
{
    struct gfx_surface picture;
    CHECK(gfx_surface_alloc(&picture, 320, 200) == 0);
    test_picture(&picture);
    struct login_backdrop b = { 0 };
    CHECK(login_backdrop_set(&b, &picture, 320, 200));
    CHECK(b.have_sharp && !b.have_blurred);
    CHECK(login_backdrop_blur(&b));
    CHECK(b.have_blurred);
    check_hash(&b.blurred, LOGIN_GOLDEN_BLUR, "the blurred backdrop");
    /* Made once: asking again keeps the same picture. */
    uint32_t *same = b.blurred.pixels;
    CHECK(login_backdrop_blur(&b));
    CHECK(b.blurred.pixels == same);
    check_hash(&b.blurred, LOGIN_GOLDEN_BLUR, "the blurred backdrop, asked twice");

    /* Drawn: the blurred one copied as it is; the sharp one shaded. */
    struct gfx_surface s;
    CHECK(gfx_surface_alloc(&s, 320, 200) == 0);
    login_draw_backdrop(&s, &b, true);
    CHECK(hash_surface(&s) == hash_surface(&b.blurred));
    login_draw_backdrop(&s, &b, false);
    CHECK(hash_surface(&s) != hash_surface(&b.blurred));
    CHECK(hash_surface(&s) != hash_surface(&b.sharp));

    /* A new picture (a new size) forgets the blur. */
    CHECK(login_backdrop_set(&b, &picture, 200, 320));
    CHECK(b.have_sharp && !b.have_blurred);
    login_backdrop_free(&b);
    CHECK(!b.have_sharp && !b.have_blurred);
    /* Nothing at all: the gradient, also for the sign-in. */
    login_draw_backdrop(&s, &b, true);
    CHECK(s.pixels[0] != 0 && s.pixels[0] != s.pixels[(size_t)199 * 320]);
    gfx_surface_free(&s);
    gfx_surface_free(&picture);
}

/* --------------------------------------------- the real wallpaper -- */

static bool load(const char *path, struct gfx_surface *out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = size > 0 ? malloc((size_t)size) : NULL;
    bool ok = data != NULL && fread(data, 1, (size_t)size, f) == (size_t)size &&
              gfx_image_decode(data, (size_t)size, NULL, out, NULL) == 0;
    fclose(f);
    free(data);
    return ok;
}

/* The pictures for the owner (--out): the first stage at the Legion's
 * size, in the normal look and high contrast, at 100 % and 150 % text,
 * its focus ring, each menu open, and the blurred sign-in backdrop. */
static void shot(const struct login_backdrop *b, struct gfx_surface *s,
                 const struct login_welcome *v, const char *name)
{
    login_draw_welcome(s, b, v);
    save(s, name);
}

static void shots(const struct gfx_surface *wallpaper, int32_t w, int32_t h)
{
    struct login_backdrop b = { 0 };
    struct gfx_surface s;
    CHECK(gfx_surface_alloc(&s, w, h) == 0);
    CHECK(login_backdrop_set(&b, wallpaper, w, h));
    CHECK(login_backdrop_blur(&b));             /* as main.c does at its start */
    char name[96];
    struct login_welcome v;
    static const uint32_t texts[] = { 100, 150 };
    for (int hc = 0; hc < 2; hc++) {
        for (int t = 0; t < 2; t++) {
            login_welcome_golden_view(&v, w, h);
            v.high_contrast = hc != 0;
            v.text_size = texts[t];
            snprintf(name, sizeof name, "login-first-%s-%u-%dx%d", hc ? "hc" : "normal",
                     texts[t], (int)w, (int)h);
            shot(&b, &s, &v, name);
            /* Each menu open, the keys on its chosen row. */
            static const char *const menus[] = { NULL, "keyboard", "network", "access",
                                                 "power" };
            for (int m = LOGIN_MENU_KEYBOARD; m <= LOGIN_MENU_POWER; m++) {
                v.menu = m;
                v.focus = m;            /* the items follow Log in in order */
                v.ring = true;
                v.menu_focus = m == LOGIN_MENU_KEYBOARD ? 0 : m == LOGIN_MENU_ACCESS ? 1
                             : m == LOGIN_MENU_POWER ? 0 : -1;
                snprintf(name, sizeof name, "login-menu-%s-%s-%u-%dx%d", menus[m],
                         hc ? "hc" : "normal", texts[t], (int)w, (int)h);
                shot(&b, &s, &v, name);
            }
            v.menu = LOGIN_MENU_NONE;
            v.focus = LOGIN_ITEM_LOG_IN;
            v.ring = true;
            snprintf(name, sizeof name, "login-first-ring-%s-%u-%dx%d", hc ? "hc" : "normal",
                     texts[t], (int)w, (int)h);
            shot(&b, &s, &v, name);
        }
    }
    /* Wi-Fi in use (3 bars) and its menu; a refused layout switch. */
    login_welcome_golden_view(&v, w, h);
    v.net.kind = LOGIN_NET_WIFI;
    v.net.wifi_connected = true;
    v.net.quality = 62;
    strcpy(v.net.ssid, "Home");
    v.menu = LOGIN_MENU_NETWORK;
    v.focus = LOGIN_ITEM_NETWORK;
    snprintf(name, sizeof name, "login-menu-network-wifi-normal-100-%dx%d", (int)w, (int)h);
    shot(&b, &s, &v, name);
    login_welcome_golden_view(&v, w, h);
    v.menu = LOGIN_MENU_KEYBOARD;
    v.focus = LOGIN_ITEM_KEYBOARD;
    v.menu_focus = 2;
    v.message_is_error = true;
    strcpy(v.message, "Can't switch the layout: only root may, while nobody is logged in");
    snprintf(name, sizeof name, "login-menu-keyboard-refused-normal-100-%dx%d", (int)w, (int)h);
    shot(&b, &s, &v, name);

    /* The curtain: normal, high contrast, 150 % text, a 12-hour clock
     * with weeks from Sunday and the month first. */
    for (int c = 0; c < 4; c++) {
        struct login_curtain cv;
        struct login_face f;
        login_curtain_golden_view(&cv, w, h);
        cv.look.high_contrast = c == 1;
        cv.look.text_size = c == 2 ? 150 : 100;
        if (c == 3) {
            cv.look.clock_24h = false;
            cv.look.week_start = 7;
            cv.look.date_format = 1;
        }
        login_face_layout(&cv.look, &cv.time, w, h, &f);
        login_draw_curtain(&s, &b, &cv, &f);
        static const char *const kinds[] = { "normal-100", "hc-100", "normal-150", "12h-100" };
        snprintf(name, sizeof name, "login-curtain-%s-%dx%d", kinds[c], (int)w, (int)h);
        save(&s, name);
    }
    login_draw_backdrop(&s, &b, true);
    snprintf(name, sizeof name, "login-sign-in-backdrop-%dx%d", (int)w, (int)h);
    save(&s, name);
    login_backdrop_free(&b);
    gfx_surface_free(&s);
}


/* ------------------------------------------------- the root prompt -- */

static bool light_theme(struct kui_theme *out)
{
    static char text[16384];
    FILE *f = fopen("res/themes/light.theme", "rb");
    if (f == NULL)
        return false;
    size_t n = fread(text, 1, sizeof text, f);
    fclose(f);
    struct kui_theme_error err;
    return n > 0 && n < sizeof text &&
           kui_theme_parse(text, n, kui_theme_builtin(), out, &err) == 0;
}

static void test_root_prompt(void)
{
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    CHECK(gfx_surface_alloc(&s, 800, 600) == 0);
    CHECK(login_backdrop_set(&b, NULL, 800, 600));
    static struct kui_theme light;
    CHECK(light_theme(&light));
    struct login_root_view v;
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    login_draw_root(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_ROOT_DARK, "the root prompt (dark)");
    login_root_golden_view(&v, &light, false, 800, 600);
    login_draw_root(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_ROOT_LIGHT, "the root prompt (light)");
    login_root_golden_view(&v, kui_theme_builtin_high_contrast(), true, 800, 600);
    login_draw_root(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_ROOT_HC, "the root prompt (high contrast)");
    /* Before Ctrl+Alt+Del (owner, 31 December 2026): the field locked,
     * saying which key opens it. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.attended = false;
    v.typed = 0;
    login_draw_root(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_ROOT_LOCKED, "the root prompt (before Ctrl+Alt+Del)");
    /* Creating an account (K1401): its password twice, then root's. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.new_account = true;
    v.what = "Create the account \"sam\"";
    v.action = "Create";
    v.typed_new = 9;
    v.typed_again = 9;
    login_draw_root(&s, &b, &v);
    check_hash(&s, LOGIN_GOLDEN_ROOT_CREATE, "the root prompt (a new account)");
    /* Another program (not of the system) is another picture. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.system = false;
    v.program = "/home/sam/apps/settings";
    login_draw_root(&s, &b, &v);
    CHECK(hash_surface(&s) != LOGIN_GOLDEN_ROOT_DARK);
    login_backdrop_free(&b);
    gfx_surface_free(&s);

    /* Who asks: the name, then the title in brackets; the same title as
     * the name is said once. */
    char who[160];
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    login_root_who(&v, who, sizeof who);
    CHECK(strcmp(who, "settings (Settings)") == 0);
    v.title = "settings";
    login_root_who(&v, who, sizeof who);
    CHECK(strcmp(who, "settings") == 0);
    v.title = "";
    login_root_who(&v, who, sizeof who);
    CHECK(strcmp(who, "settings") == 0);

    /* Every size and text size: the card inside the screen, its parts top
     * to bottom, the buttons side by side under the field, each control
     * found where it is drawn; a long job (twelve lines) wraps whole. */
    static const int32_t sizes[][2] = { { 800, 600 }, { 1280, 720 }, { 1920, 1080 },
                                        { 2560, 1440 }, { 3840, 2160 } };
    static const uint32_t texts[] = { 100, 125, 150 };
    static const char long_job[] =
        "Run as root: /bin/taskmgr\nArgument 1: \"--page\"\nArgument 2: \"Startup apps\"\n"
        "Argument 3: \"a\"\nArgument 4: \"b\"\nArgument 5: \"c\"\nArgument 6: \"d\"\n"
        "Argument 7: \"e\"\nArgument 8: \"f\"";
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        for (size_t t = 0; t < 3; t++) {
            int32_t w = sizes[i][0], h = sizes[i][1];
            login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
            v.text_size = texts[t];
            v.what = long_job;
            struct login_root_layout l;
            login_root_layout(&v, &l);
            CHECK(l.card.x >= 0 && l.card.y >= 0 && l.card.x + l.card.w <= w);
            CHECK(l.card.y + l.card.h <= h);        /* never past the edge */
            if (h >= 900)
                CHECK(!l.too_long);                 /* fits whole on a real screen */
            if (l.too_long) {
                /* The short card (K1400 review F8): Cancel only. */
                CHECK(l.field.w == 0 && l.ok.w == 0 && l.cancel.w > 0);
                CHECK(login_root_hit(&v, l.cancel.x + 4, l.cancel.y + 4) == LOGIN_ROOT_CANCEL);
                continue;
            }
            CHECK(l.title.y < l.who.y && l.who.y < l.what.y && l.what.y < l.field.y &&
                  l.field.y < l.ok.y);
            CHECK(l.cancel.y == l.ok.y && l.cancel.x + l.cancel.w < l.ok.x);
            CHECK(l.what.h >= 9 * 16 * (int32_t)texts[t] / 100);  /* nine lines, whole */
            CHECK(login_root_hit(&v, l.field.x + 4, l.field.y + 4) == LOGIN_ROOT_FIELD);
            CHECK(login_root_hit(&v, l.cancel.x + l.cancel.w / 2, l.cancel.y + 4) ==
                  LOGIN_ROOT_CANCEL);
            CHECK(login_root_hit(&v, l.ok.x + l.ok.w / 2, l.ok.y + 4) == LOGIN_ROOT_OK);
            CHECK(login_root_hit(&v, 1, 1) == -1);
        }

    /* The line under the field. */
    char line[160];
    bool alarm;
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    login_root_line(&v, line, sizeof line, &alarm);
    CHECK(!alarm && strcmp(line, "Enter to allow, Esc to cancel") == 0);
    strcpy(v.message, "That is not root's password");
    v.wait_s = 4;
    login_root_line(&v, line, sizeof line, &alarm);
    CHECK(alarm && strcmp(line, "That is not root's password - try again in 4 s") == 0);
    v.caps_lock = true;
    login_root_line(&v, line, sizeof line, &alarm);
    CHECK(alarm && strncmp(line, "Caps Lock is on. ", 17) == 0);

    /* The meaning text: every control named, the program and the job as
     * the kernel gave them, hostile quoting. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.title = "My \"app\"\n";
    v.agent = "helper";
    static char tree[8192];
    size_t n = login_root_meaning(&v, tree, sizeof tree);
    CHECK(n == strlen(tree));
    CHECK(strncmp(tree, "kui-meaning 1 elements=6 width=800 height=600", 45) == 0);
    CHECK(strstr(tree, "value=\"settings (My \\\"app\\\"\\x0a)\" system=yes agent=\"helper\"") !=
          NULL);
    CHECK(strstr(tree, "  password name=\"Root's password\" typed=5 state=focused") != NULL);
    CHECK(strstr(tree, "  button name=\"Cancel\" actions=press") != NULL);
    CHECK(strstr(tree, "  button name=\"Remove\" actions=press") != NULL);
    char small[40];
    n = login_root_meaning(&v, small, sizeof small);
    CHECK(n > sizeof small && strlen(small) == sizeof small - 1);

    /* The biggest job the kernel lets through: LOGIN_SECURE_ROOT_WHAT_ROWS
     * rows of LOGIN_SECURE_ROOT_ROW_BYTES - ordinary path-like text, then
     * all wide letters - with a long program path and an agent. Ordinary
     * text shows whole on the Legion's screen (1920 x 1080) and larger at
     * every text size; whatever the text and the screen, the card stays
     * inside it: whole, or the short card with Cancel only - never a field
     * below the edge, typed into blind (K1400 review F8). */
    static char big_job[LOGIN_SECURE_ROOT_WHAT_MAX], wide_job[LOGIN_SECURE_ROOT_WHAT_MAX];
    size_t at = 0;
    for (uint32_t row = 0; row < LOGIN_SECURE_ROOT_WHAT_ROWS; row++) {
        if (row > 0) {
            big_job[at] = '\n';
            wide_job[at++] = '\n';
        }
        for (uint32_t i = 0; i < LOGIN_SECURE_ROOT_ROW_BYTES; i++, at++) {
            big_job[at] = i % 9 == 8 ? '/' : (char)('a' + (row * 7 + i) % 26);
            wide_job[at] = i % 2 ? 'W' : 'M';
        }
    }
    big_job[at] = wide_job[at] = '\0';
    static const char path[] = "/home/sam/Downloads/a-rather-long-folder-name/tools/the-tool";
    static char big_program[256];
    memset(big_program, 'W', sizeof big_program - 1);
    big_program[0] = '/';
    static const int32_t real[][2] = { { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 },
                                       { 800, 600 } };
    for (size_t i = 0; i < sizeof real / sizeof real[0]; i++)
        for (size_t t = 0; t < 3; t++)
            for (int wide = 0; wide < 2; wide++) {
                int32_t sw = real[i][0], sh = real[i][1];
                login_root_golden_view(&v, kui_theme_builtin(), false, sw, sh);
                v.text_size = texts[t];
                v.what = wide ? wide_job : big_job;
                v.program = wide ? big_program : path;
                v.title = "A title of some length here";
                v.agent = "helper";
                v.system = false;
                struct login_root_layout l;
                login_root_layout(&v, &l);
                CHECK(l.card.y >= 0 && l.card.y + l.card.h <= sh);
                if (!wide && sh >= 1080)
                    CHECK(!l.too_long);
                if (l.too_long)
                    CHECK(l.field.w == 0 && l.ok.w == 0 && l.cancel.y + l.cancel.h <= sh);
                else
                    CHECK(l.ok.y + l.ok.h <= sh && l.field.y + l.field.h <= sh);
            }
    /* A card that doesn't fit: the short one - no field, no job button,
     * only Cancel, inside the screen; its meaning text says why. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.text_size = 150;
    v.what = big_job;
    v.program = big_program;
    struct login_root_layout tl;
    login_root_layout(&v, &tl);
    CHECK(tl.too_long);
    CHECK(tl.field.w == 0 && tl.ok.w == 0 && tl.cancel.w > 0);
    CHECK(tl.card.y + tl.card.h <= 600 && tl.cancel.y + tl.cancel.h <= 600);
    CHECK(login_root_hit(&v, tl.cancel.x + 4, tl.cancel.y + 4) == LOGIN_ROOT_CANCEL);
    CHECK(login_root_hit(&v, tl.what.x + 4, tl.what.y + 4) == -1);
    n = login_root_meaning(&v, tree, sizeof tree);
    CHECK(strncmp(tree, "kui-meaning 1 elements=3", 24) == 0);
    CHECK(strstr(tree, "too long to show whole") != NULL);
    CHECK(strstr(tree, "  password ") == NULL);
    {
        struct gfx_surface ts;
        struct login_backdrop tb = { 0 };
        CHECK(gfx_surface_alloc(&ts, 800, 600) == 0);
        login_draw_root(&ts, &tb, &v);  /* drawn without a fault (ASan) */
        gfx_surface_free(&ts);
    }

    /* Before Ctrl+Alt+Del (owner, 31 December 2026; K1400 review F1):
     * the line says which key opens the field, the meaning text marks it
     * locked with no action - and the same picture never says "typed". */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.attended = false;
    v.typed = 0;
    login_root_line(&v, line, sizeof line, &alarm);
    CHECK(!alarm && strstr(line, "Press Ctrl+Alt+Del to type root's password") == line);
    n = login_root_meaning(&v, tree, sizeof tree);
    CHECK(strstr(tree, "password name=\"Root's password\" typed=0 state=locked hint=") != NULL);
    CHECK(strstr(tree, "actions=type") == NULL);
    strcpy(v.message, "That is not root's password");
    login_root_line(&v, line, sizeof line, &alarm);
    CHECK(alarm && strcmp(line, "That is not root's password") == 0);
    CHECK(LOGIN_ROOT_ARM_MS == LOGIN_SECURE_ROOT_ARM_MS);   /* one arming, both sides */

    /* The asker's own text can't pose as a kernel mark (second review
     * N3): a path padded with spaces so a wrap puts "System program: part
     * of Kovalen" on a line of its own stays inside its box, and every
     * mark is above the box. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 1920, 1080);
    v.program = "/tmp/a                                                          "
                "System program: part of Kovalen";
    v.title = "x                                         System program: part of Kovalen";
    {
        struct login_root_layout wl;
        login_root_layout(&v, &wl);
        CHECK(!wl.too_long);
        CHECK(wl.who.y >= wl.who_box.y && wl.who.y + wl.who.h <= wl.who_box.y + wl.who_box.h);
        CHECK(wl.who.x > wl.who_box.x && wl.who.x + wl.who.w < wl.who_box.x + wl.who_box.w);
        CHECK(wl.mark.y + wl.mark.h <= wl.who_box.y);
        CHECK(wl.agent.y + wl.agent.h <= wl.who_box.y);
        CHECK(wl.who_box.y + wl.who_box.h <= wl.what_label.y);
    }

    /* A new account's password on the secure screen (K1401): two fields
     * above root's, found where drawn, Tab through all five, locked
     * until Ctrl+Alt+Del like root's, named in the meaning text. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 1920, 1080);
    v.new_account = true;
    v.what = "Create the account \"sam\"";
    v.action = "Create";
    {
        struct login_root_layout cl;
        login_root_layout(&v, &cl);
        CHECK(!cl.too_long);
        CHECK(cl.what.y < cl.new_field.y && cl.new_field.y < cl.again_field.y &&
              cl.again_field.y < cl.field.y && cl.field.y < cl.ok.y);
        CHECK(login_root_hit(&v, cl.new_field.x + 4, cl.new_field.y + 4) == LOGIN_ROOT_NEW);
        CHECK(login_root_hit(&v, cl.again_field.x + 4, cl.again_field.y + 4) ==
              LOGIN_ROOT_AGAIN);
        CHECK(login_root_next_focus(&v, LOGIN_ROOT_NEW, false) == LOGIN_ROOT_AGAIN);
        CHECK(login_root_next_focus(&v, LOGIN_ROOT_AGAIN, false) == LOGIN_ROOT_FIELD);
        CHECK(login_root_next_focus(&v, LOGIN_ROOT_OK, false) == LOGIN_ROOT_NEW);
        CHECK(login_root_next_focus(&v, LOGIN_ROOT_NEW, true) == LOGIN_ROOT_OK);
        n = login_root_meaning(&v, tree, sizeof tree);
        CHECK(strncmp(tree, "kui-meaning 1 elements=8", 24) == 0);
        CHECK(strstr(tree, "password name=\"The new account's password\" typed=0 "
                           "state=focused") == NULL);   /* focus starts at root's here */
        CHECK(strstr(tree, "password name=\"The same again\" typed=0") != NULL);
        v.attended = false;
        n = login_root_meaning(&v, tree, sizeof tree);
        CHECK(strstr(tree, "password name=\"The new account's password\" typed=0 "
                           "state=locked") != NULL);
        /* Every size at 100 %: the five controls inside the screen. */
        login_root_golden_view(&v, kui_theme_builtin(), false, 1280, 720);
        v.new_account = true;
        login_root_layout(&v, &cl);
        CHECK(!cl.too_long && cl.ok.y + cl.ok.h <= 720);
    }
    /* Plain requests: three controls only. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    CHECK(login_root_next_focus(&v, LOGIN_ROOT_OK, false) == LOGIN_ROOT_FIELD);

    /* Arming (K1400 review F5): nothing counts before the card has been
     * drawn and LOGIN_ROOT_ARM_MS have passed; a key held from before
     * counts only once let go and pressed again; a click likewise. */
    struct login_root_arm arm;
    memset(&arm, 0, sizeof arm);
    CHECK(!login_root_arm_key(&arm, 5000, 30, 1));          /* not drawn yet */
    CHECK(!login_root_arm_button(&arm, 5000, true, false));
    CHECK(!login_root_arm_button(&arm, 5000, false, true));
    login_root_arm_start(&arm, 1000);
    login_root_arm_start(&arm, 1500);                       /* the first draw only */
    CHECK(arm.armed_at == 1000 + LOGIN_ROOT_ARM_MS);
    CHECK(!login_root_arm_key(&arm, 1000, 30, 1));          /* typed into the moment */
    CHECK(!login_root_arm_key(&arm, 1000 + LOGIN_ROOT_ARM_MS - 1, 28, 1));   /* Enter */
    /* The button pressed before arming, let go after: no click (R2-8). */
    CHECK(!login_root_arm_button(&arm, 1000 + LOGIN_ROOT_ARM_MS - 1, true, false));
    CHECK(!login_root_arm_button(&arm, 1000 + LOGIN_ROOT_ARM_MS + 5, false, true));
    uint64_t armed = 1000 + LOGIN_ROOT_ARM_MS;
    CHECK(!login_root_arm_key(&arm, armed, 28, 2));         /* Enter held: its repeats */
    CHECK(!login_root_arm_key(&arm, armed + 50, 28, 0));    /* let go */
    CHECK(login_root_arm_key(&arm, armed + 60, 28, 1));     /* pressed anew: counts */
    CHECK(login_root_arm_key(&arm, armed + 90, 28, 2));     /* and its repeats */
    CHECK(!login_root_arm_key(&arm, armed + 95, 28, 0));
    CHECK(!login_root_arm_key(&arm, armed + 99, 28, 2));    /* no repeat after a release */
    CHECK(login_root_arm_key(&arm, armed, 600, 1));         /* a key beyond the table */
    CHECK(!login_root_arm_key(&arm, armed, 600, 2));
    /* Pressed anew once armed: its release is a click, once. */
    CHECK(!login_root_arm_button(&arm, armed + 10, true, false));
    CHECK(login_root_arm_button(&arm, armed + 20, false, true));
    CHECK(!login_root_arm_button(&arm, armed + 30, false, true));
}

static void root_shot(const struct login_backdrop *b, struct gfx_surface *s,
                      const struct login_root_view *v, const char *name)
{
    login_draw_root(s, b, v);
    save(s, name);
}

static void root_shots(const struct gfx_surface *wallpaper, int32_t w, int32_t h)
{
    if (out_dir == NULL)
        return;
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    static struct kui_theme light;
    if (gfx_surface_alloc(&s, w, h) < 0 || !login_backdrop_set(&b, wallpaper, w, h) ||
        !login_backdrop_blur(&b) || !light_theme(&light)) {
        CHECK(!"the root prompt's pictures");
        return;
    }
    static const uint32_t texts[] = { 100, 150 };
    char name[96];
    struct login_root_view v;
    for (size_t t = 0; t < 2; t++) {
        login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
        v.text_size = texts[t];
        snprintf(name, sizeof name, "rootprompt-dark-%u", texts[t]);
        root_shot(&b, &s, &v, name);
        login_root_golden_view(&v, &light, false, w, h);
        v.text_size = texts[t];
        snprintf(name, sizeof name, "rootprompt-light-%u", texts[t]);
        root_shot(&b, &s, &v, name);
        login_root_golden_view(&v, kui_theme_builtin_high_contrast(), true, w, h);
        v.text_size = texts[t];
        snprintf(name, sizeof name, "rootprompt-hc-%u", texts[t]);
        root_shot(&b, &s, &v, name);
    }
    /* A program from the person's home, asked for by an agent, with a
     * wrong password said; a program as root with its arguments. */
    login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
    v.system = false;
    v.program = "/home/sam/apps/tool";
    v.title = "Tool";
    v.agent = "helper";
    v.what = "Install the app \"tool\"\nfrom /home/sam/Downloads/tool.kapp";
    v.action = "Install";
    v.typed = 0;
    v.wait_s = 3;
    strcpy(v.message, "That is not root's password");
    root_shot(&b, &s, &v, "rootprompt-not-system-agent-wrong");
    login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
    v.program = "taskmgr";
    v.title = "Task Manager";
    v.what = "Run as root: /bin/taskmgr\nArgument 1: \"--page\"\nArgument 2: \"Startup apps\"";
    v.action = "Run";
    v.focus = LOGIN_ROOT_OK;
    root_shot(&b, &s, &v, "rootprompt-run-program-ok-focused");
    /* Before Ctrl+Alt+Del: the field locked (owner, 31 December 2026). */
    login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
    v.attended = false;
    v.typed = 0;
    root_shot(&b, &s, &v, "rootprompt-locked");
    login_root_golden_view(&v, &light, false, w, h);
    v.attended = false;
    v.typed = 0;
    root_shot(&b, &s, &v, "rootprompt-locked-light");
    login_root_golden_view(&v, kui_theme_builtin(), false, w, h);
    v.new_account = true;
    v.what = "Create the account \"sam\"";
    v.action = "Create";
    v.typed_new = 9;
    v.typed_again = 9;
    v.typed = 0;
    root_shot(&b, &s, &v, "rootprompt-create");
    login_backdrop_free(&b);
    gfx_surface_free(&s);
}

static void test_wallpaper(const char *path)
{
    struct gfx_surface wallpaper;
    CHECK(load(path, &wallpaper));
    if (wallpaper.pixels == NULL)
        return;
    /* Wider and taller than the picture's shape: covered, never failing. */
    static const int32_t sizes[][2] = { { 1920, 1080 }, { 1280, 720 }, { 800, 600 },
                                        { 600, 1000 }, { 1, 1 } };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        struct login_backdrop b = { 0 };
        CHECK(login_backdrop_set(&b, &wallpaper, sizes[i][0], sizes[i][1]));
        CHECK(login_backdrop_blur(&b));
        login_backdrop_free(&b);
    }
    shots(&wallpaper, 1920, 1080);
    /* Other screens, for the eye (--out): the small and the largest. */
    if (out_dir != NULL) {
        static const int32_t more[][2] = { { 640, 480 }, { 1280, 720 }, { 1366, 768 },
                                           { 3840, 2160 } };
        for (size_t i = 0; i < sizeof more / sizeof more[0]; i++)
            shots(&wallpaper, more[i][0], more[i][1]);
    }
    root_shots(&wallpaper, 1920, 1080);
    gfx_surface_free(&wallpaper);
}

/* ------------------------------------------------ what a key types -- */

/* The event the kernel sends for a press of `key` with `mods` held in
 * layout `name` (the kernel's own tables), and what keys.c types for it,
 * as UTF-32 into `out` (0-terminated). */
static size_t typed_in(const char *name, struct keymap_state *st, uint16_t key, uint32_t mods,
                       uint32_t out[LOGIN_KEY_TEXT_MAX + 1])
{
    const struct keymap *m = keymap_find(name);
    CHECK(m != NULL);
    out[0] = 0;
    if (m == NULL)
        return 0;
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.key = key;
    e.action = KEY_ACTION_PRESS;
    e.modifiers = (uint16_t)mods;
    keymap_translate(m, st, key, mods, &e.codepoint, &e.accent);
    size_t n = login_key_text(&e, out);
    CHECK(n <= LOGIN_KEY_TEXT_MAX);
    out[n] = 0;
    return n;
}

static bool types(const char *name, uint16_t key, uint32_t mods, uint32_t want)
{
    struct keymap_state st = { 0 };
    uint32_t out[LOGIN_KEY_TEXT_MAX + 1];
    size_t n = typed_in(name, &st, key, mods, out);
    if (want == 0)
        return n == 0;
    return n == 1 && out[0] == want;
}

static void test_keys(void)
{
    /* German: AltGr (right Alt) characters reach the field. */
    CHECK(types("de", KEY_Q, MOD_RIGHT_ALT, '@'));
    CHECK(types("de", KEY_E, MOD_RIGHT_ALT, 0x20AC));          /* € */
    CHECK(types("de", KEY_7, MOD_RIGHT_ALT, '{'));
    CHECK(types("de", KEY_MINUS, MOD_RIGHT_ALT, '\\'));
    CHECK(types("de", KEY_102ND, MOD_RIGHT_ALT, '|'));
    CHECK(types("de", KEY_RIGHT_BRACKET, MOD_RIGHT_ALT, '~'));
    CHECK(types("de", KEY_Q, MOD_RIGHT_ALT | MOD_CAPS_LOCK, '@'));
    /* French and Spanish too (their '@'). */
    CHECK(types("fr", KEY_0, MOD_RIGHT_ALT, '@'));
    CHECK(types("es", KEY_2, MOD_RIGHT_ALT, '@'));
    /* Plain, Shift and the layout's own letters as before. */
    CHECK(types("de", KEY_Q, 0, 'q'));
    CHECK(types("de", KEY_Q, MOD_LEFT_SHIFT, 'Q'));
    CHECK(types("de", KEY_Y, 0, 'z'));
    CHECK(types("de", KEY_SEMICOLON, 0, 0xF6));                /* ö */
    /* Shortcuts type nothing: Ctrl (either), left Alt, Ctrl with AltGr. */
    CHECK(types("de", KEY_Q, MOD_LEFT_CTRL, 0));
    CHECK(types("de", KEY_Q, MOD_RIGHT_CTRL, 0));
    CHECK(types("de", KEY_Q, MOD_LEFT_ALT, 0));
    CHECK(types("de", KEY_Q, MOD_LEFT_CTRL | MOD_RIGHT_ALT, 0));
    CHECK(types("us", KEY_A, MOD_LEFT_ALT, 0));
    /* A layout without AltGr: right Alt types the plain letter, as kui. */
    CHECK(types("us", KEY_A, MOD_RIGHT_ALT, 'a'));
    /* Control keys type nothing. */
    CHECK(types("de", KEY_ENTER, 0, 0));
    CHECK(types("de", KEY_ESCAPE, 0, 0));

    /* Dead keys (German ^): ^ then e is ê; ^ then x types "^x", the
     * accent first; ^ then Space the accent alone. */
    struct keymap_state st = { 0 };
    uint32_t out[LOGIN_KEY_TEXT_MAX + 1];
    CHECK(typed_in("de", &st, KEY_GRAVE, 0, out) == 0);
    CHECK(typed_in("de", &st, KEY_E, 0, out) == 1 && out[0] == 0xEA);
    CHECK(typed_in("de", &st, KEY_GRAVE, 0, out) == 0);
    CHECK(typed_in("de", &st, KEY_X, 0, out) == 2 && out[0] == '^' && out[1] == 'x');
    CHECK(typed_in("de", &st, KEY_GRAVE, 0, out) == 0);
    CHECK(typed_in("de", &st, KEY_SPACE, 0, out) == 1 && out[0] == '^');

    /* A release types nothing; nor do code points a field can't store. */
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.action = KEY_ACTION_RELEASE;
    e.codepoint = 'a';
    CHECK(login_key_text(&e, out) == 0);
    e.action = KEY_ACTION_REPEAT;
    CHECK(login_key_text(&e, out) == 1 && out[0] == 'a');
    e.codepoint = 0xD800;
    CHECK(login_key_text(&e, out) == 0);
    e.codepoint = 0x110000;
    CHECK(login_key_text(&e, out) == 0);
    e.codepoint = 0x7F;
    CHECK(login_key_text(&e, out) == 0);
    CHECK(login_key_text(NULL, out) == 0);
}

/* ---------------------------------------------------- the secure screen -- */

/* securedraw.c's sign-in and menu (K1424): the numbers `login --selftest`
 * checks in Kovalen, normal and in high contrast; `make login-shots`
 * writes them as pictures. */
static void test_secure_screen(void)
{
    static const struct { int stage; bool hc; uint64_t golden; const char *what; } goldens[] = {
        { LOGIN_SECURE_DRAW_SIGN_IN, false, LOGIN_GOLDEN_SECURE_SIGN_IN, "the secure sign-in" },
        { LOGIN_SECURE_DRAW_SIGN_IN, true, LOGIN_GOLDEN_SECURE_SIGN_IN_HC,
          "the secure sign-in in high contrast" },
        { LOGIN_SECURE_DRAW_MENU, false, LOGIN_GOLDEN_SECURE_MENU, "the secure menu" },
        { LOGIN_SECURE_DRAW_MENU, true, LOGIN_GOLDEN_SECURE_MENU_HC,
          "the secure menu in high contrast" },
    };
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    CHECK(gfx_surface_alloc(&s, 800, 600) == 0);
    CHECK(login_backdrop_set(&b, NULL, 800, 600));
    for (size_t i = 0; i < sizeof goldens / sizeof goldens[0]; i++) {
        struct login_secure_view v;
        login_secure_golden_view(&v, 800, 600, goldens[i].stage);
        v.high_contrast = goldens[i].hc;
        login_draw_secure(&s, &b, &v, NULL, NULL);
        check_hash(&s, goldens[i].golden, goldens[i].what);
        char name[64];
        snprintf(name, sizeof name, "login-secure-golden-%zu", i);
        save(&s, name);
    }
    login_backdrop_free(&b);
    gfx_surface_free(&s);
}

/* ------------------------------------------------ a new password's rule -- */

/* K1481: the login screen's forced change and the secure screen's new
 * account judge a new password by the kernel's rule (K1435: 8 characters
 * counted as characters, not a common one) and not root's built-in one -
 * no longer 4 bytes. */
static void test_new_password_rule(void)
{
    CHECK(!login_new_password_ok("abcd"));                 /* the old 4 */
    CHECK(!login_new_password_ok("abcdefg"));
    CHECK(!login_new_password_ok("\xc5\xbc\xc3\xb3\xc5\x82wiak")); /* 7 characters, 10 bytes */
    CHECK(login_new_password_ok("\xc5\xbc\xc3\xb3\xc5\x82wiaki"));
    CHECK(!login_new_password_ok("Password"));             /* a common one */
    CHECK(!login_new_password_ok("toor"));
    CHECK(login_new_password_ok("sunny day"));
    CHECK(strlen(LOGIN_PASSWORD_RULE_SHORT) < 64);          /* fits the secure message */
}

/* THE IN-MEMORY LINE (K1412 L4): the sign-in says why the accounts are
 * in memory, the strongest reason first, and each line fits at 800 x 600
 * (half the width): two lines at 100 % text, four at 150 %. */
static void test_memory_line(void)
{
    CHECK(login_memory_line(0) == NULL);
    CHECK(login_memory_line(LOGIN_FLAG_DISK_TWINS) == NULL);      /* not in memory */
    const char *plain = login_memory_line(LOGIN_FLAG_IN_MEMORY);
    CHECK(plain != NULL && strstr(plain, "No FAT32 disk") != NULL);
    static const struct { uint32_t flags; const char *says; } cases[] = {
        { LOGIN_FLAG_DISK_TWINS, "Remove the other stick" },
        { LOGIN_FLAG_DISK_SWAPPED, "not the system disk this boot" },
        { LOGIN_FLAG_DISK_UNKNOWN, "can't tell which disk" },
        { LOGIN_FLAG_DISK_OUTSIDE, "CD or DVD" },
        { LOGIN_FLAG_DISK_ELSEWHERE, "not on the disk Kovalen started from" },
        /* The order: twins over the rest, a swap over the unknown... */
        { LOGIN_FLAG_DISK_TWINS | LOGIN_FLAG_DISK_ELSEWHERE | LOGIN_FLAG_DISK_UNKNOWN,
          "Remove the other stick" },
        { LOGIN_FLAG_DISK_SWAPPED | LOGIN_FLAG_DISK_UNKNOWN, "not the system disk this boot" },
        { LOGIN_FLAG_DISK_UNKNOWN | LOGIN_FLAG_DISK_OUTSIDE, "can't tell which disk" },
        { LOGIN_FLAG_DISK_OUTSIDE | LOGIN_FLAG_DISK_ELSEWHERE, "CD or DVD" },
    };
    struct login_fonts f, big;
    login_fonts_get(&f, 100);
    login_fonts_get(&big, 150);
    CHECK(f.small != NULL && big.small != NULL);
    for (size_t i = 0; i <= sizeof cases / sizeof cases[0]; i++) {
        const char *line = i == sizeof cases / sizeof cases[0]
                               ? plain : login_memory_line(LOGIN_FLAG_IN_MEMORY | cases[i].flags);
        if (i < sizeof cases / sizeof cases[0])
            CHECK(line != NULL && strstr(line, cases[i].says) != NULL);
        if (line == NULL || f.small == NULL || big.small == NULL)
            continue;
        CHECK(gfx_text_wrapped_height(f.small, line, 400) <= 2 * f.small->line_height);
        CHECK(gfx_text_wrapped_height(big.small, line, 400) <= 4 * big.small->line_height);
    }
}

int main(int argc, char **argv)
{
    if (!(argc == 4 || (argc == 6 && strcmp(argv[4], "--out") == 0))) {
        fprintf(stderr, "usage: login_test FONTS.kfp DISPLAY.kfp WALLPAPER.png [--out DIR]\n");
        return 2;
    }
    if (!kui_host_fonts(argv[1]) || !kui_host_fonts(argv[2]))
        return 2;
    out_dir = argc == 6 ? argv[5] : NULL;
    test_first_stage();
    test_face();
    test_curtain();
    test_memory_line();
    test_secure_screen();
    test_new_password_rule();
    test_blur();
    test_root_prompt();
    test_keys();
    test_wallpaper(argv[3]);
    printf("login host test: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
