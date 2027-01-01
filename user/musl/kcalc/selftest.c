/*
 * selftest.c - `kcalc --selftest`: the Scientific machine (keys as a
 * person presses them, results, refusals), then the whole window
 * headless as kui runs it - both views, pressed through the meaning tree
 * by a person and by an agent, the pop-ups - and the reference pictures:
 * Basic and Scientific, dark, light and high contrast, portrait and
 * landscape, SHIFT on.
 *
 * The same file runs on Kovalen (main.c; started by the kernel's test
 * src/proc/kcalc_test.c) and on the build machine under the sanitizers
 * (tests/host/kcalc_test.c): the pictures' hashes are the same on both,
 * as the fonts and the drawing code are. The engine's own tests are
 * tests/host/kcalc_engine_test.c; here only what the window adds.
 *
 * Every failure is printed with its line; the result is how many failed.
 */
#include "app.h"
#include "consts.h"
#include "selftest.h"
#include "clipboard.h"
#include "settings.h"
#include <errno.h>
#include <stdio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The pictures (golden.h; looked at with --golden-out before a number
 * here is changed). */
#define GOLDEN_BASIC_DARK          0x9de94c13bb075c39ull
#define GOLDEN_BASIC_LIGHT         0x1d8922ef6a46a415ull
#define GOLDEN_BASIC_HC            0x08ab79915025f81aull
#define GOLDEN_BASIC_WIDE_DARK     0x663b9eb6d1ad4a75ull
#define GOLDEN_BASIC_WIDE_LIGHT    0x32baa67c8b577593ull
#define GOLDEN_BASIC_WIDE_HC       0xec71db0042743721ull
#define GOLDEN_SCI_EDIT            0x85310b3065607a01ull
#define GOLDEN_SCI_DARK            0xc39857be6df391ebull
#define GOLDEN_SCI_LIGHT           0x8aeb7c8694720817ull
#define GOLDEN_SCI_HC              0xa48f4929130933f7ull
#define GOLDEN_SCI_SHIFT_DARK      0xf188c4059007f5e0ull
#define GOLDEN_SCI_SHIFT_LIGHT     0x079acc4a8a99d513ull
#define GOLDEN_SCI_WIDE_DARK       0xf4f2d64c0e89003dull
#define GOLDEN_SCI_WIDE_LIGHT      0xc7763d5d35a3caf4ull
#define GOLDEN_SCI_WIDE_HC         0xb09ce146d6e4ea21ull
#define GOLDEN_SCI_ERROR           0x452d9ed759fc1bffull
#define GOLDEN_SCI_CONSTANTS       0x8efb8d4474ebee97ull
#define GOLDEN_SCI_MENU            0x08fa35a60925e82aull
#define GOLDEN_SCI_FORMAT          0x138e4951aa0d5410ull
#define GOLDEN_SCI_OTHER           0xe7bb4833803cededull
#define GOLDEN_SCI_VARIABLES       0x4122700e2bb2bd03ull
#define GOLDEN_SCI_STAT            0x155f479969d2fb14ull
#define GOLDEN_SCI_STAT_FITS       0x6dd94e4d1fb40379ull
#define GOLDEN_SCI_STAT_QUAD_DARK  0x3eeddf6c94dffc95ull
#define GOLDEN_SCI_STAT_QUAD_LIGHT 0x16574b19d2269354ull
#define GOLDEN_SCI_STAT_QUAD_HC    0xc34323774abd08cbull
#define GOLDEN_SCI_TABLE_DARK      0x76f99703509063c4ull
#define GOLDEN_SCI_TABLE_LIGHT     0xfcf60d719c3ca41dull
#define GOLDEN_SCI_TABLE_HC        0x5d646f3e869751cbull
#define GOLDEN_SCI_INFO            0xbbed8dbaf34e4a7dull

static int failures, checks;
static kcalc_picture_fn picture_fn;
static const struct kui_theme *light_theme;

#define CHECK(cond) do {                                                      \
        checks++;                                                             \
        if (!(cond)) {                                                        \
            failures++;                                                       \
            printf("kcalc selftest FAILED, line %d: %s\n", __LINE__, #cond);  \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------ the machine -- */

static void press(struct sci *s, const enum sci_key *keys, size_t n)
{
    for (size_t i = 0; i < n; i++)
        sci_press(s, keys[i]);
}
#define PRESS(s, ...) press((s), (const enum sci_key[]){ __VA_ARGS__ }, \
                            sizeof((const enum sci_key[]){ __VA_ARGS__ }) / sizeof(enum sci_key))

static bool result_is(const struct sci *s, const char *plain)
{
    if (s->phase == SP_RESULT && strcmp(s->result_plain, plain) == 0)
        return true;
    printf("    result: phase %d, \"%s\" (wanted \"%s\")\n", (int)s->phase, s->result_plain,
           plain);
    return false;
}

/* X, Y, M and Ans as the settings keep them: written and read back the
 * same, and nothing but a number read (a settings file can be edited). */
static void test_variables(void)
{
    static struct kc_env env;
    kc_env_init(&env);
    kc_num v, back;
    kc_num_init(&v);
    kc_num_init(&back);
    char text[KC_NUM_TEXT_MAX];
    CHECK(kc_variable_from_text(&env, "-1/3+2i", &v) == false);   /* a division: refused */
    CHECK(kc_variable_from_text(&env, "-0.3333333333333333333333333333333333333333+2i", &v));
    CHECK(kc_variable_text(&v, text, sizeof text));
    CHECK(kc_variable_from_text(&env, text, &back));
    CHECK(kc_variable_text(&back, text + 256, sizeof text - 256) &&
          strcmp(text, text + 256) == 0);
    kc_set_si(&back, 7);
    static const char *const refused[] = {
        "Ans", "X+1", "sin(1)", "#c", "pi", "1/0", "", "1E99999", "(((", NULL,
    };
    for (int i = 0; i < 10; i++)
        CHECK(!kc_variable_from_text(&env, refused[i], &back));
    int64_t n = 0;
    bool fits = false;
    CHECK(kc_is_int(&back, &n, &fits) && fits && n == 7);   /* a refusal leaves it alone */
    kc_num_free(&v);
    kc_num_free(&back);
    kc_env_free(&env);
}

static void test_machine(void)
{
    static struct sci s;
    sci_init(&s);
    /* √2 × sin(45) = 1 (degrees), the mockup's expression */
    PRESS(&s, SK_SQRT, SK_2, SK_MUL, SK_SIN, SK_4, SK_5, SK_CLOSE, SK_EQUALS);
    CHECK(result_is(&s, "1"));
    /* after a result, an operator continues from Ans */
    PRESS(&s, SK_ADD, SK_1, SK_EQUALS);
    CHECK(result_is(&s, "2"));
    /* SHIFT is one press: SHIFT sin is asin, the next sin is sin */
    PRESS(&s, SK_AC, SK_SHIFT, SK_SIN, SK_1, SK_EQUALS);
    CHECK(result_is(&s, "90"));
    CHECK(!s.shift);
    /* an error says why, and ◀ goes back to the expression */
    PRESS(&s, SK_AC, SK_1, SK_DIV, SK_0, SK_EQUALS);
    CHECK(s.phase == SP_ERROR && s.last.err == KC_E_DIVZERO);
    PRESS(&s, SK_LEFT);
    CHECK(s.phase == SP_EDIT);
    /* MTRX refuses with its debt row; TABLE without an expression says
     * what it needs, and opens with one */
    PRESS(&s, SK_AC, SK_MTRX);
    CHECK(s.message != NULL && strstr(s.message, "K947") != NULL);
    PRESS(&s, SK_AC);
    CHECK(sci_press(&s, SK_SHIFT) == SO_NONE && sci_press(&s, SK_SOLVE) == SO_NONE);
    CHECK(s.message != NULL && strstr(s.message, "f(X)") != NULL);
    PRESS(&s, SK_X, SK_SQUARE);
    CHECK(sci_press(&s, SK_SHIFT) == SO_NONE && sci_press(&s, SK_SOLVE) == SO_TABLE);
    CHECK(s.table.count == 5 && strcmp(s.table.rows[4].fx_plain, "25") == 0);
    /* x→M, MR */
    PRESS(&s, SK_AC, SK_4, SK_2, SK_STO, SK_AC, SK_MR, SK_MUL, SK_2, SK_EQUALS);
    CHECK(result_is(&s, "84"));
    /* D°M′S shows the result in degrees, minutes, seconds; again: back */
    PRESS(&s, SK_AC, SK_1, SK_POINT, SK_5, SK_EQUALS, SK_DMS);
    CHECK(strcmp(s.result_text, "1\xC2\xB0" "30\xE2\x80\xB2" "0\xE2\x80\xB3") == 0);
    PRESS(&s, SK_DMS);
    CHECK(result_is(&s, "1.5"));
    /* a b/c after 0.75 */
    PRESS(&s, SK_AC, SK_0, SK_POINT, SK_7, SK_5, SK_EQUALS, SK_FRAC);
    CHECK(strcmp(s.result_text, "3/4") == 0);
    sci_end(&s);
}

/* ------------------------------------------------------- the window -- */

static uint64_t now = 1000;

static void step(kui_app *app, int32_t w, int32_t h)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(app, &none);
    now += 10;
    kui_app_tick(app, now);
    kui_app_frame(app, w, h);
}

static kui_id part(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}
#define PART(...) part((const char *const[]){ __VA_ARGS__ }, \
                       (int)(sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *)))

static void picture(kui_app *app, const char *name, int32_t w, int32_t h, uint64_t expected)
{
    struct gfx_surface s;
    checks++;
    uint32_t *pixels = malloc((size_t)w * (size_t)h * sizeof *pixels);
    if (pixels == NULL || !gfx_surface_init(&s, pixels, w, h, w)) {
        free(pixels);
        failures++;
        printf("kcalc selftest FAILED: no memory for the picture %s\n", name);
        return;
    }
    step(app, w, h);
    kui_paint(kui_app_ui(app), &s, true);
    if (picture_fn(name, &s, expected) != 0)
        failures++;
    free(pixels);
}

enum look { LOOK_DARK, LOOK_LIGHT, LOOK_HC };

static void follow(kui_app *app, enum look look)
{
    struct kui_choices c = *kui_get_choices(NULL);
    c.dark = look != LOOK_LIGHT;
    c.high_contrast = look == LOOK_HC;
    CHECK(kui_app_follow(app, &c, look == LOOK_LIGHT ? light_theme : NULL) >= 0);
}

/* An element of the open pop-up `name` (layer_key's name and generation). */
static kui_id layer_part(const struct kc_app *a, const char *name, const char *const *keys,
                         const uint64_t *numbers, int n)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key_n(name, a->generation));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, numbers[i] == UINT64_MAX ? kui_key(keys[i])
                                                       : kui_key_n(keys[i], numbers[i]));
    return id;
}

/* The meaning tree's last line that holds `needle` (empty when none): so
 * a test can ask about one element's state and tip. */
static const char *meaning_line(const char *meaning, const char *needle, char *line, size_t cap)
{
    line[0] = '\0';
    /* the last element with it: the window's commands and the display come
     * before the panels in the tree */
    const char *at = NULL;
    for (const char *p = strstr(meaning, needle); p != NULL; p = strstr(p + 1, needle))
        at = p;
    if (at == NULL)
        return line;
    const char *start = at;
    while (start > meaning && start[-1] != '\n')
        start--;
    const char *end = strchr(at, '\n');
    size_t n = end != NULL ? (size_t)(end - start) : strlen(start);
    if (n >= cap)
        n = cap - 1;
    memcpy(line, start, n);
    line[n] = '\0';
    return line;
}

/* One typed event: text, or a key. */
static void type_text_event(kui_app *app, const char *text, int32_t w, int32_t h)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text), .time_ms = now };
    kui_app_event(app, &e);
    step(app, w, h);
}

static void type_key_event(kui_app *app, uint32_t key, int32_t w, int32_t h)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .time_ms = now };
    kui_app_event(app, &e);
    step(app, w, h);
}

static void type_key_mods(kui_app *app, uint32_t key, uint32_t mods, int32_t w, int32_t h)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods, .time_ms = now };
    kui_app_event(app, &e);
    step(app, w, h);
}

static int setup(kui_app *app, void *user)
{
    (void)user;
    return kc_app_setup(kui_app_ui(app));
}

static void test_window(void)
{
    static struct kc_app a;
    kc_app_init(&a, false, true);
    struct kui_app_def def = { .size = sizeof def, .state = &a, .view = kc_view,
                               .update = kc_update, .keys_msg = MSG_KEYS, .setup = setup };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    CHECK(r == 0);
    if (r != 0) {
        kc_app_end(&a);
        return;
    }
    kui_ui *ui = kui_app_ui(app);
    const int32_t BW = 336, BH = 540, SW = 460, SH = 784, WW = 980, WH = 524;

    /* Basic: 12 + 3 = through the meaning tree, as a person */
    follow(app, LOOK_DARK);
    step(app, BW, BH);
    kui_id body = PART("window", "main", "calculator", "keys");
    kui_id row4 = kui_child_id(body, kui_key_n("row", 4));
    kui_id one = kui_child_id(row4, kui_key_n("key", CALC_KEY_1));
    CHECK(kui_act(ui, one, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, BW, BH);
    CHECK(strcmp(a.basic.calc.display, "1") == 0);
    basic_press(&a, CALC_KEY_2);
    basic_press(&a, CALC_KEY_ADD);
    static char meaning[131072];
    char line[1024];
    /* audit 14: the pending operation is in the display's name, not only
     * the number */
    follow(app, LOOK_DARK);
    step(app, BW, BH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"12 + 12\"") != NULL);
    basic_press(&a, CALC_KEY_3);
    basic_press(&a, CALC_KEY_EQUALS);
    CHECK(strcmp(a.basic.calc.display, "15") == 0);
    picture(app, "basic", BW, BH, GOLDEN_BASIC_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "basic-light", BW, BH, GOLDEN_BASIC_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "basic-hc", BW, BH, GOLDEN_BASIC_HC);
    follow(app, LOOK_DARK);

    /* the drop-down switches to Scientific */
    kui_id view = PART("window", "main", "calculator", "header", "view");
    CHECK(kui_act(ui, view, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, BW, BH);
    CHECK(a.layer == L_VIEWS);
    kui_id list = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                               kui_key_n("views", a.generation));
    CHECK(kui_act(ui, kui_child_id(list, kui_key_n("view", 1)), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.view == KC_VIEW_SCIENTIFIC && a.layer == L_NONE);

    /* an agent presses keys by their names' places: √2×sin(45)+116.2182 */
    kui_id sci = PART("window", "main", "calculator", "body", "scientific");
    kui_id pad = PART("window", "main", "calculator", "body", "pad");
#define SCI_KEY(k) kui_child_id(kui_child_id(sci, kui_key_n("row", ((k) - SK_DRG) / 6)), \
                                kui_key_n("key", (k)))
#define PAD_KEY(k) kui_child_id(kui_child_id(pad, kui_key_n("row", ((k) - SK_7) / 5)), \
                                kui_key_n("key", (k)))
    static const enum sci_key expression[] = {
        SK_SQRT, SK_2, SK_MUL, SK_SIN, SK_4, SK_5, SK_CLOSE, SK_ADD, SK_1, SK_1,
        SK_6, SK_POINT, SK_2, SK_1, SK_8, SK_2,
    };
    for (size_t i = 0; i < sizeof expression / sizeof expression[0]; i++) {
        enum sci_key k = expression[i];
        kui_id id = k >= SK_7 ? PAD_KEY(k) : SCI_KEY(k);
        CHECK(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_AGENT, true) == 0);
        step(app, SW, SH);
    }
    picture(app, "sci-edit", SW, SH, GOLDEN_SCI_EDIT);
    CHECK(kui_act(ui, PAD_KEY(SK_EQUALS), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(result_is(&a.sci, "117.2182"));
    /* D°M′S, the mockup's result */
    sci_press(&a.sci, SK_DMS);
    CHECK(strcmp(a.sci.result_text, "117\xC2\xB0" "13\xE2\x80\xB2" "5.52\xE2\x80\xB3") == 0);
    picture(app, "sci", SW, SH, GOLDEN_SCI_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "sci-light", SW, SH, GOLDEN_SCI_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "sci-hc", SW, SH, GOLDEN_SCI_HC);
    follow(app, LOOK_DARK);

    /* SHIFT: the keys' names follow (the meaning tree tells the truth) */
    kui_id shift = PART("window", "main", "calculator", "body", "top-row");
    shift = kui_child_id(shift, kui_key_n("key", SK_SHIFT));
    CHECK(kui_act(ui, shift, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.sci.shift);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Inverse sine\"") != NULL);
    CHECK(strstr(meaning, "name=\"Sine\"") == NULL);
    picture(app, "sci-shift", SW, SH, GOLDEN_SCI_SHIFT_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "sci-shift-light", SW, SH, GOLDEN_SCI_SHIFT_LIGHT);
    follow(app, LOOK_DARK);
    CHECK(kui_act(ui, shift, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(!a.sci.shift);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Sine\"") != NULL);
    CHECK(!a.sci.shift);
    /* audit 14 (M1): the modes are in the meaning tree in words - and the
     * angle unit an agent's sin(30) is worked out in */
    CHECK(strstr(meaning, "name=\"Modes: degrees, shown as degrees minutes seconds, word size "
                          "32-bit.\"") != NULL);
    /* landscape, with the history beside */
    picture(app, "sci-wide", WW, WH, GOLDEN_SCI_WIDE_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "sci-wide-light", WW, WH, GOLDEN_SCI_WIDE_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "sci-wide-hc", WW, WH, GOLDEN_SCI_WIDE_HC);
    follow(app, LOOK_DARK);
    /* (M3) hyp on: the trig keys are named, and labelled, for what they
     * insert - sinh(, asinh( with SHIFT */
    a.sci.shift = true;
    sci_press(&a.sci, SK_PI);
    CHECK(a.sci.hyp);
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Hyperbolic sine\"") != NULL);
    CHECK(strstr(meaning, "name=\"Sine\"") == NULL);
    CHECK(strstr(meaning, "hyperbolic on") != NULL);
    a.sci.shift = true;
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Inverse hyperbolic cosine\"") != NULL);
    CHECK(kui_act(ui, SCI_KEY(SK_COS), KUI_ACT_PRESS, KUI_SOURCE_AGENT, true) == 0);
    step(app, SW, SH);
    CHECK(!a.sci.hyp && a.sci.expr.count > 0 &&
          a.sci.expr.tok[a.sci.expr.cursor - 1].kind == T_ACOSH);
    /* (M1) a refusal is in the tree, and the caret where the next key goes */
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_STO);          /* nothing to store */
    sci_press(&a.sci, SK_7);
    sci_press(&a.sci, SK_LEFT);
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"\xE2\x80\xB8" "7\"") != NULL);
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_STO);
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Work something out first: there is no result to store.\"") !=
          NULL);
    /* (L9) MTRX can't be pressed, and says why before it is */
    CHECK(kui_act(ui, SCI_KEY(SK_MTRX), KUI_ACT_PRESS, KUI_SOURCE_AGENT, true) == -EPERM);
    meaning_line(meaning, "name=\"Matrices\"", line, sizeof line);
    CHECK(strstr(line, "disabled") != NULL && strstr(line, "K947") != NULL);
    sci_press(&a.sci, SK_AC);
    follow(app, LOOK_DARK);
    step(app, SW, SH);


    /* an error, shown with its reason */
    sci_press(&a.sci, SK_AC);
    static const enum sci_key bad[] = { SK_SQRT, SK_OPEN, SK_SUB, SK_4, SK_CLOSE, SK_EQUALS };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        sci_press(&a.sci, bad[i]);
    CHECK(a.sci.phase == SP_ERROR);
    picture(app, "sci-error", SW, SH, GOLDEN_SCI_ERROR);

    /* CNST opens the constants; choosing c inserts it */
    sci_press(&a.sci, SK_AC);
    a.sci.shift = true;
    CHECK(kui_act(ui, PAD_KEY(SK_1), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_CONSTANTS);
    picture(app, "sci-constants", SW, SH, GOLDEN_SCI_CONSTANTS);
    kui_id dialog = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                 kui_key_n("constants", a.generation));
    kui_id c0 = kui_child_id(kui_child_id(dialog, kui_key("list")), kui_key_n("constant", 0));
    CHECK(kui_act(ui, c0, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_NONE && a.sci.expr.count == 1 && a.sci.expr.tok[0].kind == T_CONST);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "299792458"));

    /* the pop-ups, as a person uses them */
    sci_press(&a.sci, SK_AC);
    /* MENU: Radians */
    CHECK(kui_act(ui, kui_child_id(PART("window", "main", "calculator", "body", "top-row"),
                                   kui_key_n("key", SK_MENU)),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_MENU);
    picture(app, "sci-menu", SW, SH, GOLDEN_SCI_MENU);
    CHECK(kui_act(ui, layer_part(&a, "more", (const char *const[]){ "angle" },
                                 (const uint64_t[]){ 1 }, 1),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_NONE && a.sci.env.m.angle == KC_RAD);
    sci_set_angle(&a.sci, KC_DEG);
    /* FSE: Fixed, OK */
    a.sci.shift = true;
    CHECK(kui_act(ui, SCI_KEY(SK_XE), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_FORMAT);
    CHECK(kui_act(ui, layer_part(&a, "format", (const char *const[]){ "notations", "notation" },
                                 (const uint64_t[]){ UINT64_MAX, KC_FIX }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    picture(app, "sci-format", SW, SH, GOLDEN_SCI_FORMAT);
    CHECK(kui_act(ui, layer_part(&a, "format", (const char *const[]){ "foot", "ok" },
                                 (const uint64_t[]){ UINT64_MAX, UINT64_MAX }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_NONE && a.sci.format.notation == KC_FIX && a.sci.format.digits == 4);
    sci_press(&a.sci, SK_2);
    sci_press(&a.sci, SK_DIV);
    sci_press(&a.sci, SK_3);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "0.6667"));
    sci_set_format(&a.sci, kc_format_default());
    /* OTHER: floor( */
    sci_press(&a.sci, SK_AC);
    a.sci.shift = true;
    CHECK(kui_act(ui, PAD_KEY(SK_0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_OTHER);
    picture(app, "sci-other", SW, SH, GOLDEN_SCI_OTHER);
    CHECK(kui_act(ui, layer_part(&a, "Other functions", (const char *const[]){ "grid", "item" },
                                 (const uint64_t[]){ UINT64_MAX, 6 }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    sci_press(&a.sci, SK_2);
    sci_press(&a.sci, SK_POINT);
    sci_press(&a.sci, SK_7);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "2"));
    /* EXP SI: 3k = 3000 */
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_3);
    a.sci.shift = true;
    CHECK(kui_act(ui, PAD_KEY(SK_EXP), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_SI);
    CHECK(kui_act(ui, layer_part(&a, "SI prefixes", (const char *const[]){ "grid", "item" },
                                 (const uint64_t[]){ UINT64_MAX, SI_KILO }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "3000"));
    /* XY,M: store the result in X, then X x 2 */
    CHECK(kui_act(ui, SCI_KEY(SK_XYM), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_VARIABLES);
    picture(app, "sci-variables", SW, SH, GOLDEN_SCI_VARIABLES);
    CHECK(kui_act(ui, layer_part(&a, "variables", (const char *const[]){ "list", "store", "store" },
                                 (const uint64_t[]){ UINT64_MAX, UINT64_MAX, 0 }, 3),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_X);
    sci_press(&a.sci, SK_MUL);
    sci_press(&a.sci, SK_2);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "6000"));
    /* STAT: 2, 4, 6 -> mean 4 */
    static const int data[3] = { 2, 4, 6 };
    for (int i = 0; i < 3; i++) {
        sci_press(&a.sci, SK_AC);
        sci_press(&a.sci, (enum sci_key)(data[i] == 2 ? SK_2 : data[i] == 4 ? SK_4 : SK_6));
        sci_press(&a.sci, SK_EQUALS);
        a.sci.shift = true;
        CHECK(kui_act(ui, SCI_KEY(SK_DMS), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
        step(app, SW, SH);
        CHECK(a.layer == L_STAT);
        CHECK(kui_act(ui, layer_part(&a, "stat", (const char *const[]){ "add", "add-x" },
                                     (const uint64_t[]){ UINT64_MAX, UINT64_MAX }, 2),
                      KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
        step(app, SW, SH);
        if (i < 2) {
            kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                                  .msg = MSG_LAYER }, NULL);
            step(app, SW, SH);
        }
    }
    CHECK(a.sci.stat_count == 3);
    const kc_num *mean = sci_stat_value(&a.sci, STAT_MEAN_X);
    CHECK(mean != NULL && kc_to_double(mean) == 4.0);
    picture(app, "sci-stat", SW, SH, GOLDEN_SCI_STAT);
    /* audit 14 (M2): an agent reads the data and the statistics */
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"Remove 4\"") != NULL);
    CHECK(strstr(meaning, "name=\"mean x = 4\"") != NULL);
    CHECK(strstr(meaning, "name=\"sx = 2\"") != NULL);
    CHECK(strstr(meaning, "STAT 3 values") != NULL);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg), .msg = MSG_LAYER },
              NULL);
    step(app, SW, SH);
    /* STAT's regressions (K941): pairs on y = 1 + 2x + 3x², the drop-down
     * over the dialog, Quadratic chosen as a person does */
    sci_stat_clear(&a.sci);
    {
        static const int px[4] = { 0, 1, 2, 3 }, py[4] = { 1, 6, 17, 34 };
        kc_num x, y;
        kc_num_init(&x);
        kc_num_init(&y);
        for (int i = 0; i < 4; i++) {
            kc_set_si(&x, px[i]);
            kc_set_si(&y, py[i]);
            CHECK(sci_stat_add(&a.sci, &x, &y));
        }
        kc_num_free(&x);
        kc_num_free(&y);
    }
    sci_press(&a.sci, SK_AC);
    a.sci.shift = true;
    CHECK(kui_act(ui, SCI_KEY(SK_DMS), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_STAT && a.sci.stat_fit == FIT_LINEAR);
    CHECK(kui_act(ui, layer_part(&a, "stat", (const char *const[]){ "panes", "results", "fit" },
                                 (const uint64_t[]){ UINT64_MAX, UINT64_MAX, UINT64_MAX }, 3),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.stat_fit_open && a.layer == L_STAT);
    picture(app, "sci-stat-fits", SW, SH, GOLDEN_SCI_STAT_FITS);
    CHECK(kui_act(ui, layer_part(&a, "fits", (const char *const[]){ "fit" },
                                 (const uint64_t[]){ FIT_QUADRATIC }, 1),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(!a.stat_fit_open && a.layer == L_STAT && a.sci.stat_fit == FIT_QUADRATIC);
    {
        const kc_num *c = sci_stat_value(&a.sci, STAT_C);
        CHECK(c != NULL && kc_to_double(c) == 3.0);
    }
    picture(app, "sci-stat-quadratic", SW, SH, GOLDEN_SCI_STAT_QUAD_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "sci-stat-quadratic-light", SW, SH, GOLDEN_SCI_STAT_QUAD_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "sci-stat-quadratic-hc", SW, SH, GOLDEN_SCI_STAT_QUAD_HC);
    follow(app, LOOK_DARK);
    /* c inserted into the expression: 3 */
    CHECK(kui_act(ui, layer_part(&a, "stat", (const char *const[]){ "panes", "results",
                                                                     "results-list", "stat" },
                                 (const uint64_t[]){ UINT64_MAX, UINT64_MAX, UINT64_MAX, STAT_C },
                                 4),
                  KUI_ACT_PRESS, KUI_SOURCE_AGENT, true) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_NONE);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "3"));
    sci_stat_set_fit(&a.sci, FIT_LINEAR);
    sci_stat_clear(&a.sci);
    /* (M5) one value beyond Σx²'s range: the rest is there, and Σx² and
     * sx say why they are not */
    {
        kc_num big;
        kc_num_init(&big);
        CHECK(kc_set_literal(&big, "1E5001", 10) == KC_OK && sci_stat_add(&a.sci, &big, NULL));
        kc_num_free(&big);
    }
    sci_press(&a.sci, SK_AC);
    a.sci.shift = true;
    CHECK(kui_act(ui, SCI_KEY(SK_DMS), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_STAT);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "name=\"mean x = 1") != NULL);
    meaning_line(meaning, "name=\"\xCE\xA3x\xC2\xB2: none.", line, sizeof line);
    CHECK(strstr(line, "disabled") != NULL && strstr(line, "too large") != NULL);
    CHECK(strstr(meaning, "name=\"sx: none. sx needs at least two values.\"") != NULL);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg), .msg = MSG_LAYER },
              NULL);
    step(app, SW, SH);
    sci_stat_clear(&a.sci);
    /* TABLE (K948): X² + 1, the end typed as a person does, the table
     * copied, a row's value inserted by an agent */
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_X);
    sci_press(&a.sci, SK_SQUARE);
    sci_press(&a.sci, SK_ADD);
    sci_press(&a.sci, SK_1);
    a.sci.shift = true;
    CHECK(kui_act(ui, SCI_KEY(SK_SOLVE), KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_TABLE && a.sci.table.count == 5);
    {
        kui_id end = layer_part(&a, "table", (const char *const[]){ "bounds", "end", "field" },
                                (const uint64_t[]){ UINT64_MAX, UINT64_MAX, UINT64_MAX }, 3);
        CHECK(kui_act_text(ui, end, "10", 2, KUI_SOURCE_PERSON, 0) == 0);
        step(app, SW, SH);
        CHECK(strcmp(a.sci.table.end, "10") == 0 && a.sci.table.count == 5);
        CHECK(kui_act(ui, layer_part(&a, "table", (const char *const[]){ "bounds", "make" },
                                     (const uint64_t[]){ UINT64_MAX, UINT64_MAX }, 2),
                      KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
        step(app, SW, SH);
        CHECK(a.sci.table.count == 10 && a.sci.table.why == NULL);
        CHECK(strcmp(a.sci.table.rows[9].fx_plain, "101") == 0);
    }
    picture(app, "sci-table", SW, SH, GOLDEN_SCI_TABLE_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "sci-table-light", SW, SH, GOLDEN_SCI_TABLE_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "sci-table-hc", SW, SH, GOLDEN_SCI_TABLE_HC);
    follow(app, LOOK_DARK);
    CHECK(kui_act(ui, layer_part(&a, "table", (const char *const[]){ "foot", "copy" },
                                 (const uint64_t[]){ UINT64_MAX, UINT64_MAX }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    {
        size_t length = 0;
        char *clip = clipboard_get_text(&length, NULL);
        CHECK(clip != NULL && strncmp(clip, "X\tX\xC2\xB2+1\n1\t2\n2\t5\n", 16) == 0 &&
              length == strlen(clip) && strstr(clip, "10\t101\n") != NULL);
        free(clip);
    }
    /* a step that would give too many rows: refused in words, shown */
    sci_table_set_text(&a.sci, 2, "0.01", 4);
    CHECK(!sci_table_make(&a.sci) && a.sci.table.why != NULL);
    sci_table_set_text(&a.sci, 2, "1", 1);
    CHECK(sci_table_make(&a.sci));
    sci_press(&a.sci, SK_AC);           /* a row's value goes in at the cursor */
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_act(ui, layer_part(&a, "table", (const char *const[]){ "rows", "row" },
                                 (const uint64_t[]){ a.sci.table.generation, 2 }, 2),
                  KUI_ACT_PRESS, KUI_SOURCE_AGENT, true) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_NONE);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "10"));
    /* the result's details */
    sci_press(&a.sci, SK_AC);
    sci_press(&a.sci, SK_1);
    sci_press(&a.sci, SK_DIV);
    sci_press(&a.sci, SK_7);
    sci_press(&a.sci, SK_EQUALS);
    follow(app, LOOK_DARK);             /* the state changed outside kui: a new frame */
    step(app, SW, SH);
    CHECK(kui_act(ui, PART("window", "main", "calculator", "body", "display-stack",
                           "display-top", "info"),
                  KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
    step(app, SW, SH);
    CHECK(a.layer == L_INFO);
    picture(app, "sci-info", SW, SH, GOLDEN_SCI_INFO);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg), .msg = MSG_LAYER },
              NULL);
    step(app, SW, SH);

    /* typing: 2^10 Enter */
    sci_press(&a.sci, SK_AC);
    static const char typed[] = "2^10";
    for (size_t i = 0; typed[i] != '\0'; i++) {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = typed + i,
                               .text_len = 1, .time_ms = now };
        kui_app_event(app, &e);
        step(app, SW, SH);
    }
    struct kui_event enter = { .size = sizeof enter, .kind = KUI_EV_KEY_DOWN,
                               .key = KUI_KEY_ENTER, .time_ms = now };
    kui_app_event(app, &enter);
    step(app, SW, SH);
    CHECK(result_is(&a.sci, "1024"));
    /* audit 14 (L4): the keyboard - ',' is the argument separator; ×, π
     * and the other signs on the keys type; a character no key takes is
     * said; Home and End; F3-F5 the angle unit */
    {
        int lines = a.sci.history_count;
        sci_press(&a.sci, SK_AC);
        type_text_event(app, "2", SW, SH);
        type_text_event(app, ",", SW, SH);
        CHECK(a.sci.expr.count == 2 && a.sci.expr.tok[1].kind == T_COMMA);
        sci_press(&a.sci, SK_AC);
        type_text_event(app, "6", SW, SH);
        type_text_event(app, "\xC3\x97", SW, SH);               /* × */
        type_text_event(app, "7", SW, SH);
        type_key_event(app, KUI_KEY_ENTER, SW, SH);
        CHECK(result_is(&a.sci, "42"));
        sci_press(&a.sci, SK_AC);
        type_text_event(app, "2\xC3\x97" "3", SW, SH);              /* an input method's 2×3 */
        CHECK(a.sci.expr.count == 3 && a.sci.expr.tok[1].kind == T_MUL);
        type_text_event(app, "\xE2\x82\xAC", SW, SH);           /* € */
        CHECK(a.sci.message != NULL && strstr(a.sci.message, "no key for") != NULL &&
              strstr(a.sci.message, "\xE2\x82\xAC") != NULL);
        /* SHIFT lit on the face: a typed 7 is still 7 */
        sci_press(&a.sci, SK_AC);
        CHECK(kui_act(ui, shift, KUI_ACT_PRESS, KUI_SOURCE_PERSON, false) == 0);
        step(app, SW, SH);
        bool complex_was = a.sci.env.m.complex_ok;
        type_text_event(app, "7", SW, SH);
        CHECK(a.sci.expr.count == 1 && a.sci.expr.tok[0].kind == T_D7 && !a.sci.shift &&
              a.sci.env.m.complex_ok == complex_was);
        /* the keyboard's SHIFT (F2): the next typed key's second meaning */
        type_key_event(app, KUI_KEY_F2, SW, SH);
        type_text_event(app, "7", SW, SH);
        CHECK(a.sci.env.m.complex_ok != complex_was);
        sci_set_complex(&a.sci, complex_was);
        type_key_event(app, KUI_KEY_HOME, SW, SH);
        CHECK(a.sci.expr.cursor == 0);
        type_key_event(app, KUI_KEY_END, SW, SH);
        CHECK(a.sci.expr.cursor == a.sci.expr.count);
        type_key_event(app, KUI_KEY_F4, SW, SH);
        CHECK(a.sci.env.m.angle == KC_RAD);
        type_key_event(app, KUI_KEY_F5, SW, SH);
        CHECK(a.sci.env.m.angle == KC_GRAD);
        type_key_event(app, KUI_KEY_F3, SW, SH);
        CHECK(a.sci.env.m.angle == KC_DEG);
        /* K1263: Delete deletes forward; Ctrl+Up/Down walk the history
         * (6×7 is its newest line) into the expression and back; plain
         * Up/Down are kui's focus moves and leave the expression alone */
        sci_press(&a.sci, SK_AC);
        type_text_event(app, "12", SW, SH);
        type_key_event(app, KUI_KEY_HOME, SW, SH);
        type_key_event(app, KUI_KEY_DELETE, SW, SH);
        CHECK(a.sci.expr.count == 1 && a.sci.expr.tok[0].kind == T_D2 && a.sci.expr.cursor == 0);
        type_key_mods(app, KUI_KEY_UP, KUI_MOD_CTRL, SW, SH);
        CHECK(a.sci.expr.count == 3 && a.sci.expr.tok[0].kind == T_D6 &&
              a.sci.expr.tok[1].kind == T_MUL && a.sci.phase == SP_EDIT);
        type_key_mods(app, KUI_KEY_DOWN, KUI_MOD_CTRL, SW, SH);
        CHECK(a.sci.expr.count == 1 && a.sci.expr.tok[0].kind == T_D2);
        type_key_event(app, KUI_KEY_UP, SW, SH);
        CHECK(a.sci.expr.count == 1 && a.sci.expr.tok[0].kind == T_D2);
        type_key_event(app, KUI_KEY_ENTER, SW, SH);
        CHECK(result_is(&a.sci, "2"));
        type_key_event(app, KUI_KEY_DELETE, SW, SH);
        CHECK(a.sci.phase == SP_EDIT && a.sci.expr.count == 0);
        /* the lines worked out here stay out of the history checks below */
        while (a.sci.history_count > lines) {
            memmove(&a.sci.history[0], &a.sci.history[1],
                    (size_t)(a.sci.history_count - 1) * sizeof a.sci.history[0]);
            a.sci.history_count--;
        }
        a.sci.history_generation++;
        sci_press(&a.sci, SK_AC);
    }

    /* one history for both views (K945): a complex result, then the Basic
     * view with its panel shows every line and greys the one it can't
     * take; a Scientific line recalled there, and a Basic line in the
     * Scientific view */
    sci_set_complex(&a.sci, true);
    sci_press(&a.sci, SK_AC);
    static const enum sci_key root[] = { SK_SQRT, SK_OPEN, SK_SUB, SK_4, SK_CLOSE, SK_EQUALS };
    for (size_t i = 0; i < sizeof root / sizeof root[0]; i++)
        sci_press(&a.sci, root[i]);
    CHECK(result_is(&a.sci, "2i"));
    sci_set_complex(&a.sci, false);
    CHECK(a.sci.history_count >= 3 && !a.sci.history[0].basic && !a.sci.history[1].basic);
    CHECK(sci_history_basic_refusal(&a.sci.history[0], NULL) != NULL);
    int basic_line = -1;
    for (int i = 0; i < a.sci.history_count && basic_line < 0; i++)
        if (a.sci.history[i].basic && strcmp(a.sci.history[i].result, "15") == 0)
            basic_line = i;
    CHECK(basic_line > 0);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_VIEW + KC_VIEW_BASIC }, NULL);
    const int32_t BWW = 720;
    step(app, BWW, BH);
    CHECK(a.view == KC_VIEW_BASIC);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_BASIC_HISTORY + 0 }, NULL);
    CHECK(strcmp(a.basic.calc.display, "15") == 0);         /* 2i: refused, unchanged */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_BASIC_HISTORY + 1 }, NULL);
    CHECK(strcmp(a.basic.calc.display, "1,024") == 0 && a.basic.line_from_sci);
    CHECK(strstr(a.basic.calc.expression, "=") != NULL);
    picture(app, "basic-wide", BWW, BH, GOLDEN_BASIC_WIDE_DARK);
    follow(app, LOOK_LIGHT);
    picture(app, "basic-wide-light", BWW, BH, GOLDEN_BASIC_WIDE_LIGHT);
    follow(app, LOOK_HC);
    picture(app, "basic-wide-hc", BWW, BH, GOLDEN_BASIC_WIDE_HC);
    follow(app, LOOK_DARK);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "complex number can't be used in the Basic view") != NULL);
    /* audit 14 (L5, L6): the panel's lines are named with their expression
     * and reached by the keyboard; the bin too */
    meaning_line(meaning, "name=\"2^10 = 1", line, sizeof line);   /* 1 024: a thin space */
    CHECK(strstr(line, "actions=press,focus") != NULL);
    meaning_line(meaning, "name=\"Clear history\"", line, sizeof line);
    CHECK(strstr(line, "focus") != NULL && strstr(line, "disabled") == NULL);
    /* the Basic engine works on from the recalled value */
    basic_press(&a, CALC_KEY_ADD);
    basic_press(&a, CALC_KEY_1);
    basic_press(&a, CALC_KEY_EQUALS);
    CHECK(strcmp(a.basic.calc.display, "1,025") == 0 && !a.basic.line_from_sci);
    CHECK(a.sci.history[0].basic && strcmp(a.sci.history[0].result, "1,025") == 0);
    /* back in Scientific: a Basic line recalled is its value */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_VIEW + KC_VIEW_SCIENTIFIC }, NULL);
    step(app, SW, SH);
    sci_press(&a.sci, SK_AC);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_SCI_HISTORY + 0 }, NULL);
    sci_press(&a.sci, SK_MUL);
    sci_press(&a.sci, SK_2);
    sci_press(&a.sci, SK_EQUALS);
    CHECK(result_is(&a.sci, "2050"));
    /* Clear history clears it for both */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_CLEAR_HISTORY }, NULL);
    CHECK(a.sci.history_count == 0 && a.basic.calc.history_count == 0);
    /* the Basic panel's bin, with nothing to clear: disabled */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_VIEW + KC_VIEW_BASIC }, NULL);
    step(app, BWW, BH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    meaning_line(meaning, "name=\"Clear history\"", line, sizeof line);
    CHECK(strstr(line, "disabled") != NULL);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_VIEW + KC_VIEW_SCIENTIFIC }, NULL);
    step(app, SW, SH);

    /* K946: the menu's switch, then keep.c's file in a folder of the
     * test's own: a round trip, removal, and files that are refused */
    CHECK(!a.keep);                                 /* off until turned on */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_KEEP }, NULL);
    CHECK(a.keep && a.keep_timer == 0);             /* the selftest never saves */
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg), .msg = MSG_MORE },
              NULL);
    follow(app, LOOK_DARK);
    step(app, SW, SH);
    CHECK(kui_meaning(ui, meaning, sizeof meaning) < sizeof meaning);
    CHECK(strstr(meaning, "Keep history after closing") != NULL);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg), .msg = MSG_LAYER },
              NULL);
    /* a folder of this run's own (audit 14: a fixed name in the shared
     * /tmp, which parallel runs on the build machine shared) */
    static char folder[] = "/tmp/kcalc-selftest-XXXXXX";
    CHECK(mkdtemp(folder) != NULL);
    a.keep_folder = folder;
    static char kept[sizeof folder + sizeof KC_KEEP_FILE + 1];
    snprintf(kept, sizeof kept, "%s/%s", folder, KC_KEEP_FILE);
    CHECK(kc_keep_load(&a) == 0 && a.sci.history_count == 0);  /* none: fine */
    static const enum sci_key six[] = { SK_AC, SK_2, SK_MUL, SK_3, SK_EQUALS };
    for (size_t i = 0; i < sizeof six / sizeof six[0]; i++)
        sci_press(&a.sci, six[i]);
    basic_press(&a, CALC_KEY_7);
    basic_press(&a, CALC_KEY_EQUALS);
    CHECK(a.sci.history_count == 2);
    CHECK(kc_keep_save(&a) == 0);
    sci_clear_history(&a.sci);
    CHECK(kc_keep_load(&a) == 0 && a.sci.history_count == 2 && a.sci.history[0].basic &&
          strcmp(a.sci.history[1].expression, "2*3") == 0 &&
          strcmp(a.sci.history[1].result, "6") == 0);
    CHECK(kc_keep_forget(&a) == 0 && kc_keep_forget(&a) == 0);
    FILE *f = fopen(kept, "rb");
    CHECK(f == NULL);
    if (f != NULL)
        fclose(f);
    /* not ours: refused, the history as it was; too long: refused */
    f = fopen(kept, "wb");
    CHECK(f != NULL);
    if (f != NULL) {
        fputs("a file of someone else's\nS\t0\t1\t1\t1\n", f);
        fclose(f);
    }
    CHECK(kc_keep_load(&a) == -EINVAL && a.sci.history_count == 2);
    f = fopen(kept, "wb");
    if (f != NULL) {
        static char big[SCI_HISTORY_FILE_MAX + 1];
        memset(big, '#', sizeof big);
        CHECK(fwrite(big, 1, sizeof big, f) == sizeof big);
        fclose(f);
    }
    CHECK(kc_keep_load(&a) == -EFBIG && a.sci.history_count == 2);
    CHECK(kc_keep_forget(&a) == 0);
    CHECK(rmdir(folder) == 0);                      /* /tmp left as found */
    a.keep_folder = SETTINGS_FOLDER;
    /* the kept expressions: what doesn't read is passed over */
    sci_press(&a.sci, SK_AC);
    CHECK(strcmp(a.basic.calc.display, "8") == 0);  /* 7 "=" repeats the +1 */
    kc_keep_state_load(&a, "@@@", "nan", "1 + 1 =");
    CHECK(a.sci.expr.count == 0 && strcmp(a.basic.calc.display, "8") == 0);
    kc_keep_state_load(&a, "sin(30)+1", "12.5", "10 + 2.5 =\x01");
    CHECK(a.sci.expr.count > 0 && a.sci.expr.cursor == a.sci.expr.count);
    CHECK(strcmp(a.basic.calc.display, "12.5") == 0 && a.basic.calc.expression[0] == '\0');
    kc_keep_state_load(&a, NULL, "1e400", NULL);
    kc_keep_state_load(&a, NULL, "3abc", NULL);
    CHECK(strcmp(a.basic.calc.display, "12.5") == 0);
    uint64_t h = kc_keep_state_hash(&a);
    sci_press(&a.sci, SK_1);
    CHECK(kc_keep_state_hash(&a) != h);
    kc_update(app, &a, &(struct kui_msg){ .size = sizeof(struct kui_msg),
                                          .msg = MSG_PICK + PICK_KEEP }, NULL);
    CHECK(!a.keep);

    kui_app_destroy(app);
    kc_app_end(&a);
}

int kcalc_selftest(const struct kui_theme *light, kcalc_picture_fn picture)
{
    failures = checks = 0;
    picture_fn = picture;
    light_theme = light;
    kc_math_init();
    consts_install();
    test_machine();
    test_variables();
    test_window();
    kc_math_end();
    printf("kcalc selftest: %d checks, %d failed\n", checks, failures);
    return failures;
}
