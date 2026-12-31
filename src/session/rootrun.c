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
 *   3. Root's password - since K1400 (audit 15 r3 F1, owner 31 December
 *      2026) on the kernel's secure screen, never in the desktop: a
 *      request carrying a password is refused (-EPERM, logged); the first
 *      call shows the request on the secure screen (session/rootprompt.c)
 *      and returns -EINPROGRESS, and the dialog calls again with the same
 *      bytes until the person has answered there. The password is checked
 *      as the login screen checks it: the waits after wrong tries, and the
 *      built-in password is refused (-ENOKEY: root must choose its own
 *      first, at the login screen).
 *   4. The program, started as root with the caller as its parent (it
 *      collects the exit code with SYS_WAIT) and the caller's chosen
 *      standard handles (the dialog reads the program's answer from a
 *      pipe). A security event says who ran what.
 *
 * VERSION 2 (K539): the request's first word is its version; the kernel
 * reads that, then the struct of that version (version 1 unchanged). A
 * version-2 request names its job: LOGIN_ROOT_JOB_LIST is version 1's
 * list, by the same rules (rootrun_request2_list turns it into a
 * version-1 request and the same code checks it), and
 * LOGIN_ROOT_JOB_PROGRAM is Task Manager's "Create this task with
 * administrative privileges": steps 1 and 3 as above, then
 *   2'. the program text is "/bin/NAME" and not one of the session's or
 *       the services' own (login_root_program_ok), its arguments are
 *       shown-safe text (rootrun_request2_program);
 *   4'. the program starts as root only if the file the kernel really
 *       opened (links resolved) is the read-only boot image's, directly
 *       in /bin (SPAWN_BOOT_IMAGE, decided in process.c on the open file:
 *       never an installed app, nothing on a disk); detached - its own
 *       group, released at once, so it is nobody's child and the dialog
 *       waits for nothing; in "/", with root's default environment
 *       (env_default: never the caller's), no standard handles
 *       (rootrun_start_program).
 * Every start and every refusal is a security event naming the rule.
 *
 * LOGIN_PASSWORD: the caller's own password, the old one checked by the
 * account service with the same waits (account_change_password).
 */
#include "session/rootrun.h"
#include "session/session.h"
#include "session/rootprompt.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/pipe.h"
#include "proc/object.h"
#include "proc/environment.h"
#include "proc/uaccess.h"
#include "security/security.h"
#include "abi/net.h"            /* net_fw_app_name_ok: the apps' name rule */
#include "abi/security.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/format.h"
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

/* Who may call, and is it the portalk named for this dialog (K488)? 0,
 * or the refusal (logged when it is the second). */
static int caller_check(struct process *me, struct cred *caller)
{
    *caller = process_cred(me);
    char person[32];
    struct cred person_cred;
    bool logged_in = session_user(person, sizeof person, &person_cred);
    int64_t desktop = session_desktop_pid();
    int err = rootrun_caller_allowed(me->system_program, me->path, process_parent_pid(me),
                                     desktop, caller, logged_in, person_cred.uid);
    if (err < 0)
        return err;
    uint64_t flags = spin_lock_irqsave(&named_lock);
    err = rootrun_dialog_named(process_pid(me), named_pid, named_desktop, desktop);
    spin_unlock_irqrestore(&named_lock, flags);
    if (err < 0)
        /* The desktop's portalk, but not the one it started for the root
         * dialog: a file chooser or a question gone wrong (K488). */
        security_event(SECURITY_EVENT_ROOT_DIALOG, caller->uid, process_pid(me), "portalk",
                       "refused: this portalk was not started for the root dialog");
    return err;
}

/* One job per dialog (K488): the naming is used up - only if it is still
 * ours: the desktop may have named another meanwhile. */
static void naming_used(struct process *me)
{
    uint64_t flags = spin_lock_irqsave(&named_lock);
    if (named_pid == process_pid(me))
        named_pid = named_desktop = 0;
    spin_unlock_irqrestore(&named_lock, flags);
}

int rootrun_password_refused(const char *password, size_t size)
{
    return size > 0 && password[0] != '\0' ? -EPERM : 0;
}

/* K1400: the old way refused - and logged, once per call: a program (or
 * an old portalk) typed root's password into the desktop. The password
 * itself is wiped and never looked at. */
static int refuse_password(struct process *me, uint32_t uid, char *password, size_t size)
{
    int err = rootrun_password_refused(password, size);
    secure_zero(password, size);
    if (err < 0)
        security_event(SECURITY_EVENT_ROOT_DIALOG, uid, process_pid(me), "root",
                       "refused: root's password is typed only on the secure screen, never "
                       "into a desktop window (K1400)");
    return err;
}

/* "\"NAME\"" checks: the name parts of the list's entries are account or
 * app names (no quotes, no controls), checked by rootrun_request_argv. */
int rootrun_describe_list(const char *const *argv, size_t argc, char *what, size_t size,
                          const char **action)
{
    if (argc < 3 || what == NULL || size == 0 || action == NULL)
        return -EINVAL;
    const char *job = argv[1], *name = argv[2];
    bool option = false;
    for (size_t i = 3; i < argc; i++)
        if (strcmp(argv[i], "--delete-data") == 0 || strcmp(argv[i], "--delete-home") == 0)
            option = true;
    int n;
    if (strcmp(job, "--install-app") == 0) {
        const char *expect = NULL;
        for (size_t i = 3; i < argc; i++)
            if (strncmp(argv[i], "--expect=", 9) == 0)
                expect = argv[i] + 9;
        *action = "Install";
        n = ksnprintf(what, size, "Install the app \"%s\"\nfrom %s", expect != NULL ? expect : "?",
                      name);
    } else if (strcmp(job, "--uninstall-app") == 0) {
        *action = "Remove";
        n = ksnprintf(what, size, "Remove the app \"%s\"%s", name,
                      option ? ", and delete its data" : " (its data is kept)");
    } else if (strcmp(job, "--create-account") == 0) {
        *action = "Create";
        n = ksnprintf(what, size, "Create the account \"%s\"", name);
    } else if (strcmp(job, "--delete-account") == 0) {
        *action = "Delete";
        n = ksnprintf(what, size, "Delete the account \"%s\"%s", name,
                      option ? ", and its home folder" : " (its home folder is kept)");
    } else {
        return -EINVAL;
    }
    return n < 0 || (size_t)n >= size ? -E2BIG : 0;
}

/* As the dialog has always shown it (portalk rootask.c): the program,
 * then each argument on a line of its own, in quotes, so spaces at its
 * edges can't pass for more lines or another argument. */
int rootrun_describe_program(const struct login_root_run2 *r, char *what, size_t size)
{
    int n = ksnprintf(what, size, "Run as root: %s%s", r->program,
                      r->argc == 0 ? " (no arguments)" : "");
    if (n < 0 || (size_t)n >= size)
        return -E2BIG;
    size_t used = (size_t)n;
    for (uint32_t a = 0; a < r->argc && a < LOGIN_ROOT2_ARGS_MAX; a++) {
        n = ksnprintf(what + used, size - used, "\nArgument %u: \"%s\"", (unsigned)a + 1,
                      r->args[a]);
        if (n < 0 || (size_t)n >= size - used)
            return -E2BIG;
        used += (size_t)n;
    }
    return 0;
}

static int64_t run_v1(struct process *me, const struct login_root_ask *ask,
                      struct login_root_run *r);
static int64_t run_v2(struct process *me, const struct login_root_ask *ask,
                      const void *user_request);

int64_t rootrun_sys_run(struct process *me, const void *user_ask, const void *user_request)
{
    if (me == NULL)
        return -EPERM;
    struct cred caller;
    int err = caller_check(me, &caller);
    if (err < 0)
        return err;
    /* The dialog's ask (K1400), copied once: who asked and the look. */
    struct login_root_ask ask_copy, *ask = NULL;
    if (user_ask != NULL) {
        if (copy_from_user(&ask_copy, user_ask, sizeof ask_copy) < 0)
            return -EFAULT;
        ask = &ask_copy;
    }
    /* The version first: it says how big the rest is. */
    uint32_t version;
    if (copy_from_user(&version, user_request, sizeof version) < 0)
        return -EFAULT;
    if (version == LOGIN_ROOT_RUN_VERSION2)
        return run_v2(me, ask, user_request);
    if (version != LOGIN_ROOT_RUN_VERSION)
        return -EINVAL;
    /* One copy, on the heap (it is about 1.2 KiB): what is checked is
     * what is used. */
    struct login_root_run *r = kmalloc(sizeof *r);
    if (r == NULL)
        return -ENOMEM;
    int64_t result;
    if (copy_from_user(r, user_request, sizeof *r) < 0)
        result = -EFAULT;
    else
        result = run_v1(me, ask, r);
    secure_zero(r, sizeof *r);
    kfree(r);
    return result;
}

/* K1401: the new account's password (typed on the secure screen, kept
 * by the kernel) as the job's standard input - one line, as `settings
 * --create-account` reads it - in a pipe of the kernel's own whose write
 * end is closed at once. No program ever holds it. */
static int give_new_password(struct spawn_std *std, const char *fresh)
{
    struct kobject *read_end = NULL, *write_end = NULL;
    int err = pipe_create_as(0, 0, &read_end, &write_end);
    if (err < 0)
        return err;
    char line[LOGIN_ROOT_NEW_PASSWORD_MAX + 2];
    size_t n = strlcpy(line, fresh, sizeof line - 1);
    line[n++] = '\n';
    long w = pipe_write(write_end, line, n, false);  /* < PIPE_ATOMIC_MAX: whole */
    secure_zero(line, sizeof line);
    kobject_put(write_end);
    if (w != (long)n) {
        kobject_put(read_end);
        return w < 0 ? (int)w : -EIO;
    }
    if (std->object[STD_INPUT] != NULL)
        kobject_put(std->object[STD_INPUT]);
    std->object[STD_INPUT] = read_end;
    std->rights[STD_INPUT] = RIGHT_READ;
    return 0;
}

/* A version-1 request (also a version-2 LOGIN_ROOT_JOB_LIST), copied and
 * the caller checked: the list, the secure screen's answer, the program. */
static int64_t run_v1(struct process *me, const struct login_root_ask *ask,
                      struct login_root_run *r)
{
    struct cred caller = process_cred(me);
    int64_t result;
    char fresh[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];    /* K1401, below */
    fresh[0] = '\0';
    bool create = false;
    const char *argv[ROOTRUN_ARGV_MAX];
    size_t argc = 0;
    result = rootrun_request_terminated(r) ? rootrun_request_argv(r, argv, &argc) : -EINVAL;
    if (result == -EPERM)
        security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), r->program,
                       "refused: %.40s %.40s is not on the root dialog's list",
                       r->program, r->args[0]);
    if (result < 0)
        goto out;

    /* K1400: root's password is the secure screen's to take; the request
     * itself carries none (a password here is the old way: refused). */
    result = refuse_password(me, caller.uid, r->password, sizeof r->password);
    if (result < 0)
        goto out;
    /* K1401: a new account's password is typed on the secure screen and
     * given to the job's input by the kernel: the dialog's own input
     * handle has no place in it. */
    create = strcmp(argv[1], "--create-account") == 0;
    if (create && r->std[0] != PIPE_SPAWN_INHERIT) {
        result = -EINVAL;
        goto out;
    }
    {
        char *what = kmalloc(LOGIN_SECURE_ROOT_WHAT_MAX);
        if (what == NULL) {
            result = -ENOMEM;
            goto out;
        }
        const char *action = NULL;
        result = rootrun_describe_list(argv, argc, what, LOGIN_SECURE_ROOT_WHAT_MAX, &action);
        if (result == 0) {
            struct rootprompt_job job = { r, sizeof *r, what, action, create,
                                          create ? fresh : NULL, sizeof fresh };
            result = rootprompt_gate(me, ask, &job);
        }
        kfree(what);
        if (result != 0)
            goto out;                   /* asking, or refused: nothing starts */
    }

    struct spawn_std std;
    result = pipe_spawn_std_get(r->std, &std);
    if (result < 0)
        goto out;
    if (create) {
        result = give_new_password(&std, fresh);
        if (result < 0) {
            pipe_spawn_std_put(&std);
            goto out;
        }
    }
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
    naming_used(me);
    security_event(SECURITY_EVENT_ROOT_DIALOG, caller.uid, process_pid(me), argv[2],
                   "started as root (process %ld): %s %s%s%s%s%s", (long)result, argv[1],
                   argv[2], argc > 3 ? " " : "", argc > 3 ? argv[3] : "",
                   argc > 4 ? " " : "", argc > 4 ? argv[4] : "");
out:
    secure_zero(fresh, sizeof fresh);
    return result;
}

/* ------------------------------------------------- version 2 (K539) -- */

int rootrun_request2_list(const struct login_root_run2 *r2, struct login_root_run *r1)
{
    if (r2->argc > LOGIN_ROOT_ARGS_MAX)
        return -EPERM;                  /* the list has no entry that long */
    for (size_t i = LOGIN_ROOT_ARGS_MAX; i < LOGIN_ROOT2_ARGS_MAX; i++)
        if (r2->args[i][0] != '\0')
            return -EINVAL;
    if (strlen(r2->program) >= sizeof r1->program)
        return -EPERM;
    memset(r1, 0, sizeof *r1);
    r1->version = LOGIN_ROOT_RUN_VERSION;
    r1->argc = r2->argc;
    for (int i = 0; i < 3; i++)
        r1->std[i] = r2->std[i];
    strlcpy(r1->password, r2->password, sizeof r1->password);
    strlcpy(r1->program, r2->program, sizeof r1->program);
    for (size_t i = 0; i < LOGIN_ROOT_ARGS_MAX; i++)
        strlcpy(r1->args[i], r2->args[i], sizeof r1->args[i]);
    return 0;
}

bool rootrun_request2_terminated(const struct login_root_run2 *r)
{
    if (!ends_inside(r->password, sizeof r->password) ||
        !ends_inside(r->program, sizeof r->program))
        return false;
    for (size_t i = 0; i < LOGIN_ROOT2_ARGS_MAX; i++)
        if (!ends_inside(r->args[i], sizeof r->args[i]))
            return false;
    return true;
}

/* An argument the dialog shows as it is: valid UTF-8, nothing invisible
 * or turning text around (shown_path_ok's rule, without the '/'). */
static bool shown_text_ok(const char *s)
{
    return login_root_text_shown_ok(s);     /* the dialog runs the same check */
}

static int request2_rules(const struct login_root_run2 *r, const char **why);

int rootrun_request2_program(const struct login_root_run2 *r, const char **why)
{
    *why = NULL;
    if (r->version != LOGIN_ROOT_RUN_VERSION2 || r->reserved != 0 ||
        r->job != LOGIN_ROOT_JOB_PROGRAM || r->argc > LOGIN_ROOT2_ARGS_MAX)
        return -EINVAL;
    for (size_t i = r->argc; i < LOGIN_ROOT2_ARGS_MAX; i++)
        if (r->args[i][0] != '\0')
            return -EINVAL;             /* the ABI's rule: unused means empty */
    for (int i = 0; i < 3; i++)
        if (r->std[i] != PIPE_SPAWN_INHERIT)
            return -EINVAL;             /* a detached program gets no handles */
    return request2_rules(r, why);
}

/* The rules of a program request (its form is checked): the program's
 * text and the allow-list, each argument shown as it is, the arguments'
 * rules. 0, or -EPERM with *why. */
static int request2_rules(const struct login_root_run2 *r, const char **why)
{
    if (strncmp(r->program, "/bin/", 5) != 0 || strchr(r->program + 5, '/') != NULL ||
        !login_root_program_ok(r->program)) {
        const char *rule = strncmp(r->program, "/bin/", 5) == 0 &&
                                   strchr(r->program + 5, '/') == NULL
                               ? login_root_program_rule(r->program + 5)
                               : NULL;
        *why = rule != NULL ? rule
                            : "only a program of the system's boot image, /bin/NAME, may run "
                              "as root from the root dialog";
        return -EPERM;
    }
    const char *args[LOGIN_ROOT2_ARGS_MAX];
    for (size_t i = 0; i < r->argc; i++) {
        if (!shown_text_ok(r->args[i])) {
            *why = "an argument holds characters the dialog can't show as they are";
            return -EPERM;
        }
        args[i] = r->args[i];
    }
    const char *rule = login_root_arguments_rule(r->program + 5, args, r->argc);
    if (rule != NULL) {
        *why = rule;
        return -EPERM;
    }
    return 0;
}

int rootrun_request2_refused(const struct login_root_run2 *r, const char **rule)
{
    *rule = NULL;
    if (r->version != LOGIN_ROOT_RUN_VERSION2 || r->reserved != 0 ||
        r->job != LOGIN_ROOT_JOB_REFUSED || r->argc > LOGIN_ROOT2_ARGS_MAX ||
        r->password[0] != '\0')
        return -EINVAL;                 /* never a password try */
    for (size_t i = r->argc; i < LOGIN_ROOT2_ARGS_MAX; i++)
        if (r->args[i][0] != '\0')
            return -EINVAL;
    for (int i = 0; i < 3; i++)
        if (r->std[i] != PIPE_SPAWN_INHERIT)
            return -EINVAL;
    /* The kernel's own rule, judged as a LOGIN_ROOT_JOB_PROGRAM would be;
     * else the dialog's (the line can't be read or shown whole). */
    const char *why = NULL;
    int err = r->program[0] != '\0' ? request2_rules(r, &why) : 0;
    *rule = err == -EPERM && why != NULL
                ? why
                : "refused by the root dialog before it asked for a password: the line "
                  "isn't a command it can read or show whole";
    return -EPERM;
}

int64_t rootrun_refused_job(struct process *me, uint32_t uid, const struct login_root_run2 *r)
{
    /* The dialog refused it up front (K539 final review): logged with the
     * kernel's own rule where it has one; never a password try, never a
     * start. Its one job is done either way: the naming is used up, so
     * the same portalk can't report again, nor ask anything after it. */
    const char *rule = NULL;
    int64_t result = rootrun_request2_refused(r, &rule);
    if (result == -EPERM)
        rootrun_log_refusal(uid, process_pid(me), rule, r);
    naming_used(me);
    return result;
}

/* Tests only (K1400 review F9): naming a dialog without the desktop is
 * not in a release kernel (GNUmakefile's RELEASE_VARIANT_SOURCES). */
#ifndef KOVALEN_RELEASE
void rootrun_test_name(int64_t pid, int64_t desktop)
{
    uint64_t flags = spin_lock_irqsave(&named_lock);
    named_pid = pid;
    named_desktop = desktop;
    spin_unlock_irqrestore(&named_lock, flags);
}

int64_t rootrun_test_named(void)
{
    uint64_t flags = spin_lock_irqsave(&named_lock);
    int64_t pid = named_pid;
    spin_unlock_irqrestore(&named_lock, flags);
    return pid;
}
#endif /* KOVALEN_RELEASE */

int rootrun_start_program(const char *path, const char *const *args, size_t count,
                          int64_t *pid_out)
{
    if (count > LOGIN_ROOT2_ARGS_MAX)
        return -E2BIG;
    const char *argv[1 + LOGIN_ROOT2_ARGS_MAX];
    const char *slash = strrchr(path, '/');
    argv[0] = slash != NULL ? slash + 1 : path;     /* its name, as a shell gives it */
    for (size_t i = 0; i < count; i++)
        argv[1 + i] = args[i];
    struct cred root = CRED_ROOT;
    struct spawn_env env = { 0 };
    int err = env_default(&root, &env);         /* never the caller's */
    if (err < 0)
        return err;
    struct spawn_std none;
    memset(&none, 0, sizeof none);              /* no standard handles */
    struct process *child = NULL;
    /* No parent: nobody's child (the dialog waits for nothing, and no
     * other thread of the caller can collect it), and nothing inherited
     * from the caller - not its group, its terminal (SPAWN_NO_TERMINAL:
     * not even the calling thread's) or its handles. SPAWN_ROOT_TASK:
     * it and everything it starts keep to the dialog's allow-list. */
    err = process_spawn_env(path, argv, 1 + count, NULL, "/",
                            SPAWN_BOOT_IMAGE | SPAWN_ROOT_TASK | SPAWN_NO_TERMINAL |
                                SPAWN_NEW_GROUP | SPAWN_HOLD,
                            &root, &none, &env, &child);
    env_free(&env);
    if (err < 0)
        return err;
    *pid_out = process_pid(child);
    /* Its exit code is wanted by no one: the creator's reference (ours)
     * is given back now, SPAWN_HOLD's last. */
    process_release(child);
    process_put(child);
    return 0;
}

void rootrun_log_start(uint32_t uid, int64_t caller, int64_t pid, const char *program,
                       const char *const *args, size_t count)
{
    const char *slash = strrchr(program, '/');
    char header[96], tag[24];
    ksnprintf(header, sizeof header, "started as root, detached (process %ld), %u argument(s)",
              (long)pid, (unsigned)count);
    ksnprintf(tag, sizeof tag, "process %ld", (long)pid);
    security_log_command(SECURITY_EVENT_ROOT_DIALOG, uid, caller,
                         slash != NULL ? slash + 1 : program, header, tag, NULL, program, args,
                         count);
}

void rootrun_log_refusal(uint32_t uid, int64_t caller, const char *rule,
                         const struct login_root_run2 *r)
{
    const char *args[LOGIN_ROOT2_ARGS_MAX];
    size_t count = r->argc <= LOGIN_ROOT2_ARGS_MAX ? r->argc : LOGIN_ROOT2_ARGS_MAX;
    for (size_t i = 0; i < count; i++)
        args[i] = r->args[i];
    char header[96];
    ksnprintf(header, sizeof header, "refused a root task, %u argument(s)", (unsigned)count);
    security_log_command(SECURITY_EVENT_ROOT_DIALOG, uid, caller, "program", header, "refused",
                         rule,
                         r->program[0] != '\0' ? r->program
                                                : "(not read: argument 1 is the whole line)",
                         args, count);
}

/* A version-2 request: the caller is checked already. */
static int64_t run_v2(struct process *me, const struct login_root_ask *ask,
                      const void *user_request)
{
    struct cred caller = process_cred(me);
    struct login_root_run2 *r = kmalloc(sizeof *r);   /* about 2.3 KiB */
    if (r == NULL)
        return -ENOMEM;
    int64_t result;
    if (copy_from_user(r, user_request, sizeof *r) < 0) {
        result = -EFAULT;
        goto out;
    }
    if (!rootrun_request2_terminated(r) || r->reserved != 0) {
        result = -EINVAL;
        goto out;
    }
    if (r->job == LOGIN_ROOT_JOB_REFUSED) {
        result = rootrun_refused_job(me, caller.uid, r);
        goto out;
    }
    if (r->job == LOGIN_ROOT_JOB_LIST) {
        struct login_root_run *r1 = kmalloc(sizeof *r1);
        if (r1 == NULL) {
            result = -ENOMEM;
            goto out;
        }
        result = rootrun_request2_list(r, r1);
        if (result == -EPERM)
            rootrun_log_refusal(caller.uid, process_pid(me), "not on the root dialog's list",
                                r);
        if (result == 0)
            result = run_v1(me, ask, r1);
        secure_zero(r1, sizeof *r1);
        kfree(r1);
        goto out;
    }
    const char *why = NULL;
    result = rootrun_request2_program(r, &why);
    if (result == -EPERM) {
        rootrun_log_refusal(caller.uid, process_pid(me), why, r);    /* the whole line */
        goto out;
    }
    if (result < 0)
        goto out;
    /* K1400: no password in the request; the secure screen asks. */
    result = refuse_password(me, caller.uid, r->password, sizeof r->password);
    if (result < 0)
        goto out;
    {
        char *what = kmalloc(LOGIN_SECURE_ROOT_WHAT_MAX);
        if (what == NULL) {
            result = -ENOMEM;
            goto out;
        }
        result = rootrun_describe_program(r, what, LOGIN_SECURE_ROOT_WHAT_MAX);
        if (result == 0) {
            struct rootprompt_job job = { r, sizeof *r, what, "Run", false, NULL, 0 };
            result = rootprompt_gate(me, ask, &job);
        }
        kfree(what);
        if (result != 0)
            goto out;                   /* asking, or refused: nothing starts */
    }
    const char *args[LOGIN_ROOT2_ARGS_MAX];
    for (size_t i = 0; i < r->argc; i++)
        args[i] = r->args[i];
    int64_t pid = 0;
    int err = rootrun_start_program(r->program, args, r->argc, &pid);
    if (err < 0) {
        /* The file opened is not the boot image's own (-EPERM), or it
         * can't run: said, and logged with the rule. */
        rootrun_log_refusal(caller.uid, process_pid(me),
                            err == -EPERM ? "the file is not the system boot image's own /bin "
                                            "program (SPAWN_BOOT_IMAGE)"
                                          : error_name(err),
                            r);
        result = err;
        goto out;
    }
    naming_used(me);
    rootrun_log_start(caller.uid, process_pid(me), pid, r->program, args, r->argc);
    result = pid;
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
