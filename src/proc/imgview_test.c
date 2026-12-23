/*
 * imgview_test.c - runs Photos' own self-test as part of the kernel tests.
 *
 * Photos (user/programs/imgview, a folder program) keeps everything that
 * is not drawing the window - the PNG, JPEG and GIF decoders it uses
 * from the gfx library, the zoom and pan arithmetic, the renderer, the
 * folder order, the cache plan, the shared-memory layout and the helper
 * processes that decode in the background - testable from user mode, and
 * `imgview --selftest` checks all of it: the decoders against reference
 * pixels, thousands of damaged files, out of memory at every allocation,
 * the 8 orientations drawn three ways, real helper processes decoding a
 * test folder, and decoding speed (see user/programs/imgview/selftest.c
 * for the full list).
 *
 * Here we only start it and check its exit code - plus the argument
 * handling, which must never open a window by mistake.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error (which are all > -100). The same
 * helper as in proc_test.c. */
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

KTEST(imgview_program_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("imgview", &image, &size));
}

KTEST(imgview_passes_its_self_test)
{
    /* With the host's disk, its golden pictures are saved there too
     * (user/include/golden.h): tests/run-tests.sh copies them out. */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("imgview", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("imgview", "--selftest"), 0);
}

KTEST(imgview_refuses_unknown_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("imgview", "--no-such-option"), 2);
    KCHECK_EQ(RUN("imgview", "a.png", "b.png"), 2);
}

KTEST(imgview_helper_without_a_window_exits)
{
    /* A decoding helper whose window doesn't exist stops at once. */
    KCHECK_EQ(RUN("imgview", "--worker", "no-such-port"), 1);
}
