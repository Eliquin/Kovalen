/*
 * login_test.c - the login and lock screens' shared drawing on the host
 * (user/programs/login/backdrop.c): the code the system builds, drawn into
 * pictures in memory and checked by hash.
 *
 *   login_test FONTS.kfp WALLPAPER.png [--out DIR]
 *
 *   - THE FIRST STAGE (owner, 25 December 2026; welcome.c): the Log in
 *     button and the corner row on the gradient backdrop at 800 x 600,
 *     plain, with its focus ring and in high contrast, hash to
 *     LOGIN_GOLDEN_FIRST / _RING / _HC - the same numbers `login
 *     --selftest` checks for the real screen in Kovalen (selftest.c), so
 *     host and system draw the same pixels. At every size from 640 x 480
 *     to 3840 x 2160 and every text size the button sits centred and low,
 *     the row's items right to left under it, each menu inside the screen
 *     above its item, and every item and menu row is found where it is
 *     drawn. The names and the meaning text, with hostile quoting.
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
 *
 * With --out DIR it also writes, as BMPs (tools/golden_png.py makes PNGs),
 * the first stage on the real wallpaper at 1920 x 1080 (the Legion) in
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

bool kui_host_fonts(const char *path);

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
    CHECK(strncmp(tree, "kui-meaning 1 elements=6 width=800 height=600 scale=100\n", 56) == 0);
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

    CHECK(login_backdrop_blur(&b));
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
    CHECK(!login_root_arm_click(&arm, 5000));
    login_root_arm_start(&arm, 1000);
    login_root_arm_start(&arm, 1500);                       /* the first draw only */
    CHECK(arm.armed_at == 1000 + LOGIN_ROOT_ARM_MS);
    CHECK(!login_root_arm_key(&arm, 1000, 30, 1));          /* typed into the moment */
    CHECK(!login_root_arm_key(&arm, 1000 + LOGIN_ROOT_ARM_MS - 1, 28, 1));   /* Enter */
    CHECK(!login_root_arm_click(&arm, 1000 + LOGIN_ROOT_ARM_MS - 1));
    uint64_t armed = 1000 + LOGIN_ROOT_ARM_MS;
    CHECK(!login_root_arm_key(&arm, armed, 28, 2));         /* Enter held: its repeats */
    CHECK(!login_root_arm_key(&arm, armed + 50, 28, 0));    /* let go */
    CHECK(login_root_arm_key(&arm, armed + 60, 28, 1));     /* pressed anew: counts */
    CHECK(login_root_arm_key(&arm, armed + 90, 28, 2));     /* and its repeats */
    CHECK(!login_root_arm_key(&arm, armed + 95, 28, 0));
    CHECK(!login_root_arm_key(&arm, armed + 99, 28, 2));    /* no repeat after a release */
    CHECK(login_root_arm_key(&arm, armed, 600, 1));         /* a key beyond the table */
    CHECK(!login_root_arm_key(&arm, armed, 600, 2));
    CHECK(login_root_arm_click(&arm, armed));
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
    root_shots(&wallpaper, 1920, 1080);
    gfx_surface_free(&wallpaper);
}

int main(int argc, char **argv)
{
    if (!(argc == 3 || (argc == 5 && strcmp(argv[3], "--out") == 0))) {
        fprintf(stderr, "usage: login_test FONTS.kfp WALLPAPER.png [--out DIR]\n");
        return 2;
    }
    if (!kui_host_fonts(argv[1]))
        return 2;
    out_dir = argc == 5 ? argv[4] : NULL;
    test_first_stage();
    test_blur();
    test_root_prompt();
    test_wallpaper(argv[2]);
    printf("login host test: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
