/*
 * recorder_test.c - runs the Recorder's own tests: `recorder --selftest`.
 *
 * The Recorder (user/programs/recorder/) keeps its work apart from the
 * microphone: its self-test records from a fake microphone, saves real
 * files under /tmp and reads them back with its strict WAV reader, plays
 * to a fake speaker, renames and deletes, checks that an agent can't
 * start a recording, and draws its golden pictures (dark, light, 150%,
 * high contrast, recording). It reports through its exit code: 0 = every
 * check passed. Here it runs in user mode on the real kernel, with the
 * real file system and toolkit.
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

KTEST(the_recorder_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("recorder", &image, &size));
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("recorder", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("recorder", "--selftest"), 0);
}

KTEST(the_recorder_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("recorder", "--no-such-option"), 2);
    KCHECK_EQ(RUN("recorder", "a.wav", "b.wav"), 2);
}
