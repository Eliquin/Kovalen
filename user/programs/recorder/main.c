/*
 * main.c - the Recorder: record from the microphone, play it back, keep
 * the recordings (recorder.h has the picture, the pieces and the rules).
 *
 *   recorder               open the window
 *   recorder FILE.wav      open the window with that file chosen
 *   recorder --selftest [--golden-out FOLDER]
 *                          test everything without a window or a
 *                          microphone (a fake one); exit code 0 = passed
 *
 * The recordings live in ~/Recordings (made when missing). Where there
 * is no home (root's shell, a session without one) they wait for Save as.
 */
#include "recorder.h"
#include "golden.h"

/* ~/Recordings for the account running us; "" when there is no home. */
static void recordings_folder(char *out, size_t size)
{
    out[0] = '\0';
    struct account_entry me;
    if (identity(&me) < 0)
        return;
    me.name[sizeof me.name - 1] = '\0';
    if (me.name[0] == '\0' || strchr(me.name, '/') != NULL)
        return;
    char home[FILE_PATH_MAX];
    if (snprintf(home, sizeof home, "/home/%s", me.name) >= sizeof home)
        return;
    struct file_info info;
    if (file_stat(home, &info) < 0 || info.type != FILE_TYPE_DIR)
        return;
    if (snprintf(out, size, "%s/Recordings", home) >= size)
        out[0] = '\0';
}

static int setup(kui_app *app, void *user)
{
    struct recorder *r = user;
    r->app = app;
    int t = kui_timer_start(app, MSG_TICK, RECORDER_TICK_MS, true);
    if (t < 0)
        return t;
    r->timer = t;
    return 0;
}

static void usage(void)
{
    printf("usage: recorder [FILE.wav | --selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return rec_selftest();
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        usage();
        return 2;
    }
    static struct recorder r;
    char folder[FILE_PATH_MAX];
    recordings_folder(folder, sizeof folder);
    rec_init(&r, &rec_real_io, folder);
    if (argc == 2) {
        int h = file_open(argv[1], FILE_READ);
        if (h < 0)
            rec_notice(&r, true, "%s can't be opened: %s.", argv[1], error_name(h));
        else {
            int err = rec_load_file(&r, h, argv[1]);
            if (err < 0)
                handle_close(h);        /* on success the sound keeps it */
            if (err < 0 && err != -EINVAL)
                rec_notice(&r, true, "%s can't be opened: %s.", argv[1], error_name(err));
        }
    }
    struct kui_app_def def = {
        .size = sizeof def, .title = "Recorder", .icon = "recorder", .width = 820,
        .height = 520, .resizable = true, .state = &r, .view = rec_view, .update = rec_update,
        .user = &r, .keys_msg = MSG_KEYS, .setup = setup, .close_msg = MSG_CLOSE,
        .choices_msg = MSG_CHOICES,
    };
    int code = kui_run_app(&def);
    rec_free(&r);
    if (code < 0) {
        printf("recorder: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}
