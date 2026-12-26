/*
 * magnifier_test.c - runs the Magnifier's own tests: `magnifier
 * --selftest` (user/programs/magnifier/selftest.c): the zoom steps, what
 * is asked of the desktop and when, its answers, agents refused turning
 * the lens on, the settings, and the golden images. Exit code 0 = every
 * check passed. The desktop's side - who may show the lens, and the lens
 * on the real screen - is tested in desktop_magnifier_test.c.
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

KTEST(the_magnifier_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("magnifier", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("magnifier", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("magnifier", "--selftest"), 0);
}

KTEST(the_magnifier_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("magnifier", "--no-such-option"), 2);
    KCHECK_EQ(RUN("magnifier", "extra"), 2);
}
