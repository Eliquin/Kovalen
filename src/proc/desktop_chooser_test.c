/*
 * desktop_chooser_test.c - the system file chooser on a real desktop
 * (TK5a; wm/protocol.h "THE SYSTEM FILE CHOOSER", desktop/portal.c,
 * /bin/portalk).
 *
 *   wmtest choose-raw   the protocol broken by hand: bad requests are
 *                       refused, too many are busy, a portal's answer
 *                       forged by a program is ignored. It leaves with
 *                       two choosers open: the desktop must stop both
 *                       portals (checked here: no portalk is left).
 *   wmtest choose       the chooser for real, this test being the person
 *                       at the keyboard: Open (Down, Enter: the first
 *                       .txt, opened read-only), Save and commit (Enter on
 *                       the suggested name: the file appears only after
 *                       the commit), Save and drop (nothing left
 *                       behind), Cancel (Esc), and a Save whose portal
 *                       is killed while the program writes (the program
 *                       hears -EPIPE at once).
 *   wmtest choose-gone  K485: a program killed while its Save chooser
 *                       asks - before the person did anything, and just
 *                       as they pressed Save (swept over a few delays, so
 *                       both orders of "Save pressed" and "the program
 *                       went" reach the desktop). The portal ends by
 *                       itself and no temporary file is left behind.
 *   notepad, paint      Save as and Open in real apps (TK5d), with keys.
 *   wmtest fill, choose-full   the desktop's window table filled by four
 *                       programs: the chooser still opens in the slots
 *                       kept for the system's own windows.
 *
 * The chooser's own rules are `portalk --selftest` (portalk_test.c).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/programs.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "proc/cred.h"
#include "lib/errno.h"

#define STEP_FILE "/tmp/wmtest-choose.step"

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static bool wait_file(const char *path, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms && !file_exists(path); waited += 50)
        thread_sleep_ms(50);
    return file_exists(path);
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

static struct process *start(const char *program, const char *mode)
{
    const char *argv[] = { program, mode };
    struct process *p;
    if (process_spawn(program, argv, mode != NULL ? 2 : 1, NULL, &p) < 0)
        return NULL;
    return p;
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p;
    input_reset_state();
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
    thread_sleep_ms(300);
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

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(60);
}

/* Portals still running (not yet ended). */
static int portals_alive(void)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    int alive = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, "portalk") == 0 && list[i].state == PROCESS_ALIVE)
            alive++;
    return alive;
}

static bool portals_gone(uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 100) {
        if (portals_alive() == 0)
            return true;
        thread_sleep_ms(100);
    }
    return portals_alive() == 0;
}

/* Kill the running portal (only its parent, the desktop, could: a
 * program can't; wmtest checks that). */
static bool kill_portal(void)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i].name, "portalk") != 0 || list[i].state != PROCESS_ALIVE)
            continue;
        struct process *p = process_find(list[i].pid);
        if (p == NULL)
            return false;
        int err = process_kill(p);
        process_put(p);
        return err == 0;
    }
    return false;
}

static void forget_steps(void)
{
    vfs_unlink(STEP_FILE "kill");
    for (int i = 1; i <= 5; i++) {
        char path[64];
        ksnprintf(path, sizeof path, STEP_FILE "%d", i);
        vfs_unlink(path);
    }
}

/* The person's keys for step `step`, once wmtest asked and the chooser's
 * window had time to come up with the keys in it. */
static bool press_for(int step, const uint16_t *keys, size_t count)
{
    char path[64];
    ksnprintf(path, sizeof path, STEP_FILE "%d", step);
    if (!wait_file(path, 30000))
        return false;
    thread_sleep_ms(2500);              /* portalk starts, draws, focuses */
    kprintf("chooser test: step %d, %d portal(s) running\n", step, portals_alive());
    for (size_t i = 0; i < count; i++)
        key(keys[i]);
    return true;
}

KTEST(desktop_file_chooser_refuses_bad_requests_and_stops_leftovers)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *raw = start("wmtest", "choose-raw");
    KCHECK_EQ(finish(raw, 60000), 0);
    /* Its two choosers ended with it (the desktop stopped them). */
    KCHECK(portals_gone(5000));
    stop_desktop(desktop);
}

KTEST(desktop_file_chooser_opens_saves_and_cancels)
{
    if (screen_width() == 0)
        return;
    forget_steps();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *test = start("wmtest", "choose");
    KCHECK(test != NULL);
    static const uint16_t open_keys[] = { KEY_DOWN, KEY_ENTER };
    static const uint16_t save_keys[] = { KEY_ENTER };
    static const uint16_t cancel_keys[] = { KEY_ESCAPE };
    KCHECK(press_for(1, open_keys, 2));
    KCHECK(press_for(2, save_keys, 1));
    KCHECK(press_for(3, save_keys, 1));
    KCHECK(press_for(4, cancel_keys, 1));
    KCHECK(press_for(5, save_keys, 1));
    /* wmtest has the file to write: the portal dies now. */
    KCHECK(wait_file(STEP_FILE "kill", 30000));
    KCHECK(kill_portal());
    KCHECK_EQ(finish(test, 60000), 0);
    KCHECK(portals_gone(5000));
    stop_desktop(desktop);
    forget_steps();
}

/* -------------------------------- the program goes mid-choice (K485) -- */

#define GONE_DIR   "/tmp/wmtest-gone"
#define GONE_STEP  "/tmp/wmtest-gone.step"

/* Entries in GONE_DIR (-1 if it can't be read); each one is removed, so
 * the next round starts empty. */
static int gone_leftovers(void)
{
    struct vfs_file *dir;
    if (vfs_open(GONE_DIR, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    static char names[8][FILE_NAME_MAX];
    struct file_entry entry;
    int count = 0;
    while (vfs_readdir(dir, &entry) == 1) {
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        kprintf("chooser test: left behind: %s\n", entry.name);
        if (count < 8)
            strlcpy(names[count], entry.name, sizeof names[count]);
        count++;
    }
    vfs_close(dir);
    for (int i = 0; i < count && i < 8; i++) {
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, GONE_DIR "/%s", names[i]);
        vfs_unlink(path);
    }
    return count;
}

/* One round: wmtest asks for a Save; with `press`, Enter goes down (the
 * chooser saves on it), `delay_ms` later wmtest is killed. */
static bool gone_round(bool press, uint64_t delay_ms)
{
    vfs_unlink(GONE_STEP);
    struct process *test = start("wmtest", "choose-gone");
    if (test == NULL || !wait_file(GONE_STEP, 30000)) {
        finish(test, 0);
        return false;
    }
    thread_sleep_ms(2500);              /* portalk starts, draws, focuses */
    if (press)
        input_report_key(KEY_ENTER, true);
    if (delay_ms > 0)
        thread_sleep_ms(delay_ms);
    process_kill(test);
    if (press) {
        thread_sleep_ms(20);
        input_report_key(KEY_ENTER, false);
    }
    finish(test, 5000);
    /* The portal ends by itself (asked to close, or told to drop): well
     * within the desktop's stop for a stuck one (DONE_GRACE_MS, 10 s). */
    bool ended = portals_gone(8000);
    int left = gone_leftovers();
    kprintf("chooser test: gone round (press %d, %llu ms): portal ended %d, %d left\n",
            press, (unsigned long long)delay_ms, ended, left);
    return ended && left == 0;
}

KTEST(desktop_file_chooser_leaves_no_temporary_file_when_the_program_goes)
{
    if (screen_width() == 0)
        return;
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    (void)gone_leftovers();             /* (a run before this one) */
    KCHECK(gone_round(false, 0));
    static const uint64_t delays[] = { 0, 1, 3, 6, 10, 20, 40 };
    for (size_t i = 0; i < sizeof delays / sizeof delays[0]; i++)
        KCHECK(gone_round(true, delays[i]));
    stop_desktop(desktop);
    vfs_unlink(GONE_STEP);
    /* wmtest's folder too: /tmp is RAM, and the runner fails a test that
     * leaves names there (K654). */
    (void)gone_leftovers();
    vfs_rmdir(GONE_DIR);
}

/* ------------------------------------------- Notepad on the chooser -- */

#define NP_DIR "/tmp/notepad-chooser"

static bool put_file(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text);
}

/* `path` holds exactly `text` (waits up to `ms` for it). */
static bool file_holds(const char *path, const char *text, uint64_t ms)
{
    for (uint64_t waited = 0;; waited += 100) {
        struct vfs_file *f;
        if (vfs_open(path, FILE_READ, &f) == 0) {
            char buffer[64];
            long n = vfs_read(f, buffer, sizeof buffer - 1);
            vfs_close(f);
            if (n >= 0) {
                buffer[n] = '\0';
                if (strcmp(buffer, text) == 0)
                    return true;
                if (waited >= ms)
                    kprintf("chooser test: %s holds \"%s\"\n", path, buffer);
            }
        }
        if (waited >= ms) {
            kprintf("chooser test: %s isn't \"%s\"\n", path, text);
            return false;
        }
        thread_sleep_ms(100);
    }
}

static void np_clean(void)
{
    vfs_unlink(NP_DIR "/a.txt");
    vfs_unlink(NP_DIR "/b.txt");
    vfs_rmdir(NP_DIR);
}

/* A portal came up and drew (the chooser's window has the keys). */
static bool chooser_up(void)
{
    for (uint64_t waited = 0; waited < 15000; waited += 100) {
        if (portals_alive() > 0) {
            thread_sleep_ms(2500);
            return true;
        }
        thread_sleep_ms(100);
    }
    return false;
}

static void chord(uint16_t first, uint16_t second, uint16_t code)
{
    input_report_key(first, true);
    if (second != 0)
        input_report_key(second, true);
    thread_sleep_ms(20);
    key(code);
    if (second != 0)
        input_report_key(second, false);
    input_report_key(first, false);
    thread_sleep_ms(60);
}

/* TK5d: Notepad's Save as and Open go through the system chooser. A new
 * file (b.txt, not there yet) is saved with Ctrl+Shift+S, the chooser
 * starting in its folder with its name: Enter, and b.txt holds what was
 * typed only once the portal committed it. Then Ctrl+O, Down, Enter opens
 * a.txt (the first file) through the chooser's read-only handle; a typed
 * "z" and Ctrl+S saving "zalpha" to a.txt shows Notepad took both the
 * text and the path from the chooser, and that the Save as left the
 * document clean (no "save changes?" question stopped the Open). */
KTEST(notepad_saves_and_opens_through_the_file_chooser)
{
    if (screen_width() == 0)
        return;
    np_clean();
    KCHECK_EQ(vfs_mkdir(NP_DIR), 0);
    KCHECK(put_file(NP_DIR "/a.txt", "alpha"));
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *np = start("notepad", NP_DIR "/b.txt");
    KCHECK(np != NULL);
    thread_sleep_ms(2500);              /* Notepad's window comes up      */
    key(KEY_H);
    key(KEY_I);
    chord(KEY_LEFT_CTRL, KEY_LEFT_SHIFT, KEY_S);
    KCHECK(chooser_up());
    key(KEY_ENTER);
    KCHECK(file_holds(NP_DIR "/b.txt", "hi", 10000));
    KCHECK(portals_gone(5000));
    chord(KEY_LEFT_CTRL, 0, KEY_O);
    KCHECK(chooser_up());
    key(KEY_DOWN);
    key(KEY_ENTER);
    KCHECK(portals_gone(5000));
    thread_sleep_ms(500);
    key(KEY_Z);
    chord(KEY_LEFT_CTRL, 0, KEY_S);
    KCHECK(file_holds(NP_DIR "/a.txt", "zalpha", 10000));
    KCHECK(file_holds(NP_DIR "/b.txt", "hi", 0));
    process_kill(np);
    finish(np, 5000);
    stop_desktop(desktop);
    np_clean();
}

/* --------------------------------------------- Paint on the chooser -- */

#define PAINT_DIR "/tmp/paint-chooser"

static void paint_clean(void)
{
    vfs_unlink(PAINT_DIR "/a.bmp");
    vfs_unlink(PAINT_DIR "/b.bmp");
    vfs_rmdir(PAINT_DIR);
}

/* A 2 x 1 24-bit BMP whose resolution fields are 0 (Paint writes 3780). */
static bool put_small_bmp(const char *path)
{
    uint8_t bmp[62];
    memset(bmp, 0, sizeof bmp);
    bmp[0] = 'B';
    bmp[1] = 'M';
    bmp[2] = sizeof bmp;
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 2;                        /* width  */
    bmp[22] = 1;                        /* height */
    bmp[26] = 1;
    bmp[28] = 24;
    bmp[34] = 8;
    bmp[56] = 0xFF;                     /* the first pixel red, the second blue */
    bmp[57] = 0xFF;
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    long n = vfs_write(f, bmp, sizeof bmp);
    vfs_close(f);
    return n == (long)sizeof bmp;
}

/* `path` is a BMP of `size` bytes with Paint's 3780 pixels per metre
 * (waits up to `ms`). */
static bool paint_wrote(const char *path, uint64_t size, uint64_t ms)
{
    for (uint64_t waited = 0;; waited += 100) {
        struct vfs_file *f;
        if (vfs_open(path, FILE_READ, &f) == 0) {
            uint8_t head[54];
            long n = vfs_read(f, head, sizeof head);
            vfs_close(f);
            struct file_info info;
            if (n == (long)sizeof head && head[0] == 'B' && head[1] == 'M' &&
                head[38] == (3780 & 0xFF) && head[39] == (3780 >> 8) &&
                vfs_stat(path, &info) == 0 && info.size == size)
                return true;
        }
        if (waited >= ms) {
            kprintf("chooser test: %s is not Paint's %lu-byte BMP\n", path,
                    (unsigned long)size);
            return false;
        }
        thread_sleep_ms(100);
    }
}

/* TK5d: Paint's Save as and Open go through the chooser. A new picture
 * (b.bmp, not there yet) saved with Ctrl+Shift+S and Enter; then Ctrl+O,
 * Down, Enter opens a.bmp (2 x 1, written here without Paint's
 * resolution), and Ctrl+S writing a 62-byte BMP with Paint's resolution
 * shows Paint took both the picture and its path from the chooser. */
KTEST(paint_saves_and_opens_through_the_file_chooser)
{
    if (screen_width() == 0)
        return;
    paint_clean();
    KCHECK_EQ(vfs_mkdir(PAINT_DIR), 0);
    KCHECK(put_small_bmp(PAINT_DIR "/a.bmp"));
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *paint = start("paint", PAINT_DIR "/b.bmp");
    KCHECK(paint != NULL);
    thread_sleep_ms(2500);
    chord(KEY_LEFT_CTRL, KEY_LEFT_SHIFT, KEY_S);
    KCHECK(chooser_up());
    key(KEY_ENTER);
    struct file_info info;
    for (int i = 0; i < 100 && vfs_stat(PAINT_DIR "/b.bmp", &info) != 0; i++)
        thread_sleep_ms(100);
    KCHECK(paint_wrote(PAINT_DIR "/b.bmp", info.size, 0) && info.size > 62);
    KCHECK(portals_gone(5000));
    chord(KEY_LEFT_CTRL, 0, KEY_O);
    KCHECK(chooser_up());
    key(KEY_DOWN);
    key(KEY_ENTER);
    KCHECK(portals_gone(5000));
    thread_sleep_ms(500);
    chord(KEY_LEFT_CTRL, 0, KEY_S);
    KCHECK(paint_wrote(PAINT_DIR "/a.bmp", 62, 10000));
    process_kill(paint);
    finish(paint, 5000);
    stop_desktop(desktop);
    paint_clean();
}

/* ---------------------------- the chooser with the table full (review) -- */

#define FILL_FILE   "/tmp/wmtest-fill."
#define FILL_DONE   "/tmp/wmtest-fill.done"
#define FILLERS     4
/* desktop.h: MAX_WINDOWS 128 less WINDOWS_RESERVED 8 for the system's
 * own windows; this desktop has none open of its own at the start. */
#define PROGRAM_WINDOWS 120

/* The windows filler `n` got, or -1 (it wrote "COUNT ERROR"); its last
 * refusal in *error if asked. */
static int filled_why(int n, uint64_t ms, int *error)
{
    char path[48];
    ksnprintf(path, sizeof path, FILL_FILE "%d", n);
    if (!wait_file(path, ms))
        return -1;
    struct vfs_file *f;
    if (vfs_open(path, FILE_READ, &f) < 0)
        return -1;
    char text[48];
    long got = vfs_read(f, text, sizeof text - 1);
    vfs_close(f);
    if (got <= 0)
        return -1;
    text[got] = '\0';
    int count = 0, i = 0;
    for (; text[i] >= '0' && text[i] <= '9'; i++)
        count = count * 10 + (text[i] - '0');
    if (error != NULL) {
        int value = 0;
        bool negative = text[i] == ' ' && text[i + 1] == '-';
        for (i += negative ? 2 : 1; text[i] >= '0' && text[i] <= '9'; i++)
            value = value * 10 + (text[i] - '0');
        *error = negative ? -value : value;
    }
    kprintf("chooser test: filler %d says \"%s\"\n", n, text);
    return count;
}

static int filled(int n, uint64_t ms)
{
    return filled_why(n, ms, NULL);
}

static void forget_fill(void)
{
    vfs_unlink(FILL_DONE);
    for (int i = 0; i < FILLERS; i++) {
        char path[48];
        ksnprintf(path, sizeof path, FILL_FILE "%d", i);
        vfs_unlink(path);
    }
}

/* Four programs of 32 windows each would fill the desktop's 128: the
 * file chooser (portalk) must still open in the slots kept for the
 * system's own windows, and a program's window past them is -ENFILE. */
KTEST(desktop_keeps_window_slots_for_the_file_chooser)
{
    if (screen_width() == 0)
        return;
    forget_steps();
    forget_fill();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *fillers[FILLERS];
    int total = 0;
    for (int i = 0; i < FILLERS; i++) {
        /* One at a time: each must have its windows before the next. */
        char n[4] = { (char)('0' + i), '\0' };
        const char *argv[] = { "wmtest", "fill", n };
        if (process_spawn("wmtest", argv, 3, NULL, &fillers[i]) < 0)
            fillers[i] = NULL;
        KCHECK(fillers[i] != NULL);
        int got = filled(i, 60000);
        KCHECK(got >= 0);
        total += got > 0 ? got : 0;
    }
    KCHECK_EQ(total, PROGRAM_WINDOWS);
    struct process *test = start("wmtest", "choose-full");
    KCHECK(test != NULL);
    static const uint16_t cancel_keys[] = { KEY_ESCAPE };
    KCHECK(press_for(1, cancel_keys, 1));
    KCHECK_EQ(finish(test, 60000), 0);
    KCHECK(portals_gone(5000));
    KCHECK(put_file(FILL_DONE, ""));
    for (int i = 0; i < FILLERS; i++)
        KCHECK_EQ(finish(fillers[i], 30000), 0);
    stop_desktop(desktop);
    forget_steps();
    forget_fill();
}

/* ------------------------------------- an account's budget (K704) -- */

/* wmtest fill-big N as `cred`'s account; NULL if it can't start. */
static struct process *start_big_filler(int n, struct cred cred)
{
    char number[4] = { (char)('0' + n), '\0' };
    const char *argv[] = { "wmtest", "fill-big", number };
    struct spawn_std std = { 0 };
    struct process *p = NULL;
    if (process_spawn_with("wmtest", argv, 3, NULL, "/", 0, &cred, &std, &p) < 0)
        return NULL;
    return p;
}

/* Every program of one account shares a budget of WM_ACCOUNT_SCREENS
 * (12) screens, beside each program's own 8 (owner, 25 December 2026).
 * Two programs of one ordinary account open the biggest flip windows
 * the screen allows until refused: the first stops at its own budget,
 * the second sooner, at the account's (-EDQUOT), although its own
 * would have room. A program of another account (root) still gets as
 * many as the first. */
KTEST(desktop_window_budget_is_shared_by_an_account)
{
    if (screen_width() == 0)
        return;
    forget_fill();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *fillers[3];
    int count[3], error[3];
    const struct cred creds[3] = { CRED_USER, CRED_USER, CRED_ROOT };
    for (int i = 0; i < 3; i++) {
        /* One at a time: each has its windows before the next starts. */
        fillers[i] = start_big_filler(i, creds[i]);
        KCHECK(fillers[i] != NULL);
        error[i] = 0;
        count[i] = filled_why(i, 60000, &error[i]);
    }
    /* The first: its own budget (a big flip window is more than one
     * screen, so fewer than 8 of them). */
    KCHECK(count[0] >= 2 && count[0] < 8);
    KCHECK_EQ(error[0], -EDQUOT);
    /* The second: refused sooner, by the account's. */
    KCHECK(count[1] >= 1 && count[1] < count[0]);
    KCHECK_EQ(error[1], -EDQUOT);
    /* Another account: as many as the first. */
    KCHECK_EQ(count[2], count[0]);
    KCHECK_EQ(error[2], -EDQUOT);
    KCHECK(put_file(FILL_DONE, ""));
    for (int i = 0; i < 3; i++)
        KCHECK_EQ(finish(fillers[i], 30000), 0);
    stop_desktop(desktop);
    forget_fill();
}
