/*
 * calc_test.c - runs the Calculator's own tests: `calc --selftest`.
 *
 * The calculator (user/programs/calc/) keeps its engine - the key state
 * machine, the exact number formatting and parsing, the decimal
 * arithmetic - apart from its window, and checks all of it against the
 * exact strings a user must see when started with --selftest. Like
 * fputest and friends (proc_test.c), it reports through its exit code:
 * 0 = every check passed, else the number of failed checks (each one is
 * printed with what was expected and what came out).
 *
 * Running it from here, in user mode on the real kernel, also tests what
 * a host build could not: floating point and SSE in a user program, and
 * the user library's string functions that the engine uses.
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

KTEST(the_calculator_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("calc", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("calc", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("calc", "--selftest"), 0);
}

KTEST(the_calculator_refuses_unknown_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("calc", "--no-such-option"), 2);
}
