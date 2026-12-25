/*
 * main.c - Snip: take a picture of a part of the screen, copy it, save it
 * (snip.h has the picture, the pieces and the rules).
 *
 *   snip                   open the window
 *   snip --new             open it and take a snip at once (Super+Shift+S)
 *   snip --selftest [--golden-out FOLDER]
 *                          test everything without a window or a desktop;
 *                          exit code 0 = passed
 */
#include "snip.h"
#include "golden.h"

static bool take_now;

static int setup(kui_app *app, void *user)
{
    struct snip *s = user;
    s->app = app;
    int err = kui_snipper(app, MSG_SNIP);
    if (err < 0)
        return err;
    /* --new: Super+Shift+S, the person's own key, started us to snip. */
    if (take_now)
        (void)snip_ask(s);
    return 0;
}

static void usage(void)
{
    printf("usage: snip [--new | --selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return snip_selftest();
    }
    if (argc == 2 && strcmp(argv[1], "--new") == 0)
        take_now = true;
    else if (argc > 1) {
        usage();
        return 2;
    }
    static struct snip s;
    struct settings *prefs = settings_open("snip");     /* NULL: the defaults */
    snip_init(&s, prefs);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Snip", .icon = "snip", .width = SNIP_WIDTH,
        .height = SNIP_HEIGHT, .resizable = true, .state = &s, .view = snip_view,
        .update = snip_update, .user = &s, .keys_msg = MSG_KEYS, .setup = setup,
        .choices_msg = MSG_CHOICES, .summon_msg = MSG_SUMMON,
    };
    int code = kui_run_app(&def);
    int err = snip_save_settings(&s, prefs);
    if (err < 0)
        printf("snip: the way and delay weren't kept: %s\n", error_name(err));
    settings_close(prefs);
    snip_free(&s);
    if (code < 0) {
        printf("snip: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}
