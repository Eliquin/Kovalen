/*
 * vkeyboard_test.c - runs the Virtual Keyboard's own tests: `vkeyboard
 * --selftest` (user/programs/vkeyboard/selftest.c): its geometry against
 * the toolkit's layout, clicks, sticky keys, hover to type and key repeat
 * timing, dock and number pad, settings, agents refused, and its golden
 * images. Exit code 0 = every check passed. The desktop's side - the gate
 * that decides whether a key is typed - is tested in
 * desktop_vkeyboard_test.c.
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

KTEST(the_virtual_keyboard_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("vkeyboard", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("vkeyboard", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("vkeyboard", "--selftest"), 0);
}

KTEST(the_virtual_keyboard_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("vkeyboard", "--no-such-option"), 2);
}
