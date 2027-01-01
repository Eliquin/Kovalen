/*
 * syscall_process.c - SYS_PROCESS (process handles, service groups,
 * spawning for services) and SYS_INIT (the calls only process 1 may
 * make). abi/process.h is the interface; docs/SERVICES.md sections 2 and
 * 3 the contract.
 *
 * PROCESS HANDLES
 * A KOBJECT_PROCESS holds a reference to the process descriptor, so the
 * descriptor - and with it the exit code - outlives the process and its
 * collection by SYS_WAIT, for as long as the handle is open. The handle
 * is readable once the process has ended: process_exit announces that
 * under the descriptor's address (poll_notify(p)), which is this object's
 * poll key.
 */
#include "proc/syscall_process.h"
#include "proc/program_log.h"
#include "proc/process.h"
#include "proc/syscall_display.h"
#include "fs/storage.h"
#include "proc/object.h"
#include "proc/pipe.h"
#include "proc/syscall_spawn.h"
#include "proc/uaccess.h"
#include "fs/vfs.h"
#include "abi/process.h"
#include "abi/pipe.h"
#include "abi/signal.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"     /* boot_options_in_effect */
#include "shell/power.h"
#include "session/session.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "sched/rgroup.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/sha256.h"           /* secure_zero */
#include "proc/accounts.h"
#include "proc/environment.h"
#include "security/security.h"
#include "security/program_key.h"
#include "abi/security.h"

/* ----------------------------------------------------- process handles -- */

struct process_object {
    struct kobject  object;
    struct process *process;    /* a reference */
};

static uint64_t objects_live;

uint64_t process_objects_live(void)
{
    return __atomic_load_n(&objects_live, __ATOMIC_RELAXED);
}

static void process_object_destroy(struct kobject *object)
{
    struct process_object *o = (struct process_object *)object;
    process_put(o->process);
    __atomic_sub_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    kfree(o);
}

static uint32_t process_object_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    return process_has_ended(((struct process_object *)object)->process) ? HANDLE_READABLE : 0;
}

static const void *process_object_poll_key(struct kobject *object)
{
    return ((struct process_object *)object)->process;
}

static const struct kobject_ops process_object_ops = {
    .destroy  = process_object_destroy,
    .poll     = process_object_poll,
    .poll_key = process_object_poll_key,
};

/* A new object for `p`, holding a new reference to it (NULL: no memory). */
static struct process_object *process_object_new(struct process *p)
{
    struct process_object *o = kzalloc(sizeof *o);
    if (o == NULL)
        return NULL;
    kobject_init(&o->object, KOBJECT_PROCESS, &process_object_ops);
    process_get(p);
    o->process = p;
    __atomic_add_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    return o;
}

/* Install `o` in the caller's table; the table's reference replaces ours.
 * The handle, or -EMFILE (then `o` is gone). */
static int install(struct process_object *o)
{
    int handle = handle_install(&process_current()->handles, &o->object, RIGHT_READ);
    kobject_put(&o->object);
    return handle;
}

int64_t process_handle_adopt(struct process *p)
{
    struct process_object *o = kzalloc(sizeof *o);
    if (o == NULL) {
        process_put(p);
        return -ENOMEM;
    }
    kobject_init(&o->object, KOBJECT_PROCESS, &process_object_ops);
    o->process = p;                     /* the caller's reference */
    __atomic_add_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    return install(o);
}

/* ----------------------------------------------------------- the ops -- */

static int64_t open_op(int64_t pid)
{
    struct process *me = process_current();
    if (pid <= 0)
        return -ESRCH;
    struct process *target = process_find(pid);
    if (target == NULL)
        return -ESRCH;
    int64_t result;
    struct cred cred = process_cred(me);
    /* Root, or an ancestor of it (itself included: a program may watch
     * itself, harmlessly). */
    if (!cred_is_root(&cred) && !process_descends_from(target, process_pid(me))) {
        result = -EPERM;
    } else {
        struct process_object *o = process_object_new(target);
        result = o != NULL ? install(o) : -ENOMEM;
    }
    process_put(target);
    return result;
}

static int64_t status_op(uint64_t handle, uint64_t out)
{
    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(handle), KOBJECT_PROCESS,
                         0, &object, NULL);
    if (err < 0)
        return err;
    struct process_status status;
    process_status_get(((struct process_object *)object)->process, &status);
    kobject_put(object);
    return copy_to_user((void *)out, &status, sizeof status) < 0 ? -EFAULT : 0;
}

static int64_t spawn_request(const struct process_spawn *request_in,
                             const struct process_spawn_env *request_env,
                             uint64_t out_user, struct rgroup *group, const struct cred *as,
                             const struct spawn_log *log, const struct spawn_signals *signals);

_Static_assert(PROCESS_SPAWN_AS_NAME_MAX == ACCOUNT_NAME_MAX, "abi/process.h: a name's size");
_Static_assert(PROCESS_SPAWN_AS_PASSWORD_MAX == ACCOUNT_PASSWORD_MAX + 1,
               "abi/process.h: a password's size");

/* PROCESS_SPAWN, and PROCESS_RGROUP_SPAWN (`group` not NULL: its request
 * is always a struct process_spawn_env). One copy of the request: what
 * is checked is what is used (G4 review: it was read twice). */
static int64_t spawn_op(uint64_t request_user, uint64_t out_user, struct rgroup *group)
{
    /* The longest request there is; its prefix is each shorter one. The
     * flags read from the first copy only pick how much to copy: every
     * field used - the flags too - comes from the one whole copy. */
    struct process_spawn_sig whole;
    if (copy_from_user(&whole.env.spawn, (const void *)request_user,
                       sizeof whole.env.spawn) < 0)
        return -EFAULT;
    uint32_t first_flags = whole.env.spawn.flags;
    size_t size = (first_flags & PROCESS_SPAWN_SIGNALS) ? sizeof whole
                : ((first_flags & PROCESS_SPAWN_ENVIRONMENT) || group != NULL)
                    ? sizeof whole.env : sizeof whole.env.spawn;
    if (size > sizeof whole.env.spawn &&
        copy_from_user(&whole, (const void *)request_user, size) < 0)
        return -EFAULT;
    /* Another thread may have changed the flags in between: the copy
     * used must be as long as its own flags say. */
    if (whole.env.spawn.flags != first_flags)
        return -EINVAL;
    bool with_env = (first_flags & PROCESS_SPAWN_ENVIRONMENT) != 0;
    bool with_signals = (first_flags & PROCESS_SPAWN_SIGNALS) != 0;
    if (size > sizeof whole.env.spawn && !with_env &&
        (whole.env.envp != 0 || whole.env.envc != 0))
        return -EINVAL;                 /* the ABI's rule: unused means 0 */
    struct spawn_signals signals = { 0, 0 };
    if (with_signals) {
        /* SIGKILL can't be ignored (SIGNAL_ACTION refuses it too); a
         * blocked SIGKILL is simply never blocked (SIGNAL_MASK's rule). */
        if (whole.ignored & SIGNAL_BIT(SIGKILL))
            return -EINVAL;
        signals.blocked = whole.blocked;
        signals.ignored = whole.ignored;
    }
    return spawn_request(&whole.env.spawn, with_env ? &whole.env : NULL, out_user, group, NULL,
                         NULL, with_signals ? &signals : NULL);
}

/*
 * PROCESS_SPAWN_AS (abi/process.h): su and sudo. The kernel's copy of the
 * request is the only one looked at; the password in it is wiped as soon
 * as it was checked, and the whole copy before returning. The account's
 * credentials come from the check itself (or, for root, from the account
 * list), never from numbers in the request.
 */
static bool person_or_root(uint32_t uid)
{
    return uid == UID_ROOT || (uid >= ACCOUNT_FIRST_UID && uid != UID_NOBODY);
}

static int64_t spawn_as_op(uint64_t request_user, uint64_t out_user)
{
    struct process *me = process_current();
    struct cred caller = process_cred(me);
    int64_t pid = process_pid(me);
    /* Before reading anything: an agent never types someone's password
     * (security/agents.h), and a program in the background can't use
     * this to try passwords out of the person's sight. */
    if (caller.agent != 0)
        return -EACCES;
    /* In front of the person: a terminal window's foreground job in the
     * window in front, or the text console's job (process_at_keyboard).
     * Not a desktop program without a terminal: su and sudo ask in a
     * terminal; a window has no typed prompt of its own here. */
    int64_t desktop = session_desktop_pid();
    if (!process_at_keyboard(me) ||
        (me->terminal == NULL && desktop != 0 && process_descends_from(me, desktop)))
        return -EPERM;

    struct process_spawn_as r;
    if (copy_from_user(&r, (const void *)request_user, sizeof r) < 0) {
        secure_zero(&r, sizeof r);
        return -EFAULT;
    }
    int64_t result = 0;
    bool reserved_clear = true;
    for (size_t i = 0; i < sizeof r.reserved; i++)
        reserved_clear = reserved_clear && r.reserved[i] == 0;
    if (memchr(r.account, '\0', sizeof r.account) == NULL || r.account[0] == '\0' ||
        memchr(r.password, '\0', sizeof r.password) == NULL || !reserved_clear ||
        r.spawn.uid != PROCESS_SPAWN_SAME_ACCOUNT || r.spawn.gid != PROCESS_SPAWN_SAME_ACCOUNT ||
        (r.spawn.flags & ~PROCESS_SPAWN_NEW_GROUP) != 0) {
        result = -EINVAL;               /* also: no environment, no service flags */
        goto out;
    }
    /* The program's name for the refusals' log lines (best effort: a bad
     * pointer fails the spawn anyway). A start is logged with the path
     * the kernel really started, not this (another thread could change
     * the caller's memory in between). */
    char program[48] = "?";
    if (copy_string_from_user(program, (const char *)r.spawn.program, sizeof program) < 0)
        strlcpy(program, "?", sizeof program);
    for (char *c = program; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7f)
            *c = '?';                   /* no forged lines in the log */

    struct cred target;
    if (cred_is_root(&caller)) {
        /* Root may already start anything as anyone: no password. */
        struct account_entry entry;
        if (!account_by_name(r.account, &entry)) {
            result = -EACCES;
            goto out;
        }
        target = (struct cred){ entry.uid, entry.gid, 0 };
    } else {
        int err = account_check_password(r.account, r.password, &target);
        secure_zero(r.password, sizeof r.password);
        if (err == -EACCES) {
            /* accountk counted and logged the wrong try; this says where. */
            security_event(SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account,
                           "wrong password to run %s as %s", program, r.account);
        } else if (err == -ENOKEY) {
            /* Right, but its encrypted home has no key yet (K157). */
            security_event(SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account,
                           "refused: %s's encrypted home has no key yet", r.account);
        }
        if (err < 0) {
            result = err;
            goto out;
        }
        /* Only someone who knows the built-in password learns that the
         * account still has it: checked after the password. */
        if (account_must_change_password(r.account)) {
            security_event(SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account,
                           "refused: %s still has the built-in password", r.account);
            result = -ENOKEY;
            goto out;
        }
    }
    target.agent = 0;
    if (!person_or_root(target.uid)) {
        security_event(SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account,
                       "refused: %s is a service account", r.account);
        result = -EPERM;
        goto out;
    }
    secure_zero(r.password, sizeof r.password);
    /* A start is logged by the spawn itself, with the path and every
     * argument it really started with (audit 13: what ran as the account
     * was not recorded, only the program). */
    const struct spawn_log log = { SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account };
    result = spawn_request(&r.spawn, NULL, out_user, NULL, &target, &log, NULL);
    if (result < 0) {
        security_event(SECURITY_EVENT_RUN_AS, caller.uid, pid, r.account,
                       "could not start %s as %s: %ld", program, r.account, (long)result);
        /* The password was right: a program the account may not run (or
         * not a program) is not to be read as a wrong password or a
         * service account (abi/process.h). */
        if (result == -EACCES || result == -EPERM)
            result = -ENOEXEC;
    }
out:
    secure_zero(&r, sizeof r);
    return result;
}

/* The checks and the spawn, from the kernel's one copy of the request.
 * `request_env`: its environment (PROCESS_SPAWN_ENVIRONMENT), or NULL.
 * `as`: PROCESS_SPAWN_AS's account (the caller checked the request's
 * numbers are SAME_ACCOUNT); the child then gets that account's default
 * environment, and without a working folder named, the caller's when the
 * account may enter it, else "/". `log` (may be NULL): the start goes into
 * the security log (syscall_spawn.h). */
static int64_t spawn_request(const struct process_spawn *request_in,
                             const struct process_spawn_env *request_env,
                             uint64_t out_user, struct rgroup *group, const struct cred *as,
                             const struct spawn_log *log, const struct spawn_signals *signals)
{
    const struct process_spawn request = *request_in;
    bool with_env = request_env != NULL;
    /* The answer's place is written now, while a bad one can still be
     * refused without a child: once the child runs, the caller must be
     * able to learn its handle. */
    struct process_spawned spawned;
    memset(&spawned, 0, sizeof spawned);
    if (copy_to_user((void *)out_user, &spawned, sizeof spawned) < 0)
        return -EFAULT;
    if (request.flags & ~PROCESS_SPAWN_ALL_FLAGS)
        return -EINVAL;

    struct process *me = process_current();
    struct cred my_cred = process_cred(me);
    bool init = process_is_init(me);

    /* The flags, each with who may ask for it (abi/process.h). */
    unsigned flags = SPAWN_HOLD;
    if (request.flags & PROCESS_SPAWN_NEW_GROUP)
        flags |= SPAWN_NEW_GROUP;
    if (request.flags & PROCESS_SPAWN_PROTECTED) {
        if (!init)
            return -EPERM;
        flags |= SPAWN_PROTECTED;       /* security_protect: /bin/securityk only */
    }
    if (request.flags & PROCESS_SPAWN_FOREGROUND) {
        if (!init && !me->session_manager)
            return -EPERM;
        flags |= SPAWN_FOREGROUND;
    }
    if (request.flags & PROCESS_SPAWN_SESSION_MANAGER) {
        if (!init)
            return -EPERM;
        flags |= SPAWN_SESSION_MANAGER;
    }
    if (request.flags & PROCESS_SPAWN_NET_SERVICE) {
        if (!init)
            return -EPERM;
        flags |= SPAWN_NET_SERVICE;
    }
    if (request.flags & PROCESS_SPAWN_ACCOUNT_SERVICE) {
        if (!init)
            return -EPERM;
        flags |= SPAWN_ACCOUNT_SERVICE; /* process.c: /bin/accountk only */
    }
    if (request.flags & PROCESS_SPAWN_DISK_SERVICE) {
        if (!init)
            return -EPERM;
        flags |= SPAWN_DISK_SERVICE;    /* process.c: /bin/diskk only */
    }
    /* Anyone: it only takes rights away (K1066). With FOREGROUND: refused
     * by process.c (-EINVAL). */
    if (request.flags & PROCESS_SPAWN_BACKGROUND)
        flags |= SPAWN_BACKGROUND;

    /* The account: the caller's, or (root) any other. Both numbers or
     * neither: half an account is a mistake, not a choice. */
    struct cred cred = as != NULL ? *as : my_cred;
    bool same_uid = request.uid == PROCESS_SPAWN_SAME_ACCOUNT;
    bool same_gid = request.gid == PROCESS_SPAWN_SAME_ACCOUNT;
    if (same_uid != same_gid || (as != NULL && !same_uid))
        return -EINVAL;
    if (!same_uid) {
        if (!cred_is_root(&my_cred) &&
            (request.uid != my_cred.uid || request.gid != my_cred.gid))
            return -EPERM;
        cred.uid = request.uid;
        cred.gid = request.gid;
    }

    /* The working folder: copied, and it must be a folder the child may
     * enter (as SYS_CHDIR would check for it). */
    char cwd_buffer[FILE_PATH_MAX];
    const char *cwd = NULL;
    if (request.cwd != 0) {
        long length = copy_string_from_user(cwd_buffer, (const char *)request.cwd,
                                            sizeof cwd_buffer);
        if (length < 0)
            return length == -ENAMETOOLONG ? -ENOENT : length;
        char here[FILE_PATH_MAX], path[FILE_PATH_MAX];
        process_get_cwd(me, here);
        if (vfs_join(here, cwd_buffer, path) < 0)
            return -ENOENT;
        /* For the child's account, the way there too (K1217). */
        int err = vfs_work_folder(&cred, path, cwd_buffer);
        if (err < 0)
            return err;
        cwd = cwd_buffer;
    } else if (as != NULL) {
        char here[FILE_PATH_MAX];
        process_get_cwd(me, here);
        if (vfs_work_folder(&cred, here, cwd_buffer) < 0)
            strlcpy(cwd_buffer, "/", sizeof cwd_buffer);
        cwd = cwd_buffer;
    }

    /* The object first: once the child runs, nothing may fail for lack
     * of memory before it is watched. */
    struct process_object *o = kzalloc(sizeof *o);
    if (o == NULL)
        return -ENOMEM;
    struct spawn_std std;
    int64_t result = pipe_spawn_std_get(request.std, &std);
    if (result < 0) {
        kfree(o);
        return result;
    }
    /* Its environment, copied in now (proc/environment.h). */
    struct spawn_env env = { 0 };
    if (with_env)
        result = env_copy_from_user(request_env->envp, request_env->envc, &env);
    else if (as != NULL)
        result = env_default(&cred, &env);  /* not the caller's HOME, USER */
    struct process *child = NULL;
    if (result >= 0)
        result = spawn_from_user_with(request.program, request.argv, request.argc, &std, cwd,
                                      &cred, flags,
                                      with_env || as != NULL ? &env : NULL, group, log,
                                      signals, &child);
    env_free(&env);
    pipe_spawn_std_put(&std);
    if (result < 0) {
        kfree(o);
        return result;
    }

    kobject_init(&o->object, KOBJECT_PROCESS, &process_object_ops);
    o->process = child;                 /* SPAWN_HOLD's reference */
    __atomic_add_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    spawned.pid = process_pid(child);
    spawned.group = process_group(child);
    int handle = handle_install(&me->handles, &o->object, RIGHT_READ);
    if (handle < 0) {
        /* No handle: the child must not run unwatched. It is killed (it
         * may have run a moment) and stays our child to be collected. */
        process_kill(child);
        kobject_put(&o->object);
        return handle;
    }
    spawned.handle = handle;
    result = spawned.pid;
    if (copy_to_user((void *)out_user, &spawned, sizeof spawned) < 0) {
        /* Written once above, so only another thread unmapping it
         * meanwhile gets here. The caller can't learn the handle: as with
         * no handle at all. */
        handle_close_if(&me->handles, handle, &o->object);
        process_kill(child);
        result = -EFAULT;
    }
    kobject_put(&o->object);            /* the table holds its own */
    return result;
}

static int64_t group_signal_op(int64_t group, uint64_t sig)
{
    struct process *me = process_current();
    struct cred cred = process_cred(me);
    if (!cred_is_root(&cred))
        return -EPERM;
    if (sig > SIGNAL_MAX || group <= 0)
        return -EINVAL;
    return (int64_t)process_group_signal(group, (int)sig, process_pid(me));
}

static int64_t group_count_op(int64_t group)
{
    struct cred cred = process_cred(process_current());
    if (!cred_is_root(&cred))
        return -EPERM;
    if (group <= 0)
        return -EINVAL;
    return (int64_t)process_group_count(group);
}

/* ------------------------------------------------------ resource groups -- */

/* A handle to a resource group: one reference to it (sched/rgroup.h). */
struct rgroup_object {
    struct kobject object;
    struct rgroup *group;
};

static void rgroup_object_destroy(struct kobject *object)
{
    struct rgroup_object *o = (struct rgroup_object *)object;
    rgroup_put(o->group);
    kfree(o);
}

static const struct kobject_ops rgroup_object_ops = {
    .destroy = rgroup_object_destroy,
};

/* The limits from user memory, checked; `creating`: the name may be set. */
static int read_limits(uint64_t user_in, bool creating, struct process_rgroup_limits *out)
{
    if (copy_from_user(out, (const void *)user_in, sizeof *out) < 0)
        return -EFAULT;
    if (out->reserved != 0 || out->cpu_permille > PROCESS_RGROUP_CPU_MAX)
        return -EINVAL;
    if (memchr(out->name, '\0', sizeof out->name) == NULL)
        return -EINVAL;                 /* no terminator */
    if (!creating && out->name[0] != '\0')
        return -EINVAL;                 /* a name is given once */
    if (out->memory_bytes > UINT64_MAX - (PAGE_SIZE - 1))
        return -EINVAL;
    return 0;
}

static int apply_limits(struct rgroup *g, const struct process_rgroup_limits *l)
{
    uint64_t pages = (l->memory_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    int err = rgroup_set_memory_limit(g, pages);
    if (err == 0)
        err = rgroup_set_cpu_cap(g, l->cpu_permille);
    return err;
}

static int64_t rgroup_create_op(uint64_t user_in)
{
    /* A program in a group stays in it (K858): a group of its own would
     * leave its caps, its counters and its kill boundary behind - an
     * agent's tool run among them. Any group, limited or not yet: limits
     * may come later, and a group kept for counting or for ending a tool
     * "with whatever it started" is escaped just the same (the review of
     * K858). Groups don't nest; whoever placed it can give it a handle to
     * another group if it should have one. */
    if (process_current()->rgroup != NULL)
        return -EPERM;
    struct process_rgroup_limits l;
    int err = read_limits(user_in, true, &l);
    if (err < 0)
        return err;
    struct rgroup_object *o = kzalloc(sizeof *o);
    if (o == NULL)
        return -ENOMEM;
    o->group = rgroup_create(l.name[0] != '\0' ? l.name : "group");
    if (o->group == NULL) {
        kfree(o);
        return -ENOMEM;
    }
    kobject_init(&o->object, KOBJECT_RGROUP, &rgroup_object_ops);
    err = apply_limits(o->group, &l);
    int64_t handle = err < 0 ? err
                             : handle_install(&process_current()->handles, &o->object,
                                              RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER);
    kobject_put(&o->object);            /* the table holds its own, if any */
    return handle;
}

/* The group behind a handle with `needed`; a reference for the caller. */
static int rgroup_from_handle(uint64_t handle, uint32_t needed, struct kobject **object,
                              struct rgroup **group)
{
    int err = handle_get(&process_current()->handles, handle_from_user(handle), KOBJECT_RGROUP,
                         needed, object, NULL);
    if (err == 0)
        *group = ((struct rgroup_object *)*object)->group;
    return err;
}

static int64_t rgroup_limits_op(uint64_t handle, uint64_t user_in)
{
    struct process_rgroup_limits l;
    int err = read_limits(user_in, false, &l);
    if (err < 0)
        return err;
    struct kobject *object;
    struct rgroup *g = NULL;
    err = rgroup_from_handle(handle, RIGHT_WRITE, &object, &g);
    if (err < 0)
        return err;
    err = apply_limits(g, &l);
    kobject_put(object);
    return err;
}

static int64_t rgroup_stats_op(uint64_t handle, uint64_t user_out)
{
    struct kobject *object;
    struct rgroup *g = NULL;
    int err = rgroup_from_handle(handle, RIGHT_READ, &object, &g);
    if (err < 0)
        return err;
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    struct process_rgroup_stats out;
    memset(&out, 0, sizeof out);
    out.id = st.id;
    out.memory_limit_bytes = st.memory_limit_pages * PAGE_SIZE;
    out.committed_bytes = st.committed_pages * PAGE_SIZE;
    out.cpu_permille = st.cpu_cap_permille;
    out.processes = st.members;
    out.cpu_ns = st.cpu_ns;
    out.capped_periods = st.capped_periods;
    out.disk_read_bytes = st.disk_read_bytes;
    out.disk_written_bytes = st.disk_written_bytes;
    strlcpy(out.name, g->name, sizeof out.name);
    kobject_put(object);
    return copy_to_user((void *)user_out, &out, sizeof out) < 0 ? -EFAULT : 0;
}

static int64_t rgroup_spawn_op(uint64_t request, uint64_t handle, uint64_t out)
{
    struct kobject *object;
    struct rgroup *g = NULL;
    int err = rgroup_from_handle(handle, RIGHT_WRITE, &object, &g);
    if (err < 0)
        return err;
    int64_t result = spawn_op(request, out, g);     /* the child holds its own */
    kobject_put(object);
    return result;
}

/* K1430: the process and handle limits, and END ON LIMIT (root's). The
 * kernel's numbers match the interface's (checked below). */
_Static_assert(PROCESS_RGROUP_PASSED_MEMORY == RGROUP_PASSED_MEMORY &&
               PROCESS_RGROUP_PASSED_PROCESSES == RGROUP_PASSED_PROCESSES &&
               PROCESS_RGROUP_PASSED_HANDLES == RGROUP_PASSED_HANDLES, "the same bits");

static int64_t rgroup_more_limits_op(uint64_t handle, uint64_t user_in)
{
    struct process_rgroup_more_limits l;
    if (copy_from_user(&l, (const void *)user_in, sizeof l) < 0)
        return -EFAULT;
    if (l.reserved != 0 || (l.flags & ~PROCESS_RGROUP_END_ON_LIMIT) != 0 ||
        (l.handles_max != 0 && (l.handles_max < 3 || l.handles_max > HANDLE_TABLE_SIZE)))
        return -EINVAL;
    if (l.flags & PROCESS_RGROUP_END_ON_LIMIT) {
        /* The kernel ends every member with its own authority: only root
         * (process 1, for its services) may ask for that. */
        struct cred me = process_cred(process_current());
        if (me.agent != 0)
            return -EACCES;
        if (!cred_is_root(&me))
            return -EPERM;
    }
    struct kobject *object;
    struct rgroup *g = NULL;
    int err = rgroup_from_handle(handle, RIGHT_WRITE, &object, &g);
    if (err < 0)
        return err;
    err = rgroup_set_process_limit(g, l.processes_max);
    if (err == 0)
        err = rgroup_set_handle_limit(g, l.handles_max);
    if (err == 0)       /* -EBUSY: it holds process 1 or a protected service */
        err = rgroup_set_end_on_limit(g, (l.flags & PROCESS_RGROUP_END_ON_LIMIT) != 0);
    kobject_put(object);
    return err;
}

static int64_t rgroup_passed_op(uint64_t handle)
{
    struct kobject *object;
    struct rgroup *g = NULL;
    int err = rgroup_from_handle(handle, RIGHT_READ, &object, &g);
    if (err < 0)
        return err;
    int64_t passed = rgroup_passed(g);
    kobject_put(object);
    return passed;
}

static int64_t rgroup_kill_op(uint64_t handle)
{
    struct kobject *object;
    struct rgroup *g = NULL;
    int err = rgroup_from_handle(handle, RIGHT_WRITE, &object, &g);
    if (err < 0)
        return err;
    struct process *me = process_current();
    struct cred cred = process_cred(me);
    size_t killed = process_rgroup_kill(g, &cred, process_pid(me));
    kobject_put(object);
    return (int64_t)killed;
}

/* PROCESS_PROGRAM_KEY (K814): the key goes straight to the caller and is
 * wiped here. */
static int64_t program_key_op(uint64_t user_out)
{
    struct process *me = process_current();
    struct cred cred = process_cred(me);
    uint8_t key[PROGRAM_KEY_SIZE];
    int err = program_key_for(cred.uid, cred.agent, me->system_program, me->path, key);
    if (err == 0 && copy_to_user((void *)user_out, key, sizeof key) < 0)
        err = -EFAULT;
    secure_zero(key, sizeof key);
    return err;
}

int64_t sys_process(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
    switch (op) {
    case PROCESS_OPEN:          return open_op((int64_t)a);
    case PROCESS_STATUS:        return status_op(a, b);
    case PROCESS_SPAWN:         return spawn_op(a, b, NULL);
    case PROCESS_SPAWN_AS:      return spawn_as_op(a, b);
    case PROCESS_GROUP_SIGNAL:  return group_signal_op((int64_t)a, b);
    case PROCESS_GROUP_COUNT:   return group_count_op((int64_t)a);
    case PROCESS_RGROUP_CREATE: return rgroup_create_op(a);
    case PROCESS_RGROUP_LIMITS: return rgroup_limits_op(a, b);
    case PROCESS_RGROUP_STATS:  return rgroup_stats_op(a, b);
    case PROCESS_RGROUP_SPAWN:  return rgroup_spawn_op(a, b, c);
    case PROCESS_RGROUP_KILL:   return rgroup_kill_op(a);
    case PROCESS_RGROUP_MORE_LIMITS:
        return c != 0 ? -EINVAL : rgroup_more_limits_op(a, b);
    case PROCESS_RGROUP_PASSED:
        return b != 0 || c != 0 ? -EINVAL : rgroup_passed_op(a);
    case PROCESS_MEMORY_BAND:
        if (b > UINT32_MAX || c != 0)
            return -EINVAL;             /* (unused arguments are refused) */
        return process_set_memory_band(process_current(), (int64_t)a, (unsigned)b);
    case PROCESS_SET_FRONT:
        if (b != 0 || c != 0)
            return -EINVAL;
        if (!display_owned_by(process_pid(process_current())))
            return -EPERM;              /* only the desktop knows the front */
        process_set_front((int64_t)a);
        return 0;
    case PROCESS_PROGRAM_KEY:
        if (b != 0 || c != 0)
            return -EINVAL;
        return program_key_op(a);
    default:                    return -EINVAL;
    }
}

/* --------------------------------------------------------------- SYS_INIT -- */

static int64_t log_op(uint64_t level, uint64_t text, uint64_t length)
{
    static const enum klog_level levels[] = {
        [INIT_LOG_INFO] = KLOG_INFO, [INIT_LOG_OK] = KLOG_OK,
        [INIT_LOG_WARN] = KLOG_WARN, [INIT_LOG_FAIL] = KLOG_FAIL,
    };
    if (level >= sizeof levels / sizeof levels[0] || length == 0 || length > INIT_LOG_LINE_MAX)
        return -EINVAL;
    char line[INIT_LOG_LINE_MAX + 1];
    long got = copy_text_from_user(line, (const char *)text, length);
    if (got < 0)
        return -EFAULT;
    init_log_text(line, (size_t)got);
    klog(levels[level], "%s", line);
    return 0;
}

size_t init_log_text(char *line, size_t length)
{
    /* One line, printable: a service's output can't forge a second log
     * entry or move the cursor. The same rule as every program's SYS_LOG
     * line (K889: INIT_LOG let the C1 controls, 0x80-0x9f - which some
     * terminals read as escape sequences - and malformed UTF-8 through).
     * A '\0' ends it early. */
    size_t n = program_log_clean(line, length);
    line[n] = '\0';
    return n;
}

static int64_t boot_options_op(uint64_t out, uint64_t capacity)
{
    /* As in effect: a release kernel leaves out the options it ignored
     * (initk must not turn the security service off for one). */
    char cmdline[BOOT_CMDLINE_MAX];
    size_t length = boot_options_in_effect(cmdline, sizeof cmdline);
    if (capacity < length + 1)
        return -ERANGE;
    if (copy_to_user((void *)out, cmdline, length + 1) < 0)
        return -EFAULT;
    return (int64_t)length;
}

static int64_t rescue_op(uint64_t text, uint64_t length)
{
    if (length == 0 || length > INIT_RESCUE_REASON_MAX)
        return -EINVAL;
    char reason[INIT_RESCUE_REASON_MAX + 1];
    if (copy_from_user(reason, (const void *)text, length) < 0)
        return -EFAULT;
    reason[length] = '\0';
    for (size_t i = 0; i < length && reason[i] != '\0'; i++)
        if ((unsigned char)reason[i] < 0x20 || reason[i] == 0x7f)
            reason[i] = '?';
    storage_automount();                /* no disk service any more either */
    return session_rescue(reason);
}

int64_t sys_init(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
    if (!process_is_init(process_current()))
        return -EPERM;
    switch (op) {
    case INIT_LOG:
        return log_op(a, b, c);
    case INIT_POWER:
        if (a != POWER_OFF && a != POWER_RESTART)
            return -EINVAL;
        return power_request((unsigned)a);
    case INIT_BOOT_OPTIONS:
        return boot_options_op(a, b);
    case INIT_RESCUE:
        return rescue_op(a, b);
    default:
        return -EINVAL;
    }
}
_Static_assert(PROGRAM_KEY_SIZE == PROGRAM_KEY_BYTES, "abi/process.h and program_key.h agree");
