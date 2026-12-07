/*
 * signal.c - signals (K3): sending, blocking, delivering on the way back
 * to the program, SIGNAL_RETURN, and polite stops that become kills.
 * Read abi/signal.h (what programs see) and proc/signal.h (the design)
 * first.
 */
#include "proc/signal.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "sched/preempt.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/string.h"

/* user_entry.asm marks a system call's frame with this "vector". */
#define SYSCALL_FRAME_VECTOR  0x80
/* `syscall` is 2 bytes (0F 05): a restart moves rip back over it. */
#define SYSCALL_INSTRUCTION_SIZE 2
/* The x86-64 ABI lets a function use 128 bytes below rsp unannounced. */
#define RED_ZONE 128
/* The rflags bits a program may change through SIGNAL_RETURN: CF, PF, AF,
 * ZF, SF, DF, OF. Never IF, IOPL, TF, NT, AC, VM... */
#define RFLAGS_USER_CHANGEABLE 0xCD5ull
#define RFLAGS_DF              (1ull << 10)
#define RFLAGS_TF              (1ull << 8)
#define RFLAGS_AC              (1ull << 18)

#define KILL_BIT SIGNAL_BIT(SIGKILL)

static bool valid_signal(uint64_t n)
{
    return n >= 1 && n <= SIGNAL_MAX;
}

/* What a signal does when its action is SIGNAL_DEFAULT. */
static bool default_ignores(int n)
{
    return n == SIGCHLD;
}

bool signal_default_ignores(int n)
{
    return default_ignores(n);
}

static bool ignored(const struct process *p, int n)
{
    const struct signal_action *a = &p->signals.actions[n];
    return n != SIGKILL &&
           (a->handler == SIGNAL_IGNORE || (a->handler == SIGNAL_DEFAULT && default_ignores(n)));
}

/* The mask that really applies: SIGKILL is never blocked. */
static uint64_t effective_blocked(const struct thread *t)
{
    return t->signals.blocked & ~KILL_BIT;
}

/*
 * Set or clear t's signal_pending flag from what is pending and not
 * blocked (p's signal lock held). Setting goes through the scheduler, so
 * a waiting thread is woken.
 */
static void recompute_locked(struct process *p, struct thread *t)
{
    uint64_t deliverable = (t->signals.pending | p->signals.pending) & ~effective_blocked(t);
    if (deliverable != 0)
        thread_signal(t);
    else
        t->signal_pending = false;
}

void signal_process_init(struct process *p)
{
    p->signals.lock = (struct spinlock)SPINLOCK_INIT("process signals");
    list_node_init(&p->signals.end_node);
    /* actions, pending, info: zero (kzalloc) = every action DEFAULT. */
}

void signal_thread_init(struct thread *t, const struct thread *creator)
{
    t->signals.blocked = creator != NULL ? creator->signals.blocked : 0;
    t->signals.syscall = -1;
}

/* ------------------------------------------------------------- sending -- */

struct send_request {
    int                sig;
    struct signal_info info;
    int                result;
};

/* Process lock held (process_with_lock): queue the signal on the process
 * and give it to a thread that does not block it. */
static void send_locked(struct process *p, void *context)
{
    struct send_request *r = context;
    if (p->state != PROCESS_ALIVE || p->exiting || p->thread_count == 0) {
        r->result = -ESRCH;
        return;
    }
    r->result = 0;
    if (r->sig == 0)
        return;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    if (!ignored(p, r->sig)) {
        uint64_t bit = SIGNAL_BIT(r->sig);
        p->signals.pending |= bit;
        p->signals.info[r->sig] = r->info;
        /* The first thread that does not block it (the main thread
         * first). If all block it, it stays pending until one unblocks
         * it (SIGNAL_MASK re-targets). */
        list_for_each(node, &p->threads) {
            struct thread *t = list_entry(node, struct thread, process_node);
            if ((effective_blocked(t) & bit) == 0) {
                thread_signal(t);
                break;
            }
        }
    }
    spin_unlock_irqrestore(&p->signals.lock, flags);
}

static int send(struct process *p, int sig, const struct signal_info *info)
{
    KASSERT(sig >= 0 && sig <= SIGNAL_MAX);
    /* Process 1 (docs/SERVICES.md section 2): no signal whose default
     * would end it, from anyone - its handlers change nothing. */
    if (sig != 0 && !default_ignores(sig) && process_is_init(p))
        return -EPERM;
    if (sig == SIGKILL)
        return process_kill(p);     /* the same as SYS_KILL: no handler, no mask */
    struct send_request r = { .sig = sig, .info = *info, .result = -ESRCH };
    process_with_lock(p, send_locked, &r);
    return r.result;
}

int signal_send_kernel(struct process *p, int sig, int64_t sender_pid)
{
    struct signal_info info = {
        .signal = sig, .code = SIGNAL_FROM_KERNEL, .sender_pid = sender_pid,
    };
    return send(p, sig, &info);
}

void signal_child_ended(struct process *parent, int64_t child_pid, int status)
{
    struct signal_info info = {
        .signal = SIGCHLD, .code = SIGNAL_FROM_KERNEL, .status = status,
        .child_pid = child_pid,
    };
    send(parent, SIGCHLD, &info);   /* -ESRCH: the parent is ending too */
}

/* Queue `sig` on thread t of p (p's lock held by the caller's caller). */
static void send_thread_signal_locked(struct process *p, struct thread *t, int sig,
                                      bool from_kernel)
{
    uint64_t bit = SIGNAL_BIT(sig);
    t->signals.pending |= bit;
    if (from_kernel)
        t->signals.pending_from_kernel |= bit;
    else
        t->signals.pending_from_kernel &= ~bit;
    recompute_locked(p, t);
}

void signal_send_current_thread(int sig)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    KASSERT(p != NULL && valid_signal((uint64_t)sig) && sig != SIGKILL);
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    if (!ignored(p, sig))
        send_thread_signal_locked(p, t, sig, true);
    spin_unlock_irqrestore(&p->signals.lock, flags);
}

void signal_send_tree(struct process *root, int sig)
{
    int64_t root_pid = process_pid(root);
    signal_send_kernel(root, sig, 0);
    struct process_info *list = kmalloc(PROCESS_LIST_MAX * sizeof *list);
    if (list == NULL)
        return;                         /* the job itself got it, at least */
    size_t count = process_snapshot(list, PROCESS_LIST_MAX);
    for (size_t i = 0; i < count; i++) {
        if (list[i].state != PROCESS_ALIVE || list[i].pid == root_pid)
            continue;
        struct process *p = process_find(list[i].pid);
        if (p == NULL)
            continue;
        if (process_descends_from(p, root_pid))
            signal_send_kernel(p, sig, 0);
        process_put(p);
    }
    kfree(list);
}

/*
 * SIGNAL_SEND's rules (abi/signal.h, WHO MAY SIGNAL WHOM). The order of
 * the checks: does it exist, then may you.
 */
static int send_from_program(struct process *caller, int64_t pid, uint64_t sig)
{
    if (sig > SIGNAL_MAX)
        return -EINVAL;
    struct process *target = process_find(pid);
    if (target == NULL)
        return -ESRCH;
    int result = 0;
    if (target != caller) {
        struct cred me = process_cred(caller), them = process_cred(target);
        if (!cred_is_root(&me) && me.uid != them.uid)
            result = -EPERM;                    /* another user's program */
        else if (security_process_protected(target))
            result = -EPERM;                    /* S4: not even root */
        /* Process 1: send() refuses every signal that would end it. */
        else if (sig != 0 && !process_descends_from(target, process_pid(caller)) &&
                 !process_in_foreground(caller))
            result = -EPERM;                    /* process_end's foreground rule */
    }
    if (result == 0) {
        struct signal_info info = {
            .signal = (int32_t)sig, .code = SIGNAL_FROM_PROCESS,
            .sender_pid = process_pid(caller), .sender_uid = process_cred(caller).uid,
        };
        result = send(target, (int)sig, &info);
    }
    process_put(target);
    return result;
}

struct thread_send_request {
    uint64_t thread_id;
    int      sig;
    int      result;
};

static void send_to_thread_locked(struct process *p, void *context)
{
    struct thread_send_request *r = context;
    r->result = -ESRCH;
    if (p->state != PROCESS_ALIVE || p->exiting)
        return;
    list_for_each(node, &p->threads) {
        struct thread *t = list_entry(node, struct thread, process_node);
        if (t->id != r->thread_id)
            continue;
        r->result = 0;
        if (r->sig != 0) {
            uint64_t flags = spin_lock_irqsave(&p->signals.lock);
            if (!ignored(p, r->sig))
                send_thread_signal_locked(p, t, r->sig, false);
            spin_unlock_irqrestore(&p->signals.lock, flags);
        }
        return;
    }
}

/* --------------------------------------------------- polite stops (End) -- */
/*
 * process_end sends SIGTERM and puts the process on this list; the
 * "polite stop" thread kills whatever is still running when its grace
 * period is over. The list holds a reference to each process; a process
 * leaves it when it ends (signal_process_exiting) or is killed.
 */
static struct spinlock end_lock = SPINLOCK_INIT("polite stops");
static struct list_node end_list = LIST_INIT(end_list);
static struct wait_queue end_queue = WAIT_QUEUE_INIT(end_queue, "polite stops");

static int polite_stop_main(void *argument)
{
    (void)argument;
    uint64_t flags = spin_lock_irqsave(&end_lock);
    for (;;) {
        if (list_empty(&end_list)) {
            wait_queue_wait_idle(&end_queue, &end_lock, WAIT_FOREVER);
            continue;
        }
        /* The earliest deadline (the list is short: at most every process). */
        struct process *due = NULL;
        list_for_each(node, &end_list) {
            struct process *p = list_entry(node, struct process, signals.end_node);
            if (due == NULL || p->signals.end_deadline < due->signals.end_deadline)
                due = p;
        }
        uint64_t now = timer_uptime_ms();
        if (due->signals.end_deadline > now) {
            wait_queue_wait(&end_queue, &end_lock,
                            timer_deadline_ms(due->signals.end_deadline - now));
            continue;
        }
        list_remove(&due->signals.end_node);
        spin_unlock_irqrestore(&end_lock, flags);
        if (process_kill(due) == 0)
            klog_info("'%s' (process %ld) did not stop within %u s of being asked: ended",
                      due->name, process_pid(due), SIGNAL_GRACE_MS / 1000);
        process_put(due);               /* the list's reference */
        flags = spin_lock_irqsave(&end_lock);
    }
    return 0;
}

void signal_init(void)
{
    struct thread *t = thread_create("polite stop", polite_stop_main, NULL);
    if (t == NULL)
        panic("signal_init: no memory for the polite stop thread");
    thread_detach(t);
}

int signal_polite_stop(struct process *p, int64_t sender_pid)
{
    if (process_is_init(p))
        return -EPERM;                  /* process 1 (process.h) */
    uint64_t flags = spin_lock_irqsave(&end_lock);
    if (!list_node_linked(&p->signals.end_node)) {
        process_get(p);                 /* the list's reference */
        p->signals.end_deadline = timer_uptime_ms() + SIGNAL_GRACE_MS;
        list_push_back(&end_list, &p->signals.end_node);
        wait_queue_wake_all(&end_queue);
    }
    spin_unlock_irqrestore(&end_lock, flags);
    /* After it is on the list: if SIGTERM ends it at once, its exit takes
     * it off again (signal_process_exiting) - never the other way round. */
    return signal_send_kernel(p, SIGTERM, sender_pid);
}

bool signal_stop_pending(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&end_lock);
    bool linked = list_node_linked(&p->signals.end_node);
    spin_unlock_irqrestore(&end_lock, flags);
    return linked;
}

void signal_process_exiting(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&end_lock);
    bool linked = list_node_linked(&p->signals.end_node);
    if (linked)
        list_remove(&p->signals.end_node);
    spin_unlock_irqrestore(&end_lock, flags);
    if (linked)
        process_put(p);                 /* never the last: our thread holds one */
}

void signal_thread_left_locked(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    if (p->signals.pending != 0) {
        list_for_each(node, &p->threads)
            recompute_locked(p, list_entry(node, struct thread, process_node));
    }
    spin_unlock_irqrestore(&p->signals.lock, flags);
}

/* Process lock held: every thread looks again (a mask change left a
 * process-wide signal with no thread to take it). */
static void retarget_locked(struct process *p, void *context)
{
    (void)context;
    signal_thread_left_locked(p);
}

/* ---------------------------------------------------------- restarting -- */

void signal_syscall_enter(struct interrupt_frame *frame)
{
    struct thread *t = thread_current();
    t->signals.syscall = (int64_t)frame->rax;
    t->signals.frame = frame;
    t->signals.restart_active = t->signals.restarting;
    t->signals.restarting = false;
    if (!t->signals.restart_active)
        t->signals.restart_deadline_set = false;
}

bool signal_restart_deadline(uint64_t *deadline)
{
    struct thread *t = thread_current();
    if (!t->signals.restart_active || !t->signals.restart_deadline_set)
        return false;
    t->signals.restart_deadline_set = false;
    *deadline = t->signals.restart_deadline;
    return true;
}

void signal_note_restart_deadline(uint64_t deadline)
{
    struct thread *t = thread_current();
    t->signals.restart_deadline = deadline;
    t->signals.restart_deadline_set = true;
}

/* May this call be made again after a handler with SIGNAL_RESTART? Not
 * the ones whose timeout would start over unnoticed, nor SIGNAL_SUSPEND
 * (it must return once a handler ran). */
static bool restartable_after_handler(int64_t call)
{
    return call >= 0 && call < SYS_COUNT && call != SYS_HANDLE_WAIT && call != SYS_SIGNAL &&
           call != SYS_EXIT;
}

/* Make the interrupted system call in `frame` run again on return. */
static void restart(struct thread *t, struct interrupt_frame *frame)
{
    frame->rip -= SYSCALL_INSTRUCTION_SIZE;
    frame->rax = (uint64_t)t->signals.syscall;
    t->signals.restarting = true;
}

/* ---------------------------------------------------------- delivering -- */

static int exit_code_for(int sig)
{
    /* What Ctrl+C, SYS_KILL and a task manager's End always gave. */
    if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT || sig == SIGHUP)
        return EXIT_KILLED;
    return EXIT_SIGNALED(sig);
}

/* Take the lowest pending signal t may receive (p's lock held): 0 if none. */
static int take_locked(struct process *p, struct thread *t, struct signal_info *info)
{
    uint64_t blocked = effective_blocked(t);
    uint64_t mine = t->signals.pending & ~blocked;
    uint64_t shared = p->signals.pending & ~blocked;
    if ((mine | shared) == 0)
        return 0;
    int sig = __builtin_ctzll(mine | shared) + 1;
    uint64_t bit = SIGNAL_BIT(sig);
    memset(info, 0, sizeof *info);
    if (mine & bit) {
        bool kernel = (t->signals.pending_from_kernel & bit) != 0;
        t->signals.pending &= ~bit;
        t->signals.pending_from_kernel &= ~bit;
        info->signal = sig;
        info->code = kernel ? SIGNAL_FROM_KERNEL : SIGNAL_FROM_THREAD;
        info->sender_pid = kernel ? 0 : process_pid(p);
        info->sender_uid = kernel ? 0 : process_cred(p).uid;
    } else {
        p->signals.pending &= ~bit;
        *info = p->signals.info[sig];
    }
    return sig;
}

/* Build the handler's frame on the program's stack and point `frame` at
 * the handler. False if the stack can't take it. */
static bool push_frame(struct interrupt_frame *frame, int sig, const struct signal_info *info,
                       const struct signal_action *action, uint64_t old_blocked)
{
    uint64_t sp = frame->rsp;
    if (sp < PAGE_SIZE + RED_ZONE + sizeof(struct signal_frame) || sp > USER_SPACE_END)
        return false;
    sp -= RED_ZONE + sizeof(struct signal_frame);
    sp = (sp & ~15ull) - 8;             /* as after a call: rsp + 8 aligned */

    struct signal_frame f;
    memset(&f, 0, sizeof f);
    f.return_address = action->restorer;
    f.info = *info;
    struct signal_context *c = &f.context;
    c->r15 = frame->r15; c->r14 = frame->r14; c->r13 = frame->r13; c->r12 = frame->r12;
    c->r11 = frame->r11; c->r10 = frame->r10; c->r9 = frame->r9;   c->r8 = frame->r8;
    c->rbp = frame->rbp; c->rdi = frame->rdi; c->rsi = frame->rsi; c->rdx = frame->rdx;
    c->rcx = frame->rcx; c->rbx = frame->rbx; c->rax = frame->rax;
    c->rip = frame->rip; c->rflags = frame->rflags; c->rsp = frame->rsp;
    c->blocked = old_blocked;
    c->magic = SIGNAL_FRAME_MAGIC;
    /* The FPU registers in this CPU are this thread's: the kernel never
     * uses the FPU, and a thread switch saves and reloads them. fxsave
     * needs a 16-byte aligned buffer. */
    uint8_t fpu[FPU_STATE_SIZE] __attribute__((aligned(16)));
    preempt_disable();
    fpu_save(fpu);
    preempt_enable();
    memcpy(c->fpu, fpu, FPU_STATE_SIZE);

    if (copy_to_user((void *)sp, &f, sizeof f) < 0)
        return false;
    /* The handler starts with a clean FPU (as after fninit, default
     * MXCSR), as a freshly called function may expect; SIGNAL_RETURN puts
     * the program's back. */
    fpu_init_state(fpu);
    preempt_disable();
    fpu_restore(fpu);
    preempt_enable();
    struct signal_frame *user = (struct signal_frame *)sp;
    frame->rip = action->handler;
    frame->rsp = sp;
    frame->rdi = (uint64_t)sig;
    frame->rsi = (uint64_t)&user->info;
    frame->rdx = (uint64_t)&user->context;
    frame->rax = 0;
    frame->rflags &= ~(RFLAGS_DF | RFLAGS_TF | RFLAGS_AC);
    return true;
}

void signal_deliver(struct interrupt_frame *frame)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    KASSERT(p != NULL && (frame->cs & 3) == 3);
    /* Returning from a system call that a signal cut short? */
    bool interrupted = frame->vector == SYSCALL_FRAME_VECTOR &&
                       (int64_t)frame->rax == -EINTR && t->signals.syscall >= 0;

    for (;;) {
        struct signal_info info;
        uint64_t flags = spin_lock_irqsave(&p->signals.lock);
        int sig = take_locked(p, t, &info);
        if (sig == 0) {
            /* Nothing (left) to deliver. A SIGNAL_SUSPEND mask goes back. */
            if (t->signals.has_saved_blocked) {
                t->signals.blocked = t->signals.saved_blocked;
                t->signals.has_saved_blocked = false;
            }
            recompute_locked(p, t);
            spin_unlock_irqrestore(&p->signals.lock, flags);
            /* The wait was cut short by a signal that then needed nothing
             * (ignored meanwhile, or taken by another thread): make the
             * call again, unnoticed. */
            if (interrupted && t->signals.syscall != SYS_EXIT)
                restart(t, frame);
            return;
        }
        struct signal_action action = p->signals.actions[sig];
        if (ignored(p, sig)) {
            spin_unlock_irqrestore(&p->signals.lock, flags);
            continue;
        }
        if (action.handler == SIGNAL_DEFAULT) {
            /* Its default: end the program. */
            spin_unlock_irqrestore(&p->signals.lock, flags);
            process_exit(exit_code_for(sig));
        }
        uint64_t old_blocked = t->signals.has_saved_blocked ? t->signals.saved_blocked
                                                            : t->signals.blocked;
        t->signals.has_saved_blocked = false;
        t->signals.blocked |= action.mask | ((action.flags & SIGNAL_NODEFER) ? 0 : SIGNAL_BIT(sig));
        t->signals.blocked &= ~KILL_BIT;
        if (action.flags & SIGNAL_RESETHAND)
            memset(&p->signals.actions[sig], 0, sizeof p->signals.actions[sig]);
        recompute_locked(p, t);
        spin_unlock_irqrestore(&p->signals.lock, flags);

        if (interrupted) {
            if ((action.flags & SIGNAL_RESTART) && restartable_after_handler(t->signals.syscall))
                restart(t, frame);
            else
                t->signals.restart_deadline_set = false;
        }
        /* The frame is no longer "a system call returning". */
        t->signals.syscall = -1;
        if (!push_frame(frame, sig, &info, &action, old_blocked)) {
            klog_warn("'%s' (process %ld): no room on its stack for signal %d's handler: ended",
                      p->name, process_pid(p), sig);
            process_exit(EXIT_SIGNALED(SIGSEGV));
        }
        return;                         /* one handler at a time */
    }
}

/* -------------------------------------------------------------- faults -- */

/* The signal a CPU exception in program code becomes (0: none). */
static int fault_signal(uint64_t vector)
{
    switch (vector) {
    case 0: case 16: case 19:   return SIGFPE;      /* #DE, #MF, #XM        */
    case 6:                     return SIGILL;      /* #UD                  */
    case 1: case 3:             return SIGTRAP;     /* #DB, #BP             */
    case 17:                    return SIGBUS;      /* #AC                  */
    case 4: case 5: case 10: case 11: case 12: case 13: case 14:
                                return SIGSEGV;     /* #OF #BR #TS #NP #SS #GP #PF */
    default:                    return 0;
    }
}

bool signal_fault(struct interrupt_frame *frame, uint64_t fault_address)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    int sig = fault_signal(frame->vector);
    if (p == NULL || (frame->cs & 3) != 3 || sig == 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    struct signal_action action = p->signals.actions[sig];
    /* Only a handler the thread does not block: anything else would run
     * the instruction again forever (ignored), or hide a crash. */
    if (action.handler <= SIGNAL_IGNORE || (t->signals.blocked & SIGNAL_BIT(sig))) {
        spin_unlock_irqrestore(&p->signals.lock, flags);
        return false;
    }
    uint64_t old_blocked = t->signals.blocked;
    t->signals.blocked |= action.mask | ((action.flags & SIGNAL_NODEFER) ? 0 : SIGNAL_BIT(sig));
    t->signals.blocked &= ~KILL_BIT;
    if (action.flags & SIGNAL_RESETHAND)
        memset(&p->signals.actions[sig], 0, sizeof p->signals.actions[sig]);
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);

    struct signal_info info;
    memset(&info, 0, sizeof info);
    info.signal = sig;
    info.code = SIGNAL_FROM_FAULT;
    info.status = (int32_t)frame->vector;
    info.fault_address = frame->vector == 14 ? fault_address : frame->rip;
    if (push_frame(frame, sig, &info, &action, old_blocked))
        return true;
    /* No room for the frame: put the mask back and crash as before. */
    flags = spin_lock_irqsave(&p->signals.lock);
    t->signals.blocked = old_blocked;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    return false;
}

/* ----------------------------------------------------- SIGNAL_RETURN -- */

static int64_t signal_return(void)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    struct interrupt_frame *frame = t->signals.frame;
    KASSERT(frame != NULL && frame->vector == SYSCALL_FRAME_VECTOR);
    /* The restorer runs with rsp just above the frame's return address
     * (the handler's `ret` took it). */
    uint64_t at = frame->rsp - 8;
    struct signal_frame f;
    if (frame->rsp < 8 || copy_from_user(&f, (const void *)at, sizeof f) < 0 ||
        f.context.magic != SIGNAL_FRAME_MAGIC)
        return -EINVAL;                 /* not a signal frame: nothing changes */
    const struct signal_context *c = &f.context;
    if (c->rip >= USER_SPACE_END || c->rsp >= USER_SPACE_END) {
        klog_warn("'%s' (process %ld): a signal handler returned to an impossible place: ended",
                  p->name, process_pid(p));
        process_exit(EXIT_SIGNALED(SIGSEGV));
    }
    /* The FPU registers. Reserved MXCSR bits would make fxrstor fault (in
     * the kernel): they are cleared with the PROCESSOR's mask - never the
     * one in the image, which the program wrote (audit 2: a mask of all
     * ones kept them and panicked the kernel). */
    uint8_t fpu[FPU_STATE_SIZE] __attribute__((aligned(16)));
    memcpy(fpu, c->fpu, FPU_STATE_SIZE);
    uint32_t mxcsr, mxcsr_mask = fpu_mxcsr_mask();
    memcpy(&mxcsr, fpu + 24, 4);
    mxcsr &= mxcsr_mask;
    memcpy(fpu + 24, &mxcsr, 4);
    memcpy(fpu + 28, &mxcsr_mask, 4);
    preempt_disable();
    fpu_restore(fpu);
    preempt_enable();

    frame->r15 = c->r15; frame->r14 = c->r14; frame->r13 = c->r13; frame->r12 = c->r12;
    frame->r11 = c->r11; frame->r10 = c->r10; frame->r9 = c->r9;   frame->r8 = c->r8;
    frame->rbp = c->rbp; frame->rdi = c->rdi; frame->rsi = c->rsi; frame->rdx = c->rdx;
    frame->rcx = c->rcx; frame->rbx = c->rbx;
    frame->rip = c->rip;
    frame->rsp = c->rsp;
    frame->rflags = (frame->rflags & ~RFLAGS_USER_CHANGEABLE) | (c->rflags & RFLAGS_USER_CHANGEABLE);
    int64_t rax = (int64_t)c->rax;      /* syscall_dispatch puts it in frame->rax */

    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t was = t->signals.blocked;
    t->signals.blocked = c->blocked & ~KILL_BIT;
    bool retarget = (p->signals.pending & t->signals.blocked & ~was) != 0;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
    /* Not a system call returning any more: never "restart" this. */
    t->signals.syscall = -1;
    return rax;
}

/* ---------------------------------------------------------- the calls -- */

static int64_t signal_action(uint64_t sig, uint64_t new_user, uint64_t old_user)
{
    struct process *p = process_current();
    if (!valid_signal(sig))
        return -EINVAL;
    struct signal_action new_action;
    if (new_user != 0) {
        if (copy_from_user(&new_action, (const void *)new_user, sizeof new_action) < 0)
            return -EFAULT;
        if (sig == SIGKILL || (new_action.flags & ~SIGNAL_FLAGS) || new_action.reserved != 0)
            return -EINVAL;
        if (new_action.handler != SIGNAL_DEFAULT && new_action.handler != SIGNAL_IGNORE &&
            (new_action.handler >= USER_SPACE_END || new_action.restorer == 0 ||
             new_action.restorer >= USER_SPACE_END))
            return -EINVAL;
        new_action.mask &= ~KILL_BIT;
    }
    if (old_user != 0 && !user_range_ok(old_user, sizeof(struct signal_action)))
        return -EFAULT;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    struct signal_action old_action = p->signals.actions[sig];
    if (new_user != 0) {
        p->signals.actions[sig] = new_action;
        /* Ignored from now on: what is pending of it goes (POSIX). Thread
         * flags are corrected at their next delivery. */
        if (ignored(p, (int)sig))
            p->signals.pending &= ~SIGNAL_BIT(sig);
    }
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (old_user != 0 && copy_to_user((void *)old_user, &old_action, sizeof old_action) < 0)
        return -EFAULT;
    return 0;
}

static int64_t signal_mask(uint64_t how, uint64_t set_user, uint64_t old_user)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    if (how > SIGNAL_SETMASK)
        return -EINVAL;
    uint64_t set = 0;
    if (set_user != 0 && copy_from_user(&set, (const void *)set_user, sizeof set) < 0)
        return -EFAULT;
    if (old_user != 0 && !user_range_ok(old_user, sizeof(uint64_t)))
        return -EFAULT;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t old = t->signals.blocked;
    if (set_user != 0) {
        uint64_t mask = how == SIGNAL_BLOCK ? old | set
                      : how == SIGNAL_UNBLOCK ? old & ~set : set;
        t->signals.blocked = mask & ~KILL_BIT;
    }
    bool retarget = (p->signals.pending & t->signals.blocked & ~old) != 0;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
    if (old_user != 0 && copy_to_user((void *)old_user, &old, sizeof old) < 0)
        return -EFAULT;
    return 0;
}

uint64_t signal_pending_current(void)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t pending = t->signals.pending | p->signals.pending;
    spin_unlock_irqrestore(&p->signals.lock, flags);
    return pending;
}

static int64_t signal_suspend(uint64_t mask_user)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    uint64_t mask;
    if (copy_from_user(&mask, (const void *)mask_user, sizeof mask) < 0)
        return -EFAULT;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t old = t->signals.blocked;
    t->signals.saved_blocked = old;
    t->signals.has_saved_blocked = true;
    t->signals.blocked = mask & ~KILL_BIT;
    bool retarget = (p->signals.pending & t->signals.blocked & ~old) != 0;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
    /* Sleep until a signal (or a kill) ends the wait. Delivery puts the
     * old mask back (as the handler's saved mask, or at once). */
    struct wait_queue never = WAIT_QUEUE_INIT(never, "signal suspend");
    flags = irq_save();
    while (wait_queue_wait_interruptible(&never, NULL, WAIT_FOREVER) != -EINTR)
        ;
    irq_restore(flags);
    return -EINTR;
}

int64_t sys_signal(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
    struct process *p = process_current();
    switch (op) {
    case SIGNAL_ACTION:
        return signal_action(a, b, c);
    case SIGNAL_MASK:
        return signal_mask(a, b, c);
    case SIGNAL_SEND:
        return send_from_program(p, (int64_t)a, b);
    case SIGNAL_SEND_THREAD: {
        if (b > SIGNAL_MAX)
            return -EINVAL;
        /* SIGKILL ends the whole program, as everywhere: look the thread
         * up (it must exist), then kill. */
        struct thread_send_request r = { .thread_id = a, .sig = b == SIGKILL ? 0 : (int)b,
                                         .result = -ESRCH };
        process_with_lock(p, send_to_thread_locked, &r);
        if (r.result == 0 && b == SIGKILL)
            return process_kill(p);
        return r.result;
    }
    case SIGNAL_PENDING: {
        uint64_t pending = signal_pending_current();
        return copy_to_user((void *)a, &pending, sizeof pending) < 0 ? -EFAULT : 0;
    }
    case SIGNAL_SUSPEND:
        return signal_suspend(a);
    case SIGNAL_RETURN:
        return signal_return();
    default:
        return -EINVAL;
    }
}
