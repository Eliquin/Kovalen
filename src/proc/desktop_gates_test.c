/*
 * desktop_gates_test.c - the desktop's trust gates on a real desktop
 * (audit 15; user/programs/desktop/gates.c, main.c, winlist.c, wm/wm.c).
 * The rules themselves, edge by edge, are the host check
 * tests/host/desk_gates_test.c; here each is seen working end to end.
 *
 *   agents     a program run for an agent, given the desktop's port as
 *              its handle 0 (a person's program could hand it over): its
 *              hello is welcome, its window refused -EACCES at once, its
 *              close and minimize of the person's window refused -EACCES
 *              (the window never hears a close), the window list gives it
 *              nothing, its lock is refused - each said in the log once
 *              with the rule (wmtest agent-desktop, perm-target).
 *   lock       Lock Now from a program in the background: refused; from
 *              the program whose window the person just pressed a key in:
 *              locks (the log names who asked); again at once: refused
 *              (wmtest lock-now, lock-ask).
 *   clients    one program holds CLIENTS_PER_PROGRAM connections and no
 *              more; the next is told -EMFILE on its port, and the wm
 *              library reports it at once, not after its time-out
 *              (wmtest hello-hold, hello-lib).
 *   orphans    a window whose answer the library no longer waits for is
 *              closed by the library, not left on the screen
 *              (wmtest late-create).
 *   system     the file chooser's window can't be closed or minimized by
 *              a program, only brought forward (wmtest choose-guarded).
 *   backlog    a busy program (not reading) whose backlog fills with wheel
 *              turns still gets the person's key releases, and the
 *              buffer of the maximized window lost with its message comes
 *              again once it reads (wmtest busy-keys).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "security/agents.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "abi/input.h"

/* desktop.h's limit: connections from one program file. */
#define CLIENTS_PER_PROGRAM 16

#define TARGET_FILE "/tmp/wmtest.target"
#define DONE_FILE   "/tmp/wmtest.done"
#define LOCK_UP     "/tmp/wmtest-lock.up"
#define HOLD_FILE   "/tmp/wmtest-hold."
#define HOLD_DONE   "/tmp/wmtest-hold.done"
#define STEP_FILE   "/tmp/wmtest-choose.step1"
#define BUSY_UP     "/tmp/wmtest-busy.up"
#define BUSY_DEAF   "/tmp/wmtest-busy.deaf"
#define BUSY_DONE   "/tmp/wmtest-busy.done"

/* --------------------------------------------------------- helpers -- */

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

static bool put_file(const char *path)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    vfs_close(f);
    return true;
}

/* The text of a small file, or "" ('\0'-ended in buffer[size]). */
static const char *read_small(const char *path, char *buffer, size_t size)
{
    buffer[0] = '\0';
    struct vfs_file *f;
    if (vfs_open(path, FILE_READ, &f) < 0)
        return buffer;
    long got = vfs_read(f, buffer, size - 1);
    vfs_close(f);
    buffer[got > 0 ? got : 0] = '\0';
    return buffer;
}

static long parse_long(const char *text)
{
    bool negative = *text == '-';
    long value = 0;
    for (text += negative; *text >= '0' && *text <= '9'; text++)
        value = value * 10 + (*text - '0');
    return negative ? -value : value;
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

/* wmtest with up to two arguments as ktuser; NULL if it can't start. */
static struct process *wmtest(const char *mode, const char *argument)
{
    const char *argv[] = { "wmtest", mode, argument };
    struct cred who = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_as("wmtest", argv, argument != NULL ? 3 : 2, NULL, "/", 0, &who, &p) < 0)
        return NULL;
    return p;
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred who = CRED_USER;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);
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

static void tap(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(60);
}

static void pointer_at(int32_t x, int32_t y, int32_t wheel)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, wheel, 0);
}

/* Lines of the kernel log since sequence `from` whose text holds every
 * one of `a` and `b` (b may be NULL). */
static struct klog_entry log_lines[256];

static uint64_t log_mark(void)
{
    struct klog_entries_info info;
    struct klog_entry none;
    klog_entries(UINT64_MAX, &none, 1, &info);
    return info.next;
}

static int log_count(uint64_t from, const char *a, const char *b)
{
    int count = 0;
    for (;;) {
        struct klog_entries_info info;
        size_t n = klog_entries(from, log_lines, 256, &info);
        for (size_t i = 0; i < n; i++)
            if (strstr(log_lines[i].text, a) != NULL &&
                (b == NULL || strstr(log_lines[i].text, b) != NULL))
                count++;
        if (n < 256)
            return count;
        from = log_lines[n - 1].sequence + 1;
    }
}

/* ---------------------------------------------------------- agents -- */

KTEST(desktop_refuses_an_agents_program_what_is_the_persons)
{
    if (screen_width() == 0)
        return;
    vfs_unlink(TARGET_FILE);
    vfs_unlink(DONE_FILE);
    uint32_t agent = 0;
    KCHECK_EQ(agent_create("ktgates", UID_USER, UID_ROOT, &agent), 0);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    uint64_t mark = log_mark();
    /* The person's window: it must hear no close, no minimize. */
    struct process *target = wmtest("perm-target", NULL);
    KCHECK(target != NULL);
    KCHECK(wait_file(TARGET_FILE, 10000));
    thread_sleep_ms(300);
    /* The agent's program, with the desktop's port as its handle 0. */
    struct port *port = port_lookup("desktop");
    KCHECK(port != NULL);
    struct process *p = NULL;
    char id[16];
    read_small(TARGET_FILE, id, sizeof id);
    if (port != NULL) {
        const char *argv[] = { "wmtest", "agent-desktop", id };
        struct spawn_std std = {
            .object = { &port->object, NULL, NULL },
            .rights = { RIGHT_SEND, 0, 0 },
        };
        struct cred who = CRED_USER;
        KCHECK_EQ(process_spawn_agent("wmtest", argv, 3, NULL, "/", 0, &who, &std, NULL, NULL,
                                      agent, &p), 0);
        kobject_put(&port->object);
    }
    KCHECK_EQ(finish(p, 30000), 0);
    KCHECK(put_file(DONE_FILE));
    KCHECK_EQ(finish(target, 30000), 0);
    /* Each refusal in the log, with the rule. */
    char who[48];
    ksnprintf(who, sizeof who, "agent %u's program", agent);
    KCHECK(log_count(mark, who, "request 2: refused") == 1);       /* WM_CREATE */
    KCHECK(log_count(mark, who, "request 13: refused") == 1);      /* WM_WINDOW_ACTION, once */
    KCHECK(log_count(mark, who, "request 11: refused") == 1);      /* WM_LIST_WINDOWS */
    KCHECK(log_count(mark, who, "request 7: refused") == 1);       /* WM_LOCK */
    KCHECK(log_count(mark, "locking the screen, asked by", NULL) == 0);
    stop_desktop(desktop);
    agent_remove(agent, UID_ROOT);
    vfs_unlink(TARGET_FILE);
    vfs_unlink(DONE_FILE);
}

/* ------------------------------------------------------------ lock -- */

KTEST(desktop_locks_only_for_the_persons_program_they_just_used)
{
    if (screen_width() == 0)
        return;
    vfs_unlink(LOCK_UP);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    uint64_t mark = log_mark();
    /* From the background: refused. */
    KCHECK_EQ(finish(wmtest("lock-now", NULL), 20000), 0);
    KCHECK(log_count(mark, "asked to lock the screen: refused",
                     "only the program whose window has the keys") == 1);
    KCHECK(log_count(mark, "locking the screen, asked by", NULL) == 0);
    /* From the window the person just pressed a key in: taken once; the
     * second, at once after, refused. */
    struct process *asker = wmtest("lock-ask", NULL);
    KCHECK(asker != NULL);
    KCHECK(wait_file(LOCK_UP, 10000));
    thread_sleep_ms(500);
    tap(KEY_K);
    KCHECK_EQ(finish(asker, 20000), 0);
    KCHECK(log_count(mark, "locking the screen, asked by /bin/wmtest", NULL) == 1);
    /* The second ask, at once: refused (too soon, or the lock screen has
     * the keys by then - either rule holds it). */
    KCHECK(log_count(mark, "asked to lock the screen: refused", NULL) == 2);
    stop_desktop(desktop);
    vfs_unlink(LOCK_UP);
}

/* --------------------------------------------------------- clients -- */

KTEST(desktop_holds_one_program_to_its_share_of_connections)
{
    if (screen_width() == 0)
        return;
    vfs_unlink(HOLD_DONE);
    vfs_unlink(HOLD_FILE "lib");
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *holders[CLIENTS_PER_PROGRAM + 1];
    int welcomed = 0;
    for (int i = 0; i <= CLIENTS_PER_PROGRAM; i++) {
        char n[8], path[48], text[16];
        ksnprintf(n, sizeof n, "%d", i);
        ksnprintf(path, sizeof path, HOLD_FILE "%d", i);
        vfs_unlink(path);
        holders[i] = wmtest("hello-hold", n);
        KCHECK(holders[i] != NULL);
        KCHECK(wait_file(path, 10000));
        thread_sleep_ms(50);
        long result = parse_long(read_small(path, text, sizeof text));
        if (i < CLIENTS_PER_PROGRAM)
            KCHECK_EQ(result, 0);
        else
            KCHECK_EQ(result, -EMFILE);         /* said on its port */
        welcomed += result == 0;
    }
    KCHECK_EQ(welcomed, CLIENTS_PER_PROGRAM);
    /* Through the library: the refusal at once, not after its 5 s. */
    KCHECK_EQ(finish(wmtest("hello-lib", NULL), 20000), 0);
    char text[32];
    const char *got = read_small(HOLD_FILE "lib", text, sizeof text);
    kprintf("    the library's connect: \"%s\" (error, ms)\n", got);
    KCHECK_EQ(parse_long(got), -EMFILE);
    const char *space = strchr(got, ' ');
    KCHECK(space != NULL && parse_long(space + 1) < 2000);
    KCHECK(put_file(HOLD_DONE));
    for (int i = 0; i <= CLIENTS_PER_PROGRAM; i++) {
        char path[48];
        ksnprintf(path, sizeof path, HOLD_FILE "%d", i);
        KCHECK_EQ(finish(holders[i], 20000), 0);
        vfs_unlink(path);
    }
    stop_desktop(desktop);
    vfs_unlink(HOLD_DONE);
    vfs_unlink(HOLD_FILE "lib");
}

/* --------------------------------------------------------- orphans -- */

KTEST(desktop_window_nobody_waits_for_is_closed_by_the_library)
{
    if (screen_width() == 0)
        return;
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    KCHECK_EQ(finish(wmtest("late-create", NULL), 20000), 0);
    stop_desktop(desktop);
}

/* ---------------------------------------------------------- system -- */

KTEST(desktop_keeps_the_choosers_window_from_other_programs)
{
    if (screen_width() == 0)
        return;
    vfs_unlink(STEP_FILE);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *test = wmtest("choose-guarded", NULL);
    KCHECK(test != NULL);
    KCHECK(wait_file(STEP_FILE, 30000));
    thread_sleep_ms(1500);
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish(test, 40000), 0);
    stop_desktop(desktop);
    vfs_unlink(STEP_FILE);
}

/* --------------------------------------------------------- backlog -- */

KTEST(desktop_keeps_a_busy_programs_key_releases_and_new_buffer)
{
    if (screen_width() == 0)
        return;
    vfs_unlink(BUSY_UP);
    vfs_unlink(BUSY_DEAF);
    vfs_unlink(BUSY_DONE);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *busy = wmtest("busy-keys", NULL);
    KCHECK(busy != NULL);
    KCHECK(wait_file(BUSY_UP, 10000));
    thread_sleep_ms(500);
    /* Thirteen keys held, M last: then it reads nothing. */
    for (uint16_t k = KEY_A; k <= KEY_M; k++) {
        input_report_key(k, true);
        thread_sleep_ms(30);
    }
    KCHECK(wait_file(BUSY_DEAF, 10000));
    thread_sleep_ms(100);
    /* The wheel over its window, a few hundred times, one by one: its
     * queue (64) and the backlog's ordinary places fill. */
    pointer_at(360, 330, 0);
    thread_sleep_ms(50);
    for (int i = 0; i < 300; i++) {
        pointer_at(360, 330, 1);
        thread_sleep_ms(4);
    }
    thread_sleep_ms(200);
    for (uint16_t k = KEY_A; k <= KEY_L; k++) {
        input_report_key(k, false);
        thread_sleep_ms(30);
    }
    /* Super+Up: maximized; its new buffer finds the backlog full. */
    input_report_key(KEY_LEFT_SUPER, true);
    thread_sleep_ms(30);
    tap(KEY_UP);
    input_report_key(KEY_LEFT_SUPER, false);
    thread_sleep_ms(30);
    input_report_key(KEY_M, false);
    thread_sleep_ms(300);
    KCHECK(put_file(BUSY_DONE));
    KCHECK_EQ(finish(busy, 30000), 0);
    stop_desktop(desktop);
    vfs_unlink(BUSY_UP);
    vfs_unlink(BUSY_DEAF);
    vfs_unlink(BUSY_DONE);
}
