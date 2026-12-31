/*
 * desktop_notify_test.c - a program's notification on a real desktop,
 * named and switched per app (desktop/notify.c "PER APP", wm/protocol.h
 * WM_NOTIFY, Settings > Notifications).
 *
 * ktuser is logged in and the desktop runs as them. The `notify` command
 * sends one notification and ends at once - the case the fresh review of
 * wip/settings-up was about: a sender gone before the desktop asks the
 * kernel who it was can't be named, so its notification is refused (it
 * could be a switched-off app's child). wm_notify therefore waits for the
 * desktop's word that it was named, and this test checks the whole way:
 *
 *   named     `notify Hello` ends with 0, and the desktop's record
 *             (/config/notifyrecord.conf, saved within
 *             NOTIFY_RECORD_SAVE_MS) counts one shown for "bin:notify";
 *   held      the desktop suspended while `notify Held` sends, notify
 *             reaped if it ended meanwhile: still named (it waited for
 *             the desktop's word) - shown 2;
 *   live      `notify --live --progress 50 --left 30 Live` (K1310 step 2):
 *             a live progress island, named and counted as shown (3); no
 *             input to read, so notify waits for its island's end - the
 *             pop-up time - and ends with 0; `--progress 150` is refused
 *             by notify itself (2), sending nothing;
 *   switched  with "bin:notify" switched off in /config/notifications.conf
 *   off       (as Settings writes it), the next one is counted dropped.
 *
 * The key is notify_key("bin:notify"): "s" + FNV-1a-64 in hex, pinned
 * here as the host test pins another (tests/host/settings_rules_test.c).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "session/homes.h"
#include "session/session.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

#define NOTIFY_KEY   "s59f5890a8e74f345"        /* notify_key("bin:notify") */
#define RECORD_FILE  "/config/notifyrecord.conf"
#define SWITCH_FILE  "/config/notifications.conf"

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

static void stop(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code = -1;
    process_wait(p, &code, false, timer_deadline_ms(5000));
    process_release(p);
}

/* `notify TITLE` as ktuser: its exit code, or -1 (not started, or not
 * ended within 10 s - wm_notify waits at most WM_NOTIFY_ANSWER_MS).
 * With `held` (the desktop): the desktop is suspended while notify sends,
 * and notify, if it has ended by then, is reaped before the desktop goes
 * on - so a notify that didn't wait for the desktop's word is gone when
 * the desktop asks who sent it (the race the waiting closes, made sure). */
static int run_notify_held(const char *title, struct process *held)
{
    const char *argv[] = { "notify", title };
    struct cred who = CRED_USER;
    struct process *p = NULL;
    if (held != NULL && process_set_suspended(held, true) < 0)
        return -1;
    if (process_spawn_as("notify", argv, 2, NULL, "/", 0, &who, &p) < 0 || p == NULL) {
        if (held != NULL)
            (void)process_set_suspended(held, false);
        return -1;
    }
    int code = -1;
    if (held != NULL) {
        thread_sleep_ms(800);           /* well inside WM_NOTIFY_ANSWER_MS */
        bool ended = process_wait(p, &code, false, timer_deadline_ms(50)) == 0;
        if (ended)
            process_release(p);         /* gone: nobody can name it now */
        (void)process_set_suspended(held, false);
        if (ended)
            return code;
    }
    if (process_wait(p, &code, false, timer_deadline_ms(10000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(5000));
        code = -1;
    }
    process_release(p);
    return code;
}

static int run_notify(const char *title)
{
    return run_notify_held(title, NULL);
}

/* `notify ARGS...` as ktuser: its exit code, or -1 (not started, or not
 * ended within `ms`). */
static int run_notify_argv(const char *const *argv, int argc, uint64_t ms)
{
    struct cred who = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_as("notify", argv, argc, NULL, "/", 0, &who, &p) < 0 || p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(5000));
        code = -1;
    }
    process_release(p);
    return code;
}

static void put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
    vfs_chown(path, UID_USER, GID_USERS);
}

/* The number `key` has in `[section]` of the record, or -1. */
static long record_value(const char *section, const char *key)
{
    static char text[8192];
    struct vfs_file *f;
    if (vfs_open(RECORD_FILE, FILE_READ, &f) < 0)
        return -1;
    long got = vfs_read(f, text, sizeof text - 1);
    vfs_close(f);
    if (got <= 0)
        return -1;
    text[got] = '\0';
    char head[32];
    ksnprintf(head, sizeof head, "[%s]", section);
    const char *at = strstr(text, head);
    if (at == NULL)
        return -1;
    const char *end = strstr(at + 1, "\n[");
    size_t key_len = strlen(key);
    for (const char *line = strchr(at, '\n'); line != NULL && (end == NULL || line < end);
         line = strchr(line + 1, '\n')) {
        const char *p = line + 1;
        if (strncmp(p, key, key_len) != 0)
            continue;
        p += key_len;
        while (*p == ' ' || *p == '=')
            p++;
        long n = 0;
        bool digits = false;
        for (; *p >= '0' && *p <= '9'; p++, digits = true)
            n = n * 10 + (*p - '0');
        return digits ? n : -1;
    }
    return -1;
}

/* Wait (at most `ms`) until the record says `want` for the key. */
static bool record_becomes(const char *section, long want, uint64_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    while (record_value(section, NOTIFY_KEY) != want && timer_ticks() < deadline)
        thread_sleep_ms(200);
    return record_value(section, NOTIFY_KEY) == want;
}

KTEST(desktop_names_a_notify_that_ends_at_once_and_keeps_its_switch)
{
    if (screen_width() < 640 || screen_height() < 480) {
        kprintf("    (skipped: the screen is %lux%lu)\n", (unsigned long)screen_width(),
                (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    (void)vfs_unlink(RECORD_FILE);
    (void)vfs_unlink(SWITCH_FILE);
    struct process *desktop = start_desktop();
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);

    int first = run_notify("Hello");
    bool shown = record_becomes("shown", 1, 25000);
    long dropped_before = record_value("dropped", NOTIFY_KEY);
    /* the desktop held while notify sends: named all the same, because
     * notify waits for its word */
    int held = run_notify_held("Held", desktop);
    bool shown_held = record_becomes("shown", 2, 25000);

    static const char *const live_argv[] = { "notify", "--live", "--progress", "50",
                                             "--left", "30", "Live" };
    int live = run_notify_argv(live_argv, 7, 30000);
    bool shown_live = record_becomes("shown", 3, 25000);
    static const char *const bad_argv[] = { "notify", "--live", "--progress", "150", "Bad" };
    int bad = run_notify_argv(bad_argv, 5, 10000);

    put_text(SWITCH_FILE, "[apps]\n" NOTIFY_KEY " = false\n");
    int second = run_notify("Blocked");
    bool dropped = record_becomes("dropped", 1, 25000);
    long shown_after = record_value("shown", NOTIFY_KEY);

    stop(desktop);
    (void)vfs_unlink(RECORD_FILE);
    (void)vfs_unlink(SWITCH_FILE);
    process_set_foreground(0);
    input_reset_state();
    session_test_desktop_pid(0);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);

    KCHECK(desktop != NULL);
    KCHECK_EQ(first, 0);
    KCHECK(shown);                      /* named, though it ended at once */
    KCHECK_EQ(dropped_before, 0);
    KCHECK_EQ(held, 0);
    KCHECK(shown_held);                 /* named while the desktop was held */
    KCHECK_EQ(second, 0);
    KCHECK_EQ(live, 0);                 /* its island ended by itself */
    KCHECK(shown_live);
    KCHECK_EQ(bad, 2);
    KCHECK(dropped);                    /* the switch counts at once */
    KCHECK_EQ(shown_after, 3);
}
