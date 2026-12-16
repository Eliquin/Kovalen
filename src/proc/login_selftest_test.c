/*
 * login_selftest_test.c - runs the login screen's own tests: `login
 * --selftest` (user/programs/login/selftest.c): the randomness line's
 * rules (shown only while the random generator is not ready), the
 * kernel's HWINFO_RANDOM answer as the screen reads it, and the line's
 * golden image. The exit code is the number of failed checks.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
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
