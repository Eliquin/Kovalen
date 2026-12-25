/*
 * login_selftest_test.c - runs the login screen's own tests: `login
 * --selftest` (user/programs/login/selftest.c): the randomness line's
 * rules (shown only while the random generator is not ready), the
 * kernel's HWINFO_RANDOM answer as the screen reads it, and the line's
 * golden image; the first stage (25 December 2026): its golden images,
 * and the screen itself driven without a window - its keys, clicks,
 * Tab order, meaning tree, corner menus, the time-out and the sign-in.
 * The exit code is the number of failed checks.
 *
 * It runs twice: as root, and as `nobody` - who the login screen really
 * is - where the kernel refuses the layout switch and the power actions
 * (the screen must say so, and nothing may happen).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/accounts.h"
#include "test/ktest.h"

static int run(const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(argv[0], argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

KTEST(the_login_screen_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("login", &image, &size));
    const char *argv[] = { "login", "--selftest" };
    KCHECK_EQ(run(argv, 2), 0);
    /* Anything else is a usage error, and opens no screen. */
    const char *bad[] = { "login", "--no-such-option" };
    KCHECK_EQ(run(bad, 2), 2);
}

KTEST(the_login_screen_passes_its_selftest_as_nobody)
{
    /* Not in the foreground, not root: the input rule refuses the layout,
     * initk (or the kernel without it) the power actions. */
    const char *argv[] = { "login", "--selftest" };
    struct cred nobody = CRED_NOBODY;
    struct process *p;
    KCHECK_EQ(process_spawn_as("login", argv, 2, NULL, "/", 0, &nobody, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
}
