/*
 * session/rootrun.c - the root dialog's kernel side (TK5c; see rootrun.h
 * and docs/TOOLKIT.md section 9).
 *
 * LOGIN_ROOT_RUN, in order:
 *   1. The caller: /bin/portalk from the boot image, whose parent is the
 *      session's desktop, running as the logged-in person, not an agent -
 *      and the very portalk the desktop named for this root dialog
 *      (LOGIN_ROOT_DIALOG, K488): the desktop starts other portalks too
 *      (file choosers, agents' questions), and one of those, hijacked,
 *      must not be able to ask. Anyone else gets -EPERM before the
 *      request is even read - so a program can't use the call to try
 *      root's password. A started job uses the naming up (one job per
 *      dialog); wrong passwords don't.
 *   2. The request, copied once and checked: every string ends inside
 *      its field, and it is an entry of the list (rootrun_request_argv).
 *   3. Root's password, as the login screen checks it: the waits after
 *      wrong tries (-EAGAIN), and the built-in password is refused
 *      (-ENOKEY: root must choose its own first, at the login screen).
 *   4. The program, started as root with the caller as its parent (it
 *      collects the exit code with SYS_WAIT) and the caller's chosen
 *      standard handles (the dialog reads the program's answer from a
 *      pipe). A security event says who ran what.
 *
 * LOGIN_PASSWORD: the caller's own password, the old one checked by the
 * account service with the same waits (account_change_password).
 */
#include "session/rootrun.h"
#include "session/session.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/pipe.h"
#include "proc/uaccess.h"
#include "security/security.h"
#include "abi/net.h"            /* net_fw_app_name_ok: the apps' name rule */
#include "abi/security.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/sha256.h"           /* secure_zero */
#include "lib/unicode.h"
#include "sync/spinlock.h"

/* K488: the one portalk the desktop named for the root dialog on the
 * screen, and the desktop that named it (a desktop restarted after a
 * crash names its own). 0: none. Pids are never reused (process.c), so a
 * pid names one process for the whole boot. */
static struct spinlock named_lock = SPINLOCK_INIT("root dialog named");
static int64_t named_pid, named_desktop;

int rootrun_caller_allowed(bool system_program, const char *path, int64_t parent_pid,
                           int64_t desktop_pid, const struct cred *cred, bool logged_in,
                           uint32_t person_uid)
{
    if (!system_program || strcmp(path, ROOTRUN_DIALOG) != 0)
        return -EPERM;
    if (desktop_pid == 0 || parent_pid != desktop_pid)
        return -EPERM;                  /* not the desktop's dialog */
    if (cred->agent != 0)
        return -EPERM;                  /* an agent never types root's password */
    if (!logged_in || cred->uid != person_uid)
        return -EPERM;
    return 0;
}

int rootrun_dialog_named(int64_t caller_pid, int64_t named, int64_t named_by,
                         int64_t desktop_pid)
{
    if (caller_pid == 0 || named == 0 || caller_pid != named)
        return -EPERM;                  /* not the portalk named for it */
    if (desktop_pid == 0 || named_by != desktop_pid)
        return -EPERM;                  /* named by a desktop that is gone */
    return 0;
}

int64_t rootrun_sys_dialog(struct process *me, int64_t pid)
{
    int64_t desktop = session_desktop_pid();
    if (me == NULL || desktop == 0 || process_pid(me) != desktop)
        return -EPERM;                  /* the session's desktop only */
    if (pid == 0) {
        uint64_t flags = spin_lock_irqsave(&named_lock);
        named_pid = named_desktop = 0;
        spin_unlock_irqrestore(&named_lock, flags);
        return 0;
    }
    if (pid < 0)
        return -EINVAL;
    struct process *child = process_find(pid);
    if (child == NULL)
        return -ESRCH;
    /* The same facts LOGIN_ROOT_RUN asks of its caller, about the child:
     * the desktop's own /bin/portalk, as the person, not an agent. */
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    struct cred c = process_cred(child);
    int err = rootrun_caller_allowed(child->system_program, child->path,
                                     process_parent_pid(child), desktop, &c, logged_in,
                                     person_cred.uid);
    process_put(child);
    if (err < 0)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&named_lock);
    named_pid = pid;
    named_desktop = desktop;
    spin_unlock_irqrestore(&named_lock, flags);
    return 0;
}

static bool ends_inside(const char *s, size_t size)
{
    return memchr(s, '\0', size) != NULL;
}

bool rootrun_request_terminated(const struct login_root_run *r)
{
    if (!ends_inside(r->password, sizeof r->password) ||
        !ends_inside(r->program, sizeof r->program))
        return false;
    for (size_t i = 0; i < LOGIN_ROOT_ARGS_MAX; i++)
        if (!ends_inside(r->args[i], sizeof r->args[i]))
            return false;
    return true;
}

/* A path the dialog shows the person as it is: absolute, valid UTF-8,
 * no control characters, and nothing invisible or that turns text
 * around - the whole General Punctuation block's controls and spaces
 * (U+2000-200F: odd spaces, zero-width ones, the direction marks;
 * U+2028-202F: the line and paragraph separators, the embeddings;
 * U+205F-206F: the isolates and invisible operators), U+061C and
 * U+FEFF (TK5c review) - so what the person reads is the file root
 * opens. */
static bool shown_path_ok(const char *s)
{
    uint16_t units[sizeof ((struct login_root_run *)0)->args[0]];  /* 512 bytes: the stack */
    size_t n = 0, length = strlen(s);
    if (s[0] != '/' || utf8_to_utf16(s, length, units, sizeof units / sizeof units[0], &n) < 0)
        return false;
    for (size_t i = 0; i < n; i++) {
        uint16_t c = units[i];
        if (c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0x2000 && c <= 0x200F) ||
            (c >= 0x2028 && c <= 0x202F) || (c >= 0x205F && c <= 0x206F) || c == 0x061C ||
            c == 0xFEFF)
            return false;
    }
    return true;
}

/* "PREFIX" then the rest, which `ok` accepts: the rest, or NULL. */
static const char *value_of(const char *arg, const char *prefix, bool (*ok)(const char *))
{
    size_t n = strlen(prefix);
    return strncmp(arg, prefix, n) == 0 && ok(arg + n) ? arg + n : NULL;
}

/* 64 lowercase hex digits: a SHA-256 as the dialog writes it. */
static bool sha256_hex_ok(const char *s)
{
    size_t n = 0;
    for (; s[n] != '\0'; n++)
        if (!((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'f')))
            return false;
    return n == 64;
}

int rootrun_request_argv(const struct login_root_run *r, const char *argv[ROOTRUN_ARGV_MAX],
                         size_t *argc)
{
    if (r->version != LOGIN_ROOT_RUN_VERSION || r->reserved != 0)
        return -EINVAL;
    if (r->argc < 2 || r->argc > 4)
        return -EPERM;                  /* action, argument, then an option or two */
    for (size_t i = r->argc; i < LOGIN_ROOT_ARGS_MAX; i++)
        if (r->args[i][0] != '\0')
            return -EINVAL;             /* the ABI's rule: unused means empty */
    if (strcmp(r->program, ROOTRUN_PROGRAM) != 0)
        return -EPERM;
    const char *action = r->args[0], *what = r->args[1];
    const char *option = r->argc >= 3 ? r->args[2] : NULL;
    argv[0] = ROOTRUN_PROGRAM;
    argv[1] = action;
    argv[2] = what;
    *argc = 3;
    if (strcmp(action, "--install-app") == 0) {
        /* K487: the package the dialog read and showed, by its app's name
         * and its bytes' SHA-256; settings and the installer refuse any
         * other. Without both it is not on the list. */
        if (r->argc != 4 || !shown_path_ok(what) ||
            value_of(r->args[2], "--expect=", net_fw_app_name_ok) == NULL ||
            value_of(r->args[3], "--sha256=", sha256_hex_ok) == NULL)
            return -EPERM;
        argv[3] = "--no-window";        /* the dialog shows the answer */
        argv[4] = r->args[2];
        argv[5] = r->args[3];
        *argc = 6;
        return 0;
    }
    if (r->argc == 4)
        return -EPERM;                  /* only an install has two options */
    if (strcmp(action, "--uninstall-app") == 0) {
        if (!net_fw_app_name_ok(what))
            return -EPERM;
        if (option != NULL && strcmp(option, "--delete-data") != 0)
            return -EPERM;
    } else if (strcmp(action, "--create-account") == 0) {
        if (option != NULL || !account_name_valid(what))
            return -EPERM;
    } else if (strcmp(action, "--delete-account") == 0) {
        if (!account_name_valid(what))
            return -EPERM;
        if (option != NULL && strcmp(option, "--delete-home") != 0)
            return -EPERM;
    } else {
        return -EPERM;
    }
    if (option != NULL)
        argv[(*argc)++] = option;
    return 0;
}

int64_t rootrun_sys_run(struct process *me, struct login_root_run *user_request)
{
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    int64_t desktop = session_desktop_pid();
    int err = rootrun_caller_allowed(me->system_program, me->path, process_parent_pid(me),
                                     desktop, &caller, logged_in, person_cred.uid);
    if (err < 0)
        return err;
    uint64_t flags = spin_lock_irqsave(&named_lock);
    err = rootrun_dialog_named(process_pid(me), named_pid, named_desktop, desktop);
    spin_unlock_irqrestore(&named_lock, flags);
    if (err < 0) {
        /* The desktop's portalk, but not the one it started for the root
         * dialog: a file chooser or a question gone wrong (K488). */
        security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), "portalk",
                       "refused: this portalk was not started for the root dialog");
        return err;
    }

    /* One copy, on the heap (it is about 1.2 KiB): what is checked is
     * what is used. */
    struct login_root_run *r = kmalloc(sizeof *r);
    if (r == NULL)
        return -ENOMEM;
    int64_t result;
    if (copy_from_user(r, user_request, sizeof *r) < 0) {
        result = -EFAULT;
        goto out;
    }
    const char *argv[ROOTRUN_ARGV_MAX];
    size_t argc = 0;
    result = rootrun_request_terminated(r) ? rootrun_request_argv(r, argv, &argc) : -EINVAL;
    if (result == -EPERM)
        security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), r->program,
                       "refused: %.40s %.40s is not on the root dialog's list",
                       r->program, r->args[0]);
    if (result < 0)
        goto out;

    /* Root's password, as the login screen checks it. */
    if (account_must_change_password("root")) {
        result = -ENOKEY;               /* the built-in one opens nothing */
        goto out;
    }
    err = account_check_password("root", r->password, NULL);
    secure_zero(r->password, sizeof r->password);
    if (err == -EHOSTDOWN || err == -ETIMEDOUT || err == -EAGAIN) {
        result = err;
        goto out;
    }
    if (err < 0) {
        /* The account service already counted and logged the wrong try;
         * this event says where it was typed. */
        security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), "root",
                       "wrong root password for: %s %s", argv[1], argv[2]);
        result = -EACCES;
        goto out;
    }

    struct spawn_std std;
    result = pipe_spawn_std_get(r->std, &std);
    if (result < 0)
        goto out;
    struct process *child = NULL;
    struct cred root = CRED_ROOT;
    /* By its whole path: a bare name would fall back to an installed app
     * of that name if /bin/settings were ever missing (TK5c review). */
    result = process_spawn_with(ROOTRUN_PROGRAM_PATH, argv, argc, me, "/", SPAWN_HOLD, &root,
                                &std, &child);
    pipe_spawn_std_put(&std);
    if (result < 0) {
        klog_warn("Root dialog: could not start %s %s: %d", argv[1], argv[2], (int)result);
        goto out;
    }
    result = process_pid(child);
    process_put(child);
    /* One job per dialog (K488): the naming is used up. Only if it is
     * still ours: the desktop may have named another meanwhile. */
    flags = spin_lock_irqsave(&named_lock);
    if (named_pid == process_pid(me))
        named_pid = named_desktop = 0;
    spin_unlock_irqrestore(&named_lock, flags);
    security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), argv[2],
                   "started as root (process %ld): %s %s%s%s%s%s", (long)result, argv[1],
                   argv[2], argc > 3 ? " " : "", argc > 3 ? argv[3] : "",
                   argc > 4 ? " " : "", argc > 4 ? argv[4] : "");
out:
    secure_zero(r, sizeof *r);
    kfree(r);
    return result;
}

int64_t rootrun_sys_password(struct process *me, const char *old_password,
                             const char *new_password)
{
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    if (caller.agent != 0)
        return -EPERM;                  /* an agent never changes a password */
    if (!session_user(person, sizeof person, &person_cred) || caller.uid != person_cred.uid)
        return -EPERM;                  /* the logged-in person, for themselves */
    char old[ACCOUNT_PASSWORD_MAX + 1], fresh[ACCOUNT_PASSWORD_MAX + 1];
    long n = copy_string_from_user(old, old_password, sizeof old);
    long m = n < 0 ? 0 : copy_string_from_user(fresh, new_password, sizeof fresh);
    int64_t result;
    if (n < 0)
        result = n == -ENAMETOOLONG ? -EACCES : n;
    else if (m < 0)
        result = m == -ENAMETOOLONG ? -EINVAL : m;
    else
        result = account_change_password(person, old, fresh);
    secure_zero(old, sizeof old);
    secure_zero(fresh, sizeof fresh);
    return result;
}
