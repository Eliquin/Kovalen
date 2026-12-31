/*
 * rust_window_test.c - a Rust program in a Kovalen window (docs/RUST.md
 * section 8, PLAN.md "Rust step 4").
 *
 * glowmoth (Kovalen-apps' glowmoth/, an installed app) is an ordinary
 * winit + softbuffer program - a small original game - built with
 * tools/kovalen-cargo against the app SDK, where winit and softbuffer carry
 * Kovalen's back ends (user/rust/patches/) over the kovalen-window crate
 * and the C window library (user/wm/wm_flat.c). Its
 * --selftest checks the game alone (its rules and three golden pictures),
 * then in a real window what a careless program may do: a 1x1 and a
 * 100000x100000 window, a buffer too big for softbuffer, a picture for a
 * window closed a moment before, a short picture, damage outside the
 * window; and another thread waking its idle event loop. Then it writes
 * /tmp/glowmoth.ready and this test plays it the way a person would,
 * while a second thread of the program calls the window library
 * nonstop: Enter (start), the right arrow held, Space twice (pause, go
 * on), the pointer across the window and a click, Super+Up (maximize:
 * the program answers in /tmp/glowmoth.resized), F2 - the program shows
 * a picture whose every pixel says where it is in the window, and this
 * test reads it back from the framebuffer, so a picture copied with a
 * wrong offset or stride fails - and Alt+F4, on which the program closes
 * its last window inside the loop, opens a new one and ends cleanly.
 * The program's exit code says what it missed (bits, main.rs); 0 is all.
 *
 * The program is not on any image: the test installs glowmoth.kapp from
 * the host disk (test/app_install.h) the owner's way, runs it by its name
 * as an installed app (the hash rule checks it at its start), and
 * uninstalls it. Kovalen-apps' `make test-glowmoth` puts the package
 * there (TEST_KAPPS); without it the test says so and passes, as every
 * app's test does. The same package's own self-test (`glowmoth --selftest
 * --unattended`, app.conf) runs under the app test runner.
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
#include "test/app_install.h"

#define OUT             "/tmp/rust-window-test.out"
#define OUT_MAX         (1u << 14)
#define READY           "/tmp/glowmoth.ready"
#define RESIZED         "/tmp/glowmoth.resized"
#define PATTERN         "/tmp/glowmoth.pattern"
/* The part of the screen the read-back checks, around its middle. */
#define CHECK_HALF_W    160
#define CHECK_HALF_H    90
#define GOLDEN_FOLDER   "/disk/Kovalen Golden"

static void forget_files(void)
{
    vfs_unlink(READY);
    vfs_unlink(RESIZED);
    vfs_unlink(PATTERN);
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

/* -------------------------------------------------------- the read-back -- */

/* glowmoth's F2 picture (main.rs `pattern`): x and y in the window. */
static uint32_t pattern(uint32_t x, uint32_t y)
{
    return ((x & 0xFF) << 16) | ((y & 0xFF) << 8) | (((x >> 8) & 0xF) << 4) | ((y >> 8) & 0xF);
}

static uint32_t pixel_at(uint64_t x, uint64_t y)
{
    uint32_t *row = screen_framebuffer_row(y);
    return row != NULL ? row[x] & 0xFFFFFF : 0xFFFFFFFF;
}

/* Is the F2 picture on the screen, pixel for pixel, around its middle?
 * The middle pixel says which window pixel it shows (the desktop places
 * the window); every other pixel must then be the one next to it. With
 * `report`, the first difference goes to the log. */
static bool pattern_on_screen(bool report)
{
    uint64_t w = screen_width(), h = screen_height();
    if (w < 2 * CHECK_HALF_W + 2 || h < 2 * CHECK_HALF_H + 2)
        return false;
    uint64_t cx = w / 2, cy = h / 2;
    uint32_t c = pixel_at(cx, cy);
    uint32_t x0 = ((c >> 16) & 0xFF) | (((c >> 4) & 0xF) << 8);
    uint32_t y0 = ((c >> 8) & 0xFF) | ((c & 0xF) << 8);
    if (x0 < CHECK_HALF_W || y0 < CHECK_HALF_H) {
        if (report)
            kprintf("rust_window_test: the middle pixel 0x%06x is no window pixel %u,%u "
                    "far enough inside\n", c, x0, y0);
        return false;
    }
    for (int32_t dy = -CHECK_HALF_H; dy <= CHECK_HALF_H; dy++) {
        for (int32_t dx = -CHECK_HALF_W; dx <= CHECK_HALF_W; dx++) {
            uint32_t want = pattern(x0 + (uint32_t)dx, y0 + (uint32_t)dy);
            uint32_t got = pixel_at(cx + (uint64_t)(int64_t)dx, cy + (uint64_t)(int64_t)dy);
            if (got != want) {
                if (report)
                    kprintf("rust_window_test: screen %u,%u is 0x%06x, the window's %u,%u "
                            "should be 0x%06x\n", (uint32_t)(cx + dx), (uint32_t)(cy + dy),
                            got, x0 + dx, y0 + dy, want);
                return false;
            }
        }
    }
    return true;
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

/* The game played, installed (the KTEST below does the installing). */
static void play_glowmoth(struct ktest_context *ktest_ctx)
{
    forget_files();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int32_t cx = (int32_t)screen_width() / 2, cy = (int32_t)screen_height() / 2;
    /* With the host disk there, the golden pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    bool disk = vfs_mounted_at("/disk") != NULL;
    const char *argv[] = { "glowmoth", "--selftest", "--golden-out", GOLDEN_FOLDER };
    struct process *p = start(argv, disk ? 4 : 2);
    bool ready = p != NULL && wait_file(READY, 60000);
    bool resized = false, shown = false, on_screen = false;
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
        /* F2: the known picture, read back from the screen (the pointer
         * out of the way, at the top left). The desktop shows it at its
         * next frame after the program's present: give it a few. */
        pointer_at(2, 2);
        key(KEY_F2);
        shown = wait_file(PATTERN, 10000);
        for (int tries = 0; shown && tries < 100 && !on_screen; tries++) {
            thread_sleep_ms(20);
            on_screen = pattern_on_screen(false);
        }
        if (shown && !on_screen)
            pattern_on_screen(true);    /* say where it differs */
        chord(KEY_LEFT_ALT, KEY_F4);    /* close it */
    }
    /* The program ended and the desktop stopped before any check: a
     * failed check ends the test at once, and must not leave them
     * running into the next test. */
    int code = finish(p, 60000);
    stop_desktop(desktop);
    show_output();                      /* the summary, always */
    vfs_unlink(OUT);
    forget_files();
    KCHECK(p != NULL);
    KCHECK(ready);
    KCHECK(resized);
    KCHECK(shown);
    KCHECK(on_screen);
    KCHECK_EQ(code, 0);
}

/* The test's apps folder: static, so that a check failing between the
 * set-up and the tear-down still has it put back (ktest_at_end; audit
 * 13: it was left for every later app test). */
static struct ktest_app_env glowmoth_env;

static void glowmoth_teardown(void *env)
{
    ktest_app_teardown(env);
}

KTEST(rust_window_game_plays_resizes_and_closes)
{
    if (screen_width() == 0)
        KSKIP("no screen on this machine");
    char path[FILE_PATH_MAX];
    if (!ktest_app_kapp(ktest_ctx, "glowmoth.kapp", path))
        return;                         /* Kovalen-apps' make test-glowmoth */
    KCHECK_EQ(ktest_app_setup(&glowmoth_env), 0);
    if (!ktest_at_end(glowmoth_teardown, &glowmoth_env)) {
        ktest_app_teardown(&glowmoth_env);
        KCHECK(!"no room left in ktest_at_end for the apps folder's tear-down");
    }
    uint64_t start = timer_uptime_ms();
    int installed = ktest_app_install(path);
    kprintf("    glowmoth.kapp installed in %lu ms\n", (unsigned long)(timer_uptime_ms() - start));
    if (installed == 0)
        play_glowmoth(ktest_ctx);       /* its checks end only it */
    int removed = installed == 0 ? ktest_app_uninstall("glowmoth") : 0;
    ktest_at_end_cancel(glowmoth_teardown, &glowmoth_env);
    ktest_app_teardown(&glowmoth_env);
    KCHECK_EQ(installed, 0);
    KCHECK_EQ(removed, 0);
}
