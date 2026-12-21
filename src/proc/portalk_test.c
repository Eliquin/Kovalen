/*
 * portalk_test.c - runs the system file chooser's own tests:
 * `portalk --selftest` (user/programs/portalk/selftest.c; TK5a).
 *
 * The chooser walks a scratch folder in /tmp with the person's rights,
 * as it does on the desktop, and draws its reference pictures headless.
 * The protocol side (the desktop's tickets and relays) is tested by
 * wmtest's raw part on a running desktop
 * (desktop_serves_windows_and_survives_bad_programs).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

#define GOLDEN_FOLDER "/disk/Kovalen Golden"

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

KTEST(the_file_chooser_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("portalk", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("portalk", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("portalk", "--selftest"), 0);
}

KTEST(the_file_chooser_refuses_to_start_without_the_desktop_arguments)
{
    /* Usage errors (exit code 2): no window is opened for them. */
    KCHECK_EQ(RUN("portalk"), 2);
    KCHECK_EQ(RUN("portalk", "choose"), 2);
    KCHECK_EQ(RUN("portalk", "choose", "0", "1", "who", "prog", "", "", ""), 2);
    KCHECK_EQ(RUN("portalk", "choose", "5", "9", "who", "prog", "", "", ""), 2);
    KCHECK_EQ(RUN("portalk", "choose", "x5", "1", "who", "prog", "", "", ""), 2);
    KCHECK_EQ(RUN("portalk", "choose", "99999999999", "1", "who", "prog", "", "", ""), 2);
}
