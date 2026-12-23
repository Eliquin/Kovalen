/*
 * settings_app_test.c - runs the Settings app's own tests:
 * `settings --selftest`.
 *
 * The Settings app (user/programs/settings/) keeps its computation - the
 * search and its ranking, calendar maths, sizes and durations, network
 * numbers and the connection test's verdict, slider scales, wallpaper
 * geometry, and reading a shell's prompts and answers - in model.c,
 * apart from its window, and checks it when started with --selftest,
 * along with the rules it shares with the desktop (desktop_prefs.h) and
 * that every page draws the anchors its search keywords name. Like the other
 * apps' self-tests it reports through its exit code: 0 = every check
 * passed, else the number of failed checks (each one is printed).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error (which are all > -100). */
static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

KTEST(the_settings_app_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("settings", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("settings", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("settings", "--selftest"), 0);
}

KTEST(the_settings_app_refuses_unknown_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("settings", "--no-such-option"), 2);
    KCHECK_EQ(RUN("settings", "appearance", "extra"), 2);
}
