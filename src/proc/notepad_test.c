/*
 * notepad_test.c - runs Notepad's own self-test as part of the kernel tests.
 *
 * Notepad (user/programs/notepad) keeps its editing core - the gap buffer
 * and line index, the document with undo, loading and the safe save - in
 * files that don't draw anything, and `notepad --selftest` checks all of
 * it from inside user mode: thousands of random edits against a reference,
 * line endings round-tripping byte for byte, a save failing at each step
 * without harming the old file, out of memory at every allocation...
 * (see user/programs/notepad/selftest.c for the full list).
 *
 * Here we only start it and check that it ends with exit code 0. It also
 * checks, for free, that the program loads at all: an ELF that fails to
 * start would give a spawn error instead.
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

KTEST(notepad_program_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("notepad", &image, &size));
}

KTEST(notepad_editing_core_passes_its_self_test)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("notepad", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("notepad", "--selftest"), 0);
}
