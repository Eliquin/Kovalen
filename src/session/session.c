/*
 * session.c - start the desktop after the boot, or the console.
 * The rules, and the console/graphics boundary, are in session.h.
 */
#include <stdint.h>
#include "session/session.h"
#include "shell/shell.h"
#include "shell/jobs.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/syscall_display.h"
#include "abi/syscall.h"
#include "abi/exceptions.h"
#include "boot/boot_info.h"
#include "boot/boot_timing.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/sha256.h"
#include "proc/accounts.h"
#include "proc/clipboard.h"
#include "proc/uaccess.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "session/homes.h"
#include "shell/common.h"
#include "sync/spinlock.h"
#include "fs/vfs.h"
#include "security/security.h"

#define DESKTOP_PROGRAM "desktop"
#define LOGIN_PROGRAM   "login"
#define END_WAIT_MS     3000            /* for the programs to end at logout */
/* After a crash, a short pause before the restart: the crashed desktop's
 * programs notice it is gone and close in the meantime. */
#define RESTART_DELAY_MS 500

/* ------------------------------------------------------------ state -- */

/*
 * Who is logged in, and the login screen's process. Under state_lock;
 * written only by the session thread, except `pending` (by the login
 * screen's SYS_LOGIN).
 */
static struct spinlock state_lock = SPINLOCK_INIT("session");
static bool        logged_in;
static struct cred user_cred;
static char        user_name[ACCOUNT_NAME_MAX];
static char        last_name[ACCOUNT_NAME_MAX];
static int64_t     login_pid;               /* the login screen; 0: none   */
static bool        pending;                 /* it logged someone in        */
static struct cred pending_cred;
static bool        pending_unsaved;         /* ...after a change not saved */
static char        pending_name[ACCOUNT_NAME_MAX];
static int64_t     desktop_pid;             /* the session's desktop, or 0 */
static uint64_t    desktop_ready_ms;        /* when it said ready; 0: not yet */
static uint64_t    ready_deadline_ms = SESSION_READY_DEADLINE_MS;

void session_set_ready_deadline(uint64_t milliseconds)
{
    ready_deadline_ms = milliseconds != 0 ? milliseconds : SESSION_READY_DEADLINE_MS;
}

/* jobs_wait_foreground_watched: false ends the program. */
struct start_watch {
    const char *name;
    uint64_t    started;
    bool        timed_out;
};

static bool ready_in_time(void *argument)
{
    struct start_watch *w = argument;
    if (__atomic_load_n(&desktop_ready_ms, __ATOMIC_ACQUIRE) != 0)
        return true;
    if (timer_uptime_ms() - w->started < ready_deadline_ms)
        return true;
    klog_fail("Session: %s did not say it was ready within %lu ms; ending it", w->name,
              ready_deadline_ms);
    w->timed_out = true;
    return false;
}
static bool        logout_requested;

static bool unsaved_change(int err);        /* the forced change, below */

struct cred session_cred(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    struct cred c = logged_in ? user_cred : cred_current();
    spin_unlock_irqrestore(&state_lock, flags);
    return c;
}

bool session_user(char *name, size_t size, struct cred *out)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool in = logged_in;
    if (in) {
        if (name != NULL)
            strlcpy(name, user_name, size);
        if (out != NULL)
            *out = user_cred;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    return in;
}

const char *session_desktop_program(void)
{
    return DESKTOP_PROGRAM;
}

const char *session_desktop_unavailable(void)
{
    if (screen_width() == 0) {
        /* Say exactly why: "no usable screen (the graphics mode is ...)". */
        static char reason[sizeof boot_info()->framebuffer_problem + 32];
        ksnprintf(reason, sizeof reason, "no usable screen (%s)",
                  boot_info()->framebuffer_problem[0] ? boot_info()->framebuffer_problem
                                                      : "unknown reason");
        return reason;
    }
    if (!display_available())
        return "graphics are not available (see 'log problems')";
    const void *image;
    size_t size;
    if (!program_find(DESKTOP_PROGRAM, &image, &size))
        return "the desktop program is not on the boot disk";
    return NULL;
}

const char *session_end_name(enum session_end end)
{
    switch (end) {
    case SESSION_LEFT:       return "closed by the user";
    case SESSION_FAILED:     return "stopped with an error";
    case SESSION_GAVE_UP:    return "crashed too often";
    case SESSION_CANT_START: return "could not be started";
    case SESSION_NEVER_READY: return "failed while starting";
    }
    return "ended";
}

/*
 * Remember when the desktop crashed; true if that makes too many crashes
 * in the window. `times` holds up to SESSION_MAX_CRASHES entries.
 */
static bool too_many_crashes(uint64_t *times, int *count, uint64_t now)
{
    int kept = 0;
    for (int i = 0; i < *count; i++)
        if (now - times[i] < SESSION_CRASH_WINDOW_MS)
            times[kept++] = times[i];
    *count = kept;
    times[(*count)++] = now;
    return *count >= SESSION_MAX_CRASHES;
}

enum session_end session_run(const char *const *argv, size_t argc, const char *cwd)
{
    uint64_t crash_times[SESSION_MAX_CRASHES];
    int crash_count = 0;
    int start_failures = 0;             /* in a row, before "ready" */
    for (unsigned attempt = 1;; attempt++) {
        struct process *p;
        /* SPAWN_FOREGROUND: it owns the screen and input from its first
         * instruction - nothing can slip in between (session.h). */
        /* The desktop is the logged-in user's, whoever asks for it - even
         * a shell that `su`-ed to root. */
        struct cred user = session_cred();
        int err = process_spawn_as(argv[0], argv, argc, NULL, cwd, SPAWN_FOREGROUND, &user,
                                   &p);
        if (err < 0) {
            klog_fail("Session: can't start %s: %s", argv[0], error_name(err));
            return SESSION_CANT_START;
        }
        klog_info("Session: %s started (process %ld%s)", argv[0], process_pid(p),
                  attempt > 1 ? ", restarted" : "");
        boot_step_reached(BOOT_STEP_DESKTOP_STARTED);

        /* jobs_wait_foreground gives our reference back, so keep one of
         * our own to ask afterwards HOW it was ended. */
        struct process *watched = process_find(process_pid(p));
        __atomic_store_n(&desktop_ready_ms, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&desktop_pid, process_pid(p), __ATOMIC_RELEASE);
        struct start_watch watch = { argv[0], timer_uptime_ms(), false };
        int code = jobs_wait_foreground_watched(p, ready_in_time, &watch);
        __atomic_store_n(&desktop_pid, 0, __ATOMIC_RELEASE);
        /* Item 7 (Boot hardening): did it get as far as "ready"? A crash
         * before is a broken start - restarting rarely helps - and one
         * after is a crash of a working desktop, restarted as before. */
        bool was_ready = __atomic_load_n(&desktop_ready_ms, __ATOMIC_ACQUIRE) != 0;
        if (was_ready)
            start_failures = 0;
        if (watch.timed_out) {
            if (watched != NULL)
                process_put(watched);
            if (++start_failures >= SESSION_MAX_START_FAILURES) {
                klog_fail("Session: %s failed while starting %d times in a row; not "
                          "restarting it", argv[0], start_failures);
                return SESSION_NEVER_READY;
            }
            kprintf("%s did not start in time; trying once more...\n", argv[0]);
            thread_sleep_ms(RESTART_DELAY_MS);
            continue;
        }
        int64_t ended_by = watched != NULL ? process_ended_by(watched) : 0;
        if (watched != NULL)
            process_put(watched);

        /*
         * Ended from a task manager (SYS_PROCESS_END): the person wanted
         * THIS desktop gone - typically because it stopped responding -
         * not to leave the graphical session. So it is started again,
         * like after a crash, and counted like one: something that ends
         * the desktop over and over is not left to loop forever.
         * (Ctrl+C, the other way to get EXIT_KILLED, still means "leave".)
         */
        if (code == EXIT_KILLED && ended_by != 0) {
            klog_info("Session: %s was ended by process %ld; starting it again",
                      argv[0], ended_by);
            if (too_many_crashes(crash_times, &crash_count, timer_uptime_ms())) {
                klog_fail("Session: %s ended %d times within %d seconds; not restarting it",
                          argv[0], crash_count, SESSION_CRASH_WINDOW_MS / 1000);
                return SESSION_GAVE_UP;
            }
            thread_sleep_ms(RESTART_DELAY_MS);
            continue;
        }
        if (code == 0 || code == EXIT_KILLED) {
            klog_info("Session: %s closed (%s)", argv[0],
                      code == 0 ? "by the user" : "stopped with Ctrl+C");
            return SESSION_LEFT;
        }
        if (!EXIT_IS_CRASH(code)) {
            klog_warn("Session: %s stopped with exit code %d%s", argv[0], code,
                      was_ready ? "" : " while starting");
            return SESSION_FAILED;
        }

        if (!was_ready) {
            klog_warn("Session: %s failed while starting (crashed before it was ready): %s",
                      argv[0], exception_name_of(EXIT_CRASH_VECTOR(code)));
            if (++start_failures >= SESSION_MAX_START_FAILURES) {
                klog_fail("Session: %s failed while starting %d times in a row; not "
                          "restarting it", argv[0], start_failures);
                return SESSION_NEVER_READY;
            }
            kprintf("%s failed while starting; trying once more...\n", argv[0]);
            thread_sleep_ms(RESTART_DELAY_MS);
            continue;
        }
        klog_warn("Session: %s crashed after it was ready: %s", argv[0],
                  exception_name_of(EXIT_CRASH_VECTOR(code)));
        if (too_many_crashes(crash_times, &crash_count, timer_uptime_ms())) {
            klog_fail("Session: %s crashed %d times within %d seconds; "
                      "not restarting it", argv[0], crash_count, SESSION_CRASH_WINDOW_MS / 1000);
            return SESSION_GAVE_UP;
        }
        kprintf("%s crashed; starting it again...\n", argv[0]);
        thread_sleep_ms(RESTART_DELAY_MS);
    }
}

enum session_end session_run_desktop(const char *cwd)
{
    const char *argv[] = { DESKTOP_PROGRAM };
    return session_run(argv, 1, cwd);
}

/* ------------------------------------------------------------ login -- */

int64_t session_sys_login(uint32_t op, const char *name, const char *password,
                          struct login_info *info)
{
    struct process *me = process_current();
    if (op == LOGIN_INFO) {
        struct login_info out;
        memset(&out, 0, sizeof out);
        out.flags = (account_root_password_is_default() ? LOGIN_FLAG_DEFAULT_ROOT : 0) |
                    (accounts_persistent() ? 0 : LOGIN_FLAG_IN_MEMORY) |
                    (account_must_change_password("root") ? LOGIN_FLAG_MUST_CHANGE : 0);
        out.accounts = (uint32_t)account_count();
        uint64_t flags = spin_lock_irqsave(&state_lock);
        strlcpy(out.last_name, last_name, sizeof out.last_name);
        spin_unlock_irqrestore(&state_lock, flags);
        return copy_to_user(info, &out, sizeof out) < 0 ? -EFAULT : 0;
    }
    if (op == LOGIN_LOGOUT) {
        struct cred caller = me != NULL ? process_cred(me) : cred_current();
        uint64_t flags = spin_lock_irqsave(&state_lock);
        int err = !logged_in ? -ENOENT
                : cred_is_root(&caller) || caller.uid == user_cred.uid ? 0 : -EPERM;
        spin_unlock_irqrestore(&state_lock, flags);
        if (err == 0)
            session_request_logout();
        return err;
    }
    if (op == LOGIN_READY) {
        int64_t pid = me != NULL ? process_pid(me) : 0;
        if (pid == 0 || pid != __atomic_load_n(&desktop_pid, __ATOMIC_ACQUIRE))
            return -EPERM;
        uint64_t now = timer_uptime_ms(), expected = 0;
        if (now == 0)
            now = 1;
        if (__atomic_compare_exchange_n(&desktop_ready_ms, &expected, now, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            klog_info("Session: the desktop is ready (process %ld)", pid);
            boot_step_reached(BOOT_STEP_DESKTOP_READY);
        }
        return 0;
    }
    if (op == LOGIN_UNLOCK) {
        /* The desktop's lock screen: only it may ask, and only about the
         * user logged in (whose name it doesn't even pass). A wrong
         * password costs the same delay as at the login screen, so this
         * is no faster way to guess. */
        char who_name[ACCOUNT_NAME_MAX], secret[ACCOUNT_PASSWORD_MAX + 1];
        uint64_t f = spin_lock_irqsave(&state_lock);
        bool is_desktop = me != NULL && desktop_pid != 0 && process_pid(me) == desktop_pid;
        bool someone = logged_in;
        strlcpy(who_name, user_name, sizeof who_name);
        spin_unlock_irqrestore(&state_lock, f);
        if (!is_desktop)
            return -EPERM;
        if (!someone)
            return -ENOENT;
        long got = copy_string_from_user(secret, password, sizeof secret);
        if (got < 0) {
            secure_zero(secret, sizeof secret);
            return got == -ENAMETOOLONG ? -EACCES : got;
        }
        int verdict = account_check_password(who_name, secret, NULL);
        secure_zero(secret, sizeof secret);
        return verdict;
    }
    if (op == LOGIN_WAIT) {
        /* How long a name must wait after wrong passwords: for the login
         * screen's and the lock screen's "Try again in 8 s" - only them,
         * so other programs can't watch someone's tries. */
        uint64_t f = spin_lock_irqsave(&state_lock);
        bool asker = me != NULL && ((login_pid != 0 && process_pid(me) == login_pid) ||
                                    (desktop_pid != 0 && process_pid(me) == desktop_pid));
        spin_unlock_irqrestore(&state_lock, f);
        if (!asker)
            return -EPERM;
        char who_name[ACCOUNT_NAME_MAX];
        long got = copy_string_from_user(who_name, name, sizeof who_name);
        if (got < 0)
            return got == -ENAMETOOLONG ? 0 : got;      /* no such account: no wait */
        return (int64_t)account_wait_ms(who_name);
    }
    if (op != LOGIN_TRY && op != LOGIN_CHANGE)
        return -EINVAL;

    /* Only the login screen the session is waiting for. */
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool allowed = me != NULL && login_pid != 0 && process_pid(me) == login_pid && !pending;
    spin_unlock_irqrestore(&state_lock, flags);
    if (!allowed)
        return -EPERM;

    char user[ACCOUNT_NAME_MAX], secret[ACCOUNT_PASSWORD_MAX + 1];
    long n = copy_string_from_user(user, name, sizeof user);
    if (n < 0)
        return n == -ENAMETOOLONG ? -EACCES : n;
    n = copy_string_from_user(secret, password, sizeof secret);
    if (n < 0) {
        secure_zero(secret, sizeof secret);
        return n == -ENAMETOOLONG ? -EACCES : n;
    }
    struct cred who;
    int err;
    bool unsaved = false;
    if (op == LOGIN_CHANGE) {
        /* The forced change (S10): the old password again, and the new
         * one in the 4th argument. Right: logged in, like LOGIN_TRY. */
        if (!account_must_change_password(user)) {
            secure_zero(secret, sizeof secret);
            return -EINVAL;             /* only for a forced change */
        }
        char fresh[ACCOUNT_PASSWORD_MAX + 1];
        n = copy_string_from_user(fresh, (const char *)(void *)info, sizeof fresh);
        if (n < 0) {
            secure_zero(secret, sizeof secret);
            secure_zero(fresh, sizeof fresh);
            return n == -ENAMETOOLONG ? -EINVAL : n;
        }
        err = account_change_password(user, secret, fresh);
        secure_zero(fresh, sizeof fresh);
        unsaved = unsaved_change(err);
        if (unsaved)
            err = 0;                    /* the owner must never be locked out */
        struct account_entry a;
        if (err == 0 && account_by_name(user, &a))
            who = (struct cred){ a.uid, a.gid };
        else if (err == 0)
            err = -ENOENT;
    } else {
        err = account_check_password(user, secret, &who);
        /* Right, but root still has its built-in password: not yet. */
        if (err == 0 && account_must_change_password(user))
            err = LOGIN_CHANGE_REQUIRED;
    }
    secure_zero(secret, sizeof secret);
    if (err != 0)
        return err;
    flags = spin_lock_irqsave(&state_lock);
    pending = true;
    pending_unsaved = unsaved;
    pending_cred = who;
    strlcpy(pending_name, user, sizeof pending_name);
    spin_unlock_irqrestore(&state_lock, flags);
    boot_step_reached(BOOT_STEP_PASSWORD_ACCEPTED);
    return 0;
}

void session_frame_shown(int64_t pid)
{
    if (pid == 0)
        return;
    if (pid == __atomic_load_n(&login_pid, __ATOMIC_ACQUIRE))
        boot_step_reached(BOOT_STEP_LOGIN_SHOWN);
    else if (pid == __atomic_load_n(&desktop_pid, __ATOMIC_ACQUIRE))
        boot_step_reached(BOOT_STEP_DESKTOP_FRAME);
}

void session_request_logout(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    logout_requested = logged_in;
    int64_t pid = desktop_pid;
    spin_unlock_irqrestore(&state_lock, flags);
    /* The desktop ending is the end of a graphical session. (In the
     * console, the shell checks logout_requested after each command.) */
    if (pid != 0) {
        struct process *p = process_find(pid);
        if (p != NULL) {
            process_kill(p);
            process_put(p);
        }
    }
}

bool session_logout_requested(void)
{
    return __atomic_load_n(&logout_requested, __ATOMIC_ACQUIRE);
}

enum login_result { LOGIN_DONE, LOGIN_NONE, LOGIN_BROKEN };

/* The login screen: a program running as nobody. */
static enum login_result login_graphical(void)
{
    const char *argv[] = { LOGIN_PROGRAM };
    struct process *p;
    struct cred nobody = CRED_NOBODY;
    int err = process_spawn_as(LOGIN_PROGRAM, argv, 1, NULL, "/", SPAWN_FOREGROUND, &nobody, &p);
    if (err < 0) {
        klog_fail("Session: can't start the login screen: %s", error_name(err));
        return LOGIN_BROKEN;
    }
    uint64_t flags = spin_lock_irqsave(&state_lock);
    login_pid = process_pid(p);
    pending = false;
    spin_unlock_irqrestore(&state_lock, flags);
    klog_info("Session: login screen started (process %ld)", process_pid(p));
    int code = jobs_wait_foreground(p);
    flags = spin_lock_irqsave(&state_lock);
    login_pid = 0;
    bool done = pending;
    bool unsaved = pending_unsaved;
    pending = pending_unsaved = false;
    spin_unlock_irqrestore(&state_lock, flags);
    /* S10, enforced here and not only in the login screen: root with the
     * built-in password gets no session, whatever the screen said. (The
     * kernel never sets `pending` for it; this is the second lock.) The
     * exception: the new password was given but could not be saved
     * (unsaved_change) - then root is let in this once. */
    if (done && !unsaved && account_must_change_password(pending_name)) {
        klog_fail("Session: refused a login as '%s' with the built-in password", pending_name);
        security_event(SECURITY_EVENT_LOGIN_FAILED, UID_NOBODY, process_pid(p), pending_name,
                       "refused: the built-in password must be changed first");
        done = false;
    }
    flags = spin_lock_irqsave(&state_lock);
    if (done) {
        logged_in = true;
        logout_requested = false;
        user_cred = pending_cred;
        strlcpy(user_name, pending_name, sizeof user_name);
        strlcpy(last_name, pending_name, sizeof last_name);
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (done) {
        security_event(SECURITY_EVENT_LOGIN_OK, pending_cred.uid, 0, pending_name,
                       "logged in at the login screen");
        return LOGIN_DONE;
    }
    if (EXIT_IS_CRASH(code)) {
        klog_warn("Session: the login screen crashed: %s",
                  exception_name_of(EXIT_CRASH_VECTOR(code)));
        return LOGIN_BROKEN;
    }
    klog_info("Session: the login screen ended (exit code %d) without a login", code);
    return LOGIN_NONE;
}

/*
 * The forced change was refused AFTER the old password was found right:
 * the new one could not be saved (a full or read-only disk, out of
 * memory). Refusing the login then would lock the owner out of their own
 * machine for as long as the disk stays that way - so they are let in
 * with the built-in password this once, and it is said loudly. True in
 * that case.
 */
static bool unsaved_change(int err)
{
    if (err == 0 || err == -EACCES || err == -EINVAL || err == -EAGAIN)
        return false;
    klog_fail("Session: root's new password could not be saved (%s): logged in with the "
              "built-in one this time; change it with 'passwd'", error_name(err));
    security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "root",
                   "new password not saved (%s): logged in with the built-in one",
                   error_name(err));
    return true;
}

/* At the console: wait out a name's wait after wrong passwords, saying
 * how long (S10). */
static void console_wait(const char *name)
{
    uint64_t ms = account_wait_ms(name);
    if (ms == 0)
        return;
    kprintf("Too many wrong passwords. Try again in %lu s...\n", (ms + 999) / 1000);
    thread_sleep_ms(ms);
}

/* At the console: root still has "toor" - choose a new password before
 * anything else (S10). True once it is changed. */
static bool console_forced_change(const char *name, const char *old_password)
{
    char fresh[ACCOUNT_PASSWORD_MAX + 1], again[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("\n%s still has the built-in password. Choose a new one now\n"
            "(at least %d characters, not the built-in one).\n", name, LOGIN_NEW_PASSWORD_MIN);
    for (int tries = 0; tries < 5; tries++) {
        kprintf("New password: ");
        shell_read_secret(fresh, sizeof fresh);
        kprintf("The same again: ");
        shell_read_secret(again, sizeof again);
        bool same = strcmp(fresh, again) == 0;
        secure_zero(again, sizeof again);
        if (!same) {
            kprintf("The two don't match.\n");
        } else if (!account_new_password_acceptable(fresh)) {
            kprintf("Not that one: at least %d characters, no control characters, and not "
                    "the built-in password.\n", LOGIN_NEW_PASSWORD_MIN);
        } else {
            int err = account_change_password(name, old_password, fresh);
            secure_zero(fresh, sizeof fresh);
            if (err == 0) {
                kprintf("Password changed%s.\n", accounts_persistent() ? ""
                        : " (kept in memory only: no system disk)");
                return true;
            }
            kprintf("Can't save the new password: %s\n", error_name(err));
            if (unsaved_change(err)) {
                kprintf("Logged in with the built-in password this time.\n");
                return true;
            }
            return false;
        }
        secure_zero(fresh, sizeof fresh);
    }
    return false;
}

/* At the console: "login:", "Password:". */
static void login_console(void)
{
    char name[SHELL_LINE_MAX], secret[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("\n");
    if (account_must_change_password("root"))
        kprintf("(root's password is still the built-in one: logging in as root asks for "
                "a new one)\n");
    for (;;) {
        shell_color(SHELL_WHITE);
        kprintf("Kovalen login: ");
        shell_read_line(name, sizeof name);
        line_history_clear(&shell_session()->history);
        shell_color(SHELL_GRAY);
        if (name[0] == '\0')
            continue;
        console_wait(name);
        kprintf("Password: ");
        shell_read_secret(secret, sizeof secret);
        struct cred who;
        int err = account_check_password(name, secret, &who);
        if (err == -EAGAIN) {
            /* Someone else tried this name meanwhile: wait, then once more. */
            console_wait(name);
            err = account_check_password(name, secret, &who);
        }
        if (err == 0 && account_must_change_password(name) &&
            !console_forced_change(name, secret))
            err = -EACCES;
        secure_zero(secret, sizeof secret);
        if (err == 0) {
            uint64_t flags = spin_lock_irqsave(&state_lock);
            logged_in = true;
            logout_requested = false;
            user_cred = who;
            strlcpy(user_name, name, sizeof user_name);
            strlcpy(last_name, name, sizeof last_name);
            spin_unlock_irqrestore(&state_lock, flags);
            security_event(SECURITY_EVENT_LOGIN_OK, who.uid, 0, name,
                           "logged in at the console");
            return;
        }
        if (err == -EAGAIN)
            kprintf("Too many wrong passwords; wait and try again.\n\n");
        else
            kprintf("Wrong name or password.\n\n");
    }
}

/* ----------------------------------------------------------- logout -- */

/* Stop every program (all of them are the user's: one session at a
 * time), and wait for them to be gone. */
static void end_all_programs(void)
{
    struct process_entry *list = kmalloc(sizeof *list * 64);
    if (list == NULL)
        return;
    uint64_t start = timer_uptime_ms();
    for (;;) {
        size_t count = process_list(list, 64, 0);
        size_t running = 0;
        for (size_t i = 0; i < count; i++) {
            if (list[i].state != PROCESS_ENTRY_RUNNING)
                continue;
            struct process *p = process_find(list[i].pid);
            if (p == NULL)
                continue;
            /* Process 1 and the security service are the system's, not
             * the user's: they stay. */
            if (!process_unstoppable(p)) {
                running++;
                process_kill(p);
            }
            process_put(p);
        }
        if (running == 0 || timer_uptime_ms() - start > END_WAIT_MS)
            break;
        thread_sleep_ms(20);
    }
    kfree(list);
}

/* Empty /tmp: the next person mustn't find this one's files. */
static void empty_tmp(void)
{
    struct vfs_file *dir;
    struct file_entry entry;
    char path[FILE_PATH_MAX];
    for (int i = 0; i < 4096; i++) {
        if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) < 0)
            return;
        int r = vfs_readdir(dir, &entry);
        vfs_close(dir);
        if (r <= 0)
            return;
        ksnprintf(path, sizeof path, "/tmp/%s", entry.name);
        if (homes_delete_tree(path) < 0)
            return;                     /* (in use: leave the rest) */
    }
}

static void logout(void)
{
    char name[ACCOUNT_NAME_MAX];
    session_user(name, sizeof name, NULL);
    cred_set_current(CRED_ROOT);
    end_all_programs();
    jobs_release_all();
    clipboard_clear(0);
    empty_tmp();
    homes_session_end();
    account_session_set(UID_ROOT);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    logged_in = false;
    logout_requested = false;
    memset(&user_cred, 0, sizeof user_cred);
    user_name[0] = '\0';
    spin_unlock_irqrestore(&state_lock, flags);
    shell_console_reset("/");
    vfs_sync_all();
    kprintf("\f");                     /* nothing of theirs left on the screen */
    klog_info("Session: '%s' logged out", name);
}

/* --------------------------------------------------------- sessions -- */

/* Someone is logged in: their desktop (or the console) until they log
 * out. */
static void user_session(bool graphical)
{
    char name[ACCOUNT_NAME_MAX], home[FILE_PATH_MAX];
    struct cred who;
    session_user(name, sizeof name, &who);
    int err = homes_session_begin(name, who.uid, home);
    if (err < 0) {
        klog_warn("Session: no home folder for '%s' (%s)", name, error_name(err));
        strlcpy(home, "/", sizeof home);
    }
    account_session_set(who.uid);
    klog_info("Session: '%s' logged in", name);
    cred_set_current(who);
    shell_console_reset(home);
    if (graphical) {
        enum session_end end = session_run_desktop(home);
        if (end == SESSION_LEFT || session_logout_requested()) {
            logout();
            return;
        }
        kprintf("\nThe desktop %s. You are at the console; 'desktop' tries again,\n"
                "'log problems' shows what went wrong, 'logout' logs you out.\n",
                session_end_name(end));
    } else {
        kprintf("Welcome, %s. Type 'help' to see what you can do; 'logout' when you "
                "are done.\n\n", name);
    }
    shell_run_session();
    logout();
}

/* Why the console was chosen, or NULL for the graphical login. */
static const char *console_reason(void)
{
    if (boot_cmdline_has("console"))
        return "the boot menu asked for the console";
    const char *reason = session_desktop_unavailable();
    if (reason != NULL)
        return reason;
    const void *image;
    size_t size;
    if (!program_find(LOGIN_PROGRAM, &image, &size))
        return "the login program is not on the boot disk";
    return NULL;
}

void session_start(void)
{
    /* The session itself acts as root: it arranges the homes and starts
     * the login screen. Whoever logs in gets their own credentials. */
    cred_set_current(CRED_ROOT);
    /* The protected security service, before anyone can log in (S4). */
    security_service_start();
    if (boot_cmdline_has("test-keep-default-password"))
        klog_warn("Session: TEST BOOT (test-keep-default-password): root may log in with the "
                  "built-in password without changing it");
    const char *reason = console_reason();
    bool graphical = reason == NULL;
    if (graphical)
        klog_info("Session: starting the login screen");
    else
        klog_info("Session: console, because %s", reason);
    uint64_t broken_times[SESSION_MAX_CRASHES];
    int broken_count = 0;
    for (;;) {
        homes_refresh();
        if (graphical) {
            enum login_result r = login_graphical();
            if (r == LOGIN_DONE) {
                user_session(true);
                continue;
            }
            if (r == LOGIN_BROKEN &&
                too_many_crashes(broken_times, &broken_count, timer_uptime_ms())) {
                klog_fail("Session: the login screen keeps failing; using the console");
                graphical = false;
            }
            if (r == LOGIN_BROKEN && graphical) {
                thread_sleep_ms(RESTART_DELAY_MS);
                continue;
            }
            /* Ended on purpose (Ctrl+Alt+Backspace): log in at the
             * console this once. */
        }
        login_console();
        user_session(false);
    }
}
