/*
 * keepfiles - "Keep your files on this stick?"
 *
 *   keepfiles --login   at root's login (the desktop starts it): shows the
 *                       offer only if the kernel says to (DISK_KEEP_ASK),
 *                       with "Set up", "Not now" and "Don't ask again";
 *                       otherwise exits at once, without a window
 *   keepfiles           from Settings > Storage: the same, with "Cancel"
 *   keepfiles --selftest [--golden-out DIR]
 *                       every screen drawn headless (golden.h), and the
 *                       window driven against a made-up kernel: nothing
 *                       is asked of the real one
 *
 * keepfiles.h says what the window does and why it is the person's alone;
 * ui.c has the screens. This file is the command line, the kernel's four
 * calls and the window's run. What the stick can do is also machine-
 * readable without a window: `homes stick --json`.
 */
#include "keepfiles.h"
#include "golden.h"

static int real_info(struct disk_keep_info *out, bool at_login)
{
    return disk_keep_info(out, at_login);
}

static int real_choose(uint32_t choice)
{
    return disk_keep_choose(choice);
}

static int real_start(struct disk_keep_request *req)
{
    return disk_keep_start(req);
}

static int real_status(struct disk_keep_status *out)
{
    return disk_keep_status(out);
}

static const struct kf_backend kernel = {
    .info = real_info, .choose = real_choose, .start = real_start, .status = real_status,
};

static int usage(void)
{
    printf("usage: keepfiles [--login | --selftest [--golden-out DIR]]\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i))
                return usage();
        return kf_selftest();
    }
    memset(&kf, 0, sizeof kf);
    kf.be = &kernel;
    kf.login = argc == 2 && strcmp(argv[1], "--login") == 0;
    if (argc > 2 || (argc == 2 && !kf.login))
        return usage();
    struct account_entry me;
    if (identity(&me) < 0 || me.uid != 0) {
        printf("keepfiles: only root can set this up (try it as root, or 'sudo homes "
               "stick')\n");
        return 1;
    }
    int err = kf.be->info(&kf.info, kf.login);
    if (err < 0) {
        printf("keepfiles: the kernel can't say what the stick can do: %s\n", error_name(err));
        return 1;
    }
    if (kf.login && !(kf.info.flags & DISK_KEEP_ASK))
        return 0;                       /* nothing to offer now: no window */
    kf.size = kf.info.free_sectors;

    /* A setup that finished after its window was closed: its recovery key
     * still waits in the kernel, handed over once - show it now. */
    struct disk_keep_status done;
    if (!(kf.info.flags & DISK_KEEP_RUNNING) && kf.be->status(&done) == 0 &&
        done.state == DISK_KEEP_FINISHED && done.recovery_key[0] != '\0') {
        kf.status = done;
        kf_wipe(kf.status.recovery_key, sizeof kf.status.recovery_key);
        strlcpy(kf.key, done.recovery_key, sizeof kf.key);
        kf.key_version = 1;
    }
    kf_wipe(&done, sizeof done);
    kf_first_screen();
    if (kf.screen == KF_ASK)
        program_log(LOG_INFO, "Keep files: the window asks (%s)",
                    kf.login ? "at root's login" : "from Settings");
    else if (kf.screen == KF_KEY)
        program_log(LOG_INFO, "Keep files: the window shows the recovery key%s", "");

    struct kui_app_def def = kf_app_def();
    int r = kui_run_app(&def);
    kf.kui = NULL;
    kf_wipe(kf.password, sizeof kf.password);
    kf_wipe(kf.key, sizeof kf.key);
    if (r < 0) {
        printf("keepfiles: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}
