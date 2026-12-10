/*
 * video_test.c - the Video Player (user/musl/video): FFmpeg's libraries
 * and Kovalen's window, drawing and sound in one musl program.
 *
 *   video --selftest       the player's engine on the test disk's clips
 *                          (/disk/Kovalen/av, avbad: tests/make-video-clips.py,
 *                          tests/run-tests.sh), with its threads, queues,
 *                          sound stream and clock but no window: every
 *                          clip plays a second with its pictures in order,
 *                          seeks, ends; the subtitle tracks and an .srt
 *                          beside a clip are shown; the damaged clips end
 *                          by themselves. It prints "video selftest: all
 *                          checks passed". Without clips (no ffmpeg on the
 *                          build machine) only its subtitle checks run.
 *   video --selftest window FILE
 *                          on a real desktop: the player opens FILE in
 *                          full screen, plays, pauses after a second and
 *                          writes which pixel of the picture it drew where
 *                          (/tmp/video.shown); this test finds that pixel
 *                          on the screen (the framebuffer), then presses Q.
 *   video --help, and refusing a wrong command line.
 *   video --bench bench.mp4 0: once through, full screen on the desktop.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

#define AV_DIR      "/disk/Kovalen/av"
#define OUT         "/tmp/video-test.out"
#define SHOWN       "/tmp/video.shown"
#define CLIP        AV_DIR "/h264-aac-movtext.mp4"

/* Start argv as root with its output in OUT. */
static struct process *start(const char *const *argv, size_t argc)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return NULL;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred root = CRED_ROOT;       /* the host disk's Kovalen folder is root's */
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    return err < 0 ? NULL : p;
}

/* Wait for p, at most ms; its exit code (-99999: it hung and was ended). */
static int finish(struct process *p, uint64_t ms)
{
    if (p == NULL)
        return -1;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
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

/* OUT into the log: all of it, or its last `tail` lines. Whether it has
 * `needle`. */
static bool show_output(const char *who, const char *needle, int tail)
{
    void *data = NULL;
    size_t size = 0;
    vfs_read_whole(OUT, 1 << 20, &data, &size);
    const char *text = data != NULL ? data : "";
    bool found = needle == NULL || find_text(text, size, needle) != NULL;
    size_t from = 0;
    if (found && tail > 0) {
        from = size;
        for (int lines = 0; from > 0 && lines <= tail; from--)
            if (text[from - 1] == '\n')
                lines++;
    }
    kprintf("%s said:\n", who);
    char chunk[257];
    for (size_t at = from; at < size; at += 256) {
        size_t n = size - at < 256 ? size - at : 256;
        memcpy(chunk, text + at, n);
        chunk[n] = 0;
        kprintf("%s", chunk);
    }
    kfree(data);
    vfs_unlink(OUT);
    return found;
}

KTEST(video_player_is_installed_and_knows_its_command_line)
{
    const void *image;
    size_t size;
    KCHECK(program_find("video", &image, &size));
    const char *help[] = { "video", "--help" };
    KCHECK_EQ(finish(start(help, 2), 30000), 0);
    KCHECK(show_output("video --help", "--bench FILE", 0));
    const char *wrong[] = { "video", "--loud" };
    KCHECK_EQ(finish(start(wrong, 2), 30000), 2);
    const char *two[] = { "video", "a.mkv", "b.mkv" };
    KCHECK_EQ(finish(start(two, 3), 30000), 2);
    vfs_unlink(OUT);
}

/* The engine on every clip: see the top of this file. */
KTEST(video_player_plays_seeks_and_shows_subtitles_of_every_clip)
{
    const char *argv[] = { "video", "--selftest" };
    int code = finish(start(argv, 2), 900000);
    bool passed = show_output("video --selftest", "video selftest: all checks passed\n", 0);
    KCHECK_EQ(code, 0);
    KCHECK(passed);
}

/* ------------------------------------------------------- on the desktop -- */

static uint32_t held;

static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, held);
    thread_sleep_ms(15);
}

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(20);
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p;
    input_reset_state();
    held = 0;
    if (process_spawn_flags("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(300);               /* its first frame */
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

static uint32_t pixel_at(uint64_t x, uint64_t y)
{
    uint32_t *row = screen_framebuffer_row(y);
    return row != NULL ? row[x] & 0xFFFFFF : 0xFFFFFFFF;
}

/* "X Y RRGGBB" from the player. */
static bool read_shown(int64_t *x, int64_t *y, uint32_t *rgb)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(SHOWN, 64, &data, &size) < 0)
        return false;
    char text[64] = { 0 };
    memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kfree(data);
    const char *p = text;
    int64_t v[2];
    for (int i = 0; i < 2; i++) {
        v[i] = 0;
        if (*p < '0' || *p > '9')
            return false;
        while (*p >= '0' && *p <= '9')
            v[i] = v[i] * 10 + (*p++ - '0');
        if (*p++ != ' ')
            return false;
    }
    uint32_t c = 0;
    int digits = 0;
    for (; digits < 6; digits++, p++) {
        int d = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : -1;
        if (d < 0)
            return false;
        c = c << 4 | (uint32_t)d;
    }
    *x = v[0];
    *y = v[1];
    *rgb = c;
    return true;
}

KTEST(video_player_shows_a_picture_on_the_desktop)
{
    struct file_info info;
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    if (vfs_stat(CLIP, &info) < 0) {
        kprintf("video: no clips on the test disk (no ffmpeg on the build machine?): skipped\n");
        return;
    }
    vfs_unlink(SHOWN);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    pointer_at(4, (int32_t)screen_height() - 4);    /* the pointer out of the way */
    const char *argv[] = { "video", "--selftest", "window", CLIP };
    struct process *p = start(argv, 4);
    KCHECK(p != NULL);
    bool shown = false;
    for (int waited = 0; p != NULL && waited < 90000 && !shown; waited += 50) {
        shown = vfs_stat(SHOWN, &info) == 0 && info.size > 0;
        if (!shown)
            thread_sleep_ms(50);
    }
    KCHECK(shown);
    int64_t x = 0, y = 0;
    uint32_t want = 0, seen = 0xFFFFFFFF;
    if (shown) {
        thread_sleep_ms(50);
        KCHECK(read_shown(&x, &y, &want));
        KCHECK(x >= 0 && y >= 0 && (uint64_t)x < screen_width() && (uint64_t)y < screen_height());
        /* The desktop composes on its own clock: give it a few frames. */
        for (int tries = 0; tries < 50 && seen != want; tries++) {
            seen = pixel_at((uint64_t)x, (uint64_t)y);
            if (seen != want)
                thread_sleep_ms(20);
        }
        kprintf("video: the player drew %06x at %d,%d; the screen has %06x\n", (unsigned)want,
                (int)x, (int)y, (unsigned)seen);
        KCHECK(want != 0);
        KCHECK_EQ(seen, want);
    }
    key(KEY_Q);                         /* quit */
    int code = finish(p, 30000);
    stop_desktop(desktop);
    show_output("video --selftest window", NULL, 0);
    KCHECK_EQ(code, 0);
    vfs_unlink(SHOWN);
}

/* The benchmark on the desktop, full screen: 1080p H.264 (bench.mp4, 2 s)
 * decoded once through, then decoded, scaled and presented. Under QEMU
 * without KVM the speed means little; on the Legion `video --bench FILE`
 * is what to run. It must finish and print both passes. */
KTEST(video_player_bench_decodes_scales_and_presents_1080p)
{
    struct file_info info;
    if (screen_width() == 0 || vfs_stat(AV_DIR "/bench.mp4", &info) < 0)
        return;
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    pointer_at(4, (int32_t)screen_height() - 4);    /* the pointer out of the way */
    const char *argv[] = { "video", "--bench", AV_DIR "/bench.mp4", "0" };
    int code = finish(start(argv, 4), 600000);
    stop_desktop(desktop);
    KCHECK(show_output("video --bench", "decode + scale + present:", 0));
    KCHECK_EQ(code, 0);
}
