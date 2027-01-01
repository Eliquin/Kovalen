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
 *   - THE TWO STAGES (owner, 25 December 2026), through the screen's own
 *     key, pointer and time-out code (main.c, login_screen_headless): it
 *     starts at the first stage; keys typed there - a password typed
 *     blind - land in no field, and only show the focus ring; Enter,
 *     Space, keypad Enter and a click on the button go to the sign-in,
 *     a click beside it doesn't; Esc in an empty name field and the
 *     time-out (LOGIN_IDLE_MS after the last key or click, not a moment
 *     before) go back, with every field wiped. And the first stage's
 *     golden images, with and without the focus ring, on the gradient
 *     backdrop at 800 x 600: tests/host/login_test.c draws the same with
 *     the same code on the host and checks the same numbers.
 *
 *   - THE SECURE SCREEN (securedraw.c): the sign-in's and the menu's
 *     golden images, normal and in the locked person's high contrast
 *     (K1424; the host check draws the same); no stage shows the version
 *     (K1443: the bottom-right corner is the bare ground, the curtain is
 *     face.c's alone); a change of the sign-in's field and lines, or the
 *     menu's items, drawn into its damage box alone gives exactly the
 *     whole new frame (K1441).
 *   - THE ROOT PROMPT (K1400; rootprompt.c): its golden images at 800 x
 *     600 on the gradient in the dark theme, the light theme read from
 *     /res/themes/light.theme (as the secure screen reads it) and High
 *     contrast black - the numbers tests/host/login_test.c checks; and a
 *     not-system program's mark changes the picture.
 *
 * The exit code is the number of failed checks.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "keyboard_layouts.h"
#include "kui/theme.h"
#include "system_prefs.h"       /* SYSTEM_DATE_MDY */
#include "login.h"
#include "input/keymap.h"     /* the kernel's own layouts, for AltGr */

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
    /* The curtain's look (LOGIN_LOCK_LOOK, LOGIN_SECURE_LOOK): this
     * program is neither the desktop nor the secure screen - refused both
     * ways, a valid look or not, and nothing is read back. */
    struct login_lock_look look = { LOGIN_LOCK_LOOK_VERSION, LOGIN_LOCK_LOOK_24H, 1, 0, 0 };
    CHECK(login_lock_look(&look) == -EPERM);
    look.week_start = 2;
    CHECK(login_lock_look(&look) == -EPERM);
    struct login_lock_look out;
    memset(&out, 0xA5, sizeof out);
    CHECK(login_secure_look(&out) == -EPERM);
    CHECK(out.version == 0xA5A5A5A5u);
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
    CHECK(login_draw_randomness(&s, 320, 20, 300, font, &ready, NULL) == 20);
    CHECK(hash_surface(&s) == plain);           /* ready: nothing drawn */

    struct login_randomness r = { .known = true, .ready = false, .bits = 96, .goal = 256 };
    int32_t below = login_draw_randomness(&s, 320, 20, 300, font, &r, NULL);
    CHECK(below == 20 + font->line_height + 8 + 4);
    uint64_t h = hash_surface(&s);
    if (h != GOLDEN_RANDOMNESS)
        printf("login selftest: the randomness line's picture hashes to 0x%016llx "
               "(golden 0x%016llx)\n", (unsigned long long)h,
               (unsigned long long)GOLDEN_RANDOMNESS);
    CHECK(h == GOLDEN_RANDOMNESS);
    gfx_surface_free(&s);
}

/* ------------------------------------------------------ the two stages -- */

static void press(uint16_t key, uint32_t codepoint)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.key = key;
    e.codepoint = codepoint;
    e.action = KEY_ACTION_PRESS;
    login_screen_key(&e);
    e.action = KEY_ACTION_RELEASE;
    e.codepoint = 0;
    login_screen_key(&e);
}

/* Lower-case letters, as typed. */
static void type(const char *text)
{
    for (; *text != '\0'; text++)
        press((uint16_t)(KEY_A + (*text - 'a')), (uint32_t)*text);
}

/* A press of `key` with `mods` held, as the kernel sends it in layout
 * `layout` (its own tables): codepoint and accent from keymap_translate. */
static void press_in(const char *layout, struct keymap_state *st, uint16_t key, uint32_t mods)
{
    const struct keymap *m = keymap_find(layout);
    CHECK(m != NULL);
    if (m == NULL)
        return;
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.key = key;
    e.modifiers = (uint16_t)mods;
    e.action = KEY_ACTION_PRESS;
    keymap_translate(m, st, key, mods, &e.codepoint, &e.accent);
    login_screen_key(&e);
    e.action = KEY_ACTION_RELEASE;
    e.codepoint = 0;
    e.accent = 0;
    login_screen_key(&e);
}

static void click(int32_t x, int32_t y)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_POINTER;
    e.x = x;
    e.y = y;
    login_screen_pointer(&e);           /* moved there */
    e.changed = e.buttons = BUTTON_LEFT;
    login_screen_pointer(&e);           /* pressed */
    e.buttons = 0;
    login_screen_pointer(&e);           /* released */
    e.changed = 0;
    e.x = e.y = 0;                      /* away, so nothing stays hot */
    login_screen_pointer(&e);
}

static void check_golden(const struct gfx_surface *s, uint64_t golden, const char *what)
{
    uint64_t h = hash_surface(s);
    if (h != golden)
        printf("login selftest: %s hashes to 0x%016llx (golden 0x%016llx)\n", what,
               (unsigned long long)h, (unsigned long long)golden);
    CHECK(h == golden);
}

static void tab(bool back)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.key = KEY_TAB;
    e.modifiers = back ? MOD_LEFT_SHIFT : 0;
    e.action = KEY_ACTION_PRESS;
    login_screen_key(&e);
    e.action = KEY_ACTION_RELEASE;
    login_screen_key(&e);
}

/* The screen's meaning text holds `line` (a whole element's start). */
static bool meaning_has(const char *text)
{
    static char tree[4096];
    login_welcome_meaning(login_screen_view(), tree, sizeof tree);
    bool found = strstr(tree, text) != NULL;
    if (!found)
        printf("login selftest: the meaning tree lacks [%s]:\n%s", text, tree);
    return found;
}

/* THE FIRST STAGE'S GOLDEN IMAGES: welcome.c's drawing of fixed views
 * (the screen draws its live view with the same function), on the
 * gradient at 800 x 600 - the numbers tests/host/login_test.c checks. */
static void test_first_golden(void)
{
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    if (gfx_surface_alloc(&s, 800, 600) < 0 || !login_backdrop_set(&b, NULL, 800, 600)) {
        CHECK(!"a picture in memory");
        return;
    }
    struct login_welcome v;
    login_welcome_golden_view(&v, 800, 600);
    login_draw_welcome(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_FIRST, "the first stage");
    v.ring = true;
    login_draw_welcome(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_FIRST_RING, "the first stage with its focus ring");
    v.ring = false;
    v.high_contrast = true;
    login_draw_welcome(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_FIRST_HC, "the first stage in high contrast");
    login_backdrop_free(&b);
    gfx_surface_free(&s);
}

/* THE CURTAIN'S GOLDEN IMAGES (31 December 2026): face.c's drawing of the
 * lock screen's curtain at the golden moment, on the gradient - the
 * numbers tests/host/login_test.c checks. secure.c draws the live curtain
 * with the same function (and the version corner over it). */
static void test_curtain_golden(void)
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
        if (gfx_surface_alloc(&s, goldens[i].w, goldens[i].h) < 0 ||
            !login_backdrop_set(&b, NULL, goldens[i].w, goldens[i].h)) {
            CHECK(!"a picture in memory");
            return;
        }
        struct login_curtain v;
        login_curtain_golden_view(&v, goldens[i].w, goldens[i].h);
        v.look.high_contrast = goldens[i].hc;
        v.look.text_size = goldens[i].text;
        if (goldens[i].h12) {
            v.look.clock_24h = false;
            v.look.week_start = 7;
            v.look.date_format = SYSTEM_DATE_MDY;
        }
        struct login_face f;
        login_face_layout(&v.look, &v.time, v.width, v.height, &f);
        CHECK(f.shown);
        login_draw_curtain(&s, &b, &v, &f);
        check_golden(&s, goldens[i].golden, goldens[i].what);
        login_backdrop_free(&b);
        gfx_surface_free(&s);
    }
}


/* THE ROOT PROMPT'S GOLDEN IMAGES (K1400): rootprompt.c's drawing of its
 * fixed view, as the secure screen draws the live one. */
static void test_root_golden(void)
{
    struct gfx_surface s;
    struct login_backdrop b = { 0 };
    if (gfx_surface_alloc(&s, 800, 600) < 0 || !login_backdrop_set(&b, NULL, 800, 600)) {
        CHECK(!"a picture in memory");
        return;
    }
    static struct kui_theme light;
    static char text[16384];
    bool have_light = false;
    int h = file_open(LOGIN_LIGHT_THEME, FILE_READ);
    if (h >= 0) {
        long n = file_read(h, text, sizeof text);
        handle_close(h);
        struct kui_theme_error err;
        have_light = n > 0 && (size_t)n < sizeof text &&
                     kui_theme_parse(text, (size_t)n, kui_theme_builtin(), &light, &err) == 0;
    }
    CHECK(have_light);
    struct login_root_view v;
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    login_draw_root(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_ROOT_DARK, "the root prompt (dark)");
    if (have_light) {
        login_root_golden_view(&v, &light, false, 800, 600);
        login_draw_root(&s, &b, &v);
        check_golden(&s, LOGIN_GOLDEN_ROOT_LIGHT, "the root prompt (light)");
    }
    login_root_golden_view(&v, kui_theme_builtin_high_contrast(), true, 800, 600);
    login_draw_root(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_ROOT_HC, "the root prompt (high contrast)");
    /* Before Ctrl+Alt+Del (owner, 31 December 2026): the field locked,
     * saying which key opens it. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.attended = false;
    v.typed = 0;
    login_draw_root(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_ROOT_LOCKED, "the root prompt (before Ctrl+Alt+Del)");
    /* Creating an account (K1401): its password twice, then root's. */
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.new_account = true;
    v.what = "Create the account \"sam\"";
    v.action = "Create";
    v.typed_new = 9;
    v.typed_again = 9;
    login_draw_root(&s, &b, &v);
    check_golden(&s, LOGIN_GOLDEN_ROOT_CREATE, "the root prompt (a new account)");
    login_root_golden_view(&v, kui_theme_builtin(), false, 800, 600);
    v.system = false;
    v.program = "/home/sam/apps/settings";
    login_draw_root(&s, &b, &v);
    CHECK(hash_surface(&s) != LOGIN_GOLDEN_ROOT_DARK);
    login_backdrop_free(&b);
    gfx_surface_free(&s);
}

/* The two stages, the corner row and its menus, through the screen's own
 * key, pointer and time-out code. `root`: this test runs as root (the
 * kernel test runs it both ways): the layout switch is then allowed and
 * put back; as `nobody` - who the login screen really is - the kernel
 * refuses it and the power actions, and the screen says so. */
static void test_stages(bool root)
{
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, 800, 600) < 0) {
        CHECK(!"a picture in memory");
        return;
    }
    login_screen_headless(&s);
    const struct login_welcome *v = login_screen_view();
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    CHECK(v->focus == LOGIN_ITEM_LOG_IN && v->menu == LOGIN_MENU_NONE && !v->ring);

    /* Every control named in the meaning tree; Log in has the keys. The
     * face too (face.c): the day, the time and the date (the self-test's
     * screen shows the golden moment; 800 x 600 has no room for the
     * calendar). */
    CHECK(meaning_has("kui-meaning 1 elements=9 width=800 height=600"));
    CHECK(meaning_has("  text name=\"Thursday\" at="));
    CHECK(meaning_has("  text name=\"15:42\" at="));
    CHECK(meaning_has("  text name=\"Thursday 31 December\" at="));
    CHECK(meaning_has("  button name=\"Log in\" state=focused actions=press,focus"));
    CHECK(meaning_has("  button name=\"Keyboard layout: "));
    CHECK(meaning_has("  button name=\"Network: "));
    CHECK(meaning_has("  button name=\"Accessibility\" actions=press,focus"));
    CHECK(meaning_has("  button name=\"Power\" actions=press,focus"));

    /* A password typed blind on the first stage: no field takes it; the
     * first key shows the focus ring, nothing else changes. */
    type("secret");
    press(KEY_BACKSPACE, 0);
    press(KEY_ESCAPE, 0);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    CHECK(login_screen_typed() == 0);
    CHECK(v->ring && v->focus == LOGIN_ITEM_LOG_IN && v->menu == LOGIN_MENU_NONE);

    /* Tab reaches every item in order, and comes round; Shift+Tab back. */
    static const int order[] = { LOGIN_ITEM_KEYBOARD, LOGIN_ITEM_NETWORK, LOGIN_ITEM_ACCESS,
                                 LOGIN_ITEM_POWER, LOGIN_ITEM_LOG_IN };
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
        tab(false);
        CHECK(v->focus == order[i]);
    }
    tab(true);
    CHECK(v->focus == LOGIN_ITEM_POWER);
    CHECK(meaning_has("  button name=\"Power\" state=focused"));

    /* Power's menu by the keys: Restart and Shut down, Esc closes it. */
    press(KEY_ENTER, '\r');
    CHECK(v->menu == LOGIN_MENU_POWER && v->menu_focus == LOGIN_POWER_RESTART);
    CHECK(meaning_has("    command name=\"Restart\" state=focused actions=press,focus"));
    CHECK(meaning_has("    command name=\"Shut down\" actions=press,focus"));
    if (!root) {
        /* As nobody, not the program at the screen: the gate refuses
         * (initk's rule, or the kernel's without it), and the menu says
         * so. As root this would switch the test machine off. */
        press(KEY_ENTER, '\r');
        CHECK(v->menu == LOGIN_MENU_POWER && v->message_is_error);
        CHECK(strncmp(v->message, "Can't restart: ", 15) == 0);
    }
    press(KEY_ESCAPE, 0);
    CHECK(v->menu == LOGIN_MENU_NONE && v->focus == LOGIN_ITEM_POWER);

    /* Accessibility: high contrast and the text size take effect at once
     * - the palette, the meaning tree, the button's size - and the menu
     * stays open to see them. */
    tab(true);
    CHECK(v->focus == LOGIN_ITEM_ACCESS);
    press(KEY_SPACE, ' ');
    CHECK(v->menu == LOGIN_MENU_ACCESS && v->menu_focus == LOGIN_ACCESS_TEXT_100);
    CHECK(meaning_has("    checkbox name=\"High contrast\" actions=press,focus"));
    CHECK(meaning_has("    radio name=\"Text size 100%\" state=focused,checked"));
    press(KEY_UP, 0);
    press(KEY_ENTER, '\r');
    CHECK(v->high_contrast && v->menu == LOGIN_MENU_ACCESS);
    CHECK(meaning_has(" contrast=high\n"));
    CHECK(meaning_has("    checkbox name=\"High contrast\" state=focused,checked"));
    CHECK(s.pixels[(size_t)10 * (size_t)s.stride + 10] == 0xFF000000u);  /* black ground */
    press(KEY_DOWN, 0);
    press(KEY_DOWN, 0);
    press(KEY_DOWN, 0);
    press(KEY_SPACE, ' ');
    CHECK(v->text_size == 150);
    CHECK(login_item_rect(v, LOGIN_ITEM_LOG_IN).w == LOGIN_BUTTON_W * 3 / 2);
    press(KEY_ESCAPE, 0);
    CHECK(v->menu == LOGIN_MENU_NONE);

    /* The network's menu only says (no rows); Enter closes it. */
    tab(true);
    CHECK(v->focus == LOGIN_ITEM_NETWORK);
    press(KEY_ENTER, '\r');
    CHECK(v->menu == LOGIN_MENU_NETWORK && login_menu_rows(v) == 0);
    CHECK(meaning_has("  group name=\"Network\""));
    press(KEY_ENTER, '\r');
    CHECK(v->menu == LOGIN_MENU_NONE);

    /* The keyboard's menu: every layout, the one in use checked. */
    tab(true);
    CHECK(v->focus == LOGIN_ITEM_KEYBOARD);
    press(KEY_ENTER, '\r');
    CHECK(v->menu == LOGIN_MENU_KEYBOARD && login_menu_rows(v) == KEYBOARD_LAYOUT_COUNT);
    char before[LOGIN_LAYOUT_MAX];
    strlcpy(before, v->layout, sizeof before);
    CHECK(login_menu_row_checked(v, v->menu_focus));
    CHECK(meaning_has("    radio name=\"US, English (United States)\""));
    /* Another layout: root, and the session's own login screen (K770),
     * may switch it (then it is put back); any other copy - this test
     * run as `nobody` by hand - is refused by the kernel's rule, said in
     * the menu, nothing changed. The kernel says which this run is. */
    struct input_explain rule;
    bool may_switch = input_explain(INPUT_EXPLAIN_SET_LAYOUT, &rule) == 0 && rule.result == 0;
    CHECK(!root || may_switch);
    int other = (v->menu_focus + 1) % KEYBOARD_LAYOUT_COUNT;
    press(KEY_DOWN, 0);
    CHECK(v->menu_focus == other);
    press(KEY_ENTER, '\r');
    if (may_switch) {
        CHECK(v->menu == LOGIN_MENU_NONE);
        CHECK(strcmp(v->layout, keyboard_layouts[other].name) == 0);
        CHECK(input_set_layout(before) == 0);
    } else {
        CHECK(v->menu == LOGIN_MENU_KEYBOARD && v->message_is_error);
        CHECK(strncmp(v->message, "Can't switch the layout: ", 25) == 0);
        CHECK(strcmp(v->layout, before) == 0);
        CHECK(meaning_has("    text name=\"Can't switch the layout: "));
    }
    press(KEY_ESCAPE, 0);
    CHECK(v->menu == LOGIN_MENU_NONE);

    /* Pointer: a click on an item opens its menu, again closes it; a
     * click on the picture closes an open one. */
    struct gfx_rect a = login_item_rect(v, LOGIN_ITEM_ACCESS);
    click(a.x + a.w / 2, a.y + a.h / 2);
    CHECK(v->menu == LOGIN_MENU_ACCESS && !v->ring);
    click(a.x + a.w / 2, a.y + a.h / 2);
    CHECK(v->menu == LOGIN_MENU_NONE);
    click(a.x + a.w / 2, a.y + a.h / 2);
    struct gfx_rect hc = login_menu_row_rect(v, LOGIN_ACCESS_HIGH_CONTRAST);
    click(hc.x + hc.w / 2, hc.y + hc.h / 2);            /* high contrast off */
    CHECK(!v->high_contrast && v->menu == LOGIN_MENU_ACCESS);
    struct gfx_rect t100 = login_menu_row_rect(v, LOGIN_ACCESS_TEXT_100);
    click(t100.x + t100.w / 2, t100.y + t100.h / 2);
    CHECK(v->text_size == 100);
    click(5, 5);
    CHECK(v->menu == LOGIN_MENU_NONE && login_screen_stage() == LOGIN_STAGE_FIRST);

    /* A clicked item keeps the keys (as a clicked kui button does): Tab
     * from Accessibility goes to Power, then wraps to Log in. */
    CHECK(v->focus == LOGIN_ITEM_ACCESS);
    tab(false);
    CHECK(v->focus == LOGIN_ITEM_POWER);
    tab(false);
    /* Space held on Log in: its press opens the sign-in; its repeats
     * must not type spaces into the name (nor Enter's say "Type your
     * user name."): dropped until the key is let go, then it types. */
    CHECK(v->focus == LOGIN_ITEM_LOG_IN);
    static const uint16_t held_keys[] = { KEY_SPACE, KEY_ENTER };
    for (int k = 0; k < 2; k++) {
        struct input_event h;
        memset(&h, 0, sizeof h);
        h.type = INPUT_EVENT_KEY;
        h.key = held_keys[k];
        h.codepoint = held_keys[k] == KEY_SPACE ? ' ' : '\r';
        h.action = KEY_ACTION_PRESS;
        login_screen_key(&h);
        CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
        h.action = KEY_ACTION_REPEAT;
        for (int i = 0; i < 5; i++)
            login_screen_key(&h);
        CHECK(login_screen_typed() == 0);
        CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
        CHECK(login_screen_said()[0] == '\0');
        h.action = KEY_ACTION_RELEASE;
        h.codepoint = 0;
        login_screen_key(&h);
        if (held_keys[k] == KEY_SPACE) {
            press(KEY_SPACE, ' ');      /* let go and pressed again: it types */
            CHECK(login_screen_typed() == 1);
            press(KEY_ESCAPE, 0);       /* the name cleared */
        }
        press(KEY_ESCAPE, 0);           /* back to the first stage */
        CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    }

    /* Enter on Log in: the sign-in, at an empty name; now keys go in. */
    CHECK(v->focus == LOGIN_ITEM_LOG_IN);
    press(KEY_ENTER, '\r');
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    CHECK(login_screen_typed() == 0);
    type("ab");
    CHECK(login_screen_typed() == 2);

    /* Esc clears the name; Esc again, in the empty field: back, wiped,
     * Log in with the keys again. */
    press(KEY_ESCAPE, 0);
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    CHECK(login_screen_typed() == 0);
    press(KEY_ESCAPE, 0);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    CHECK(v->focus == LOGIN_ITEM_LOG_IN && !v->ring);

    /* From the password step, Esc goes back one step at a time. */
    press(KEY_SPACE, ' ');
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    type("ab");
    press(KEY_ENTER, '\r');            /* the password step */
    type("pw");
    CHECK(login_screen_typed() == 4);
    press(KEY_ESCAPE, 0);               /* the password cleared */
    CHECK(login_screen_typed() == 2);
    press(KEY_ESCAPE, 0);               /* back to the name, still there */
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    press(KEY_ESCAPE, 0);               /* the name cleared */
    press(KEY_ESCAPE, 0);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    CHECK(login_screen_typed() == 0);

    /* Keypad Enter too; a release alone does nothing. */
    struct input_event up;
    memset(&up, 0, sizeof up);
    up.type = INPUT_EVENT_KEY;
    up.key = KEY_ENTER;
    up.action = KEY_ACTION_RELEASE;
    login_screen_key(&up);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    press(KEY_KP_ENTER, '\r');
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);

    /* The time-out: not a moment early; then back, with the name wiped. */
    type("abc");
    uint64_t last = login_screen_last_input();
    login_screen_idle(last + LOGIN_IDLE_MS - 1);
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    CHECK(login_screen_typed() == 3);
    login_screen_idle(last + LOGIN_IDLE_MS);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    CHECK(login_screen_typed() == 0);
    /* The first stage has no time-out of its own. */
    login_screen_idle(last + 10 * LOGIN_IDLE_MS);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    /* In the sign-in a mouse movement alone counts as use (moving the
     * mouse is what the randomness line asks for): the clock restarts. */
    press(KEY_ENTER, '\r');
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    uint64_t before_move = login_screen_last_input();
    struct input_event mv;
    memset(&mv, 0, sizeof mv);
    mv.type = INPUT_EVENT_POINTER;
    mv.x = 5;
    mv.y = 5;
    login_screen_pointer(&mv);
    uint64_t moved = login_screen_last_input();
    CHECK(moved >= before_move);
    login_screen_idle(moved + LOGIN_IDLE_MS - 1);
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    press(KEY_ESCAPE, 0);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);

    /* A click beside the button: nothing; on it: the sign-in. */
    struct gfx_rect b = login_item_rect(v, LOGIN_ITEM_LOG_IN);
    click(b.x - 2, b.y + b.h / 2);
    click(b.x + b.w / 2, b.y + b.h + 2);
    CHECK(login_screen_stage() == LOGIN_STAGE_FIRST);
    click(b.x + b.w / 2, b.y + b.h / 2);
    CHECK(login_screen_stage() == LOGIN_STAGE_SIGN_IN);
    CHECK(login_screen_typed() == 0);
    type("z");
    CHECK(login_screen_typed() == 1);

    /* AltGr on a German keyboard (audit 16, R2-1): '@' (AltGr+Q) and '€'
     * (AltGr+E, 3 bytes) reach the field, as they do in Settings; Ctrl
     * and left Alt type nothing; ^ then x types "^x". */
    struct keymap_state st = { 0 };
    press_in("de", &st, KEY_Q, MOD_RIGHT_ALT);
    CHECK(login_screen_typed() == 2);
    press_in("de", &st, KEY_E, MOD_RIGHT_ALT);
    CHECK(login_screen_typed() == 5);
    press_in("de", &st, KEY_Q, MOD_LEFT_CTRL);
    press_in("de", &st, KEY_Q, MOD_LEFT_ALT);
    press_in("de", &st, KEY_Q, MOD_LEFT_CTRL | MOD_RIGHT_ALT);
    CHECK(login_screen_typed() == 5);
    press_in("de", &st, KEY_GRAVE, 0);
    CHECK(login_screen_typed() == 5);
    press_in("de", &st, KEY_X, 0);
    CHECK(login_screen_typed() == 7);

    login_screen_end();
    gfx_surface_free(&s);
}

/* THE SECURE SCREEN (securedraw.c; K1424, K1441, K1443). */

/* Are the two pictures the same inside `r`? */
static bool same_in(const struct gfx_surface *a, const struct gfx_surface *b, struct gfx_rect r)
{
    for (int32_t y = r.y; y < r.y + r.h; y++)
        for (int32_t x = r.x; x < r.x + r.w; x++)
            if (a->pixels[(size_t)y * (size_t)a->stride + (size_t)x] !=
                b->pixels[(size_t)y * (size_t)b->stride + (size_t)x])
                return false;
    return true;
}

static void copy_surface(struct gfx_surface *to, const struct gfx_surface *from)
{
    for (int32_t y = 0; y < from->height; y++)
        memcpy(to->pixels + (size_t)y * (size_t)to->stride,
               from->pixels + (size_t)y * (size_t)from->stride, (size_t)from->width * 4);
}

static void test_secure(void)
{
    struct gfx_surface s, t, u;
    struct login_backdrop b = { 0 };
    if (gfx_surface_alloc(&s, 800, 600) < 0 || gfx_surface_alloc(&t, 800, 600) < 0 ||
        gfx_surface_alloc(&u, 800, 600) < 0 || !login_backdrop_set(&b, NULL, 800, 600)) {
        CHECK(!"pictures in memory");
        return;
    }
    /* The golden pictures: the sign-in and the menu, normal and in the
     * locked person's high contrast (K1424). */
    static const struct { int stage; bool hc; uint64_t golden; const char *what; } goldens[] = {
        { LOGIN_SECURE_DRAW_SIGN_IN, false, LOGIN_GOLDEN_SECURE_SIGN_IN, "the secure sign-in" },
        { LOGIN_SECURE_DRAW_SIGN_IN, true, LOGIN_GOLDEN_SECURE_SIGN_IN_HC,
          "the secure sign-in in high contrast" },
        { LOGIN_SECURE_DRAW_MENU, false, LOGIN_GOLDEN_SECURE_MENU, "the secure menu" },
        { LOGIN_SECURE_DRAW_MENU, true, LOGIN_GOLDEN_SECURE_MENU_HC,
          "the secure menu in high contrast" },
    };
    struct login_secure_view v;
    for (size_t i = 0; i < sizeof goldens / sizeof goldens[0]; i++) {
        login_secure_golden_view(&v, 800, 600, goldens[i].stage);
        v.high_contrast = goldens[i].hc;
        login_draw_secure(&s, &b, &v, NULL, NULL);
        check_golden(&s, goldens[i].golden, goldens[i].what);
    }
    /* High contrast: no picture behind (the plain black ground), and not
     * the normal picture. */
    struct login_palette hc;
    login_palette_get(&hc, true);
    for (int stage = LOGIN_SECURE_DRAW_SIGN_IN; stage <= LOGIN_SECURE_DRAW_LEAVING; stage++) {
        login_secure_golden_view(&v, 800, 600, stage);
        login_draw_secure(&t, &b, &v, NULL, NULL);
        v.high_contrast = true;
        login_draw_secure(&s, &b, &v, NULL, NULL);
        CHECK(gfx_get_pixel(&s, 4, 4) == gfx_get_pixel(&s, 795, 595));
        CHECK(hash_surface(&s) != hash_surface(&t));
        login_draw_ground(&u, &b, &hc, true);
        CHECK(gfx_get_pixel(&s, 4, 4) == gfx_get_pixel(&u, 4, 4));
    }

    /* K1443: no version or commit in any stage - the bottom-right corner
     * (where the login screen shows it) is the bare ground, normal and
     * high contrast; the curtain is exactly face.c's, nothing over it. */
    struct gfx_rect corner = gfx_rect_make(800 - 320, 600 - 80, 320, 80);
    for (int hcv = 0; hcv < 2; hcv++) {
        struct login_palette p;
        login_palette_get(&p, hcv != 0);
        for (int stage = LOGIN_SECURE_DRAW_SIGN_IN; stage <= LOGIN_SECURE_DRAW_LEAVING; stage++) {
            login_secure_golden_view(&v, 800, 600, stage);
            v.high_contrast = hcv != 0;
            login_draw_secure(&s, &b, &v, NULL, NULL);
            login_draw_ground(&u, &b, &p, true);
            CHECK(same_in(&s, &u, corner));
        }
        struct login_curtain cv;
        struct login_face f;
        login_curtain_golden_view(&cv, 800, 600);
        cv.look.high_contrast = hcv != 0;
        login_face_layout(&cv.look, &cv.time, cv.width, cv.height, &f);
        login_secure_golden_view(&v, 800, 600, LOGIN_SECURE_DRAW_CURTAIN);
        login_draw_secure(&s, &b, &v, &cv, &f);
        login_draw_curtain(&u, &b, &cv, &f);
        CHECK(hash_surface(&s) == hash_surface(&u));
    }

    /* K1441: a change inside the sign-in's moving part (the dots, the
     * wait, the caps warning, a message, the shake, the randomness line)
     * drawn into its box alone over the old frame gives exactly the new
     * frame drawn whole; so does the menu's. And the boxes are a strip,
     * not the screen. */
    for (int hcv = 0; hcv < 2; hcv++) {
        struct login_secure_view before, after;
        login_secure_golden_view(&before, 800, 600, LOGIN_SECURE_DRAW_SIGN_IN);
        before.high_contrast = hcv != 0;
        for (int change = 0; change < 7; change++) {
            after = before;
            switch (change) {
            case 0: after.typed = 11; break;
            case 1: after.wait_s = 17; break;
            case 2: after.caps_lock = true; break;
            case 3: strlcpy(after.message, "Wrong password", sizeof after.message); break;
            case 4: after.shake = -9; break;
            case 5: after.randomness.ready = false; after.randomness.bits = 96; break;
            case 6: after.typed = 0; after.checking = true; break;
            }
            struct gfx_rect area = login_secure_sign_in_damage(&after);
            CHECK(area.w == 800 && area.h > 0 && area.h < 600 / 3);
            login_draw_secure(&t, &b, &before, NULL, NULL);
            login_draw_secure(&s, &b, &after, NULL, NULL);      /* whole */
            CHECK(hash_surface(&s) != hash_surface(&t));
            copy_surface(&u, &t);
            gfx_set_clip(&u, area);
            login_draw_secure(&u, &b, &after, NULL, NULL);      /* the box alone */
            gfx_reset_clip(&u);
            CHECK(hash_surface(&u) == hash_surface(&s));
            /* ... and back. */
            copy_surface(&u, &s);
            gfx_set_clip(&u, area);
            login_draw_secure(&u, &b, &before, NULL, NULL);
            gfx_reset_clip(&u);
            CHECK(hash_surface(&u) == hash_surface(&t));
        }
        login_secure_golden_view(&before, 800, 600, LOGIN_SECURE_DRAW_MENU);
        before.high_contrast = hcv != 0;
        for (int change = 0; change < 3; change++) {
            after = before;
            if (change == 0)
                after.selected = 2;
            else if (change == 1)
                after.hover = -1;
            else
                strlcpy(after.message, "Can't lock: EIO", sizeof after.message);
            struct gfx_rect area = login_secure_menu_damage(&after);
            CHECK(area.w == 800 && area.h > 0 && area.h < 600 / 2);
            login_draw_secure(&t, &b, &before, NULL, NULL);
            login_draw_secure(&s, &b, &after, NULL, NULL);
            CHECK(hash_surface(&s) != hash_surface(&t));
            copy_surface(&u, &t);
            gfx_set_clip(&u, area);
            login_draw_secure(&u, &b, &after, NULL, NULL);
            gfx_reset_clip(&u);
            CHECK(hash_surface(&u) == hash_surface(&s));
        }
    }
    login_backdrop_free(&b);
    gfx_surface_free(&s);
    gfx_surface_free(&t);
    gfx_surface_free(&u);
}

int login_selftest(void)
{
    test_rules();
    test_kernel();
    test_golden();
    test_first_golden();
    test_curtain_golden();
    test_root_golden();
    test_secure();
    struct account_entry me;
    memset(&me, 0, sizeof me);
    CHECK(identity(&me) == 0);
    test_stages(me.uid == 0);
    printf("login selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
