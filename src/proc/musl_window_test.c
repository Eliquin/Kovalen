/*
 * musl_window_test.c - musl programs with windows, pictures and sound
 * (docs/MUSL.md section 3.1, "the bridge"; the groundwork for video
 * playback in PLAN.md).
 *
 * The programs are built with Kovalen's musl and libkovalen-musl.a - the
 * window client, gfx, look and the sound helpers compiled a second time,
 * against musl - and do their own checks; this file drives them the way a
 * person would and looks at the screen:
 *   muslwindow --selftest  on a real desktop: this test types "kv" into
 *                          its field, maximizes it (Super+Up), clicks its
 *                          middle and closes it (Alt+F4); it checks it saw
 *                          each, then plays a tone and waits until it was
 *                          heard (QEMU's HD Audio, or the null output);
 *   muslframes --selftest  whole frames (WM_FLAG_FLIP): five colours, each
 *                          flipped into the frame the desktop isn't
 *                          showing; this test reads the framebuffer's
 *                          middle pixel for each - so the desktop really
 *                          shows the frame named, from both halves of the
 *                          buffer and from a new buffer after a resize -
 *                          and, for the last one (full screen), the
 *                          screen's edges too: no frame, no panel or
 *                          taskbar; then one second of each path, plain
 *                          and flip, whose numbers go to the log;
 *   muslwindow --clock     the sound clock as a video player uses it
 *                          (abi/audio.h, "A/V SYNC"): its rate against
 *                          the monotonic clock, pause, flush for a seek.
 * The desktop's part of WM_FLIP is in user/programs/desktop/windows.c.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

#define OUT             "/tmp/musl-window-test.out"
#define WINDOW_READY    "/tmp/muslwindow.ready"
#define WINDOW_RESIZED  "/tmp/muslwindow.resized"
#define FRAMES_SHOWN    "/tmp/muslframes.shown"
#define FRAMES_NEXT     "/tmp/muslframes.next"

/* muslframes' colours, in its order (0x00RRGGBB, as the framebuffer). */
static const uint32_t colours[5] = { 0xD02020, 0x20B040, 0x2040E0, 0xE0C010, 0x10C0C0 };
#define FULL_SCREEN 4                   /* the colour muslframes shows full screen */

static void forget_files(void)
{
    vfs_unlink(WINDOW_READY);
    vfs_unlink(WINDOW_RESIZED);
    vfs_unlink(FRAMES_SHOWN);
    vfs_unlink(FRAMES_NEXT);
}

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static bool wait_file(const char *path, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms && !file_exists(path); waited += 20)
        thread_sleep_ms(20);
    return file_exists(path);
}

/* Does `path` hold the number `value` (as muslframes writes it)? */
static bool file_says(const char *path, int value)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, 64, &data, &size) < 0)
        return false;
    char text[16] = { 0 };
    memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kfree(data);
    char want[16];
    ksnprintf(want, sizeof want, "%d\n", value);
    return strcmp(text, want) == 0;
}

static void file_write_number(const char *path, int value)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return;
    char text[16];
    size_t n = ksnprintf(text, sizeof text, "%d\n", value);
    vfs_write(f, text, n);
    vfs_close(f);
}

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
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    return err < 0 ? NULL : p;
}

/* Wait for p, at most ms; its exit code (-1: it hung and was ended). */
static int finish(struct process *p, uint64_t ms)
{
    if (p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

/* OUT into the log (the programs' findings and numbers). */
static void show_output(const char *who)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(OUT, 1 << 14, &data, &size) < 0)
        return;
    char *text = kmalloc(size + 1);
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        kprintf("%s said:\n%s", who, text);
        kfree(text);
    }
    kfree(data);
    vfs_unlink(OUT);
}

/* ------------------------------------------------- the pointer and keys -- */

static uint32_t held;

static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, held);
    thread_sleep_ms(15);
}

static void buttons(int32_t x, int32_t y, uint32_t now)
{
    held = now;
    pointer_at(x, y);
}

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(20);
}

/* `modifier` held around `code`. */
static void chord(uint16_t modifier, uint16_t code)
{
    input_report_key(modifier, true);
    thread_sleep_ms(20);
    key(code);
    input_report_key(modifier, false);
    thread_sleep_ms(20);
}

/* ------------------------------------------------------------- desktop -- */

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

/* ---------------------------------------------------------- the tests -- */

KTEST(musl_window_types_resizes_clicks_closes_and_plays)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    forget_files();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int32_t cx = (int32_t)screen_width() / 2, cy = (int32_t)screen_height() / 2;
    const char *argv[] = { "muslwindow", "--selftest" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    bool ready = p != NULL && wait_file(WINDOW_READY, 30000);
    KCHECK(ready);
    bool resized = false;
    if (ready) {
        thread_sleep_ms(300);
        key(KEY_K);                     /* into its field: "kv" */
        key(KEY_V);
        chord(KEY_LEFT_SUPER, KEY_UP);  /* maximize: a resize */
        resized = wait_file(WINDOW_RESIZED, 10000);
        thread_sleep_ms(200);
        pointer_at(cx, cy);             /* in the maximized contents */
        buttons(cx, cy, BUTTON_LEFT);
        thread_sleep_ms(50);
        buttons(cx, cy, 0);
        thread_sleep_ms(300);
        chord(KEY_LEFT_ALT, KEY_F4);    /* close it */
    }
    KCHECK(resized);
    int code = finish(p, 30000);
    stop_desktop(desktop);
    if (code != 0)
        show_output("muslwindow --selftest");
    vfs_unlink(OUT);
    KCHECK_EQ(code, 0);
    forget_files();
}

/* The framebuffer's pixel at the middle of the screen. */
static uint32_t pixel_at(uint64_t x, uint64_t y)
{
    uint32_t *row = screen_framebuffer_row(y);
    return row != NULL ? row[x] & 0xFFFFFF : 0xFFFFFFFF;
}

static uint32_t middle_pixel(void)
{
    return pixel_at(screen_width() / 2, screen_height() / 2);
}

KTEST(musl_window_flips_whole_frames_to_the_screen)
{
    if (screen_width() == 0)
        return;
    forget_files();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    pointer_at(4, (int32_t)screen_height() - 4);    /* the pointer away from the middle */
    const char *argv[] = { "muslframes", "--selftest" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    for (int i = 0; p != NULL && i < 5; i++) {
        bool shown = false;
        for (int waited = 0; waited < 20000 && !shown; waited += 20) {
            shown = file_says(FRAMES_SHOWN, i);
            if (!shown)
                thread_sleep_ms(20);
        }
        KCHECK(shown);
        if (!shown)
            break;
        /* The desktop composes on a steady clock: the frame is on the
         * screen once the program's frame callback came (it says so only
         * then), but give a slow machine a few frames. */
        uint32_t seen = middle_pixel();
        for (int tries = 0; tries < 25 && seen != colours[i]; tries++) {
            thread_sleep_ms(20);
            seen = middle_pixel();
        }
        KCHECK_EQ(seen, colours[i]);
        if (i == FULL_SCREEN) {
            /* Edge to edge: where the title bar, the borders and the
             * panel (top) or taskbar (bottom) would be. Not the bottom
             * left: the pointer is there. */
            uint64_t w = screen_width(), h = screen_height();
            KCHECK_EQ(pixel_at(w / 2, 0), colours[i]);
            KCHECK_EQ(pixel_at(w - 1, 0), colours[i]);
            KCHECK_EQ(pixel_at(w - 1, h / 2), colours[i]);
            KCHECK_EQ(pixel_at(w / 2, h - 1), colours[i]);
            KCHECK_EQ(pixel_at(w - 1, h - 1), colours[i]);
        }
        if (i == 1) {
            chord(KEY_LEFT_SUPER, KEY_UP);      /* maximize: a new buffer */
            thread_sleep_ms(300);
        }
        file_write_number(FRAMES_NEXT, i);
    }
    int code = finish(p, 60000);
    stop_desktop(desktop);
    show_output("muslframes --selftest");       /* the numbers, always */
    KCHECK_EQ(code, 0);
    forget_files();
}

KTEST(musl_audio_clock_follows_the_sound)
{
    const char *argv[] = { "muslwindow", "--clock" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    int code = finish(p, 60000);
    show_output("muslwindow --clock");          /* the clock's precision, always */
    KCHECK_EQ(code, 0);
}
