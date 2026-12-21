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
