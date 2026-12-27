/*
 * transfers_app_test.c - runs the Transfers window's own tests:
 * `transfers --selftest` (TR3; docs/TRANSFERS.md section 13).
 *
 * The window (user/programs/transfers/) talks to transferk through a
 * small table of calls; its self-test puts a fake service behind them and
 * checks the words, the model (sections, the chosen job followed, the
 * rows in sight, a lost service), every per-file button pressed as the
 * person (Stop, Skip, Last, Undo, Retry, "for all") and refused for an
 * agent, and its golden pictures (dark, light, 150%, high contrast, the
 * set-aside filter, no service). Exit code 0: every check passed. Here it
 * runs in user mode on the real kernel and toolkit. transferk itself is
 * tested by transfer_service_test.c and the host checks.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

#define GOLDEN_FOLDER "/disk/Kovalen Golden"

/* Start a program (from the kernel) and wait for its exit code, or the
 * spawn error. */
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

KTEST(the_transfers_window_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("transfers", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("transfers", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("transfers", "--selftest"), 0);
}

KTEST(the_transfers_window_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("transfers", "--no-such-option"), 2);
    KCHECK_EQ(RUN("transfers", "a", "b"), 2);
}
