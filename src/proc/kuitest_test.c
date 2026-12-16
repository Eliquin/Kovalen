/*
 * kuitest_test.c - runs Kovalen UI's on-Kovalen check: `kuitest
 * --selftest` (user/programs/kuitest.c).
 *
 * kuitest reads the shipped themes from /res/themes, draws the toolkit's
 * sample window in the dark and light themes at 100% and 150% with the
 * fonts from /res/fonts, and compares each picture with the reference
 * hash the host test (tests/host/kui_core_test.c) checks too: the same
 * pixels must come from the toolkit built for Kovalen as from the build
 * machine. It reports through its exit code: 0 = every check passed, else
 * the number of failed checks (each printed).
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

KTEST(the_toolkit_draws_its_sample_as_on_the_host)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kuitest", &image, &size));
    /* With the host disk there, the pictures are saved for a person to see
     * (tests/run-tests.sh copies them to build/golden). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("kuitest", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("kuitest", "--selftest"), 0);
}

KTEST(the_toolkit_test_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("kuitest", "--no-such-option"), 2);
}
