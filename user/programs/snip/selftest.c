/*
 * selftest.c - `snip --selftest`: Snip without a window or a desktop.
 *
 *   model     the way and delay held to their range; New asks the desktop
 *             (and not twice while one is being taken); the desktop's
 *             answers: a snip kept as our own opaque copy, copied at
 *             once; cancelled (the last snip kept); refused (the reason
 *             in words); nonsense sizes refused; the status line;
 *   copy      a small snip lands on the clipboard as a BMP that decodes
 *             to the same pixels; a whole 1920 x 1080 screen too (6.2
 *             MB); a picture over 64 MB is refused (-EFBIG) unallocated;
 *   png       the PNG Save writes decodes (gfx/png.c) to the same pixels;
 *             nonsense sizes give NULL;
 *   window    through kui: an agent can't press New (person only), the
 *             person can; Copy is an agent's too; the desktop's answer
 *             counts only from the program side; the meaning tree names
 *             the controls and says what the snip is;
 *   settings  kept and read back; a hand-edited file out of range held;
 *   pictures  golden images (golden.h): empty, a snip (dark, light, high
 *             contrast), a refusal.
 * Exit code: the failed checks.
 */
#include "snip.h"
#include "clipboard.h"
#include "golden.h"
#include "png_write.h"
#include "gfx/bmp.h"
#include "gfx/image.h"
#include "gfx/system.h"
#include "wm/wm.h"

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)
#define CHECK_HAS(got, want) do {                                               \
    checks++;                                                                   \
    if (strstr((got), (want)) == NULL) {                                        \
        failures++;                                                             \
        printf("FAIL %s:%d: \"%s\" lacks \"%s\"\n", __FILE__, __LINE__,         \
               (got), (want));                                                  \
    }                                                                           \
} while (0)

/* A made-up screen part: bands of colour and a few blocks (alpha 0, as a
 * desktop's pixels may be: the copy must make them opaque). */
#define PW 400
#define PH 240
static uint32_t pattern[PW * PH];

static void make_pattern(void)
{
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++) {
            uint32_t r = (uint32_t)(x * 255 / (PW - 1)), g = (uint32_t)(y * 255 / (PH - 1));
            uint32_t b = ((x / 40 + y / 40) & 1) ? 0xC0u : 0x30u;
            pattern[y * PW + x] = r << 16 | g << 8 | b;
        }
}

static bool same_pixels(const struct gfx_surface *s, const uint32_t *p, int w, int h)
{
    if (s->width != w || s->height != h)
        return false;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if ((s->pixels[y * s->stride + x] & 0xFFFFFFu) != (p[y * w + x] & 0xFFFFFFu))
                return false;
    return true;
}

/* A headless kui app that holds the asks (nothing is sent). */
static kui_app *headless(struct snip *s)
{
    struct kui_app_def def = { .size = sizeof def, .state = s, .user = s, .view = snip_view,
                               .update = snip_update, .keys_msg = MSG_KEYS };
    kui_app *a = NULL;
    if (kui_app_create(&def, &a) != 0)
        return NULL;
    s->app = a;
    if (kui_snipper(a, MSG_SNIP) != 0) {
        kui_app_destroy(a);
        s->app = NULL;
        return NULL;
    }
    return a;
}

/* --------------------------------------------------------------- model -- */

static void test_model(void)
{
    static struct snip s;
    snip_init(&s, NULL);
    CHECK(s.mode == KUI_SNIP_RECTANGLE && s.delay == 0 && !s.have && !s.taking);
    snip_set_mode(&s, 7);
    CHECK(s.mode == KUI_SNIP_RECTANGLE && !s.settings_dirty);
    snip_set_mode(&s, KUI_SNIP_WINDOW);
    CHECK(s.mode == KUI_SNIP_WINDOW && s.settings_dirty);
    snip_set_delay(&s, SNIP_DELAYS);
    CHECK(s.delay == 0);
    snip_set_delay(&s, 2);
    CHECK(snip_delays[s.delay] == 5);

    kui_app *a = headless(&s);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    /* Without kui_snipper nothing may be asked; out of range is refused. */
    struct kui_app_def bare = { .size = sizeof bare, .state = &s, .view = snip_view,
                                .update = snip_update };
    kui_app *b = NULL;
    CHECK(kui_app_create(&bare, &b) == 0);
    CHECK(kui_snip(b, KUI_SNIP_RECTANGLE, 0) == -EPERM);
    kui_app_destroy(b);
    CHECK(kui_snip(a, 3, 0) == -EINVAL);
    CHECK(kui_snip(a, KUI_SNIP_RECTANGLE, 11) == -EINVAL);

    uint32_t mode, delay;
    CHECK(snip_ask(&s) == 0 && s.taking);
    uint32_t s1 = kui_app_snip_asked(a, &mode, &delay);
    CHECK(s1 != 0 && mode == KUI_SNIP_WINDOW && delay == 5);
    CHECK_HAS(s.notice, "freezes in 5 seconds");
    CHECK(snip_ask(&s) == -EBUSY);                  /* one at a time */
    CHECK(kui_app_snip_asked(a, NULL, NULL) == s1);

    /* Cancelled: nothing kept, said plainly. */
    snip_answer(&s, WM_SNIP_CANCELLED, NULL, 0, 0, "you cancelled the snip");
    CHECK(!s.taking && !s.have);
    CHECK_HAS(s.notice, "No snip taken.");
    /* Refused: the reason in words. */
    CHECK(snip_ask(&s) == 0);
    snip_answer(&s, WM_SNIP_NOT_PERSON, NULL, 0, 0, "it must run as you");
    CHECK(!s.taking && !s.have && s.notice_bad);
    CHECK_HAS(s.notice, "No snip: it must run as you.");
    /* Taken: our own opaque copy, on the clipboard at once. */
    CHECK(snip_ask(&s) == 0);
    snip_answer(&s, WM_SNIP_OK, pattern, PW, PH, "");
    CHECK(s.have && !s.taking && s.version == 1);
    CHECK(same_pixels(&s.picture, pattern, PW, PH));
    CHECK((s.picture.pixels[0] >> 24) == 0xFF);
    CHECK(s.copied && !s.saved);
    CHECK_HAS(s.notice, "Copied to the clipboard.");
    char status[160];
    snip_status(&s, status, sizeof status);
    CHECK_HAS(status, "400 x 240");
    CHECK_HAS(status, "On the clipboard");
    CHECK_HAS(status, "Not saved");
    /* A cancelled one after it keeps the last. */
    snip_answer(&s, WM_SNIP_CANCELLED, NULL, 0, 0, "");
    CHECK(s.have && s.version == 1);
    CHECK_HAS(s.notice, "The last one is kept.");
    /* Nonsense from below: refused, the last kept. */
    snip_answer(&s, WM_SNIP_OK, NULL, 10, 10, "");
    CHECK(s.have && s.notice_bad);
    snip_answer(&s, WM_SNIP_OK, pattern, 0, 10, "");
    CHECK(s.have && s.version == 1);
    snip_answer(&s, WM_SNIP_OK, pattern, WM_SNIP_SIDE_MAX + 1, 1, "");
    CHECK(s.version == 1);
    snip_free(&s);
    CHECK(!s.have);
    kui_app_destroy(a);
    s.app = NULL;
}

/* ---------------------------------------------------------------- copy -- */

static void test_copy(void)
{
    static struct snip s;
    snip_init(&s, NULL);
    CHECK(snip_copy(&s) == -ENOENT);
    snip_answer(&s, WM_SNIP_OK, pattern, PW, PH, "");
    CHECK(s.copied);
    size_t size = 0;
    int err = 0;
    void *bmp = clipboard_get_image(&size, &err);
    CHECK(bmp != NULL);
    if (bmp != NULL) {
        struct gfx_surface back;
        CHECK(gfx_image_decode(bmp, size, NULL, &back, NULL) == 0);
        CHECK(same_pixels(&back, pattern, PW, PH));
        gfx_surface_free(&back);
        free(bmp);
    }
    snip_free(&s);
    /* A whole full-HD screen (6.2 MB as a BMP, over version 1's 4 MB):
     * copied whole since the limit is 64 MB. */
    static uint32_t screen[1920 * 1080];
    snip_answer(&s, WM_SNIP_OK, screen, 1920, 1080, "");
    CHECK(s.have && s.copied);
    CHECK_HAS(s.notice, "Copied");
    struct clipboard_info info;
    CHECK(clipboard_info(&info) == 0);
    CHECK(info.size[CLIPBOARD_IMAGE] == (uint64_t)gfx_bmp_encoded_size(1920, 1080, false));
    snip_free(&s);
    /* Over the limit (8000 x 8000 is 192 MB as a BMP): refused before
     * anything is allocated - the size is checked first, so a picture
     * with only its size set is enough here. */
    struct snip big = s;
    big.have = true;
    big.picture.width = 8000;
    big.picture.height = 8000;
    CHECK(snip_copy(&big) == -EFBIG);
}

/* ----------------------------------------------------------------- png -- */

static void test_png(void)
{
    size_t size = 0;
    void *png = png_write_xrgb(pattern, PW, PH, PW, &size);
    CHECK(png != NULL && size > 8 && memcmp(png, "\x89PNG\r\n\x1a\n", 8) == 0);
    if (png != NULL) {
        struct gfx_surface back;
        CHECK(gfx_image_decode(png, size, NULL, &back, NULL) == 0);
        CHECK(same_pixels(&back, pattern, PW, PH));
        gfx_surface_free(&back);
        free(png);
    }
    /* A part of a wider picture (stride > width). */
    png = png_write_xrgb(pattern + 10, 50, 20, PW, &size);
    CHECK(png != NULL);
    if (png != NULL) {
        struct gfx_surface back;
        CHECK(gfx_image_decode(png, size, NULL, &back, NULL) == 0);
        CHECK(back.width == 50 && back.height == 20 &&
              (back.pixels[0] & 0xFFFFFFu) == (pattern[10] & 0xFFFFFFu) &&
              (back.pixels[19 * back.stride + 49] & 0xFFFFFFu) ==
              (pattern[19 * PW + 59] & 0xFFFFFFu));
        gfx_surface_free(&back);
        free(png);
    }
    CHECK(png_write_xrgb(pattern, 0, 10, PW, &size) == NULL && size == 0);
    CHECK(png_write_xrgb(pattern, 10, PNG_WRITE_SIDE_MAX + 1, 10, &size) == NULL);
    CHECK(png_write_xrgb(pattern, 10, 10, 9, &size) == NULL);
    CHECK(png_write_xrgb(NULL, 10, 10, 10, &size) == NULL);
}

/* -------------------------------------------------------------- window -- */

static kui_id control(const char *leaf)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    id = kui_child_id(id, kui_key("snip"));
    id = kui_child_id(id, kui_key("tools"));
    return kui_child_id(id, kui_key(leaf));
}

static void step(kui_app *a)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(a, &none);
    kui_app_frame(a, SNIP_WIDTH, SNIP_HEIGHT);
}

/* The desktop's answer, as the runner delivers it. */
static void desktop_says(kui_app *a, uint32_t result, const uint32_t *pixels, int32_t w,
                         int32_t h, const char *text, enum kui_source source)
{
    struct wm_snip_info info = { .result = result, .pixels = pixels, .width = w, .height = h };
    strlcpy(info.text, text, sizeof info.text);
    struct kui_msg msg = { .size = sizeof msg, .msg = MSG_SNIP, .what = KUI_WHAT_SNIP,
                           .source = source, .value = result, .raw = &info,
                           .raw_size = sizeof info };
    CHECK(kui_app_deliver(a, &msg));
}

static void test_window(void)
{
    static struct snip s;
    snip_init(&s, NULL);
    kui_app *a = headless(&s);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    CHECK(kui_app_frame(a, SNIP_WIDTH, SNIP_HEIGHT) == 0);
    kui_ui *ui = kui_app_ui(a);
    static char meaning[32768];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "New snip");
    CHECK_HAS(meaning, "Snip mode");
    CHECK_HAS(meaning, "No snip yet");
    CHECK_HAS(meaning, "for=person");
    /* New is the person's: not the button, not a message from an agent. */
    CHECK(kui_act(ui, control("new"), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    struct kui_msg msg = { .size = sizeof msg, .msg = MSG_NEW, .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &msg));
    step(a);
    CHECK(!s.taking && kui_app_snip_asked(a, NULL, NULL) == 0);
    /* The way is an agent's to choose (it freezes nothing). */
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_MODE + KUI_SNIP_SCREEN, .value = 1,
                            .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &msg));
    CHECK(s.mode == KUI_SNIP_SCREEN);
    CHECK(kui_act(ui, control("new"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    uint32_t mode;
    CHECK(s.taking && kui_app_snip_asked(a, &mode, NULL) == 1 && mode == KUI_SNIP_SCREEN);
    /* An agent can't fake the desktop's answer. */
    desktop_says(a, WM_SNIP_OK, pattern, PW, PH, "", KUI_SOURCE_AGENT);
    CHECK(s.taking && !s.have);
    desktop_says(a, WM_SNIP_OK, pattern, PW, PH, "", KUI_SOURCE_PROGRAM);
    CHECK(!s.taking && s.have);
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "The snip, 400 by 240 pixels");
    CHECK_HAS(meaning, "400 x 240");
    CHECK_HAS(meaning, "Copied to the clipboard.");
    /* Copy is anyone's. */
    CHECK(clipboard_put_text("x", 1) == 0);
    CHECK(kui_act(ui, control("copy"), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0);
    step(a);
    CHECK(clipboard_has(CLIPBOARD_IMAGE));

    /* Audit 17 L3: the ask never reached the desktop (kui says so with
     * .raw NULL and the error): New works again, the reason is said. */
    CHECK(kui_act(ui, control("new"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(s.taking && s.wait_timer > 0);
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_SNIP, .what = KUI_WHAT_SNIP,
                            .source = KUI_SOURCE_AGENT, .value = -EPIPE };
    CHECK(kui_app_deliver(a, &msg));                /* not an agent's to say */
    CHECK(s.taking);
    msg.source = KUI_SOURCE_PROGRAM;
    CHECK(kui_app_deliver(a, &msg));
    CHECK(!s.taking && s.wait_timer == 0 && s.notice_bad && s.have);
    CHECK_HAS(s.notice, "The desktop couldn't be asked for a snip: ");
    /* ... or no answer ever comes (the desktop restarted): after the wait
     * New works again; only the current timer's message counts. */
    step(a);
    CHECK(kui_act(ui, control("new"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(s.taking && s.wait_timer > 0);
    int timer = s.wait_timer;
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_WAIT, .value = timer,
                            .source = KUI_SOURCE_PERSON };
    CHECK(kui_app_deliver(a, &msg));
    msg.source = KUI_SOURCE_AGENT;
    CHECK(kui_app_deliver(a, &msg));
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_WAIT, .value = timer + 99,
                            .source = KUI_SOURCE_PROGRAM };
    CHECK(kui_app_deliver(a, &msg));
    CHECK(s.taking);
    msg.value = timer;
    CHECK(kui_app_deliver(a, &msg));
    CHECK(!s.taking && s.wait_timer == 0 && s.notice_bad);
    CHECK_HAS(s.notice, "The desktop didn't answer.");
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "The desktop didn't answer.");
    /* A late answer is still taken. */
    desktop_says(a, WM_SNIP_OK, pattern, PW, PH, "", KUI_SOURCE_PROGRAM);
    CHECK(!s.taking && s.have && s.version == 2);
    step(a);
    /* An answer in time ends the wait's timer. */
    CHECK(kui_act(ui, control("new"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(s.wait_timer > 0);
    desktop_says(a, WM_SNIP_CANCELLED, NULL, 0, 0, "", KUI_SOURCE_PROGRAM);
    CHECK(!s.taking && s.wait_timer == 0);

    /* Audit 17 L4: the clipboard's limit in words is CLIPBOARD_ITEM_LIMIT
     * (64 MB, K795), for a new snip and the Copy button alike. */
    char limit[32];
    snprintf(limit, sizeof limit, "it holds %u MB", (unsigned)(CLIPBOARD_ITEM_LIMIT >> 20));
    snip_copy_notice(&s, -EFBIG);
    CHECK_HAS(s.notice, limit);
    CHECK(CLIPBOARD_ITEM_LIMIT >> 20 == 64);
    snip_free(&s);
    kui_app_destroy(a);
}

/* ------------------------------------------------------------ settings -- */

static void test_settings(void)
{
    const char *root = "/tmp/snip-selftest";
    (void)dir_create(root);
    struct settings *prefs = settings_open_in(root, "snip");
    CHECK(prefs != NULL);
    if (prefs == NULL)
        return;
    static struct snip s;
    snip_init(&s, prefs);
    CHECK(snip_save_settings(&s, prefs) == 0);     /* nothing changed: nothing written */
    snip_set_mode(&s, KUI_SNIP_WINDOW);
    snip_set_delay(&s, 3);
    CHECK(snip_save_settings(&s, prefs) == 0 && !s.settings_dirty);
    settings_close(prefs);
    prefs = settings_open_in(root, "snip");
    snip_init(&s, prefs);
    CHECK(s.mode == KUI_SNIP_WINDOW && s.delay == 3);
    settings_set_int(prefs, "snip", "mode", 99);
    settings_set_int(prefs, "snip", "delay", -2);
    snip_init(&s, prefs);
    CHECK(s.mode <= KUI_SNIP_SCREEN && s.delay < SNIP_DELAYS);
    settings_close(prefs);
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/snip.conf", root);
    (void)file_delete(path);
    (void)dir_delete(root);
}

/* ------------------------------------------------------------ pictures -- */

#define GOLDEN_EMPTY     0xea39bcd841f9150full
#define GOLDEN_SNIP      0xf189c3aa513b6440ull
#define GOLDEN_LIGHT     0xfefa1fb9bde28ad0ull
#define GOLDEN_CONTRAST  0xd0ce75a982eac43bull
#define GOLDEN_REFUSED   0xbc393efab74346d0ull

static void picture(const char *name, struct snip *s, const struct kui_choices *ch,
                    uint64_t expected)
{
    checks++;
    struct gfx_surface out;
    if (gfx_surface_alloc(&out, SNIP_WIDTH, SNIP_HEIGHT) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = s, .user = s, .view = snip_view,
                               .update = snip_update };
    kui_app *a = NULL;
    int err = kui_app_create(&def, &a);
    if (err == 0 && ch != NULL && kui_app_follow(a, ch, kui_system_theme(ch->dark)) < 0)
        err = -EINVAL;
    if (err == 0)
        err = kui_app_frame(a, out.width, out.height);
    if (err == 0)
        kui_paint(kui_app_ui(a), &out, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (err != 0) {
        printf("FAIL picture %s: not drawn (%s)\n", name, error_name(err));
        failures++;
    } else if (golden_check("snip", name, &out, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&out);
}

static void test_pictures(void)
{
    static struct snip s;
    snip_init(&s, NULL);
    picture("empty", &s, NULL, GOLDEN_EMPTY);
    snip_answer(&s, WM_SNIP_OK, pattern, PW, PH, "");
    snip_notice(&s, false, "Copied to the clipboard.");
    picture("snip", &s, NULL, GOLDEN_SNIP);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    picture("light", &s, &light, GOLDEN_LIGHT);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    picture("contrast", &s, &contrast, GOLDEN_CONTRAST);
    snip_answer(&s, WM_SNIP_NOT_SNIP, NULL, 0, 0,
                "only the system's Snip, started from the desktop, may take snips");
    picture("refused", &s, NULL, GOLDEN_REFUSED);
    snip_free(&s);
}

int snip_selftest(void)
{
    make_pattern();
    test_model();
    test_copy();
    test_png();
    test_window();
    test_settings();
    test_pictures();
    printf("snip selftest: %d checks, %d failed\n", checks, failures);
    return failures > 255 ? 255 : failures;
}
