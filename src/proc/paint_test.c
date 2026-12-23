/*
 * paint_test.c - runs Paint's own self-test as part of the kernel tests.
 *
 * Paint (user/programs/paint) keeps its picture core - the picture and
 * its size changes, the tile-based undo history, the drawing functions
 * and the flood fill, the selection, the colour conversions, BMP files
 * and the safe save - in files that draw no user interface, and
 * `paint --selftest` checks all of it from inside user mode: the flood
 * fill against a reference on random pictures, undo and redo of strokes,
 * crops and resizes, the zoom coordinate maps at every zoom, BMP round
 * trips, a save failing at each step, out of memory at every allocation,
 * the speed of drawing a big picture, and the window on Kovalen UI driven
 * headless - by keys, clicks and agents - with its golden pictures (see
 * user/programs/paint/selftest.c for the full list).
 *
 * Here we only start it and check its exit code. It also checks, for
 * free, that the program loads at all: an ELF that fails to start would
 * give a spawn error instead.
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

KTEST(paint_program_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("paint", &image, &size));
}

KTEST(paint_picture_core_passes_its_self_test)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("paint", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("paint", "--selftest"), 0);
}

KTEST(paint_refuses_unknown_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("paint", "--no-such-option"), 2);
    KCHECK_EQ(RUN("paint", "a.bmp", "b.bmp"), 2);
}
