/*
 * keepfiles_test.c - the "Keep your files on this stick?" window
 * (user/programs/keepfiles) checked without a screen: `keepfiles
 * --selftest` draws every screen headless from made-up facts - nothing is
 * asked of the kernel, no disk is touched - and checks the pictures
 * (user/include/golden.h). Here we start it and expect exit code 0; and a
 * wrong command line ends with exit code 2 before any window is opened.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "test/ktest.h"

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

KTEST(keepfiles_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("keepfiles", &image, &size));
    KCHECK(size > 64 && memcmp(image, "\x7f" "ELF", 4) == 0);
}

KTEST(keepfiles_selftest_passes)
{
    /* With the host disk there, its pictures are saved for a person to
     * see (tests/run-tests.sh copies them to build/golden). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("keepfiles", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("keepfiles", "--selftest"), 0);
}

KTEST(keepfiles_rejects_bad_arguments)
{
    KCHECK_EQ(RUN("keepfiles", "--no-such-option"), 2);
    KCHECK_EQ(RUN("keepfiles", "--login", "extra"), 2);
    KCHECK_EQ(RUN("keepfiles", "--selftest", "--golden-out"), 2);
}
