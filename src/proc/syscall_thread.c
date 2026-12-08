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
#include "security/security.h"
#include "lib/errno.h"
#include "lib/panic.h"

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
    kobject_put(object);
    if (err < 0)
        return err;
    if (code_out != 0 && copy_to_user((void *)code_out, &code, sizeof code) != 0)
        return -EFAULT;                 /* handle kept: join again with a good pointer */
    /* Joined: the handle has done its job. Another thread may have closed
     * it meanwhile - then this close says -EBADF, which is harmless. */
    handle_close(&p->handles, handle_from_user(handle));
    return 0;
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
        process_thread_exit((int)a);
    case THREAD_JOIN:
        return thread_join_op(p, a, b, c);
    case THREAD_DETACH: {
        struct kobject *object;
        int err = handle_get(&p->handles, handle_from_user(a), KOBJECT_THREAD, 0, &object, NULL);
        if (err < 0)
            return err;
        kobject_put(object);
        return handle_close(&p->handles, handle_from_user(a));
    }
    case THREAD_SELF:
        return (int64_t)thread_current()->id;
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
    (void)a5;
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
    int64_t result;
    switch (op) {
    case SCHED_GET_PRIORITY:
        result = process_priority(target);         /* anyone may look */
        break;
    case SCHED_SET_PRIORITY:
        if (!may_control(&caller, target) ||
            (a > SCHED_PRIORITY_NORMAL && !cred_is_root(&caller)))
            result = -EPERM;
        else
            result = process_set_priority(target, (uint8_t)a);
        break;
    default:                        /* SCHED_SUSPEND, SCHED_RESUME */
        if (!may_control(&caller, target))
            result = -EPERM;
        else if (op == SCHED_SUSPEND && process_descends_from(self, pid))
            result = -EPERM;        /* an ancestor: it could never resume us */
        else
            result = process_set_suspended(target, op == SCHED_SUSPEND);
        break;
    }
    process_put(target);
    return result;
}
