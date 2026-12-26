/*
 * main.c - Magnifier: a lens around the pointer that shows what is under
 * it larger (magnifier.h has the picture, the pieces and the rules).
 *
 *   magnifier              open the window; the lens comes on
 *   magnifier --selftest [--golden-out FOLDER]
 *                          test everything without a window or a desktop;
 *                          exit code 0 = passed
 */
#include "magnifier.h"
#include "golden.h"

static struct settings *prefs;

static int setup(kui_app *app, void *user)
{
    struct mag *m = user;
    m->app = app;
    int err = kui_magnifier(app, MSG_LENS);
    if (err < 0)
        return err;
    mag_ask(m);                         /* the lens on, as the person opened it */
    return 0;
}

static void usage(void)
{
    printf("usage: magnifier [--selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return mag_selftest();
    }
    if (argc > 1) {
        usage();
        return 2;
    }
    static struct mag m;
    prefs = settings_open("magnifier");     /* NULL: the defaults, nothing kept */
    mag_init(&m, prefs);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Magnifier", .icon = "magnifier", .width = MAG_WIDTH,
        .height = MAG_HEIGHT, .resizable = false, .state = &m, .view = mag_view,
        .update = mag_update, .user = &m, .keys_msg = MSG_KEYS, .setup = setup,
        .close_msg = MSG_CLOSE, .choices_msg = MSG_CHOICES,
    };
    int code = kui_run_app(&def);
    /* The lens goes with the program (the desktop sees to it); the sizes
     * and zoom are kept for next time. */
    int err = mag_save(&m, prefs);
    if (err < 0)
        printf("magnifier: the lens's size wasn't kept: %s\n", error_name(err));
    settings_close(prefs);
    if (code < 0) {
        printf("magnifier: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}
