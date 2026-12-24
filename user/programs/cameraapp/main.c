/*
 * main.c - Camera: turn the camera on and off and see its picture
 * (cameraapp.h has the picture, the pieces and the rules).
 *
 *   cameraapp              open the window (the camera stays off until
 *                          the person turns it on)
 *   cameraapp --selftest [--golden-out FOLDER]
 *                          test everything without a window or a camera
 *                          (a fake one); exit code 0 = passed
 */
#include "cameraapp.h"
#include "golden.h"

static int setup(kui_app *app, void *user)
{
    struct camapp *c = user;
    c->app = app;
    int t = kui_timer_start(app, MSG_TICK, CAMAPP_TICK_MS, true);
    if (t < 0)
        return t;
    c->timer = t;
    return 0;
}

static void usage(void)
{
    printf("usage: cameraapp [--selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return camapp_selftest();
    }
    if (argc > 1) {
        usage();
        return 2;
    }
    static struct camapp c;
    camapp_init(&c, &camapp_real_io);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Camera", .icon = "cameraapp", .width = CAMAPP_WIDTH,
        .height = CAMAPP_HEIGHT, .resizable = true, .state = &c, .view = camapp_view,
        .update = camapp_update, .user = &c, .keys_msg = MSG_KEYS, .setup = setup,
        .close_msg = MSG_CLOSE, .choices_msg = MSG_CHOICES,
    };
    int code = kui_run_app(&def);
    camapp_free(&c);
    if (code < 0) {
        printf("cameraapp: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}
