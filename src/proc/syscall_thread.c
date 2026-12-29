/*
 * syscall_thread.c - more threads per program (SYS_THREAD), the futexes
 * their locks sleep on (SYS_FUTEX), and priorities, suspend and resume
 * (SYS_SCHED). abi/thread.h describes every operation and error; the
 * machinery lives in proc/process.c (threads, the exit group, suspend),
 * sched/sched.c (priority levels) and sync/futex.c.
 *
 * THREAD HANDLES
 * THREAD_CREATE returns a handle to a kernel object of type
 * KOBJECT_THREAD. The object holds the thread descriptor's creator
 * reference (thread_detach when the object goes), so the exit code stays
 * readable until the handle is joined or closed. It is not transferable
 * (no RIGHT_TRANSFER): a thread belongs to its program. SYS_HANDLE_WAIT
 * reports it readable once the thread has left its program (leave_locked
 * in process.c announces that under the thread's address as poll key).
 *
 * CHECKING ADDRESSES
 * Every user address that the kernel will later load into a CPU register
 * - a thread's entry point, stack, FS base - is checked here to be a
 * canonical user address. An address outside it would not just crash the
 * program: `iretq` to a non-canonical rip, or wrmsr of a non-canonical FS
 * base, faults IN THE KERNEL.
 */
#include "proc/syscall_thread.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "proc/signal.h"
#include "sched/thread.h"
#include "sched/poll.h"
#include "sync/futex.h"
#include "drivers/timer.h"
#include "arch/x86_64/cpu.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "abi/thread.h"
#include "abi/clock.h"
#include "sched/clock.h"
#include "security/security.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/klog.h"
#include "security/agents.h"
#include "proc/program_log.h"
#include "lib/string.h"

STATIC_ASSERT(PRIORITY_IDLE == SCHED_PRIORITY_IDLE && PRIORITY_LOW == SCHED_PRIORITY_LOW &&
              PRIORITY_NORMAL == SCHED_PRIORITY_NORMAL && PRIORITY_HIGH == SCHED_PRIORITY_HIGH,
              "the ABI's priority numbers are the scheduler's levels");

/* ------------------------------------------------------ thread objects -- */

struct thread_object {
    struct kobject  object;
    struct thread  *thread;     /* we hold its creator reference */
};

static uint64_t objects_live;

uint64_t thread_objects_live(void)
{
    return __atomic_load_n(&objects_live, __ATOMIC_RELAXED);
}

static void thread_object_destroy(struct kobject *object)
{
    struct thread_object *o = (struct thread_object *)object;
    if (o->thread != NULL)              /* NULL: the thread was never made */
        thread_detach(o->thread);       /* freed once it has also finished */
    __atomic_sub_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    kfree(o);
}

static uint32_t thread_object_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct thread_object *o = (struct thread_object *)object;
    return __atomic_load_n(&o->thread->left_process, __ATOMIC_ACQUIRE) ? HANDLE_READABLE : 0;
}

static const void *thread_object_poll_key(struct kobject *object)
{
    return ((struct thread_object *)object)->thread;
}

static const struct kobject_ops thread_object_ops = {
    .destroy  = thread_object_destroy,
    .poll     = thread_object_poll,
    .poll_key = thread_object_poll_key,
};

/* ------------------------------------------------------------ SYS_THREAD -- */

/* A user address that may go into rip, rsp or FS_BASE (see the top). */
static bool user_address_ok(uint64_t address)
{
    return address < USER_SPACE_END;
}

/* Milliseconds (TIMEOUT_FOREVER: none) to a deadline in ticks. */
static uint64_t deadline_from_ms(uint64_t timeout_ms)
{
    return timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER : timer_deadline_ms(timeout_ms);
}

static int64_t thread_create_op(struct process *p, uint64_t entry, uint64_t argument,
                                uint64_t stack_top, uint64_t tls)
{
    if (entry == 0 || !user_address_ok(entry) || !user_address_ok(tls) ||
        stack_top < PAGE_SIZE || !user_address_ok(stack_top) || (stack_top & 15) != 0)
        return -EINVAL;
    /* The thread starts as if entry(argument) had just been called: a
     * zero return address sits below stack_top, so the stack is aligned
     * the way compiled code expects, and returning from `entry` crashes
     * (cleanly) instead of running off into whatever is there. Written
     * now, in the creator's context, so a bad stack is the creator's
     * -EFAULT and not a mystery crash of the new thread. */
    uint64_t zero = 0;
    if (copy_to_user((void *)(stack_top - 8), &zero, sizeof zero) != 0)
        return -EFAULT;

    struct thread_object *o = kzalloc(sizeof *o);
    if (o == NULL)
        return -ENOMEM;
    struct thread *t;
    int err = process_thread_add(p, entry, argument, stack_top - 8, tls, &t);
    if (err < 0) {
        kfree(o);
        return err;
    }
    kobject_init(&o->object, KOBJECT_THREAD, &thread_object_ops);
    o->thread = t;
    __atomic_add_fetch(&objects_live, 1, __ATOMIC_RELAXED);
    /* The handle first, the thread's start after: with no free handle the
     * thread is undone before it ever ran, and THREAD_CREATE fails as a
     * whole. (Once installed, another thread may already join or close
     * the handle; the thread descriptor stays valid regardless - it holds
     * its own "alive" reference until it has run and finished.) */
    int handle = handle_install(&p->handles, &o->object, RIGHT_READ);
    if (handle < 0) {
        o->thread = NULL;
        process_thread_abandon(p, t);   /* frees it: both references */
    } else {
        process_thread_start(t);
    }
    kobject_put(&o->object);            /* the handle holds it now (or nobody) */
    return handle;
}

/* Thread t's clear-ID word is now `address` (0: none): remember the
 * futex it names, if in shared memory (K464; see clear_id_at_exit). The
 * caller is t's own program, whose address space holds the word. */
static void clear_id_set(struct process *p, struct thread *t, uint64_t address)
{
    struct futex_name name = { 0 };
    if (address != 0)
        futex_name_of(process_address_space(p), (uintptr_t)address, &name);
    t->user_clear_id = address;
    t->user_clear_object = name.shared ? name.object : NULL;
    t->user_clear_offset = name.shared ? name.offset : 0;
    t->user_clear_serial = name.shared ? name.serial : 0;
}

/* THREAD_CREATE_EX (abi/thread.h): a thread without a handle. */
static int64_t thread_create_ex_op(struct process *p, uint64_t request_user)
{
    struct thread_create r;
    if (copy_from_user(&r, (const void *)request_user, sizeof r) != 0)
        return -EFAULT;
    if (r.flags != 0 || r.reserved != 0 || (r.set_id & 3) != 0 || (r.clear_id & 3) != 0 ||
        !user_address_ok(r.clear_id))
        return -EINVAL;
    if (r.entry == 0 || !user_address_ok(r.entry) || !user_address_ok(r.tls) ||
        r.stack_top < PAGE_SIZE || !user_address_ok(r.stack_top) || (r.stack_top & 15) != 0)
        return -EINVAL;
    uint64_t zero = 0;
    if (copy_to_user((void *)(r.stack_top - 8), &zero, sizeof zero) != 0)
        return -EFAULT;
    struct thread *t;
    int err = process_thread_add(p, r.entry, r.argument, r.stack_top - 8, r.tls, &t);
    if (err < 0)
        return err;
    clear_id_set(p, t, r.clear_id);
    uint32_t id = (uint32_t)thread_prepared_id(t);
    if (r.set_id != 0 && copy_to_user((void *)r.set_id, &id, sizeof id) != 0) {
        process_thread_abandon(p, t);   /* never ran */
        return -EFAULT;
    }
    int64_t result = (int64_t)t->id;
    process_thread_start(t);
    thread_detach(t);                   /* no handle holds it: nobody joins */
    return result;
}

/* A thread ending by THREAD_EXIT(_RANGE): its clear_id word, if any, is
 * zeroed and one sleeper on it woken (abi/thread.h). Its stack is no
 * longer used by then: only the kernel stack runs from here.
 *
 * A word that can't be written (unmapped, or made read-only, before the
 * thread ended: a bug in the program or its C library) is not zeroed,
 * but its sleeper is still woken (G4b): the joiner then sees the word
 * unchanged and decides for itself, instead of waiting for good on a
 * thread that is gone. Said once per program in the log - a program
 * that does it in a loop can't flood it. */
static void clear_id_at_exit(struct process *p)
{
    struct thread *t = thread_current();
    uint64_t address = t->user_clear_id;
    if (address == 0)
        return;
    struct futex_name then = { .object = t->user_clear_object, .offset = t->user_clear_offset,
                               .serial = t->user_clear_serial,
                               .shared = t->user_clear_object != NULL };
    t->user_clear_id = 0;
    t->user_clear_object = NULL;
    t->user_clear_offset = 0;
    t->user_clear_serial = 0;
    uint32_t zero = 0;
    if (copy_to_user((void *)address, &zero, sizeof zero) != 0 &&
        !__atomic_exchange_n(&p->clear_id_logged, true, __ATOMIC_ACQ_REL))
        klog_warn("%s (pid %ld): thread %lu ended with its clear-ID word at %#lx not "
                  "writable; its sleeper woken, the word left as it was", p->name,
                  (long)process_pid(p), (unsigned long)t->id, (unsigned long)address);
    /* The futex the word names NOW (its memory's, or the address alone
     * if nothing is mapped there any more) ... */
    struct address_space *space = process_address_space(p);
    futex_wake(space, (uintptr_t)address, 1);
    /* ... and, if the word was in shared memory when it was set and is
     * no longer that same object's word, the object's futex too (K464):
     * a joiner sleeping there was keyed by the object, and the wake by
     * the address alone missed it - it slept until its timeout. (Both
     * wakes may find someone only if the word moved to other shared
     * memory and both had sleepers: a spare wake-up, which futex waiters
     * expect.) */
    if (then.shared) {
        struct futex_name now;
        futex_name_of(space, (uintptr_t)address, &now);
        if (!now.shared || now.object != then.object || now.offset != then.offset ||
            now.serial != then.serial)
            futex_wake_name(&then, 1);
    }
}

static int64_t thread_join_op(struct process *p, uint64_t handle, uint64_t code_out,
                              uint64_t timeout_ms)
{
    if (code_out != 0 && !user_range_ok(code_out, sizeof(int)))
        return -EFAULT;
    struct kobject *object;
    int err = handle_get(&p->handles, handle_from_user(handle), KOBJECT_THREAD, 0, &object, NULL);
    if (err < 0)
        return err;
    struct thread_object *o = (struct thread_object *)object;
    int code = 0;
    if (o->thread == thread_current())
        err = -EINVAL;                  /* it would wait for itself forever */
    else
        err = process_thread_join(p, o->thread, &code, deadline_from_ms(timeout_ms));
    if (err == 0 && code_out != 0 &&
        copy_to_user((void *)code_out, &code, sizeof code) != 0)
        err = -EFAULT;                  /* handle kept: join again with a good pointer */
    /* Joined: the handle has done its job - if it is still THIS thread's.
     * Another thread may have closed the number meanwhile and opened
     * something else in its place: that is not ours to close. Compared
     * while our reference keeps the object (and its address) alive. */
    if (err == 0)
        handle_close_if(&p->handles, handle_from_user(handle), object);
    kobject_put(object);
    return err;
}

/* ------------------------------------------------------ thread names -- */

STATIC_ASSERT(THREAD_NAME_LENGTH_MAX + 1 == THREAD_NAME_MAX, "the ABI's name length is the kernel's");

/* THREAD_SET_NAME / THREAD_GET_NAME (K587): the text checked here, the
 * thread found and named in process.c (process_thread_name), among the
 * calling program's own threads only. */
static int64_t thread_set_name_op(struct process *p, uint64_t tid, uint64_t user_name)
{
    char name[THREAD_NAME_MAX];
    memset(name, 0, sizeof name);
    long length = copy_string_from_user(name, (const char *)user_name, sizeof name);
    if (length < 0)
        return length;                  /* -EFAULT, -ENAMETOOLONG */
    if (length == 0)
        strlcpy(name, p->name, sizeof name);
    /* Shown to people: what the program log does to a line. */
    length = (long)program_log_clean(name, strlen(name));
    name[length] = '\0';
    return process_thread_name(p, tid, name, NULL);
}

static int64_t thread_get_name_op(struct process *p, uint64_t tid, uint64_t out, uint64_t size)
{
    char name[THREAD_NAME_MAX];
    int err = process_thread_name(p, tid, NULL, name);
    if (err < 0)
        return err;
    name[THREAD_NAME_MAX - 1] = '\0';
    size_t length = strlen(name);
    if (size < length + 1)
        return -ERANGE;
    if (!user_range_ok(out, length + 1) || copy_to_user((void *)out, name, length + 1) != 0)
        return -EFAULT;
    return (int64_t)length;
}

int64_t sys_thread(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    struct process *p = process_current();
    switch (op) {
    case THREAD_CREATE:
        return thread_create_op(p, a, b, c, d);
    case THREAD_EXIT:
        if (b != 0) {
            /* Free the thread's stack first (it can't do that itself
             * while it runs on it). On failure the thread goes on. */
            int err = process_unmap(p, (uintptr_t)b);
            if (err < 0)
                return err;
        }
        clear_id_at_exit(p);
        process_thread_exit((int)a);
    case THREAD_EXIT_RANGE: {
        if (c != 0) {
            int err = process_unmap_range(p, (uintptr_t)b, (size_t)c);
            if (err < 0)
                return err;
        }
        clear_id_at_exit(p);
        process_thread_exit((int)a);
    }
    case THREAD_CREATE_EX:
        return thread_create_ex_op(p, a);
    case THREAD_SET_CLEAR_ID:
        if ((a & 3) != 0 || !user_address_ok(a))
            return -EINVAL;
        clear_id_set(p, thread_current(), a);
        return (int64_t)thread_current()->id;
    case THREAD_JOIN:
        return thread_join_op(p, a, b, c);
    case THREAD_DETACH: {
        struct kobject *object;
        int err = handle_get(&p->handles, handle_from_user(a), KOBJECT_THREAD, 0, &object, NULL);
        if (err < 0)
            return err;
        /* Only if the number still names this thread (see join). */
        err = handle_close_if(&p->handles, handle_from_user(a), object);
        kobject_put(object);
        return err;
    }
    case THREAD_SELF:
        return (int64_t)thread_current()->id;
    case THREAD_SET_NAME:
        return thread_set_name_op(p, a, b);
    case THREAD_GET_NAME:
        return thread_get_name_op(p, a, b, c);
    case THREAD_SET_TLS: {
        if (!user_address_ok(a))
            return -EINVAL;
        /* Interrupts off: a switch between the two lines would load the
         * old value back (switch_hardware) after we wrote the new one. */
        uint64_t flags = irq_save();
        thread_current()->fs_base = a;
        wrmsr(MSR_FS_BASE, a);
        irq_restore(flags);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

/* ------------------------------------------------------------- SYS_FUTEX -- */

int64_t sys_futex(uint64_t op, uint64_t address, uint64_t a, uint64_t b, uint64_t a5)
{
    struct process *p = process_current();
    struct address_space *space = process_address_space(p);
    switch (op) {
    case FUTEX_WAIT: {
        if (a > UINT32_MAX)
            return -EINVAL;
        /* Restarted after a handler (SIGNAL_RESTART, K98)? Then until the
         * deadline the first call computed: only the time that was left. */
        uint64_t deadline;
        if (!signal_restart_deadline(&deadline))
            deadline = deadline_from_ms(b);
        int64_t result = futex_wait(space, (uintptr_t)address, (uint32_t)a, deadline);
        if (result == -EINTR)
            signal_note_restart_deadline(deadline);
        return result;
    }
    case FUTEX_WAKE:
        return futex_wake(space, (uintptr_t)address, a > UINT32_MAX ? UINT32_MAX : (uint32_t)a);
    case FUTEX_WAIT_NS: {
        if (a > UINT32_MAX)
            return -EINVAL;
        uint32_t mask = (uint32_t)a5 ? (uint32_t)a5 : FUTEX_BITSET_ALL;
        uint32_t flags = (uint32_t)(a5 >> 32);
        if (flags & ~(FUTEX_NS_ABSOLUTE | FUTEX_NS_REALTIME))
            return -EINVAL;
        uint64_t deadline;
        if (b == TIMEOUT_FOREVER) {
            deadline = WAIT_FOREVER;
        } else if (!(flags & FUTEX_NS_ABSOLUTE)) {
            deadline = timer_deadline_ns(b);
        } else if (!(flags & FUTEX_NS_REALTIME)) {
            deadline = b >= WAIT_FOREVER - 1 ? WAIT_FOREVER - 1 : b;
        } else {
            uint64_t real_now;
            if (!clock_realtime_ns(&real_now))
                return -EIO;
            deadline = b <= real_now ? timer_uptime_ns() : timer_deadline_ns(b - real_now);
        }
        return futex_wait_ns(space, (uintptr_t)address, (uint32_t)a, mask, deadline);
    }
    case FUTEX_WAKE_MASK:
        return futex_wake_mask(space, (uintptr_t)address,
                               a > UINT32_MAX ? UINT32_MAX : (uint32_t)a,
                               (uint32_t)b ? (uint32_t)b : FUTEX_BITSET_ALL);
    case FUTEX_REQUEUE:
        if ((a5 >> 32) > 1)
            return -EINVAL;
        return futex_requeue(space, (uintptr_t)address, (uint32_t)a, (uint32_t)(a >> 32),
                             (uintptr_t)b, (a5 & FUTEX_REQUEUE_COMPARE) != 0, (uint32_t)a5);
    default:
        return -EINVAL;
    }
}

/* ------------------------------------------------------------- SYS_SCHED -- */

/* May `caller` change `target` at all? Its owner or root. */
/* May the caller change target's priority or suspend it? Its owner or
 * root may - except the protected security service (S4), which nobody
 * may slow down or stop, root included (K54). Reading its priority is
 * fine. */
static bool may_control(const struct cred *caller, struct process *target)
{
    if (process_unstoppable(target))
        return false;
    struct cred cred = process_cred(target);
    if (!agent_may_touch(caller, &cred))
        return false;                   /* an agent: its own programs only */
    return cred_is_root(caller) || caller->uid == cred.uid;
}

int64_t sys_sched(uint64_t op, uint64_t pid_in, uint64_t a, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    struct process *self = process_current();
    int64_t pid = pid_in == 0 ? process_pid(self) : (int64_t)pid_in;
    if (op > SCHED_RESUME)
        return -EINVAL;
    if (op == SCHED_SET_PRIORITY && a >= SCHED_PRIORITY_LEVELS)
        return -EINVAL;
    if ((op == SCHED_SUSPEND || op == SCHED_RESUME) && pid == process_pid(self))
        return -EINVAL;             /* suspended, it could never resume itself */

    struct process *target = process_find(pid);
    if (target == NULL)
        return -ESRCH;
    struct cred caller = process_cred(self);
    struct cred them = process_cred(target);
    int64_t result;
    switch (op) {
    case SCHED_GET_PRIORITY:
        result = process_priority(target);         /* anyone may look */
        break;
    case SCHED_SET_PRIORITY:
        /* Above NORMAL: a root person only. An agent only lowers (K859):
         * a priority the person lowered for its program stays lowered. */
        if (!may_control(&caller, target) ||
            (a > SCHED_PRIORITY_NORMAL && (!cred_is_root(&caller) || caller.agent != 0)))
            result = -EPERM;
        else    /* an agent: "lower only" checked with the change, one step */
            result = process_set_priority_checked(target, (uint8_t)a, caller.agent != 0);
        break;
    default:                        /* SCHED_SUSPEND, SCHED_RESUME */
        if (!may_control(&caller, target))
            result = -EPERM;
        else if (op == SCHED_SUSPEND && process_descends_from(self, pid))
            result = -EPERM;        /* an ancestor: it could never resume us */
        else if (op == SCHED_SUSPEND && !process_descends_from(target, process_pid(self)) &&
                 !process_in_foreground(self))
            result = -EPERM;        /* SIGNAL_SEND's foreground rule (audit 7, K970):
                                     * freezing is stopping, outside the person's
                                     * view only for one's own children. Resuming
                                     * stays open: it only undoes a freeze. */
        else
            result = process_set_suspended(target, op == SCHED_SUSPEND);
        break;
    }
    /* An agent's program reaching for a program not its agent's (K889):
     * recorded in its log. */
    if (result == -EPERM && op != SCHED_GET_PRIORITY && !agent_may_touch(&caller, &them))
        agent_touch_refused(&caller, pid, op == SCHED_SET_PRIORITY ? "a priority" : "a suspend");
    process_put(target);
    return result;
}
