/*
 * avtest_test.c - FFmpeg's libraries and dav1d, built unchanged with
 * Kovalen's musl, decode real films' formats in Kovalen (docs/MUSL.md
 * section 8.5).
 *
 * The clips are made on the build machine by its own ffmpeg
 * (tests/make-video-clips.py): one per container and codec, with sound
 * and subtitles, each with its reference listing - every decoded
 * picture, sound frame and subtitle as an MD5 - made by avtest built for
 * the build machine against the SAME FFmpeg and dav1d. tests/run-tests.sh
 * puts them on the host-made FAT32 disk:
 *     /disk/Kovalen/av       the clips, NAME.ref, NAME.cref, list.txt and
 *                            bench.mp4 (1080p H.264)
 *     /disk/Kovalen/avbad    the clips cut short and with bytes flipped
 *     /disk/Kovalen/avremoved files in the formats removed on purpose
 *                            (K1164): RealMedia, H.261, Cinepak, ...
 * Without them (no ffmpeg on the build machine) the tests say so and pass.
 *
 * The checks run inside avtest (user/musl/tests/avtest.c), which says
 * "avtest: all checks passed"; the kernel's part is that it runs, with
 * its threads, to the end - and that damaged files end no one but the
 * avtest that read them.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define AV_DIR      "/disk/Kovalen/av"
#define AV_BAD_DIR  "/disk/Kovalen/avbad"
#define AV_REMOVED_DIR "/disk/Kovalen/avremoved"
#define AV_OUT      "/tmp/avtest.out"

static bool have_clips(void)
{
    struct file_info info;
    if (vfs_stat(AV_DIR "/list.txt", &info) == 0)
        return true;
    kprintf("avtest: no clips on the test disk (no ffmpeg on the build machine?): skipped\n");
    return false;
}

/* Run avtest with `argv` as root, its output in AV_OUT, for at most
 * `seconds`. Its exit code (-99999: killed at the limit). */
static int run_avtest(const char *const *argv, size_t argc, uint32_t seconds)
{
    struct vfs_file *log = NULL;
    struct spawn_std std = { 0 };
    int err = vfs_open(AV_OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred root = CRED_ROOT;      /* the host disk's Kovalen folder is root's */
    struct process *p;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    if (err < 0)
        return err;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms((uint64_t)seconds * 1000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

static const char *find_text(const char *text, size_t size, const char *needle)
{
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= size; i++)
        if (memcmp(text + i, needle, n) == 0)
            return text + i;
    return NULL;
}

/* Show what avtest printed: all of it when it failed, else its last
 * `tail` lines (its summary). Whether it exited 0 and passed. */
static bool avtest_passed(int code, bool show_all, int tail)
{
    void *data = NULL;
    size_t size = 0;
    vfs_read_whole(AV_OUT, 1 << 20, &data, &size);
    const char *text = data != NULL ? data : "";
    bool passed = code == 0 && find_text(text, size, "avtest: all checks passed\n") != NULL;
    size_t from = 0;
    if (passed && !show_all) {
        from = size;
        for (int lines = 0; from > 0 && lines <= tail; from--)
            if (text[from - 1] == '\n')
                lines++;
    }
    if (!passed)
        kprintf("avtest (exit %d) said:\n", code);
    char chunk[257];
    for (size_t at = from; at < size; at += 256) {
        size_t n = size - at < 256 ? size - at : 256;
        memcpy(chunk, text + at, n);
        chunk[n] = 0;
        kprintf("%s", chunk);
    }
    kfree(data);
    vfs_unlink(AV_OUT);
    return passed;
}

/* Every clip decodes as on the build machine: pictures (H.264, HEVC, VP8,
 * VP9, AV1 through dav1d, MPEG-4, MS-MPEG-4 v3, MPEG-2, MPEG-1, Theora,
 * MJPEG; 8 and 10 bits) to the bit through libswscale, sound through
 * libswresample (integer decoders to the bit, float ones within rounding
 * and to the bit in plain C), subtitles' text and times - from MKV, MP4,
 * AVI, MPEG-TS, MPEG-PS, Ogg, FLV, WebM, WAV, ASF and raw streams, with
 * every decoder's threads. */
KTEST(ffmpeg_and_dav1d_decode_every_clip_as_on_the_build_machine)
{
    if (!have_clips())
        return;
    const char *argv[] = { "avtest", "--verify", AV_DIR };
    int code = run_avtest(argv, 3, 600);
    KCHECK(avtest_passed(code, false, 2));
}

/* Damaged files - each clip cut short, and with bytes flipped - end the
 * avtest that reads them by themselves, with exit 0 or 1: no crash, no
 * hang, and nothing else touched (this test, and the kernel, go on). */
KTEST(ffmpeg_ends_cleanly_on_damaged_clips)
{
    if (!have_clips())
        return;
    const char *argv[] = { "avtest", "--hostile", AV_BAD_DIR };
    int code = run_avtest(argv, 3, 900);
    KCHECK(avtest_passed(code, false, 2));
}

/* Files in the formats Kovalen's FFmpeg leaves out on purpose (K1164,
 * user/include/av_removed.h) are refused with a sentence that names the
 * format and the rule, never with FFmpeg's generic words ("Invalid data
 * found when processing input", "no decoder"): a container FFmpeg can no
 * longer open (RealMedia, raw H.261) is recognised by its first bytes; a
 * removed decoder in a kept container (Cinepak, MS-MPEG-4 v2 in AVI) is
 * named by its stream, and with nothing else to decode the file is
 * refused (exit 1); beside a stream that still plays (SVQ1 with PCM sound
 * in MOV) its own line says why and the rest decodes (exit 0). With the
 * old decoders built in again these files would decode, and the test
 * fails too. */
static const struct removed_case {
    const char *name;
    const char *format;     /* the sentence's first words */
    int exit_code;
    const char *where;      /* what comes just before the sentence */
} removed_cases[] = {
    { "rv20-ra144.rm", "RealMedia video", 1, "avtest: " AV_REMOVED_DIR "/rv20-ra144.rm: " },
    { "h261.h261", "H.261 video", 1, "avtest: " AV_REMOVED_DIR "/h261.h261: " },
    { "cinepak.avi", "Cinepak video", 1, "avtest: " AV_REMOVED_DIR "/cinepak.avi: " },
    { "msmpeg4v2.avi", "MS-MPEG-4 v2 video", 1, "avtest: " AV_REMOVED_DIR "/msmpeg4v2.avi: " },
    { "svq1-pcm.mov", "Sorenson video", 0, " video svq1: " },
};

KTEST(ffmpeg_refuses_removed_formats_by_name)
{
    if (!have_clips())
        return;
    unsigned present = 0;
    for (size_t i = 0; i < sizeof removed_cases / sizeof removed_cases[0]; i++) {
        const struct removed_case *c = &removed_cases[i];
        char path[128];
        ksnprintf(path, sizeof path, "%s/%s", AV_REMOVED_DIR, c->name);
        struct file_info info;
        if (vfs_stat(path, &info) < 0) {
            kprintf("avtest: %s not on the test disk (the build machine's ffmpeg "
                    "could not make it: build/video-clips/report.txt)\n", path);
            continue;
        }
        present++;
        const char *argv[] = { "avtest", path };
        int code = run_avtest(argv, 2, 120);
        void *data = NULL;
        size_t size = 0;
        vfs_read_whole(AV_OUT, 1 << 20, &data, &size);
        const char *text = data != NULL ? data : "";
        char want[192];
        ksnprintf(want, sizeof want, "%s%s is not supported: its decoders were removed "
                  "for security\n", c->where, c->format);
        bool named = find_text(text, size, want) != NULL;
        if (!named || code != c->exit_code) {
            kprintf("avtest %s: exit %d (want %d); wanted the line \"%s\"; it said:\n",
                    c->name, code, c->exit_code, want);
            char shown[1024] = { 0 };
            memcpy(shown, text, size < sizeof shown - 1 ? size : sizeof shown - 1);
            kprintf("%s\n", shown);
        }
        kfree(data);
        vfs_unlink(AV_OUT);
        KCHECK(named);
        KCHECK_EQ(code, c->exit_code);
    }
    if (present == 0)
        KSKIP("no files in removed formats on the test disk (" AV_REMOVED_DIR ")");
}

/* The benchmark runs: 1080p H.264 decoded once through, then again
 * converted to BGRA. Under QEMU without KVM the speed means nothing;
 * on hardware, avtest --bench is what to run. */
KTEST(avtest_bench_decodes_1080p)
{
    struct file_info info;
    if (!have_clips() || vfs_stat(AV_DIR "/bench.mp4", &info) < 0)
        return;
    const char *argv[] = { "avtest", "--bench", AV_DIR "/bench.mp4", "0" };
    int code = run_avtest(argv, 4, 600);
    void *data = NULL;
    size_t size = 0;
    vfs_read_whole(AV_OUT, 1 << 16, &data, &size);
    const char *text = data != NULL ? data : "";
    char shown[1024] = { 0 };
    memcpy(shown, text, size < sizeof shown - 1 ? size : sizeof shown - 1);
    kprintf("%s", shown);
    KCHECK_EQ(code, 0);
    /* 2 s at 25 pictures/s: 50 pictures each way. */
    KCHECK(find_text(text, size, "    50 pictures in") != NULL);
    KCHECK(find_text(text, size, "decode + BGRA:") != NULL);
    kfree(data);
    vfs_unlink(AV_OUT);
}
