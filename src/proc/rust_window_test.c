/*
 * rust_window_test.c - a Rust program in a Kovalen window (docs/RUST.md
 * section 8, PLAN.md "Rust step 4").
 *
 * glowmoth (user/rust/glowmoth) is an ordinary winit + softbuffer program
 * - a small original game - built with tools/kovalen-cargo, where winit
 * and softbuffer carry Kovalen's back ends (user/rust/patches/) over the
 * kovalen-window crate and the C window library (user/wm/wm_flat.c). Its
 * --selftest checks the game alone (its rules and three golden pictures),
 * then in a real window what a careless program may do: a 1x1 and a
 * 100000x100000 window, a buffer too big for softbuffer, a picture for a
 * window closed a moment before, a short picture, damage outside the
 * window. Then it writes /tmp/glowmoth.ready and this test plays it the
 * way a person would: Enter (start), the right arrow held, Space twice
 * (pause, go on), the pointer across the window and a click, Super+Up
 * (maximize: the program answers in /tmp/glowmoth.resized) and Alt+F4.
 * The program's exit code says what it missed (bits, main.rs); 0 is all.
 *
 * The program is on the test images only (GNUmakefile RUST_PROGRAMS).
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
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

#define OUT             "/tmp/rust-window-test.out"
#define OUT_MAX         (1u << 14)
#define READY           "/tmp/glowmoth.ready"
#define RESIZED         "/tmp/glowmoth.resized"
#define GOLDEN_FOLDER   "/disk/Kovalen Golden"

static void forget_files(void)
{
    vfs_unlink(READY);
    vfs_unlink(RESIZED);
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

/* Start argv as root, its output in OUT (as the musl window test does:
 * the golden pictures are saved on the host disk, which is root's). */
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

/* OUT into the log: the program's summary line, and what failed. */
static void show_output(void)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(OUT, OUT_MAX, &data, &size) < 0)
        return;
    char *text = kmalloc(size + 1);
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        kprintf("glowmoth --selftest said:\n%s", text);
        kfree(text);
    }
    kfree(data);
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

/* ---------------------------------------------------------- the test -- */

KTEST(rust_window_game_plays_resizes_and_closes)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    forget_files();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int32_t cx = (int32_t)screen_width() / 2, cy = (int32_t)screen_height() / 2;
    /* With the host disk there, the golden pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    bool disk = vfs_mounted_at("/disk") != NULL;
    const char *argv[] = { "glowmoth", "--selftest", "--golden-out", GOLDEN_FOLDER };
    struct process *p = start(argv, disk ? 4 : 2);
    KCHECK(p != NULL);
    bool ready = p != NULL && wait_file(READY, 60000);
    KCHECK(ready);
    bool resized = false;
    if (ready) {
        thread_sleep_ms(300);
        key(KEY_ENTER);                 /* start */
        input_report_key(KEY_RIGHT, true);      /* fly right a while */
        thread_sleep_ms(400);
        input_report_key(KEY_RIGHT, false);
        thread_sleep_ms(50);
        key(KEY_SPACE);                 /* pause */
        thread_sleep_ms(200);
        key(KEY_SPACE);                 /* and on */
        for (int i = 0; i < 12; i++)    /* the moth follows the pointer */
            pointer_at(cx - 120 + i * 20, cy - 40 + i * 6);
        buttons(cx, cy, BUTTON_LEFT);
        thread_sleep_ms(50);
        buttons(cx, cy, 0);
        chord(KEY_LEFT_SUPER, KEY_UP);  /* maximize: a resize */
        resized = wait_file(RESIZED, 10000);
        /* Playing, maximized: the moment a screenshot of the test shows
         * (docs/RUST.md section 8 says how one is taken). */
        kprintf("rust_window_test: glowmoth is playing\n");
        for (int i = 0; i < 40; i++)
            pointer_at(cx + 200 - i * 10, cy + 100 - i * 5);
        thread_sleep_ms(1500);
        chord(KEY_LEFT_ALT, KEY_F4);    /* close it */
    }
    KCHECK(resized);
    int code = finish(p, 60000);
    stop_desktop(desktop);
    show_output();                      /* the summary, always */
    vfs_unlink(OUT);
    KCHECK_EQ(code, 0);
    forget_files();
}
