/*
 * main.c - the C app template (TK8b; docs/APPS-SDK.md "Apps in C on
 * Kovalen UI"): the smallest whole Kovalen UI app. Copy the folder and
 * change it.
 *
 * The app is three things (docs/TOOLKIT.md section 7): its STATE (a
 * struct), its VIEW (a function that describes the window from the state,
 * every frame; kui works out what changed) and its UPDATE (a function
 * that changes the state for each message: a press, typing, a timer).
 *
 * `c-template --selftest [--golden-out DIR]` checks it without a window:
 * the presses, the meaning tree (what a screen reader or an agent sees)
 * and a reference picture (golden.h). Kovalen's app test runs it after
 * installing the package (docs/APPS-SDK.md section 3).
 */
#include "kui/kui.h"
#include "golden.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------ the app -- */

enum { MSG_PRESS = 1, MSG_RESET };

struct state {
    int presses;
};

static void view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct state *s = state;
    kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW, .pad = KUI_EDGES(24),
               .gap = 16, .align_x = KUI_CENTER, .align_y = KUI_CENTER) {
        kui_text(ui, "Hello from Kovalen UI", KUI_KEY("title"), .font = KUI_FONT(KUI_F_TITLE));
        kui_textf(ui, KUI_P(KUI_KEY("count"), .color = KUI_TOKEN(KUI_C_TEXT_2)),
                  s->presses == 1 ? "Pressed %d time" : "Pressed %d times", s->presses);
        kui_row(ui, KUI_KEY("buttons"), .gap = 8) {
            kui_button(ui, "Press me", KUI_KEY("press"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = MSG_PRESS, .shortcut = KUI_SHORTCUT(0, KUI_KEY_SPACE));
            kui_button(ui, "Reset", KUI_KEY("reset"), .msg = MSG_RESET,
                       .flags = s->presses == 0 ? KUI_DISABLED : 0);
        }
    }
}

static void update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct state *s = state;
    if (m->msg == MSG_PRESS && s->presses < 1000000)
        s->presses++;
    else if (m->msg == MSG_RESET)
        s->presses = 0;
}

static struct kui_app_def definition(struct state *s)
{
    return (struct kui_app_def){ .size = sizeof(struct kui_app_def), .title = "C Template",
                                 .width = 400, .height = 260, .resizable = true, .state = s,
                                 .view = view, .update = update };
}

/* ------------------------------------------------------- the self-test -- */

/* The window after two presses (looked at with --golden-out before the
 * number is changed). */
#define GOLDEN_PRESSED 0xe9e0145ac5eab9acull

static int failures;

#define CHECK(cond) do {                                                       \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            printf("c-template selftest FAILED, line %d: %s\n", __LINE__, #cond); \
        }                                                                      \
    } while (0)

static kui_id button(const char *key)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    id = kui_child_id(kui_child_id(id, kui_key("main")), kui_key("buttons"));
    return kui_child_id(id, kui_key(key));
}

static int selftest(void)
{
    static struct state s;
    struct kui_app_def def = definition(&s);
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0);
    if (app == NULL)
        return 1;
    kui_ui *ui = kui_app_ui(app);
    struct kui_event none = { .size = sizeof none };
    uint64_t now = 1000;
    CHECK(kui_app_frame(app, 400, 260) == 0);
    /* Reset is disabled until something was pressed */
    CHECK(kui_act(ui, button("reset"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == -EPERM);
    for (int i = 0; i < 2; i++) {
        CHECK(kui_act(ui, button("press"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
        kui_app_event(app, &none);
        kui_app_tick(app, now += 10);
        kui_app_frame(app, 400, 260);
    }
    CHECK(s.presses == 2);
    /* what a screen reader or an agent reads */
    static char meaning[4096];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Pressed 2 times") != NULL);

    struct gfx_surface pic;
    static uint32_t pixels[400 * 260];
    CHECK(gfx_surface_init(&pic, pixels, 400, 260, 400));
    kui_paint(ui, &pic, true);
    if (golden_check("c-template", "pressed", &pic, GOLDEN_PRESSED) < 0)
        failures++;

    /* Space presses it too (its shortcut) */
    struct kui_event space = { .size = sizeof space, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_SPACE,
                               .time_ms = now };
    kui_app_event(app, &space);
    kui_app_tick(app, now += 10);
    CHECK(s.presses == 3);
    kui_app_destroy(app);
    printf("c-template selftest: %d failed\n", failures);
    return failures;
}

/* --------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    bool test = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 && !test)
            test = true;
        else if (!test || !golden_option(argc, argv, &i)) {
            fprintf(stderr, "usage: c-template [--selftest [--golden-out DIR]]\n");
            return 2;
        }
    }
    if (test)
        return selftest() == 0 ? 0 : 1;
    static struct state s;
    struct kui_app_def def = definition(&s);
    int r = kui_run_app(&def);
    if (r < 0) {
        fprintf(stderr, "c-template: the window couldn't open (error %d)\n", -r);
        return 1;
    }
    return r;
}
