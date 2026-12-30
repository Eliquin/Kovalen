/*
 * kcalc_test.c - runs KCalculator's own tests: `kcalc --selftest`
 * (user/musl/kcalc/selftest.c).
 *
 * KCalculator is a musl program with LibBF inside. Its self-test drives
 * the Scientific machine key by key, then its whole window headless -
 * both views, pressed through the meaning tree by a person and by an
 * agent, the pop-ups - and checks the reference pictures (Basic and
 * Scientific; dark, light and high contrast; portrait and landscape;
 * SHIFT on) against golden.h's hashes, which are the same on the build
 * machine (tests/host/kcalc_test.c). It reports through its exit code: 0
 * = every check passed, else 1 (each failure is printed with its line).
 *
 * Running it here also tests what the host build can't: LibBF's 64-bit
 * limb arithmetic and the bridge's maths library (musl's libm) in a user
 * program on the real kernel, and the window's fonts as the ISO has them.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

#define GOLDEN_FOLDER "/disk/Kovalen Golden"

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

KTEST(kcalculator_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kcalc", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("kcalc", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("kcalc", "--selftest"), 0);
}

KTEST(kcalculator_refuses_unknown_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("kcalc", "--no-such-option"), 2);
    KCHECK_EQ(RUN("kcalc", "--selftest", "--selftest"), 2);
}
