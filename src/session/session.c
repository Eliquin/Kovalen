/*
 * session.c - who is logged in, the login screen's and the desktop's
 * processes, the console thread, the rescue console, and SYS_SESSION.
 * The policy (graphical or console, restarts, deadlines) is sessionk's,
 * a service of initk: session.h has the split, abi/session.h the calls.
 */
#include <stdint.h>
#include "session/session.h"
#include "session/secure.h"
#include "session/rootrun.h"
#include "session/rootprompt.h"
#include "shell/shell.h"
#include "shell/jobs.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/syscall_display.h"
#include "proc/syscall_process.h"
#include "abi/syscall.h"
#include "abi/session.h"
#include "abi/exceptions.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"    /* boot_weakening_option */
#include "boot/boot_timing.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "input/keymap.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/sha256.h"
#include "proc/accounts.h"
#include "fs/storage.h"
#include "proc/clipboard.h"
#include "proc/uaccess.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "session/homes.h"
#include "session/vault.h"
#include "shell/common.h"
#include "shell/homes_cmds.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "security/security.h"
#include "lib/password_rule.h"         /* PASSWORD_RULE_TEXT (K1435) */

#define DESKTOP_PROGRAM "desktop"
#define LOGIN_PROGRAM   "login"
#define END_WAIT_MS     3000            /* for the programs to end at logout */

/* ------------------------------------------------------------ state -- */

/*
 * Who is logged in, the login screen's and the desktop's processes, and
 * the console thread's work. Under state_lock.
 */
static struct spinlock state_lock = SPINLOCK_INIT("session");
static bool        logged_in;
static struct cred user_cred;
static char        user_name[ACCOUNT_NAME_MAX];
static char        user_home[FILE_PATH_MAX];
static char        last_name[ACCOUNT_NAME_MAX];
static int64_t     login_pid;               /* the login screen; 0: none   */
static bool        login_shown;             /* ...and it drew a frame       */
static bool        pending;                 /* it logged someone in        */
static struct cred pending_cred;
static bool        pending_unsaved;         /* ...after a change not saved */
static char        pending_name[ACCOUNT_NAME_MAX];
/* The keyboard layout when the first login screen of this round started
 * (K770: the login screen may switch it while nobody is logged in). Put
 * back when someone logs in, so the session starts as it did before the
 * login screen could switch layouts, and the desktop sets the person's
 * own. NULL: no round open. Kept across a login screen's restarts, so a
 * crashed one's choice is not taken for the original. */
static const struct keymap *login_layout_before;
static int64_t     desktop_pid;             /* the session's desktop, or 0 */
static uint64_t    desktop_ready_ms;        /* when it said ready; 0: not yet */
static bool        desktop_ready_once;      /* a desktop said ready since this
                                               login began (LOGIN_READY_FIRST) */
static bool        logout_requested;
static bool        desktop_wanted;          /* `desktop` typed at the console */
static int64_t     manager_pid;             /* the session manager, or 0   */

/* The console thread's work (one request at a time) and the rescue
 * console. */
static uint32_t    console_request;         /* SESSION_CONSOLE_LOGIN/CONTINUE */
static bool        console_running;
static int         console_result;
static uint64_t    console_done_count;      /* requests finished           */
static char        console_message[SESSION_MESSAGE_MAX + 1];
static bool        rescue;
static int         rescue_accounts_error;   /* why accountk couldn't run  */
static char        rescue_reason[INIT_RESCUE_REASON_MAX + 1];
static struct wait_queue console_work = WAIT_QUEUE_INIT(console_work, "console work");
static struct wait_queue console_done = WAIT_QUEUE_INIT(console_done, "console done");

/* One SYS_SESSION operation at a time (they spawn and end programs). */
static struct mutex session_mutex = MUTEX_INIT(session_mutex, "session");

/*
 * The login gate (K496, shortened by K501): a login commits (logged_in
 * set) under it, and a delete checks "not logged in" and names the
 * account it deletes (`deleting`) under it - then lets it go for the slow
 * part (accountk's answer, the whole home tree) and takes it once more to
 * clear the name. A login of the account being deleted is refused at
 * once, never kept waiting: the gate is held only for a few checks, so a
 * login result (which holds session_mutex) never waits for a delete, and
 * no SYS_SESSION call stalls behind one. The guarantees stay: a delete
 * never runs between a login's "the account exists" and its home (the
 * commit sees `deleting` or the account gone), "not logged in" stays true
 * until the home is gone (the name is cleared only after), and a login
 * checked against a deleted account never commits as one made again with
 * its name (the uid check, K499).
 *
 * Deletes run one at a time (delete_mutex, taken before the gate; it is
 * held across the slow part, but only another delete waits for it).
 * Lock order: delete_mutex, session_mutex (login_result_op; never both),
 * then the gate, then whatever account_delete and homes_retire take (the
 * accounts store, the vault, homes_lock, file systems); none of those
 * ever take the gate, delete_mutex or session_mutex.
 */
static struct mutex login_gate = MUTEX_INIT(login_gate, "session logins");
static struct mutex delete_mutex = MUTEX_INIT(delete_mutex, "session account delete");
static char deleting[ACCOUNT_NAME_MAX];     /* under login_gate: "" when none */

static bool unsaved_change(int err);        /* the forced change, below */

struct cred session_cred(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    struct cred c = logged_in ? user_cred : cred_current();
    spin_unlock_irqrestore(&state_lock, flags);
    return c;
}

int64_t session_desktop_pid(void)
{
    return __atomic_load_n(&desktop_pid, __ATOMIC_ACQUIRE);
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

/* Why the login must be at the console, or NULL for the graphical one. */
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

/* ------------------------------------------------------------ login -- */

uint32_t session_login_root_flags(bool may_know, bool is_default, bool must_change)
{
    if (!may_know)
        return 0;
    return (is_default ? LOGIN_FLAG_DEFAULT_ROOT : 0) | (must_change ? LOGIN_FLAG_MUST_CHANGE : 0);
}

/* LOGIN_FLAG_DISK_*: why the accounts are in memory (K1412 L4), from the
 * system disk rule's refusals this boot (fs/storage.c, WHY NOT). Nothing
 * secret: which disks were refused is the login screen's to say. */
uint32_t session_login_disk_flags(uint32_t refusals)
{
    return (refusals & STORAGE_REFUSED_TWINS ? LOGIN_FLAG_DISK_TWINS : 0) |
           (refusals & STORAGE_REFUSED_SWAPPED ? LOGIN_FLAG_DISK_SWAPPED : 0) |
           (refusals & STORAGE_REFUSED_UNKNOWN ? LOGIN_FLAG_DISK_UNKNOWN : 0) |
           (refusals & STORAGE_REFUSED_ELSEWHERE ? LOGIN_FLAG_DISK_ELSEWHERE : 0) |
           (refusals & STORAGE_REFUSED_OUTSIDE ? LOGIN_FLAG_DISK_OUTSIDE : 0);
}

uint32_t session_login_flags(const struct cred *caller, int64_t pid)
{
    bool in_memory = !accounts_persistent() && !vault_present();
    /* Root still on its built-in password: the store marks root both
     * DEFAULT_PASSWORD and MUST_CHANGE, so both flags tell it, and both
     * go only to who may know (K889 review: MUST_CHANGE alone told every
     * caller what DEFAULT_ROOT was kept from). The login screen and the
     * logged-in person's Settings still get them. */
    return session_login_root_flags(session_may_know_root_default(caller, pid),
                                    account_root_password_is_default(),
                                    account_must_change_password("root")) |
           (in_memory ? LOGIN_FLAG_IN_MEMORY |
                            session_login_disk_flags(storage_system_disk_refusals()) : 0) |
           (vault_root_password_is_recovery_key() ? LOGIN_FLAG_RECOVERY_KEY : 0) |
           (homes_config_missing() ? LOGIN_FLAG_NO_SETTINGS : 0);
}

int64_t session_sys_login(uint32_t op, const char *name, const char *password,
                          struct login_info *info)
{
    struct process *me = process_current();
    if (op == LOGIN_INFO) {
        struct login_info out;
        memset(&out, 0, sizeof out);
        struct cred caller = me != NULL ? process_cred(me) : cred_current();
        out.flags = session_login_flags(&caller, me != NULL ? process_pid(me) : 0);
        uint32_t locked = account_store_locked();
        if (locked & ACCOUNT_ENTRY_STORE_DAMAGED)
            out.flags |= LOGIN_FLAG_ACCOUNTS_DAMAGED;
        if (locked & ACCOUNT_ENTRY_STORE_UNREADABLE)
            out.flags |= LOGIN_FLAG_ACCOUNTS_UNREADABLE;
        out.accounts = (uint32_t)account_people_count();
        uint64_t flags = spin_lock_irqsave(&state_lock);
        strlcpy(out.last_name, last_name, sizeof out.last_name);
        spin_unlock_irqrestore(&state_lock, flags);
        return copy_to_user(info, &out, sizeof out) < 0 ? -EFAULT : 0;
    }
    if (op == LOGIN_LOGOUT) {
        struct cred caller = me != NULL ? process_cred(me) : cred_current();
        uint64_t flags = spin_lock_irqsave(&state_lock);
        bool secure_screen = me != NULL && session_is_secure_screen(process_pid(me));
        bool in = logged_in;            /* read with user_cred (audit 8, K996) */
        bool person = in && caller.uid == user_cred.uid;
        spin_unlock_irqrestore(&state_lock, flags);
        /* The person's programs only from the foreground (G8d stage 4):
         * a program in the background must not end everyone's work, as
         * the kernel shell's `logout` refused it from a background window.
         * The desktop is the foreground itself; root and the secure
         * screen may at any time. In a terminal window, the job in its
         * foreground and the window in front (process_at_keyboard). An
         * agent never (also refused by its gate). Outside the lock: the
         * process lock is taken by process_at_keyboard. */
        int err = caller.agent != 0 ? -EACCES
                : !in ? -ENOENT
                : cred_is_root(&caller) || secure_screen ? 0
                : person && me != NULL && process_at_keyboard(me) ? 0
                : -EPERM;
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
        /* The first desktop of this login (not one restarted after a
         * crash): the desktop starts the person's startup apps only then. */
        uint64_t f = spin_lock_irqsave(&state_lock);
        bool first = logged_in && !desktop_ready_once;
        if (logged_in)
            desktop_ready_once = true;
        spin_unlock_irqrestore(&state_lock, f);
        return first ? LOGIN_READY_FIRST : 0;
    }
    if (op == LOGIN_UNLOCK)             /* the secure screen only (secure.c) */
        return session_unlock(me != NULL ? process_pid(me) : 0, password);
    if (op == LOGIN_LOCK) {
        /* The desktop and the secure screen; and, since G8d stage 4 (the
         * `lock` program), root or the person logged in from a program in
         * the foreground (a command typed in the window they look at). */
        int64_t pid = me != NULL ? process_pid(me) : 0;
        if (me != NULL && process_cred(me).agent != 0)
            return -EACCES;             /* an agent never (also its gate) */
        int err = session_lock(pid);
        if (err != -EPERM || me == NULL || !process_at_keyboard(me))
            return err;
        struct cred caller = process_cred(me);
        return session_lock_for(&caller);
    }
    if (op == LOGIN_SECURE_INFO)
        return session_secure_info(me != NULL ? process_pid(me) : 0, info);
    if (op == LOGIN_LOCK_LOOK) {        /* the desktop: the curtain's look */
        if (me != NULL && process_cred(me).agent != 0)
            return -EACCES;             /* an agent never */
        return session_lock_look_set(me != NULL ? process_pid(me) : 0,
                                     (const struct login_lock_look *)(const void *)info);
    }
    if (op == LOGIN_SECURE_LOOK)        /* the secure screen reads it */
        return session_secure_look(me != NULL ? process_pid(me) : 0,
                                   (struct login_lock_look *)(void *)info);
    if (op == LOGIN_WAIT) {
        /* How long a name must wait after wrong passwords: for the login
         * screen's and the secure screen's "Try again in 8 s" - only them,
         * so other programs can't watch someone's tries. */
        uint64_t f = spin_lock_irqsave(&state_lock);
        bool asker = me != NULL && ((login_pid != 0 && process_pid(me) == login_pid) ||
                                    session_is_secure_screen(process_pid(me)));
        spin_unlock_irqrestore(&state_lock, f);
        if (!asker)
            return -EPERM;
        char who_name[ACCOUNT_NAME_MAX];
        long got = copy_string_from_user(who_name, name, sizeof who_name);
        if (got < 0)
            return got == -ENAMETOOLONG ? 0 : got;      /* no such account: no wait */
        return (int64_t)account_wait_ms(who_name);
    }
    if (op == LOGIN_ROOT_RUN)           /* the root dialog (session/rootrun.c) */
        return rootrun_sys_run(me, (const void *)name, (const void *)info);
    if (op == LOGIN_SECURE_ROOT_INFO)   /* the secure screen (session/rootprompt.c) */
        return rootprompt_info(me != NULL ? process_pid(me) : 0,
                               (struct login_secure_root *)(void *)info);
    if (op == LOGIN_SECURE_ROOT_ANSWER)
        return rootprompt_answer_new(me != NULL ? process_pid(me) : 0,
                                     (const struct login_root_new_password *)(const void *)name,
                                     password, (uint64_t)(uintptr_t)info);
    if (op == LOGIN_ROOT_DIALOG)        /* the desktop names it (K488) */
        return rootrun_sys_dialog(me, (int64_t)(uintptr_t)info);
    if (op == LOGIN_PASSWORD)           /* the caller's own password */
        return rootrun_sys_password(me, password, (const char *)(void *)info);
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
            who = (struct cred){ a.uid, a.gid, 0 };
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
    if (pid == __atomic_load_n(&login_pid, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&login_shown, true, __ATOMIC_RELEASE);
        boot_step_reached(BOOT_STEP_LOGIN_SHOWN);
    }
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
    /* Only an error from SAVING it: the old password was checked by then.
     * Anything else (no account service, no answer) means it was not. */
    if (err != -EIO && err != -ENOSPC && err != -EROFS && err != -EFBIG)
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
            "(%s; not the built-in one).\n", name, PASSWORD_RULE_TEXT);
    for (int tries = 0; tries < 5; tries++) {
        kprintf("New password: ");
        enum shell_secret first = shell_read_secret(fresh, sizeof fresh);
        enum shell_secret second = first == SHELL_SECRET_CANCELLED ? first
                                 : (kprintf("The same again: "),
                                    shell_read_secret(again, sizeof again));
        if (first == SHELL_SECRET_CANCELLED || second == SHELL_SECRET_CANCELLED) {
            secure_zero(fresh, sizeof fresh);           /* Ctrl+C: given up */
            secure_zero(again, sizeof again);
            return false;
        }
        bool same = strcmp(fresh, again) == 0;
        secure_zero(again, sizeof again);
        if (!same) {
            kprintf("The two don't match.\n");
        } else if (!account_new_password_acceptable(fresh)) {
            kprintf("Not that one - %s; no control characters, and not the built-in "
                    "password.\n", PASSWORD_RULE_TEXT);
        } else {
            int err = account_change_password(name, old_password, fresh);
            secure_zero(fresh, sizeof fresh);
            if (err == 0) {
                kprintf("Password changed%s.\n", accounts_persistent() ? ""
                        : " (kept in memory only: no system disk)");
                return true;
            }
            if (err == -ENOTREADY) {
                /* K470: no salt yet - nothing changed; try again. */
                kprintf("Not yet: the random generator isn't ready. Type a little and "
                        "choose it again.\n");
                continue;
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

/*
 * Log `name` in (state_lock not held): the one place a login commits,
 * for the console and the login screen. Under the login gate (K496), and
 * only while the account still exists with the uid its password check
 * gave: a delete that ran after that check (the account gone, or a new
 * one made with its name) wins, and the login is refused (false). The
 * uid is enough to tell a new account of the same name from the old
 * one because accountk never gives a uid twice (K499: the accounts
 * file keeps the next uid; it only grows). Root
 * can't be deleted, and in the rescue console's recovery it may not be
 * in the directory yet: not looked up.
 */
static void restore_login_layout(void);

static bool login_commit(const char *name, struct cred who)
{
    mutex_lock(&login_gate);
    struct account_entry a;
    /* Being deleted right now (K501): refused at once, as if gone. */
    bool being_deleted = deleting[0] != '\0' && strcmp(deleting, name) == 0;
    bool exists = !being_deleted &&
                  (strcmp(name, "root") == 0 ||
                   (account_by_name(name, &a) && a.uid == who.uid && a.uid != UID_NOBODY));
    if (exists) {
        uint64_t flags = spin_lock_irqsave(&state_lock);
        logged_in = true;
        logout_requested = false;
        desktop_ready_once = false;
        user_cred = who;
        strlcpy(user_name, name, sizeof user_name);
        strlcpy(last_name, name, sizeof last_name);
        spin_unlock_irqrestore(&state_lock, flags);
    }
    mutex_unlock(&login_gate);
    /* Every login commits here - the login screen's and the console's -
     * so here the login round closes (K770, K775): a login screen that
     * switched the layout and then died must not leave its layout to a
     * console login, nor its stale record to the next graphical one. */
    if (exists)
        restore_login_layout();
    if (!exists && being_deleted) {
        klog_fail("Session: refused a login as '%s': the account is being deleted", name);
        security_event(SECURITY_EVENT_LOGIN_FAILED, UID_NOBODY, 0, name,
                       "refused: the account was being deleted when its login would commit");
    } else if (!exists) {
        klog_fail("Session: refused a login as '%s': the account was deleted (or made again) "
                  "meanwhile", name);
        security_event(SECURITY_EVENT_LOGIN_FAILED, UID_NOBODY, 0, name,
                       "refused: the account was deleted after its password was checked");
    }
    return exists;
}

/* Tests: called inside a delete, between its check and account_delete,
 * with the account named as being deleted and the login gate NOT held
 * (K496's race made deterministic; K501: logins go on meanwhile). */
static void (*delete_test_hook)(const char *name);

void session_test_delete_hook(void (*hook)(const char *name))
{
    __atomic_store_n(&delete_test_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool session_test_delete_hook_disarm(void)
{
    return __atomic_exchange_n(&delete_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

int session_delete_account(const char *name, bool delete_home, char *kept, size_t size,
                           int *home_error)
{
    if (size > 0)
        kept[0] = '\0';
    *home_error = 0;
    if (strlen(name) >= sizeof deleting)
        return account_delete(name);    /* no account has such a name: its
                                         * own answer (-EPERM, -ENOENT) */
    mutex_lock(&delete_mutex);
    /* Under the gate, briefly: "not logged in", and the name marked, so
     * a login of it from now on is refused (K501). */
    mutex_lock(&login_gate);
    char current[ACCOUNT_NAME_MAX];
    bool busy = session_user(current, sizeof current, NULL) && strcmp(current, name) == 0;
    if (!busy)
        strlcpy(deleting, name, sizeof deleting);
    mutex_unlock(&login_gate);
    int err = -EBUSY;
    if (!busy) {
        /* The slow part, without the gate: accountk's answer, the home. */
        void (*hook)(const char *) = __atomic_load_n(&delete_test_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook(name);
        err = account_delete(name);
        if (err == 0) {
            int home = homes_retire(name, delete_home, kept, size);
            *home_error = home > 0 ? 0 : home;
        }
        mutex_lock(&login_gate);
        deleting[0] = '\0';
        mutex_unlock(&login_gate);
    }
    mutex_unlock(&delete_mutex);
    return err;
}

/*
 * FAIL CLOSED (G8; proc/accounts.h): the accounts file is damaged or
 * can't be read, so nobody can log in. Said before every "login:".
 */
static void say_accounts_locked(uint32_t locked)
{
    shell_color(SHELL_RED);
    kprintf("THE ACCOUNTS FILE %s: nobody can log in, root neither.\n",
            locked & ACCOUNT_ENTRY_STORE_DAMAGED ? "IS DAMAGED (kept aside, not written over)"
                                                 : "CAN'T BE READ");
    shell_color(SHELL_GRAY);
    if (vault_present())
        kprintf("Log in as root with the encrypted homes' recovery key as the password: it\n"
                "becomes root's password, and the accounts are written again.\n");
    else if (vault_noted_missing())
        kprintf("This computer has encrypted homes, but their disk is missing or can't be\n"
                "read (a system disk says they were moved into one): put that disk back,\n"
                "then log in as root with the recovery key as the password. Root's password\n"
                "is not reset without them (if they are gone for good, delete the note\n"
                "Kovalen/ENCRYPTED on the system disk from another computer).\n");
    else if (session_rescue_active())
        kprintf("This computer has no encrypted homes: here, at the rescue console, root may\n"
                "be given a new password - log in as root and leave the password empty.\n");
    else
        kprintf("Start the boot menu's entry \"Kovalen (rescue console)\" to give root a new\n"
                "password (or log in as root with the recovery key, if the homes are\n"
                "encrypted).\n");
}

/*
 * The rescue console's recovery (G8): root, an empty password, a locked
 * accounts file, NO encrypted homes. Whoever sits here could take the
 * disk out and delete the file on another computer (README.md, "If you
 * lock yourself out"), so this gives nobody more than they have; with
 * encrypted homes the accounts are inside the volume and only the
 * recovery key gets root back. A new password twice, then RECOVER.
 */
static bool rescue_recovery(struct cred *who)
{
    /* vault_known, not vault_present (K1186): encrypted homes whose disk
     * is missing or can't be read must not look like none. */
    if (!session_rescue_active() || vault_known() || account_store_locked() == 0)
        return false;
    char fresh[ACCOUNT_PASSWORD_MAX + 1], again[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("\nRecovery: choose root's new password (%s;\n"
            "not the built-in one). The people whose lines in the damaged file are whole get\n"
            "their accounts back; a new accounts file is written.\n", PASSWORD_RULE_TEXT);
    for (int tries = 0; tries < 5; tries++) {
        kprintf("New password for root: ");
        enum shell_secret first = shell_read_secret(fresh, sizeof fresh);
        enum shell_secret second = first == SHELL_SECRET_CANCELLED ? first
                                 : (kprintf("The same again: "),
                                    shell_read_secret(again, sizeof again));
        if (first == SHELL_SECRET_CANCELLED || second == SHELL_SECRET_CANCELLED) {
            secure_zero(fresh, sizeof fresh);           /* Ctrl+C: given up */
            secure_zero(again, sizeof again);
            return false;
        }
        bool same = strcmp(fresh, again) == 0;
        secure_zero(again, sizeof again);
        if (!same) {
            kprintf("The two don't match.\n");
        } else if (!account_new_password_acceptable(fresh)) {
            kprintf("Not that one - %s; no control characters, and not the built-in "
                    "password.\n", PASSWORD_RULE_TEXT);
        } else {
            int err = account_recover_root(fresh, ACCOUNT_REQ_BY_RESCUE);
            int checked = err == 0 ? account_check_password("root", fresh, who) : err;
            secure_zero(fresh, sizeof fresh);
            security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "root",
                           "rescue console: the accounts were recovered (%s)",
                           checked == 0 ? "root has a new password" : error_name(checked));
            if (checked == 0) {
                kprintf("Recovered: root has the new password. The damaged file is in the "
                        "store\nas accounts.damaged-N.\n");
                return true;
            }
            kprintf("The recovery failed: %s\n", error_name(checked));
            return false;
        }
        secure_zero(fresh, sizeof fresh);
    }
    return false;
}

enum console_login_step session_console_login_step(const char *name, int how,
                                                   const char *secret, bool rescue_possible)
{
    if (how != SHELL_SECRET_TYPED)
        return CONSOLE_LOGIN_ASK_AGAIN;     /* Ctrl+C, too long: no try */
    if (secret[0] == '\0' && strcmp(name, "root") == 0 && rescue_possible)
        return CONSOLE_LOGIN_RESCUE;
    return CONSOLE_LOGIN_CHECK;
}

/* "login:" until someone gets in (true) - or, in the rescue console,
 * until it turns out the account service isn't running (false: the
 * rescue decides what then). */
static bool login_console(void)
{
    char name[SHELL_LINE_MAX], secret[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("\n");
    uint32_t locked = account_store_locked();
    if (locked != 0)
        say_accounts_locked(locked);
    else if (vault_present() && !vault_is_open())
        kprintf("(the homes are encrypted: the first login opens them; if every password "
                "is forgotten, log in as root with the recovery key)\n");
    else if (account_must_change_password("root"))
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
        enum shell_secret how = shell_read_secret(secret, sizeof secret);
        enum console_login_step step = session_console_login_step(
            name, how, secret, session_rescue_active() && account_store_locked() != 0 &&
                               !vault_known());
        if (step == CONSOLE_LOGIN_ASK_AGAIN) {
            /* Ctrl+C or too long: start over, not a wrong try (finding 12). */
            secure_zero(secret, sizeof secret);
            kprintf("\n");
            continue;
        }
        struct cred who;
        int err;
        if (step == CONSOLE_LOGIN_RESCUE)
            err = rescue_recovery(&who) ? 0 : -EACCES;
        else
            err = account_check_password(name, secret, &who);
        if (err == -EAGAIN) {
            /* Someone else tried this name meanwhile: wait, then once more. */
            console_wait(name);
            err = account_check_password(name, secret, &who);
        }
        if (err == 0 && account_must_change_password(name) &&
            !console_forced_change(name, secret))
            err = -EACCES;
        secure_zero(secret, sizeof secret);
        if (err == 0 && !login_commit(name, who)) {
            kprintf("That account was deleted just now.\n\n");
            continue;
        }
        if (err == 0) {
            security_event(SECURITY_EVENT_LOGIN_OK, who.uid, 0, name,
                           "logged in at the console");
            return true;
        }
        if (err == -EHOSTDOWN || err == -ETIMEDOUT) {
            kprintf("The account service (accountk) is not running, so no password can be "
                    "checked.\n");
            if (session_rescue_active())
                return false;
            kprintf("It is started again by itself; try again in a moment.\n\n");
            continue;
        }
        if (account_store_locked() != 0 && err != -EAGAIN)
            say_accounts_locked(account_store_locked());
        else if (err == -EAGAIN)
            kprintf("Too many wrong passwords; wait and try again.\n\n");
        else if (err == -ENOKEY)
            kprintf("Your account has no key to the encrypted homes yet. Ask root to set "
                    "your password\nagain ('passwd %s').\n\n", name);
        else if (err == -ENOTREADY)     /* K470: nothing was checked */
            kprintf("Not yet: the random generator isn't ready. Type a little, then try "
                    "again.\n\n");
        else
            kprintf("Wrong name or password.\n\n");
    }
}


/* ----------------------------------------------------------- logout -- */

/* Does `p` stay at a logout? Process 1, the protected security service,
 * and the services (process 1's and what they started - the session
 * manager included, but not what it started for the person). */
static bool stays(struct process *p)
{
    return process_unstoppable(p) || process_is_service(p) || p->session_manager;
}

/* Tests (session_test_unstoppable): a pid end_all_programs counts as
 * running but never tells to end - the program that does not end when
 * told (one stuck in the kernel), which nothing in a test makes on cue.
 * 0: none. Everything else about the logout stays real. */
static int64_t test_unstoppable_pid;

/* Stop every program of the person's, and wait for them to be gone. True
 * when they are; false when some still run after END_WAIT_MS (or the
 * list could not even be read): `left` says how many (0 if unknown). */
static bool end_all_programs(size_t *left)
{
    *left = 0;
    struct process_entry *list = kmalloc(sizeof *list * 64);
    if (list == NULL)
        return false;
    uint64_t start = timer_uptime_ms();
    size_t running;
    for (;;) {
        /* Page by pid: a person with more than 64 programs mustn't keep
         * the rest past the logout (audit 2). */
        running = 0;
        int64_t after = 0;
        for (;;) {
            size_t count = process_list(list, 64, after);
            for (size_t i = 0; i < count; i++) {
                after = list[i].pid;
                if (list[i].state != PROCESS_ENTRY_RUNNING)
                    continue;
                struct process *p = process_find(list[i].pid);
                if (p == NULL)
                    continue;
                if (!stays(p)) {
                    running++;
                    if (p->pid != __atomic_load_n(&test_unstoppable_pid, __ATOMIC_ACQUIRE))
                        process_kill(p);
                }
                process_put(p);
            }
            if (count < 64)
                break;
        }
        if (running == 0 || timer_uptime_ms() - start > END_WAIT_MS)
            break;
        thread_sleep_ms(20);
    }
    kfree(list);
    *left = running;
    return running == 0;
}

/* Empty /tmp: the next person mustn't find this one's files. In batches,
 * never following a link (fs/tree.h); /tmp itself stays. Only once every
 * program of the session is gone: one still running could keep adding
 * files, or hold one open, and the next person would find the rest. */
static void empty_tmp(bool programs_gone, size_t left)
{
    if (!programs_gone) {
        klog_warn("Session: /tmp was not emptied: %lu of the session's programs still run "
                  "after the logout (they did not end when told to)", (uint64_t)left);
        return;
    }
    struct tree_delete how = { TREE_DEPTH_MAX, NULL, NULL, true };
    int err = tree_delete("/tmp", &how);
    if (err < 0)
        klog_warn("Session: /tmp was not emptied completely (%s)", error_name(err));
}

/* The end of a session, from the console thread or a SYS_SESSION call:
 * neither changes its caller's own account here. */
static void logout(void)
{
    char name[ACCOUNT_NAME_MAX];
    bool someone = session_user(name, sizeof name, NULL);
    size_t left;
    bool gone = end_all_programs(&left);
    jobs_release_all();
    clipboard_history_logout(account_session_uid());   /* before the uid goes */
    clipboard_clear(0);
    empty_tmp(gone, left);
    if (someone)
        homes_session_end();
    account_session_set(UID_ROOT);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    logged_in = false;
    logout_requested = false;
    desktop_wanted = false;
    desktop_ready_once = false;
    memset(&user_cred, 0, sizeof user_cred);
    user_name[0] = '\0';
    user_home[0] = '\0';
    spin_unlock_irqrestore(&state_lock, flags);
    session_secure_logged_out();        /* no lock left behind */
    shell_console_reset("/");
    vfs_sync_all();
    kprintf("\f");                     /* nothing of theirs left on the screen */
    console_forget_secrets();          /* ... nor in its scrollback (K1220) */
    if (someone)
        klog_info("Session: '%s' logged out", name);
}

/* Someone was just logged in (the login screen's word, accepted, or the
 * console's): their home and account. */
static void session_begin(void)
{
    char name[ACCOUNT_NAME_MAX], home[FILE_PATH_MAX];
    struct cred who;
    if (!session_user(name, sizeof name, &who))
        return;
    homes_refresh();
    int err = homes_session_begin(name, who.uid, home);
    if (err < 0) {
        klog_warn("Session: no home folder for '%s' (%s)", name, error_name(err));
        strlcpy(home, "/", sizeof home);
    }
    account_session_set(who.uid);
    clipboard_history_login(who.uid);   /* nobody else's clips kept through it */
    uint64_t flags = spin_lock_irqsave(&state_lock);
    strlcpy(user_home, home, sizeof user_home);
    spin_unlock_irqrestore(&state_lock, flags);
    klog_info("Session: '%s' logged in", name);
}

/* ------------------------------------------------------ the console -- */

/* Tests: SESSION_CONSOLE calls this instead of handing the request to the
 * console thread (which a test kernel doesn't run). */
static int (*console_test_runner)(uint32_t mode, const char *message);

void session_test_console_runner(int (*runner)(uint32_t mode, const char *message))
{
    __atomic_store_n(&console_test_runner, runner, __ATOMIC_RELEASE);
}

/* The logged-in person's shell at the console, until they log out (their
 * session ends: SESSION_CONSOLE_LOGGED_OUT) or type `desktop`
 * (SESSION_CONSOLE_DESKTOP: still logged in). Console thread only. */
static int console_shell(void)
{
    struct cred who;
    char home[FILE_PATH_MAX];
    if (!session_user(NULL, 0, &who))
        return SESSION_CONSOLE_LOGGED_OUT;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    strlcpy(home, user_home[0] != '\0' ? user_home : "/", sizeof home);
    desktop_wanted = false;
    spin_unlock_irqrestore(&state_lock, flags);
    cred_set_current(who);
    shell_console_reset(home);
    shell_run_session();
    cred_set_current(CRED_ROOT);
    flags = spin_lock_irqsave(&state_lock);
    bool desktop = desktop_wanted && !logout_requested && !rescue;
    desktop_wanted = false;
    spin_unlock_irqrestore(&state_lock, flags);
    if (desktop) {
        shell_console_reset("/");
        return SESSION_CONSOLE_DESKTOP;
    }
    logout();
    return SESSION_CONSOLE_LOGGED_OUT;
}

/* "login:" at the console, then that person's session. */
static int console_login(void)
{
    while (!login_console())
        ;                               /* (only the rescue returns false) */
    session_begin();
    char name[ACCOUNT_NAME_MAX];
    session_user(name, sizeof name, NULL);
    kprintf("Welcome, %s. Type 'help' to see what you can do; 'logout' when you are done.\n\n",
            name);
    if (strcmp(name, "root") == 0) {
        shell_recovery_key_reminder();
        shell_keepfiles_hint();
    }
    return console_shell();
}

static int console_run(uint32_t mode, const char *message)
{
    if (mode == SESSION_CONSOLE_LOGIN)
        return console_login();
    if (message != NULL && message[0] != '\0')
        kprintf("\n%s\n", message);
    return console_shell();
}

static void rescue_banner(void)
{
    char reason[sizeof rescue_reason];
    uint64_t flags = spin_lock_irqsave(&state_lock);
    strlcpy(reason, rescue_reason, sizeof reason);
    spin_unlock_irqrestore(&state_lock, flags);
    shell_color(SHELL_RED);
    kprintf("\nRESCUE CONSOLE: %s\n", reason);
    shell_color(SHELL_GRAY);
    /* Only what works here: no services run (no 'service ...'). */
    kprintf("No system services run. Log in as root to look and repair:\n"
            "  log problems      what went wrong in this boot ('log previous': the last one)\n"
            "  boot, bootcheck   how this boot went; the boot files' hashes, at boot and now\n"
            "  disks, df         the disks and partitions; what is mounted, and free space\n"
            "  hw disks          the disks' own health reports\n"
            "  fsck /disk        check a volume (only looks); 'fsck /disk repair' fixes it\n"
            "  passwd NAME       set any account's password; 'users' lists them\n"
            "  help recovery     getting files off a disk, step by step\n"
            "  reboot            when you are done\n");
}

/*
 * The rescue console's passwords (docs/SERVICES.md section 13, the
 * owner's decision): checked by accountk as always - if none is
 * attached, the kernel starts /bin/accountk itself. True once one runs.
 */
static bool rescue_accounts_ready(void)
{
    if (accounts_service_attached())
        return true;
    kprintf("Starting the account service to check root's password...\n");
    int err = accounts_service_start(true, 5000);
    if (err == 0)
        return true;
    rescue_accounts_error = err;
    return false;
}

/*
 * accountk is missing, broken, or did not attach in 5 s. The console
 * stays locked - in every build (the owner's decision, December 2026,
 * replacing "a development build opens without a password"): a missing
 * accountk is exactly what someone who changed the stick would arrange,
 * and no broken or missing file may ever give anyone root. It says why
 * on the screen, in the log and in the security log, and tries again
 * every 30 s; the repair is writing the stick again.
 */
static void rescue_without_accounts(void)
{
    const char *why = rescue_accounts_error == -ENOENT ? "/bin/accountk is missing"
                    : rescue_accounts_error == -ETIMEDOUT
                        ? "it did not attach within 5 s"
                    : rescue_accounts_error == -ECHILD ? "it ended before it attached"
                    : rescue_accounts_error != 0 ? error_name(rescue_accounts_error)
                                                 : "it stopped";
    shell_color(SHELL_RED);
    kprintf("\nTHE ACCOUNT SERVICE CAN'T RUN (%s): no password can be checked.\n", why);
    shell_color(SHELL_GRAY);
    klog_fail("Rescue: the account service can't run (%s); the console does not open "
              "without a password", why);
    security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "root",
                   "rescue: no account service (%s): console stays locked", why);
    kprintf("The console never opens without a password. Write the stick again (its\n"
            "boot files, /bin/accountk among them) and restart; trying again in 30 s.\n");
    for (;;) {
        thread_sleep_ms(30000);
        if (rescue_accounts_ready() && login_console())
            return;
    }
}

/* The rescue console: from now on the console is the person's, as long
 * as the computer runs. Whoever's session there was ends first. */
__attribute__((noreturn)) static void rescue_forever(void)
{
    size_t left;
    if (session_user(NULL, 0, NULL))
        logout();
    else if (!end_all_programs(&left))
        klog_warn("Session: %lu program(s) did not end for the rescue console",
                  (uint64_t)left);
    for (;;) {
        rescue_banner();
        if (!rescue_accounts_ready() || !login_console())
            rescue_without_accounts();
        session_begin();
        console_shell();
    }
}

void session_console_thread(void)
{
    cred_set_current(CRED_ROOT);
    if (boot_weakening_option("test-keep-default-password"))
        klog_warn("Session: TEST BOOT (test-keep-default-password): root may log in with the "
                  "built-in password without changing it");
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&state_lock);
        while (!rescue && console_request == 0)
            wait_queue_wait_idle(&console_work, &state_lock, WAIT_FOREVER);
        if (rescue) {
            spin_unlock_irqrestore(&state_lock, flags);
            rescue_forever();
        }
        uint32_t mode = console_request;
        char message[sizeof console_message];
        strlcpy(message, console_message, sizeof message);
        console_running = true;
        spin_unlock_irqrestore(&state_lock, flags);

        int result = console_run(mode, message);

        flags = spin_lock_irqsave(&state_lock);
        console_running = false;
        console_request = 0;
        console_result = result;
        console_done_count++;
        wait_queue_wake_all(&console_done);
        spin_unlock_irqrestore(&state_lock, flags);
    }
}

/* The kernel shell's `desktop` at the console. */
void session_console_desktop(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool in_rescue = rescue;
    bool someone = logged_in;
    if (!in_rescue && someone)
        desktop_wanted = true;
    spin_unlock_irqrestore(&state_lock, flags);
    if (!someone) {
        kprintf("desktop: nobody is logged in\n");
        return;
    }
    if (!in_rescue) {
        /* The session manager starts it, with its restarts and deadlines,
         * once this shell has ended. */
        kprintf("Starting the desktop...\n");
        shell_session()->ended = true;
        return;
    }
    /* The rescue console: once, as the person, without restarts - there
     * is no session manager to look after it. */
    const char *argv[] = { DESKTOP_PROGRAM };
    struct cred who = session_cred();
    struct process *p;
    int err = process_spawn_as(DESKTOP_PROGRAM, argv, 1, NULL, shell_cwd(), SPAWN_FOREGROUND,
                               &who, &p);
    if (err < 0) {
        kprintf("desktop: can't start it: %s\n", error_name(err));
        return;
    }
    __atomic_store_n(&desktop_ready_ms, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&desktop_pid, process_pid(p), __ATOMIC_RELEASE);
    int code = jobs_wait_foreground(p);
    __atomic_store_n(&desktop_pid, 0, __ATOMIC_RELEASE);
    if (EXIT_IS_CRASH(code))
        kprintf("desktop: it crashed (%s); 'log problems' may say why.\n",
                exception_name_of(EXIT_CRASH_VECTOR(code)));
    else if (code != 0 && code != EXIT_KILLED)
        kprintf("desktop: it stopped with exit code %d.\n", code);
}

/* ------------------------------------------------------- the rescue -- */

int session_rescue(const char *reason)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool already = rescue;
    bool busy = console_running;
    if (!already) {
        rescue = true;
        strlcpy(rescue_reason, reason, sizeof rescue_reason);
        wait_queue_wake_all(&console_work);
        wait_queue_wake_all(&console_done);
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (already) {
        klog_fail("Rescue: also: %s", reason);
        return -EALREADY;
    }
    klog_fail("Rescue: THE RESCUE CONSOLE TAKES OVER: %s", reason);
    /* Nothing graphical keeps the screen or the input, or gets them back:
     * only the console's own programs may be in the foreground now. */
    process_set_foreground(0);
    display_take_back("the rescue console");
    input_revoke_grab();
    if (busy) {
        /* Someone is at the console already: they see it now; the rescue
         * console follows when they log out. */
        rescue_banner();
    }
    return 0;
}

bool session_rescue_active(void)
{
    return __atomic_load_n(&rescue, __ATOMIC_ACQUIRE);
}

/* ------------------------------------------------------- SYS_SESSION -- */

/* Is the process `pid` still running? (0: no process.) */
static bool alive(int64_t pid)
{
    if (pid == 0)
        return false;
    struct process *p = process_find(pid);
    if (p == NULL)
        return false;
    bool running = !process_has_ended(p);
    process_put(p);
    return running;
}

/* Forget a desktop that has ended (session_mutex held). */
static void forget_ended_desktop(void)
{
    int64_t pid = __atomic_load_n(&desktop_pid, __ATOMIC_ACQUIRE);
    if (pid != 0 && !alive(pid))
        __atomic_compare_exchange_n(&desktop_pid, &pid, 0, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
}

/* The caller may be the session manager: root, started as one, and the
 * only one alive. */
static int manager_check(struct process *me)
{
    if (me == NULL || !me->session_manager)
        return -EPERM;
    struct cred cred = process_cred(me);
    if (!cred_is_root(&cred))
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t current = manager_pid;
    spin_unlock_irqrestore(&state_lock, flags);
    if (current == process_pid(me))
        return 0;
    if (alive(current))
        return -EBUSY;
    /* Taken over only from the one seen dead (audit 8, K996): two root
     * managers that both saw it dead don't both become it. */
    flags = spin_lock_irqsave(&state_lock);
    bool taken = manager_pid == current;
    if (taken)
        manager_pid = process_pid(me);
    int64_t now = manager_pid;
    spin_unlock_irqrestore(&state_lock, flags);
    if (!taken)
        return now == process_pid(me) ? 0 : -EBUSY;
    if (current != 0)
        klog_info("Session: process %ld is the session manager now (was %ld)",
                  process_pid(me), current);
    return 0;
}

static int64_t info_op(uint64_t out)
{
    struct session_info info;
    memset(&info, 0, sizeof info);
    forget_ended_desktop();
    const char *why = console_reason();
    const char *problem = session_desktop_unavailable();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (logged_in) {
        info.flags |= SESSION_LOGGED_IN;
        info.uid = user_cred.uid;
        strlcpy(info.user, user_name, sizeof info.user);
    }
    if (login_pid != 0) {
        info.flags |= SESSION_LOGIN_RUNNING;
        info.login_pid = login_pid;
        if (__atomic_load_n(&login_shown, __ATOMIC_ACQUIRE))
            info.flags |= SESSION_LOGIN_SHOWN;
    }
    if (desktop_pid != 0) {
        info.flags |= SESSION_DESKTOP_RUNNING;
        info.desktop_pid = desktop_pid;
    }
    info.desktop_ready_ms = desktop_ready_ms;
    if (desktop_ready_ms != 0 && desktop_pid != 0)
        info.flags |= SESSION_DESKTOP_READY;
    if (logout_requested)
        info.flags |= SESSION_LOGOUT_REQUESTED;
    if (console_running || console_request != 0)
        info.flags |= SESSION_CONSOLE_RUNNING;
    if (rescue)
        info.flags |= SESSION_RESCUE;
    spin_unlock_irqrestore(&state_lock, flags);
    if (why != NULL)
        strlcpy(info.console_reason, why, sizeof info.console_reason);
    if (problem != NULL)
        strlcpy(info.desktop_problem, problem, sizeof info.desktop_problem);
    return copy_to_user((void *)out, &info, sizeof info) < 0 ? -EFAULT : 0;
}

/* Is anything of a session going on: a login screen, a desktop, the
 * console? (session_mutex held, the desktop refreshed.) */
static bool busy_locked(void)
{
    return login_pid != 0 || desktop_pid != 0 || console_running || console_request != 0;
}

/* Start `program` as `cred` in `cwd`, in the foreground, as the caller's
 * child; a process handle to it for the caller. */
/* Tests: the program SESSION_DESKTOP starts instead of the desktop. */
static const char *const *test_desktop_argv;
static size_t test_desktop_argc;

void session_test_desktop(const char *const *argv, size_t argc)
{
    test_desktop_argv = argv;
    test_desktop_argc = argc;
}

static const char *const *test_login_argv;
static size_t test_login_argc;

void session_test_login_program(const char *const *argv, size_t argc)
{
    test_login_argv = argv;
    test_login_argc = argc;
}

int64_t session_test_login_shown(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t pid = __atomic_load_n(&login_shown, __ATOMIC_ACQUIRE) ? login_pid : 0;
    spin_unlock_irqrestore(&state_lock, flags);
    return pid;
}

/* In a group of its own: initk ending or restarting sessionk's group
 * must not end the person's desktop with it. */
static int64_t spawn_for_manager(struct process *me, const char *program, const char *cwd,
                                 const struct cred *cred, int64_t *pid_slot)
{
    const char *one[] = { program };
    const char *const *argv = one;
    size_t argc = 1;
    if (strcmp(program, DESKTOP_PROGRAM) == 0 && test_desktop_argv != NULL) {
        argv = test_desktop_argv;
        argc = test_desktop_argc;
        program = argv[0];
    } else if (strcmp(program, LOGIN_PROGRAM) == 0 && test_login_argv != NULL) {
        argv = test_login_argv;
        argc = test_login_argc;
        program = argv[0];
    }
    struct process *p;
    int err = process_spawn_as(program, argv, argc, me, cwd,
                               SPAWN_FOREGROUND | SPAWN_NEW_GROUP | SPAWN_HOLD, cred, &p);
    if (err < 0)
        return err;
    __atomic_store_n(pid_slot, process_pid(p), __ATOMIC_RELEASE);
    /* The handle takes SPAWN_HOLD's reference. */
    int64_t handle = process_handle_adopt(p);
    if (handle < 0) {
        /* Unwatched it must not run: ended, still the caller's child. */
        process_kill(p);
        return handle;
    }
    return handle;
}

static int64_t login_screen_op(struct process *me)
{
    /* Read before state_lock: the input hub's lock is never taken under
     * it (input_may_configure takes state_lock through session_user). */
    const struct keymap *layout_now = input_layout();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t err = rescue ? -EBUSY : logged_in || busy_locked() ? -EBUSY : 0;
    if (err == 0) {
        pending = pending_unsaved = false;
        __atomic_store_n(&login_shown, false, __ATOMIC_RELEASE);
        if (login_layout_before == NULL)
            login_layout_before = layout_now;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (err < 0)
        return err;
    struct cred nobody = CRED_NOBODY;
    int64_t handle = spawn_for_manager(me, LOGIN_PROGRAM, "/", &nobody, &login_pid);
    if (handle < 0) {
        klog_fail("Session: can't start the login screen: %s", error_name((int)handle));
        return handle;
    }
    klog_info("Session: login screen started (process %ld)", login_pid);
    return handle;
}

/* Someone logged in (login_commit: at the login screen or the console):
 * the layout a login screen may have switched (K770) goes back to the one
 * before the round's first login screen, and the round is closed. */
static void restore_login_layout(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    const struct keymap *before = login_layout_before;
    login_layout_before = NULL;
    spin_unlock_irqrestore(&state_lock, flags);
    if (before == NULL || input_layout() == before)
        return;
    int err = input_set_layout(keymap_name(before));
    if (err < 0)
        klog_fail("Session: can't put the keyboard layout back to '%s': %s",
                  keymap_name(before), error_name(err));
    else
        klog_info("Session: the keyboard layout is '%s' again, as before the login screen",
                  keymap_name(before));
}

bool session_is_login_screen(int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    /* The login screen the session started, while nobody is logged in
     * and it has not logged anyone in yet (`pending`: from then on it is
     * only on its way out). */
    bool is = pid != 0 && login_pid == pid && !logged_in && !pending;
    spin_unlock_irqrestore(&state_lock, flags);
    return is;
}

bool session_may_know_root_default(const struct cred *c, int64_t pid)
{
    if (c->agent != 0)
        return false;                   /* never an agent: a way in */
    if (cred_is_root(c))
        return true;
    if (session_is_login_screen(pid))
        return true;                    /* it says "root's password: toor" */
    struct cred person;
    return session_user(NULL, 0, &person) && person.uid == c->uid;
}

static int64_t login_result_op(void)
{
    int64_t pid = __atomic_load_n(&login_pid, __ATOMIC_ACQUIRE);
    if (pid == 0)
        return -ENOENT;
    if (alive(pid))
        return -EBUSY;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    login_pid = 0;
    bool done = pending;
    bool unsaved = pending_unsaved;
    struct cred who = pending_cred;
    char name[ACCOUNT_NAME_MAX];
    strlcpy(name, pending_name, sizeof name);
    pending = pending_unsaved = false;
    spin_unlock_irqrestore(&state_lock, flags);
    /* S10, enforced here and not only in the login screen: root with the
     * built-in password gets no session, whatever the screen said. (The
     * kernel never sets `pending` for it; this is the second lock.) The
     * exception: the new password was given but could not be saved
     * (unsaved_change) - then root is let in this once. */
    if (done && !unsaved && account_must_change_password(name)) {
        klog_fail("Session: refused a login as '%s' with the built-in password", name);
        security_event(SECURITY_EVENT_LOGIN_FAILED, UID_NOBODY, pid, name,
                       "refused: the built-in password must be changed first");
        done = false;
    }
    if (!done) {
        klog_info("Session: the login screen ended without a login");
        return 0;
    }
    if (!login_commit(name, who))
        return 0;                       /* deleted meanwhile: no login (logged) */
    security_event(SECURITY_EVENT_LOGIN_OK, who.uid, 0, name, "logged in at the login screen");
    session_begin();
    return 1;
}

static int64_t desktop_op(struct process *me)
{
    forget_ended_desktop();
    char home[FILE_PATH_MAX];
    struct cred who;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t err = rescue ? -EBUSY : !logged_in ? -ENOENT : busy_locked() ? -EBUSY : 0;
    if (err == 0) {
        who = user_cred;
        strlcpy(home, user_home[0] != '\0' ? user_home : "/", sizeof home);
        desktop_ready_ms = 0;
        logout_requested = false;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (err < 0)
        return err;
    int64_t handle = spawn_for_manager(me, DESKTOP_PROGRAM, home, &who, &desktop_pid);
    if (handle < 0) {
        klog_fail("Session: can't start %s: %s", DESKTOP_PROGRAM, error_name((int)handle));
        return handle;
    }
    klog_info("Session: %s started (process %ld)", DESKTOP_PROGRAM, desktop_pid);
    boot_step_reached(BOOT_STEP_DESKTOP_STARTED);
    return handle;
}

static int64_t logout_op(void)
{
    forget_ended_desktop();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t err = rescue ? -EBUSY : !logged_in ? -ENOENT : busy_locked() ? -EBUSY : 0;
    spin_unlock_irqrestore(&state_lock, flags);
    if (err == 0)
        logout();
    return err;
}

static int64_t console_op(uint32_t mode, uint64_t message_user)
{
    if (mode != SESSION_CONSOLE_LOGIN && mode != SESSION_CONSOLE_CONTINUE &&
        mode != SESSION_CONSOLE_WAIT)
        return -EINVAL;
    char message[SESSION_MESSAGE_MAX + 1] = "";
    if (mode == SESSION_CONSOLE_CONTINUE && message_user != 0) {
        long n = copy_string_from_user(message, (const char *)message_user, sizeof message);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
    }
    forget_ended_desktop();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t err = 0;
    if (rescue)
        err = -EBUSY;
    else if (mode == SESSION_CONSOLE_WAIT)
        err = console_running || console_request != 0 ? 0 : -ENOENT;
    else if (login_pid != 0 || desktop_pid != 0 || console_running || console_request != 0)
        err = -EBUSY;
    else if (mode == SESSION_CONSOLE_LOGIN && logged_in)
        err = -EBUSY;
    else if (mode == SESSION_CONSOLE_CONTINUE && !logged_in)
        err = -ENOENT;
    int (*runner)(uint32_t, const char *) =
        __atomic_load_n(&console_test_runner, __ATOMIC_ACQUIRE);
    if (err == 0 && mode == SESSION_CONSOLE_LOGIN) {
        /* A stable marker (tests/hw-matrix.sh): why the login is here. */
        const char *why = console_reason();
        klog_info("Session: console, because %s",
                  why != NULL ? why : "the session manager chose it");
    }
    if (err == 0 && mode != SESSION_CONSOLE_WAIT && runner == NULL) {
        console_request = mode;
        strlcpy(console_message, message, sizeof console_message);
        wait_queue_wake_all(&console_work);
    }
    uint64_t target = console_done_count + 1;
    spin_unlock_irqrestore(&state_lock, flags);
    if (err < 0)
        return err;
    if (runner != NULL && mode != SESSION_CONSOLE_WAIT)
        return runner(mode, message);   /* tests: no console thread */
    return target;                      /* (the caller waits: below) */
}

/* Wait for the console request numbered `target` to finish. */
static int64_t console_wait_done(uint64_t target)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int64_t result = 0;
    for (;;) {
        if (console_done_count >= target) {
            result = console_result;
            break;
        }
        if (rescue && !console_running) {
            result = -EBUSY;            /* the rescue console has it now */
            break;
        }
        if (wait_queue_wait_interruptible(&console_done, &state_lock, WAIT_FOREVER) == -EINTR) {
            result = -EINTR;
            break;
        }
    }
    spin_unlock_irqrestore(&state_lock, flags);
    return result;
}

int64_t session_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)c; (void)d;
    struct process *me = process_current();
    int64_t err = manager_check(me);
    if (err < 0)
        return err;
    if (op == SESSION_INFO)
        return info_op(a);
    if (op == SESSION_CONSOLE) {
        /* The mode is 32 bits: anything above is not a mode (the reserved
         * rule; K462 found it was cut off and the rest obeyed). */
        if (a > UINT32_MAX)
            return -EINVAL;
        mutex_lock(&session_mutex);
        bool test = __atomic_load_n(&console_test_runner, __ATOMIC_ACQUIRE) != NULL;
        int64_t r = console_op((uint32_t)a, b);
        mutex_unlock(&session_mutex);
        /* The wait itself is outside the mutex: SESSION_INFO, and a new
         * session manager's calls, must not wait for the console. */
        if (r < 0 || test)
            return r;
        return console_wait_done((uint64_t)r);
    }
    mutex_lock(&session_mutex);
    switch (op) {
    case SESSION_LOGIN_SCREEN: err = login_screen_op(me); break;
    case SESSION_LOGIN_RESULT: err = login_result_op();   break;
    case SESSION_DESKTOP:      err = desktop_op(me);      break;
    case SESSION_LOGOUT:       err = logout_op();         break;
    default:                   err = -EINVAL;             break;
    }
    mutex_unlock(&session_mutex);
    return err;
}

/* ------------------------------------------------------------ tests -- */

void session_test_login(const char *name, struct cred who)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    logged_in = true;
    logout_requested = false;
    desktop_ready_once = false;
    user_cred = who;
    strlcpy(user_name, name, sizeof user_name);
    strlcpy(user_home, "/", sizeof user_home);
    spin_unlock_irqrestore(&state_lock, flags);
}

bool session_test_login_commit(const char *name, struct cred who)
{
    return login_commit(name, who);
}

void session_test_unstoppable(int64_t pid)
{
    __atomic_store_n(&test_unstoppable_pid, pid, __ATOMIC_RELEASE);
}

int64_t session_test_logout(void)
{
    mutex_lock(&session_mutex);
    int64_t err = logout_op();
    mutex_unlock(&session_mutex);
    return err;
}

void session_test_login_pid(int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    login_pid = pid;
    spin_unlock_irqrestore(&state_lock, flags);
}

void session_test_login_round(bool open)
{
    const struct keymap *now = input_layout();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    login_layout_before = open ? now : NULL;
    spin_unlock_irqrestore(&state_lock, flags);
}

void session_test_desktop_pid(int64_t pid)
{
    __atomic_store_n(&desktop_pid, pid, __ATOMIC_RELEASE);
}

void session_test_forget(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    logged_in = false;
    logout_requested = false;
    desktop_wanted = false;
    desktop_ready_once = false;
    memset(&user_cred, 0, sizeof user_cred);
    user_name[0] = user_home[0] = '\0';
    login_pid = desktop_pid = 0;
    login_shown = false;
    manager_pid = 0;
    desktop_ready_ms = 0;
    rescue = false;
    rescue_reason[0] = '\0';
    spin_unlock_irqrestore(&state_lock, flags);
}
