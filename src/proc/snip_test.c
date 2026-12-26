/*
 * snip_test.c - runs Snip's own tests: `snip --selftest`
 * (user/programs/snip/selftest.c): the way and delay, what is asked of
 * the desktop, its answers, Copy (the clipboard, and a whole screen too
 * big for it), the PNG Save writes, agents refused New, the settings and
 * the golden images. Exit code 0 = every check passed. The desktop's
 * side - who may snip, and the capture on the real screen - is tested in
 * desktop_snip_test.c.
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

KTEST(snip_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("snip", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("snip", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("snip", "--selftest"), 0);
}

KTEST(snip_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("snip", "--no-such-option"), 2);
    KCHECK_EQ(RUN("snip", "--new", "extra"), 2);
}
