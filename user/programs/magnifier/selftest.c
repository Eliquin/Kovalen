/*
 * selftest.c - `magnifier --selftest`: the Magnifier without a window or
 * a desktop.
 *
 *   steps     the zoom steps: 1x .. 32x in order, the nearest step to any
 *             zoom, the words ("1.25x", "1.5x", "4x", "32x");
 *   model     the lens asked on at the start with the kept sizes; each
 *             change asks again (and only a change); sizes held to the
 *             range and the sliders' step; the desktop's answers: shown,
 *             refused (the switch goes back off, the reason in words),
 *             taken away with Super+Esc;
 *   window    through kui as an agent and as the person: an agent can't
 *             turn the lens on (person only), but can turn it off and
 *             change the sizes; the meaning tree names every control with
 *             its value ("Zoom, 4x") and says honestly whether the lens
 *             is shown; the desktop's answer counts only from the program
 *             side (an agent can't fake it);
 *   settings  kept and read back; a hand-edited file out of range is
 *             held to the limits;
 *   pictures  golden images (golden.h): on, off with a refusal, the lens
 *             taken away, light, high contrast, 150%.
 * Exit code: the failed checks.
 */
#include "magnifier.h"
#include "golden.h"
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

/* --------------------------------------------------------------- steps -- */

static void test_steps(void)
{
    CHECK(mag_zoom_steps[0] == KUI_MAG_ZOOM_MIN);
    CHECK(mag_zoom_steps[MAG_ZOOM_STEPS - 1] == KUI_MAG_ZOOM_MAX);
    for (int i = 1; i < MAG_ZOOM_STEPS; i++)
        CHECK(mag_zoom_steps[i] > mag_zoom_steps[i - 1]);
    CHECK(mag_zoom_index(100) == 0);
    CHECK(mag_zoom_index(3200) == MAG_ZOOM_STEPS - 1);
    CHECK(mag_zoom_steps[mag_zoom_index(410)] == 400);
    CHECK(mag_zoom_steps[mag_zoom_index(0)] == 100);
    CHECK(mag_zoom_steps[mag_zoom_index(UINT32_MAX)] == 3200);
    char w[16];
    mag_zoom_words(125, w, sizeof w);
    CHECK(strcmp(w, "1.25x") == 0);
    mag_zoom_words(150, w, sizeof w);
    CHECK(strcmp(w, "1.5x") == 0);
    mag_zoom_words(400, w, sizeof w);
    CHECK(strcmp(w, "4x") == 0);
    mag_zoom_words(3200, w, sizeof w);
    CHECK(strcmp(w, "32x") == 0);
    /* K792: the desktop's steps (magnifier_zoom.h) are the slider's. */
    for (int i = 0; i < MAG_ZOOM_STEPS; i++) {
        uint32_t z = mag_zoom_steps[i];
        CHECK(mag_zoom_next(z, +1) == mag_zoom_steps[i + 1 < MAG_ZOOM_STEPS ? i + 1 : i]);
        CHECK(mag_zoom_next(z, -1) == mag_zoom_steps[i > 0 ? i - 1 : 0]);
        CHECK(mag_zoom_next(z, 0) == z);
    }
    CHECK(mag_zoom_next(410, +1) == 500 && mag_zoom_next(410, -1) == 400);
    CHECK(mag_zoom_next(0, -1) == 100 && mag_zoom_next(UINT32_MAX, +1) == 3200);
}

/* --------------------------------------------------------------- model -- */

/* A headless kui app that holds the asks (nothing is sent). */
static kui_app *headless(struct mag *m)
{
    struct kui_app_def def = { .size = sizeof def, .state = m, .user = m, .view = mag_view,
                               .update = mag_update, .keys_msg = MSG_KEYS };
    kui_app *a = NULL;
    if (kui_app_create(&def, &a) != 0)
        return NULL;
    m->app = a;
    if (kui_magnifier(a, MSG_LENS) != 0) {
        kui_app_destroy(a);
        return NULL;
    }
    return a;
}

static void test_model(void)
{
    static struct mag m;
    mag_init(&m, NULL);
    CHECK(m.want_on && !m.shown && m.width == MAG_DEFAULT_W && m.height == MAG_DEFAULT_H &&
          m.zoom_pct == MAG_DEFAULT_ZOOM);
    CHECK(strcmp(mag_title(&m), "Turning the lens on...") == 0);
    kui_app *a = headless(&m);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    /* Without kui_magnifier nothing may be asked. */
    struct kui_app_def bare = { .size = sizeof bare, .state = &m, .view = mag_view,
                                .update = mag_update };
    kui_app *b = NULL;
    CHECK(kui_app_create(&bare, &b) == 0);
    CHECK(kui_magnify(b, true, 400, 250, 400) == -EPERM);
    kui_app_destroy(b);
    CHECK(kui_magnify(a, true, 99, 250, 400) == -EINVAL);
    CHECK(kui_magnify(a, true, 400, 901, 400) == -EINVAL);
    CHECK(kui_magnify(a, true, 400, 250, 3201) == -EINVAL);

    bool on;
    int32_t w, h;
    uint32_t z;
    mag_ask(&m);
    uint32_t s1 = kui_app_magnify_asked(a, &on, &w, &h, &z);
    CHECK(s1 != 0 && on && w == 400 && h == 250 && z == 400);
    mag_ask(&m);                                    /* nothing new: no new ask */
    CHECK(kui_app_magnify_asked(a, NULL, NULL, NULL, NULL) == s1);
    mag_set_width(&m, 803);                         /* to the step */
    uint32_t s2 = kui_app_magnify_asked(a, &on, &w, &h, &z);
    CHECK(s2 == s1 + 1 && w == 800 && m.dirty);
    mag_set_width(&m, 5000);
    CHECK(m.width == KUI_MAG_WIDTH_MAX);
    mag_set_height(&m, 1);
    CHECK(m.height == KUI_MAG_HEIGHT_MIN);
    mag_set_zoom_index(&m, 99);
    CHECK(m.zoom_pct == 3200);
    mag_set_zoom_index(&m, -4);
    CHECK(m.zoom_pct == 100);
    kui_app_magnify_asked(a, &on, &w, &h, &z);
    CHECK(on && w == KUI_MAG_WIDTH_MAX && h == KUI_MAG_HEIGHT_MIN && z == 100);

    /* The desktop's answers. */
    mag_answer(&m, true, WM_MAG_OK, "");
    CHECK(m.shown && m.notice[0] == '\0');
    CHECK(strcmp(mag_title(&m), "Magnifier is on") == 0);
    mag_answer(&m, false, WM_MAG_PERSON_OFF, "you turned it off with Super+Esc");
    CHECK(!m.shown && !m.want_on);
    CHECK_HAS(m.notice, "Turned off with Super+Esc.");
    CHECK(strcmp(mag_title(&m), "Magnifier is off") == 0);
    mag_set_on(&m, true);
    CHECK(m.want_on && m.notice[0] == '\0');
    kui_app_magnify_asked(a, &on, NULL, NULL, NULL);
    CHECK(on);
    mag_answer(&m, false, WM_MAG_NOT_MAGNIFIER, "only the system's Magnifier may show the lens");
    CHECK(!m.want_on && !m.shown);
    CHECK_HAS(m.notice, "Can't show the lens: only the system's Magnifier");
    mag_answer(&m, false, WM_MAG_NOT_PERSON, "");
    CHECK_HAS(m.notice, "no reason given");

    /* K792: the person's keys changed the lens (the desktop's
     * WM_MAG_PERSON_KEYS): the sliders follow, it is kept, and nothing is
     * asked again; values off the steps are held to them. */
    mag_set_on(&m, true);
    mag_answer(&m, true, WM_MAG_OK, "");
    m.dirty = false;
    uint32_t before = kui_app_magnify_asked(a, NULL, NULL, NULL, NULL);
    mag_person_keys(&m, true, 450, 300, 500);
    CHECK(m.shown && m.width == 450 && m.height == 300 && m.zoom_pct == 500 && m.dirty);
    CHECK(kui_app_magnify_asked(a, NULL, NULL, NULL, NULL) == before);
    mag_person_keys(&m, true, 5000, 1, 410);
    CHECK(m.width == KUI_MAG_WIDTH_MAX && m.height == KUI_MAG_HEIGHT_MIN && m.zoom_pct == 400);
    kui_app_destroy(a);
    m.app = NULL;
}

/* -------------------------------------------------------------- window -- */

static kui_id control(const char *slider, const char *leaf)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    id = kui_child_id(id, kui_key("magnifier"));
    if (slider == NULL) {
        id = kui_child_id(id, kui_key("top"));
        return kui_child_id(id, kui_key(leaf));
    }
    id = kui_child_id(id, kui_key(slider));
    return kui_child_id(id, kui_key(leaf));
}

static void step(kui_app *a)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(a, &none);
    kui_app_frame(a, MAG_WIDTH, MAG_HEIGHT);
}

/* The desktop's answer, as the runner delivers it (KUI_SOURCE_PROGRAM). */
static void desktop_says(kui_app *a, bool on, uint32_t reason, const char *text)
{
    struct wm_magnifier_info info = { .on = on, .reason = reason };
    strlcpy(info.text, text, sizeof info.text);
    struct kui_msg msg = { .size = sizeof msg, .msg = MSG_LENS, .what = KUI_WHAT_MAGNIFIER,
                           .source = KUI_SOURCE_PROGRAM, .value = reason, .raw = &info,
                           .raw_size = sizeof info };
    CHECK(kui_app_deliver(a, &msg));
}

static void test_window(void)
{
    static struct mag m;
    mag_init(&m, NULL);
    kui_app *a = headless(&m);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    CHECK(kui_app_frame(a, MAG_WIDTH, MAG_HEIGHT) == 0);
    kui_ui *ui = kui_app_ui(a);
    desktop_says(a, true, WM_MAG_OK, "");
    step(a);
    static char meaning[16384];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Magnifier is on");
    CHECK_HAS(meaning, "Lens width, 400 pixels");
    CHECK_HAS(meaning, "Lens height, 250 pixels");
    CHECK_HAS(meaning, "Zoom, 4x");
    /* Off is anyone's: an agent may take the lens away. */
    CHECK(kui_act(ui, control(NULL, "switch"), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0);
    step(a);
    CHECK(!m.want_on);
    desktop_says(a, false, WM_MAG_OK, "");
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Magnifier is off");
    /* On is the person's: neither the switch nor a message from an agent. */
    CHECK(kui_act(ui, control(NULL, "switch"), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    struct kui_msg msg = { .size = sizeof msg, .msg = MSG_SWITCH, .value = 1,
                           .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &msg));
    step(a);
    CHECK(!m.want_on);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "for=person");
    CHECK(kui_act(ui, control(NULL, "switch"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(m.want_on);
    bool on;
    CHECK(kui_app_magnify_asked(a, &on, NULL, NULL, NULL) != 0 && on);
    /* The sizes are anyone's (an agent may help "make the lens bigger"). */
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_ZOOM, .value = 9,
                            .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &msg));
    CHECK(m.zoom_pct == 800);
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Zoom, 8x");
    /* K792: the person's keys, as the runner delivers the desktop's word:
     * the sliders show the lens as it is now. */
    struct wm_magnifier_info keys = { .on = 1, .reason = WM_MAG_PERSON_KEYS, .width = 450,
                                      .height = 300, .zoom_pct = 1000 };
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_LENS, .what = KUI_WHAT_MAGNIFIER,
                            .source = KUI_SOURCE_PROGRAM, .raw = &keys, .raw_size = sizeof keys };
    CHECK(kui_app_deliver(a, &msg));
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Zoom, 10x");
    CHECK_HAS(meaning, "Lens width, 450 pixels");
    CHECK_HAS(meaning, "Lens height, 300 pixels");
    /* The desktop's answer counts only from the program's side. */
    struct wm_magnifier_info info = { .on = 0, .reason = WM_MAG_PERSON_OFF };
    strlcpy(info.text, "faked", sizeof info.text);
    msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_LENS, .what = KUI_WHAT_MAGNIFIER,
                            .source = KUI_SOURCE_AGENT, .raw = &info, .raw_size = sizeof info };
    CHECK(kui_app_deliver(a, &msg));
    CHECK(m.want_on && m.notice[0] == '\0');
    msg.source = KUI_SOURCE_PROGRAM;
    CHECK(kui_app_deliver(a, &msg));
    CHECK(!m.want_on);
    CHECK_HAS(m.notice, "Turned off with Super+Esc.");
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Turned off with Super+Esc.");
    /* Audit 17 F1: the desktop took the lens away by itself; the person's
     * "on" again must be asked anew (it equals the last ask, but the
     * desktop has answered since), not dropped as "asked already". */
    uint32_t before_on = kui_app_magnify_asked(a, NULL, NULL, NULL, NULL);
    CHECK(kui_act(ui, control(NULL, "switch"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(m.want_on);
    CHECK(kui_app_magnify_asked(a, &on, NULL, NULL, NULL) == before_on + 1 && on);
    /* A refusal, then on again: asked anew too. */
    desktop_says(a, false, WM_MAG_NOT_PERSON, "the screen is locked");
    CHECK(!m.want_on);
    step(a);
    CHECK(kui_act(ui, control(NULL, "switch"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(m.want_on);
    CHECK(kui_app_magnify_asked(a, &on, NULL, NULL, NULL) == before_on + 2 && on);
    /* With no answer since, the same ask is still sent only once. */
    mag_ask(&m);
    CHECK(kui_app_magnify_asked(a, NULL, NULL, NULL, NULL) == before_on + 2);
    kui_app_destroy(a);

    /* Audit 17 L15: an ask kui refuses (here: no kui_magnifier) is said,
     * and the switch shows what is true - not "Turning the lens on..."
     * for ever. */
    struct kui_app_def bare = { .size = sizeof bare, .state = &m, .view = mag_view,
                                .update = mag_update };
    kui_app *b = NULL;
    CHECK(kui_app_create(&bare, &b) == 0);
    if (b != NULL) {
        mag_init(&m, NULL);
        m.app = b;
        mag_set_on(&m, true);
        CHECK(!m.want_on && m.answered);
        CHECK_HAS(m.notice, "Can't ask for the lens: not allowed.");
        CHECK(strcmp(mag_title(&m), "Magnifier is off") == 0);
        kui_app_destroy(b);
        m.app = NULL;
    }
}

/* ------------------------------------------------------------ settings -- */

static void test_settings(void)
{
    const char *root = "/tmp/magnifier-selftest";
    (void)dir_create(root);
    struct settings *prefs = settings_open_in(root, "magnifier");
    CHECK(prefs != NULL);
    if (prefs == NULL)
        return;
    static struct mag m;
    mag_init(&m, prefs);
    CHECK(mag_save(&m, prefs) == 0);                /* nothing changed: nothing written */
    m.width = 620;
    m.height = 330;
    m.zoom_pct = 1200;
    m.dirty = true;
    CHECK(mag_save(&m, prefs) == 0 && !m.dirty);
    settings_close(prefs);
    prefs = settings_open_in(root, "magnifier");
    mag_init(&m, prefs);
    CHECK(m.width == 620 && m.height == 330 && m.zoom_pct == 1200);
    /* A hand-edited file out of range: held to the limits and the steps. */
    settings_set_int(prefs, "lens", "width", 99999);
    settings_set_int(prefs, "lens", "height", -3);
    settings_set_int(prefs, "lens", "zoom", 450);
    mag_init(&m, prefs);
    CHECK(m.width == KUI_MAG_WIDTH_MAX && m.height == KUI_MAG_HEIGHT_MIN);
    CHECK(m.zoom_pct == 400 || m.zoom_pct == 500);
    /* Audit 17 L15: a change is kept a moment later, without the window
     * closing (a killed Magnifier kept nothing before). */
    mag_init(&m, prefs);
    kui_app *a = headless(&m);
    CHECK(a != NULL);
    if (a != NULL) {
        struct kui_msg msg = { .size = sizeof msg, .msg = MSG_WIDTH, .value = 730,
                               .source = KUI_SOURCE_PERSON };
        CHECK(kui_app_deliver(a, &msg));
        CHECK(m.dirty && m.save_timer > 0);
        int timer = m.save_timer;
        msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_HEIGHT, .value = 410,
                                .source = KUI_SOURCE_PERSON };
        CHECK(kui_app_deliver(a, &msg));
        CHECK(m.save_timer == timer);               /* one save for a drag */
        msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_SAVE, .value = timer,
                                .source = KUI_SOURCE_PERSON };
        CHECK(kui_app_deliver(a, &msg));            /* not a control's */
        CHECK(m.dirty);
        msg.source = KUI_SOURCE_PROGRAM;
        CHECK(kui_app_deliver(a, &msg));
        CHECK(!m.dirty && m.save_timer == 0 && m.notice[0] == '\0');
        kui_app_destroy(a);
        settings_close(prefs);
        prefs = settings_open_in(root, "magnifier");
        mag_init(&m, prefs);
        CHECK(m.width == 730 && m.height == 410);
    }
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/magnifier.conf", root);
    /* Audit 17 review L-2 (K1695): a save that fails is said once and not
     * tried again every 1.5 s; the next change tries again. (The folder
     * gone: every save fails.) */
    a = headless(&m);
    CHECK(a != NULL);
    if (a != NULL) {
        (void)file_delete(path);
        (void)dir_delete(root);
        struct kui_msg msg = { .size = sizeof msg, .msg = MSG_WIDTH, .value = 650,
                               .source = KUI_SOURCE_PERSON };
        CHECK(kui_app_deliver(a, &msg));
        int timer = m.save_timer;
        CHECK(m.dirty && timer > 0);
        msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_SAVE, .value = timer,
                                .source = KUI_SOURCE_PROGRAM };
        CHECK(kui_app_deliver(a, &msg));
        CHECK(m.dirty && m.save_failed && m.save_timer == 0);    /* no new timer */
        CHECK_HAS(m.notice, "wasn't kept");
        msg = (struct kui_msg){ .size = sizeof msg, .msg = MSG_HEIGHT, .value = 450,
                                .source = KUI_SOURCE_PERSON };
        CHECK(kui_app_deliver(a, &msg));
        CHECK(!m.save_failed && m.save_timer > 0);                /* a change: a try */
        kui_app_destroy(a);
        (void)dir_create(root);
    }
    settings_close(prefs);
    (void)file_delete(path);
    (void)dir_delete(root);
}

/* ------------------------------------------------------------ pictures -- */

#define GOLDEN_ON           0x963150ce3e335df5ull
#define GOLDEN_REFUSED      0xfb3112170229f8ceull
#define GOLDEN_PERSON_OFF   0x81c2f10398ca238bull
#define GOLDEN_LIGHT        0x3d28e9f7512754fcull
#define GOLDEN_CONTRAST     0x696fea139154428aull
#define GOLDEN_150          0x618a721522f88c1aull

static void picture(const char *name, struct mag *m, const struct kui_choices *ch,
                    uint64_t expected)
{
    checks++;
    uint32_t scale = ch != NULL ? ch->scale : 100;
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, (int32_t)(MAG_WIDTH * scale / 100),
                          (int32_t)(MAG_HEIGHT * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = m, .user = m, .view = mag_view,
                               .update = mag_update };
    kui_app *a = NULL;
    int err = kui_app_create(&def, &a);
    if (err == 0 && ch != NULL && kui_app_follow(a, ch, kui_system_theme(ch->dark)) < 0)
        err = -EINVAL;
    if (err == 0)
        err = kui_app_frame(a, s.width, s.height);
    if (err == 0)
        kui_paint(kui_app_ui(a), &s, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (err != 0) {
        printf("FAIL picture %s: not drawn (%s)\n", name, error_name(err));
        failures++;
    } else if (golden_check("magnifier", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

static void test_pictures(void)
{
    static struct mag m;
    mag_init(&m, NULL);
    mag_answer(&m, true, WM_MAG_OK, "");
    picture("on", &m, NULL, GOLDEN_ON);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    picture("light", &m, &light, GOLDEN_LIGHT);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    picture("contrast", &m, &contrast, GOLDEN_CONTRAST);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    picture("150", &m, &big, GOLDEN_150);
    mag_answer(&m, false, WM_MAG_PERSON_OFF, "you turned it off with Super+Esc");
    picture("person-off", &m, NULL, GOLDEN_PERSON_OFF);
    m.want_on = true;
    mag_answer(&m, false, WM_MAG_NOT_MAGNIFIER,
               "only the system's Magnifier, started from the desktop, may show the lens");
    picture("refused", &m, NULL, GOLDEN_REFUSED);
}

int mag_selftest(void)
{
    test_steps();
    test_model();
    test_window();
    test_settings();
    test_pictures();
    printf("magnifier selftest: %d checks, %d failed\n", checks, failures);
    return failures > 255 ? 255 : failures;
}
