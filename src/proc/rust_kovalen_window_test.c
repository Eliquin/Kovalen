/*
 * rust_kovalen_window_test.c - Kovalen's own Rust window test (K625,
 * K611): `rustwindow` (user/rust/rustwindow, on the test image) over the
 * kovalen-window crate and the flat window interface
 * (user/wm/wm_flat.c, version 3), on a real desktop, with this test as
 * the person at the pointer and keys.
 *
 * rustwindow checks on its own the clipboard (text, files, a picture,
 * refusals, two threads at once), the person's choices, and the window
 * limit (32, then -EMFILE with a message that says so). Then:
 *
 *   drag and drop between its two windows - a target that fills the work
 *   area, opened first, and a 200 x 150 source opened after it, which
 *   stands at the first cascade place (its contents at about (61, work
 *   top + 30 + title bar); (161, 130) is inside them with the panel at
 *   the top or the taskbar at the bottom, as desktop_dnd_test.c relies
 *   on). Round 1: press in the source, glide over the target, let go -
 *   a copy of both paths dropped. Round 2: the same, Esc over the target
 *   - cancelled.
 *
 *   the system file chooser (desktop_chooser_test.c's keys): Open - Down,
 *   Enter (the first .txt); Save - Enter on the suggested name; Cancel -
 *   Esc.
 *
 * It runs as an ordinary user, the one "logged in" for the test's
 * length: the clipboard is only the session's account's
 * (clipboard_may_use).
 *
 * Its exit code and its "rustwindow: PASS" line say whether every check
 * held; its output goes to the log when not.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/accounts.h"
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

#define OUT        "/tmp/rustwindow-test.out"
#define OUT_MAX    (1u << 15)
#define DND_READY  "/tmp/rustwindow.dnd-ready"
#define ROUND      "/tmp/rustwindow.round"
#define STEP       "/tmp/rustwindow.step"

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

/* Start rustwindow as an ordinary user, its output in OUT. */
static struct process *start(void)
{
    static const char *const argv[] = { "rustwindow" };
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return NULL;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, 1, NULL, "/", 0, &user, &std, &p);
    vfs_close(log);
    return err < 0 ? NULL : p;
}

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

/* OUT, whole, into the log (in pieces the log keeps); whether it holds
 * the PASS line. */
static bool show_output(bool always)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(OUT, OUT_MAX, &data, &size) < 0)
        return false;
    char *text = kmalloc(size + 1);
    bool passed = false;
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        passed = strstr(text, "rustwindow: PASS (") != NULL && strstr(text, "FAIL") == NULL;
        if (always || !passed) {
            kprintf("rustwindow said:\n");
            for (size_t at = 0; at < size; at += 512)
                kprintf("%.512s", text + at);
            kprintf("\n");
        }
        kfree(text);
    }
    kfree(data);
    return passed;
}

/* ------------------------------------------------- the pointer and keys -- */

static uint32_t held;

/* The pointer to (x, y) in screen pixels, exactly (as desktop_dnd_test.c). */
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

static void glide(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const int steps = 24;
    for (int i = 1; i <= steps; i++)
        pointer_at(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps);
}

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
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

static void forget_files(void)
{
    vfs_unlink(DND_READY);
    for (int i = 1; i <= 3; i++) {
        char path[48];
        ksnprintf(path, sizeof path, "%s%d", ROUND, i);
        vfs_unlink(path);
        ksnprintf(path, sizeof path, "%s%d", STEP, i);
        vfs_unlink(path);
    }
}

/* -------------------------------------------------------------- rounds -- */

/* The two drags. 0, or the round that went wrong. */
static int drag_rounds(void)
{
    int32_t w = (int32_t)screen_width(), h = (int32_t)screen_height();
    const int32_t sx = 161, sy = 130;
    int32_t tx = w * 3 / 4, ty = h * 3 / 4;
    for (int round = 1; round <= 2; round++) {
        pointer_at(sx, sy);
        thread_sleep_ms(100);
        buttons(sx, sy, BUTTON_LEFT);
        thread_sleep_ms(100);
        glide(sx, sy, sx + 20, sy + 10);        /* the source starts its drag */
        thread_sleep_ms(300);
        glide(sx + 20, sy + 10, tx, ty);        /* ... over the target */
        thread_sleep_ms(300);
        pointer_at(tx + 3, ty + 3);             /* one more move: an OVER */
        thread_sleep_ms(200);
        if (round == 2) {
            key(KEY_ESCAPE);                    /* never mind */
            thread_sleep_ms(200);
        }
        buttons(tx + 3, ty + 3, 0);
        char name[48];
        ksnprintf(name, sizeof name, "%s%d", ROUND, round);
        if (!wait_file(name, 15000))
            return round;
        thread_sleep_ms(200);
    }
    return 0;
}

/* The person's keys for chooser step `step`, once rustwindow asked and the
 * chooser had time to come up. */
static bool press_for(int step, const uint16_t *keys, size_t count)
{
    char path[48];
    ksnprintf(path, sizeof path, "%s%d", STEP, step);
    if (!wait_file(path, 30000))
        return false;
    thread_sleep_ms(2500);              /* portalk starts, draws, focuses */
    for (size_t i = 0; i < count; i++)
        key(keys[i]);
    return true;
}

KTEST(rust_window_crate_clipboard_limit_drags_and_chooser_work)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    forget_files();
    account_session_set(UID_USER);
    struct process *desktop = start_desktop();
    struct process *p = desktop != NULL ? start() : NULL;
    bool started = p != NULL;
    bool dnd_ready = started && wait_file(DND_READY, 60000);
    int dragged = -1;
    bool chose = false;
    if (dnd_ready) {
        thread_sleep_ms(500);           /* both windows drawn */
        dragged = drag_rounds();
        static const uint16_t open_keys[] = { KEY_DOWN, KEY_ENTER };
        static const uint16_t save_keys[] = { KEY_ENTER };
        static const uint16_t cancel_keys[] = { KEY_ESCAPE };
        chose = dragged == 0 && press_for(1, open_keys, 2) && press_for(2, save_keys, 1) &&
                press_for(3, cancel_keys, 1);
    }
    /* Ended and the desktop stopped before any check, so a failure can't
     * leave them running into the next test. */
    int code = finish(p, 90000);
    stop_desktop(desktop);
    account_session_set(UID_ROOT);      /* nobody logged in, as before */
    bool passed = show_output(code != 0);
    vfs_unlink(OUT);
    forget_files();
    if (dragged != 0)
        kprintf("rustwindow test: drag round %d went wrong\n", dragged);
    KCHECK(desktop != NULL);
    KCHECK(started);
    KCHECK(dnd_ready);
    KCHECK_EQ(dragged, 0);
    KCHECK(chose);
    KCHECK_EQ(code, 0);
    KCHECK(passed);
}
