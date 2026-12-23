/*
 * music_test.c - runs Music's own self-test as part of the kernel tests.
 *
 * Music (user/programs/music) keeps everything that has no window - the
 * WAV, FLAC and MP3 decoders, the tag readers, the resampler, the player
 * engine, the library and the queue - apart from its user interface, and
 * `music --selftest fast` checks all of it from user mode: FLAC bit for
 * bit against the signal it was made from, MP3 against ffmpeg's decoding
 * of the same files (embedded in the program), exact seeking, gapless
 * joins through the resampler, the engine against a pretend sound card,
 * a library scan and its cache in /tmp, a few thousand damaged files
 * (the "fast" part: fewer than the full run), and the decoding speed
 * (see user/programs/music/selftest.c for the full list), and the window's
 * reference pictures (scenes.c), hashed.
 *
 * Here we only start it and check its exit code. It also checks, for
 * free, that the program loads at all: an ELF that fails to start would
 * give a spawn error instead.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "test/ktest.h"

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

KTEST(music_program_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("music", &image, &size));
}

KTEST(music_core_passes_its_self_test)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("music", "--selftest", "fast", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("music", "--selftest", "fast"), 0);
}

KTEST(music_refuses_unknown_arguments)
{
    /* Usage errors (exit code 2), and no window is opened for them. */
    KCHECK_EQ(RUN("music", "--no-such-option"), 2);
    KCHECK_EQ(RUN("music", "--selftest", "slowly"), 2);
    KCHECK_EQ(RUN("music", "song.mp3", "--loud"), 2);
}
