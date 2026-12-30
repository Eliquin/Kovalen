/*
 * main.c - KCalculator (app.h): the window, or
 * `kcalc --selftest [--golden-out DIR]`.
 *
 * The window opens in the view used last, at that view's size: the Basic
 * view at the Calculator's 336 x 540 points, the Scientific view at a
 * portrait 440 x 740 (wider windows turn it to landscape).
 */
#include "app.h"
#include "consts.h"
#include "selftest.h"
#include "golden.h"
#include "wm/wm.h"

#include <stdio.h>
#include <string.h>

static int check_picture(const char *name, const struct gfx_surface *s, uint64_t expected)
{
    return golden_check("kcalc", name, s, expected) < 0 ? -1 : 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: kcalc [--selftest [--golden-out DIR]]\n");
    return 2;
}

static int setup(kui_app *app, void *user)
{
    (void)user;
    return kc_app_setup(kui_app_ui(app));
}

int main(int argc, char **argv)
{
    bool selftest = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 && !selftest)
            selftest = true;
        else if (!selftest || !golden_option(argc, argv, &i))
            return usage();
    }
    if (selftest)
        return kcalc_selftest(kui_system_theme(false), check_picture) == 0 ? 0 : 1;

    kc_math_init();
    consts_install();
    static struct kc_app state;
    kc_app_init(&state, wm_standalone(), false);
    kc_prefs_load(&state);
    bool sci = state.view == KC_VIEW_SCIENTIFIC;
    struct kui_app_def def = {
        .size = sizeof def, .title = "KCalculator", .icon = "kcalc",
        .width = sci ? 440 : 336, .height = sci ? 740 : 540, .resizable = true,
        .state = &state, .view = kc_view, .update = kc_update, .keys_msg = MSG_KEYS,
        .setup = setup,
    };
    int r = kui_run_app(&def);
    state.kept_state = 0;               /* the expressions saved once more */
    kc_keep_now(&state);                /* saves the settings too */
    kc_app_end(&state);
    kc_math_end();
    if (r < 0) {
        printf("kcalc: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}
