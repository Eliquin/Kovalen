/*
 * cameraapp_test.c - runs the Camera app's own tests: `cameraapp
 * --selftest`.
 *
 * The Camera app (user/programs/cameraapp/) keeps its work apart from the
 * camera: its self-test turns a fake camera on and off, asks and waits
 * for the person's answer, converts YUY2, NV12 and Motion JPEG pictures
 * (the JPEG without Huffman tables, as webcams send it) and checks their
 * colours, refuses picture records that lie about their size, words every
 * refusal, checks that an agent can turn the camera off but never on, and
 * draws its golden pictures (off, on in dark, light, high contrast and
 * 150%, no camera, denied). It reports through its exit code: 0 = every
 * check passed. Here it runs in user mode on the real kernel, with the
 * real toolkit.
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

KTEST(the_camera_app_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("cameraapp", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("cameraapp", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("cameraapp", "--selftest"), 0);
}

KTEST(the_camera_app_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("cameraapp", "--no-such-option"), 2);
    KCHECK_EQ(RUN("cameraapp", "extra"), 2);
}
