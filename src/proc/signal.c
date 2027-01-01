/*
 * signal.c - signals (K3): sending, blocking, delivering on the way back
 * to the program, SIGNAL_RETURN, and polite stops that become kills.
 * Read abi/signal.h (what programs see) and proc/signal.h (the design)
 * first.
 */
#include <stddef.h>
#include "proc/signal.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "sched/preempt.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "security/agents.h"
#include "lib/format.h"
#include "test/ktest.h"

/* user_entry.asm marks a system call's frame with this "vector". */
#define SYSCALL_FRAME_VECTOR  INTERRUPT_FRAME_SYSCALL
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
    return n == SIGCHLD || n == SIGMEMORY;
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

/* What may wake t: its unblocked signals, and those it waits for in
 * SIGNAL_WAIT (K238). */
static uint64_t wanted(const struct thread *t)
{
    return ~effective_blocked(t) | t->signals.waiting;
}

/*
 * Set or clear t's signal_pending flag from what is pending and not
 * blocked, or waited for (p's signal lock held). Setting goes through the
 * scheduler, so a waiting thread is woken.
 */
static void recompute_locked(struct process *p, struct thread *t)
{
    uint64_t deliverable = (t->signals.pending | p->signals.pending) & wanted(t);
    if (deliverable != 0)
        thread_signal(t);
    else
        t->signal_pending = false;
}

/* ------------------------------------------------------------- queuing -- */
/*
 * K98. A pending bit stands for the first delivery of its signal; any
 * more sent before it is taken wait in the process's queue, each with its
 * own info, oldest first - the process's and its threads' in one list
 * (`thread`: NULL for the process). The records come from a fixed pool:
 * nothing is allocated under the signal lock, and the whole system's
 * queued signals can never take more than the pool. Each record is
 * charged to the receiving process (SIGNAL_QUEUE_PROCESS) and its user
 * (SIGNAL_QUEUE_USER, counted in a small table); when any of the three
 * is full, the signal merges with the pending one instead.
 *
 * LOCK ORDER: a process's signal lock -> queue_lock (nothing else).
 */
#define QUEUE_POOL   512                /* records for the whole system      */
#define QUEUE_USERS  64                 /* users with records at one time    */

struct signal_queued {
    struct list_node   node;            /* process_signals.queue, or free    */
    struct thread     *thread;          /* NULL: sent to the process         */
    uint32_t           uid;             /* charged to                        */
    struct signal_info info;
};

static struct spinlock queue_lock = SPINLOCK_INIT("signal queue");
static struct signal_queued queue_pool[QUEUE_POOL];
static struct list_node queue_free = LIST_INIT(queue_free);
static bool queue_ready;
static struct { uint32_t uid; uint32_t count; } queue_users[QUEUE_USERS];  /* count 0: free */

/* queue_lock held: the user's count (a slot made if `make`), or NULL. */
static uint32_t *queue_user_count_locked(uint32_t uid, bool make)
{
    int free_slot = -1;
    for (int i = 0; i < QUEUE_USERS; i++) {
        if (queue_users[i].count != 0 && queue_users[i].uid == uid)
            return &queue_users[i].count;
        if (queue_users[i].count == 0 && free_slot < 0)
            free_slot = i;
    }
    if (!make || free_slot < 0)
        return NULL;
    queue_users[free_slot].uid = uid;
    return &queue_users[free_slot].count;
}

/* A record charged to p and its user, or NULL (a cap reached). p's lock held. */
static struct signal_queued *queue_alloc_locked(struct process *p)
{
    if (p->signals.queued >= SIGNAL_QUEUE_PROCESS)
        return NULL;
    uint32_t uid = process_cred(p).uid;
    struct signal_queued *q = NULL;
    uint64_t flags = spin_lock_irqsave(&queue_lock);
    if (!queue_ready) {
        for (int i = 0; i < QUEUE_POOL; i++)
            list_push_back(&queue_free, &queue_pool[i].node);
        queue_ready = true;
    }
    uint32_t *count = queue_user_count_locked(uid, true);
    if (count != NULL && *count < SIGNAL_QUEUE_USER && !list_empty(&queue_free)) {
        q = list_entry(list_pop_front(&queue_free), struct signal_queued, node);
        (*count)++;
        q->uid = uid;
    }
    spin_unlock_irqrestore(&queue_lock, flags);
    if (q != NULL)
        p->signals.queued++;
    return q;
}

/* Take q off p's queue and give it back. p's lock held. */
static void queue_release_locked(struct process *p, struct signal_queued *q)
{
    list_remove(&q->node);
    KASSERT(p->signals.queued > 0);
    p->signals.queued--;
    uint64_t flags = spin_lock_irqsave(&queue_lock);
    uint32_t *count = queue_user_count_locked(q->uid, false);
    KASSERT(count != NULL && *count > 0);
    (*count)--;
    list_push_back(&queue_free, &q->node);
    spin_unlock_irqrestore(&queue_lock, flags);
}

/* Queue another delivery of info->signal behind the pending one, for
 * thread t (NULL: the process). False if a cap is reached (then it
 * merges). p's lock held. */
static bool queue_add_locked(struct process *p, struct thread *t, const struct signal_info *info)
{
    struct signal_queued *q = queue_alloc_locked(p);
    if (q == NULL)
        return false;
    q->thread = t;
    q->info = *info;
    list_push_back(&p->signals.queue, &q->node);
    return true;
}

/* The oldest delivery of `sig` queued for thread t (NULL: the process),
 * taken off the queue into *info; false if there is none. p's lock held. */
static bool queue_take_locked(struct process *p, struct thread *t, int sig,
                              struct signal_info *info)
{
    list_for_each(node, &p->signals.queue) {
        struct signal_queued *q = list_entry(node, struct signal_queued, node);
        if (q->thread == t && q->info.signal == sig) {
            *info = q->info;
            queue_release_locked(p, q);
            return true;
        }
    }
    return false;
}

/* The oldest record of `sig` queued for thread t (NULL: the process), left
 * on the queue; NULL if there is none. p's lock held. */
static struct signal_queued *queue_peek_locked(struct process *p, struct thread *t, int sig)
{
    list_for_each(node, &p->signals.queue) {
        struct signal_queued *q = list_entry(node, struct signal_queued, node);
        if (q->thread == t && q->info.signal == sig)
            return q;
    }
    return NULL;
}

/* Throw away what is queued for thread t (`all`: for anyone), of `sig`
 * (0: of every signal). p's lock held. */
static void queue_drop_locked(struct process *p, struct thread *t, bool all, int sig)
{
    list_for_each_safe(node, &p->signals.queue) {
        struct signal_queued *q = list_entry(node, struct signal_queued, node);
        if ((all || q->thread == t) && (sig == 0 || q->info.signal == sig))
            queue_release_locked(p, q);
    }
}

size_t signal_queued_count(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    size_t n = p->signals.queued;
    spin_unlock_irqrestore(&p->signals.lock, flags);
    return n;
}

size_t signal_queued_user_count(uint32_t uid)
{
    uint64_t flags = spin_lock_irqsave(&queue_lock);
    uint32_t *count = queue_user_count_locked(uid, false);
    size_t n = count != NULL ? *count : 0;
    spin_unlock_irqrestore(&queue_lock, flags);
    return n;
}

void signal_process_init(struct process *p)
{
    p->signals.lock = (struct spinlock)SPINLOCK_INIT("process signals");
    list_node_init(&p->signals.end_node);
    list_init(&p->signals.queue);
    /* actions, pending, info: zero (kzalloc) = every action DEFAULT. */
}

void signal_process_free(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    queue_drop_locked(p, NULL, true, 0);
    spin_unlock_irqrestore(&p->signals.lock, flags);
}

void signal_thread_init(struct thread *t, const struct thread *creator)
{
    t->signals.blocked = creator != NULL ? creator->signals.blocked : 0;
    t->signals.pending_queued = 0;
    t->signals.waiting = 0;
    t->signals.syscall = -1;
    t->signals.alt_base = 0;            /* no alternate stack (K96) */
    t->signals.alt_size = 0;
}

void signal_spawn_apply(struct process *p, struct thread *t, uint64_t blocked, uint64_t ignored)
{
    KASSERT((ignored & KILL_BIT) == 0);
    /* Under the lock all the same: the fields' rule (signal_state.h). */
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    t->signals.blocked = blocked & ~KILL_BIT;
    for (int n = 1; n <= SIGNAL_MAX; n++)
        if (ignored & SIGNAL_BIT(n))
            p->signals.actions[n].handler = SIGNAL_IGNORE;  /* mask, flags: 0 */
    spin_unlock_irqrestore(&p->signals.lock, flags);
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
    uint64_t bit = SIGNAL_BIT(r->sig);
    /* Who takes it: a thread waiting for it in SIGNAL_WAIT (K238) first,
     * else the first thread that does not block it (the main thread
     * first). If all block it, it stays pending until one unblocks it
     * (SIGNAL_MASK re-targets) or waits for it. */
    struct thread *waiter = NULL, *taker = NULL;
    list_for_each(node, &p->threads) {
        struct thread *t = list_entry(node, struct thread, process_node);
        if (waiter == NULL && (t->signals.waiting & bit))
            waiter = t;
        if (taker == NULL && (effective_blocked(t) & bit) == 0)
            taker = t;
    }
    /* Ignored: thrown away - unless it is waited for, or blocked by every
     * thread: then it is kept, as on Linux (the action may change before
     * it is unblocked; a blocked SIGCHLD can be waited for with its
     * default action), and thrown away if it is still ignored when
     * delivered (K238). */
    if (!ignored(p, r->sig) || waiter != NULL || taker == NULL) {
        /* Already pending: queued behind it (K98), or - a cap reached -
         * merged with it, which keeps the first one's info. */
        if ((p->signals.pending & bit) == 0)
            p->signals.info[r->sig] = r->info;
        else
            queue_add_locked(p, NULL, &r->info);
        p->signals.pending |= bit;
        if (waiter != NULL)
            thread_signal(waiter);
        else if (taker != NULL)
            thread_signal(taker);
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

void signal_child_ended_locked(struct process *parent, int64_t child_pid, int status)
{
    /* Straight to send_locked: SIGCHLD is never SIGKILL, and process 1
     * may get it (it is ignored by default), so send()'s checks have
     * nothing to say. -ESRCH: the parent is ending too. */
    struct send_request r = {
        .sig = SIGCHLD, .result = -ESRCH,
        .info = {
            .signal = SIGCHLD, .code = SIGNAL_FROM_KERNEL, .status = status,
            .child_pid = child_pid,
        },
    };
    send_locked(parent, &r);
}

/* The info of a signal sent to one thread: by the kernel, or by a thread
 * of its own process. */
static void thread_signal_info(struct process *p, int sig, bool from_kernel,
                               struct signal_info *info)
{
    memset(info, 0, sizeof *info);
    info->signal = sig;
    info->code = from_kernel ? SIGNAL_FROM_KERNEL : SIGNAL_FROM_THREAD;
    info->sender_pid = from_kernel ? 0 : process_pid(p);
    info->sender_uid = from_kernel ? 0 : process_cred(p).uid;
}

/* Thrown away if sent to thread t: ignored, and t neither blocks it nor
 * waits for it (as send_locked, K238). p's signal lock held. */
static bool thread_discards(const struct process *p, const struct thread *t, int sig)
{
    uint64_t bit = SIGNAL_BIT(sig);
    return ignored(p, sig) && (effective_blocked(t) & bit) == 0 &&
           (t->signals.waiting & bit) == 0;
}

/* Queue `info` (its signal) on thread t of p (p's lock held by the
 * caller's caller). */
static void send_thread_signal_locked(struct process *p, struct thread *t,
                                      const struct signal_info *info)
{
    uint64_t bit = SIGNAL_BIT(info->signal);
    if (t->signals.pending & bit) {
        /* Behind the pending one (K98); merged with it if a cap is reached. */
        queue_add_locked(p, t, info);
    } else {
        t->signals.pending |= bit;
        if (info->code == SIGNAL_FROM_KERNEL)
            t->signals.pending_from_kernel |= bit;
        else
            t->signals.pending_from_kernel &= ~bit;
        /* A value (K238): the masks can't hold it, a record does - the
         * first of the thread's queue for this signal. None left: it
         * comes without its value, as a merge would. */
        t->signals.pending_queued &= ~bit;
        if (info->code == SIGNAL_FROM_QUEUE && queue_add_locked(p, t, info))
            t->signals.pending_queued |= bit;
    }
    recompute_locked(p, t);
}

void signal_send_current_thread(int sig)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    KASSERT(p != NULL && valid_signal((uint64_t)sig) && sig != SIGKILL);
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    if (!thread_discards(p, t, sig)) {
        struct signal_info info;
        thread_signal_info(p, sig, true, &info);
        send_thread_signal_locked(p, t, &info);
    }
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
 * SIGNAL_SEND's rules (abi/signal.h, WHO MAY SIGNAL WHOM): may `caller`
 * send `sig` to `target`? 0 or -EPERM.
 */
static int may_send(struct process *caller, struct process *target, uint64_t sig)
{
    if (target == caller)
        return 0;
    struct cred me = process_cred(caller), them = process_cred(target);
    if (!cred_is_root(&me) && me.uid != them.uid)
        return -EPERM;                          /* another user's program */
    if (!agent_may_touch(&me, &them))
        return -EPERM;                          /* an agent: its own programs only */
    if (security_process_protected(target))
        return -EPERM;                          /* S4: not even root */
    /* Process 1: send() refuses every signal that would end it. */
    if (sig != 0 && !process_descends_from(target, process_pid(caller)) &&
        !process_in_foreground(caller))
        return -EPERM;                          /* process_end's foreground rule */
    return 0;
}

/* Is `caller` the system itself - process 1 or a service - rather than
 * a person's program? Their stops of the services aren't logged. */
static bool system_caller(struct process *caller)
{
    return process_is_init(caller) || process_is_service(caller);
}

void signal_log_cross_account(struct process *caller, struct process *target,
                              const char *what)
{
    struct cred me = process_cred(caller), them = process_cred(target);
    if (!cred_is_root(&me) || me.uid == them.uid || system_caller(caller))
        return;
    char who[16], whose[16], name[PROGRAM_NAME_MAX];
    strlcpy(name, target->name, sizeof name);
    security_event(SECURITY_EVENT_ADMIN, me.uid, process_pid(caller), name,
                   "%.15s %s process %ld (%.31s) of %.15s",
                   account_user_name(me.uid, who, sizeof who), what,
                   (long)process_pid(target), name,
                   account_user_name(them.uid, whose, sizeof whose));
}

/* The info of a signal a program sends: SIGNAL_FROM_QUEUE with `value`
 * if it has one (K238). */
static struct signal_info program_signal_info(struct process *caller, uint64_t sig,
                                              bool has_value, uint64_t value)
{
    struct signal_info info = {
        .signal = (int32_t)sig,
        .code = has_value ? SIGNAL_FROM_QUEUE : SIGNAL_FROM_PROCESS,
        .sender_pid = process_pid(caller), .sender_uid = process_cred(caller).uid,
    };
    if (has_value)
        info.value = value;
    return info;
}

/* SIGNAL_SEND and SIGNAL_SEND_VALUE. The order of the checks: does it
 * exist, then may you. */
static int send_from_program(struct process *caller, int64_t pid, uint64_t sig,
                             bool has_value, uint64_t value)
{
    if (sig > SIGNAL_MAX)
        return -EINVAL;
    struct process *target = process_find(pid);
    if (target == NULL)
        return -ESRCH;
    int result = may_send(caller, target, sig);
    if (result == -EPERM) {
        /* An agent's program reaching for a program not its agent's
         * (K889): refused as always, and recorded in its log. */
        struct cred me = process_cred(caller), them = process_cred(target);
        if (!agent_may_touch(&me, &them))
            agent_touch_refused(&me, process_pid(target), "a signal");
    }
    if (result == 0) {
        struct signal_info info = program_signal_info(caller, sig, has_value, value);
        result = send(target, (int)sig, &info);
    }
    if (result == 0 && sig != 0) {
        /* Root signalling another account's program (finding 15). */
        char what[32];
        if (sig == SIGKILL)
            strlcpy(what, "killed", sizeof what);
        else
            ksnprintf(what, sizeof what, "sent signal %lu to", (unsigned long)sig);
        signal_log_cross_account(caller, target, what);
    }
    process_put(target);
    return result;
}

/*
 * SIGNAL_SEND_TREE (`all` false: the caller and the programs it started)
 * and SIGNAL_SEND_ALL (`all`: every program but process 1, the services
 * and the caller), K238 - kill(0, ...) and kill(-1, ...), abi/signal.h.
 * Each program goes through may_send; one it refuses is left out
 * silently, as Linux leaves out what kill(-1) may not reach. 0 if at
 * least one got it, else -ESRCH.
 */
static int send_to_many(struct process *caller, uint64_t sig, bool all)
{
    if (sig > SIGNAL_MAX)
        return -EINVAL;
    int64_t me = process_pid(caller);
    struct process_info *list = kmalloc(PROCESS_LIST_MAX * sizeof *list);
    if (list == NULL)
        return -ENOMEM;
    size_t count = process_snapshot(list, PROCESS_LIST_MAX);
    struct signal_info info = program_signal_info(caller, sig, false, 0);
    size_t reached = 0, others = 0;
    struct cred me_cred = process_cred(caller);
    for (size_t i = 0; i < count; i++) {
        if (list[i].state != PROCESS_ALIVE || list[i].pid == me)
            continue;
        struct process *p = process_find(list[i].pid);
        if (p == NULL)
            continue;
        bool chosen = all ? !process_is_init(p) && !process_is_service(p)
                          : process_descends_from(p, me);
        if (chosen && may_send(caller, p, sig) == 0 && send(p, (int)sig, &info) == 0) {
            reached++;
            others += process_cred(p).uid != me_cred.uid;
        }
        process_put(p);
    }
    kfree(list);
    /* Root reaching other accounts' programs (finding 15): one record for
     * the whole act, not one per program. */
    if (others > 0 && sig != 0 && cred_is_root(&me_cred) && !system_caller(caller)) {
        char who[16];
        security_event(SECURITY_EVENT_ADMIN, me_cred.uid, me, caller->name,
                       "%.15s sent signal %lu to %lu program(s) of other accounts (%s)",
                       account_user_name(me_cred.uid, who, sizeof who), (unsigned long)sig,
                       (unsigned long)others, all ? "all programs" : "its own tree");
    }
    /* The caller last (kill(0, SIGKILL) ends it only once the others had
     * theirs). */
    if (!all && send(caller, (int)sig, &info) == 0)
        reached++;
    return reached > 0 ? 0 : -ESRCH;
}

struct thread_send_request {
    uint64_t           thread_id;
    struct signal_info info;        /* .signal 0: only look the thread up */
    int                result;
};

static void send_to_thread_locked(struct process *p, void *context)
{
    struct thread_send_request *r = context;
    r->result = -ESRCH;
    if (p->state != PROCESS_ALIVE || p->exiting)
        return;
    list_for_each(node, &p->threads) {
        struct thread *t = list_entry(node, struct thread, process_node);
        /* id 0: a thread added but not started yet (THREAD_CREATE between
         * its add and its start) - not there for the program (audit 7,
         * K967). */
        if (t->id == 0 || t->id != r->thread_id)
            continue;
        r->result = 0;
        if (r->info.signal != 0) {
            uint64_t flags = spin_lock_irqsave(&p->signals.lock);
            if (!thread_discards(p, t, r->info.signal))
                send_thread_signal_locked(p, t, &r->info);
            spin_unlock_irqrestore(&p->signals.lock, flags);
        }
        return;
    }
}

/* Tests only (audit 7, K967): SIGNAL_SEND_THREAD_VALUE's path, from the
 * kernel, to thread `tid` of `p`. */
int signal_test_send_thread(struct process *p, uint64_t tid, int sig, uint64_t value)
{
    KASSERT(ktest_is_running());
    struct thread_send_request r = { .thread_id = tid, .result = -ESRCH };
    r.info = (struct signal_info){ .signal = sig, .code = SIGNAL_FROM_QUEUE, .value = value };
    process_with_lock(p, send_to_thread_locked, &r);
    return r.result;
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
    /* Ending already (process_exit sets `exiting` before it takes this
     * lock to leave the list): not put on it again - it would pin the
     * finished descriptor, and its account's count, for the whole grace
     * period (audit 7, K968; process_end checks this too, but it drops
     * process_lock before calling here). */
    if (__atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&end_lock, flags);
        return -ESRCH;
    }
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
    signal_process_free(p);             /* nothing will be delivered any more */
    uint64_t flags = spin_lock_irqsave(&end_lock);
    bool linked = list_node_linked(&p->signals.end_node);
    if (linked)
        list_remove(&p->signals.end_node);
    spin_unlock_irqrestore(&end_lock, flags);
    if (linked)
        process_put(p);                 /* never the last: our thread holds one */
}

void signal_thread_left_locked(struct process *p, struct thread *gone)
{
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    if (gone != NULL)
        queue_drop_locked(p, gone, false, 0);   /* only it would have taken them */
    if (p->signals.pending != 0 && !p->exiting) {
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
    signal_thread_left_locked(p, NULL);
}

/* ---------------------------------------------------------- restarting -- */

void signal_syscall_enter(struct interrupt_frame *frame)
{
    struct thread *t = thread_current();
    t->signals.syscall = (int64_t)frame->rax;
    t->signals.frame = frame;
    /* The restart is an armed one's call, from the very `syscall`
     * instruction and stack it was cut short at. A handler's own calls
     * (before its SIGNAL_RETURN arms it, or in another handler that comes
     * first) leave a pending restart alone (K98: before, the handler's
     * first call took it, and a restarted sleep or futex wait started its
     * whole timeout again). */
    t->signals.restart_active = t->signals.restart_armed &&
        frame->rip - SYSCALL_INSTRUCTION_SIZE == t->signals.restart_rip &&
        frame->rsp == t->signals.restart_rsp;
    if (t->signals.restart_active) {
        t->signals.restart_armed = false;
        t->signals.restart_pending = false;
    }
    if (!t->signals.restart_active && !t->signals.restart_pending)
        t->signals.restart_deadline_set = false;
}

bool signal_restart_deadline(uint64_t *deadline)
{
    struct thread *t = thread_current();
    if (!t->signals.restart_active || !t->signals.restart_deadline_set)
        return false;
    t->signals.restart_deadline_set = false;
    if (t->signals.restart_call != t->signals.syscall)
        return false;                   /* another call came back (K857) */
    *deadline = t->signals.restart_deadline;
    return true;
}

void signal_note_restart_deadline(uint64_t deadline)
{
    struct thread *t = thread_current();
    t->signals.restart_deadline = deadline;
    t->signals.restart_deadline_set = true;
    t->signals.restart_call = t->signals.syscall;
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
    t->signals.restart_rip = frame->rip;
    t->signals.restart_rsp = frame->rsp;
    t->signals.restart_pending = true;
    t->signals.restart_armed = false;   /* by SIGNAL_RETURN, or the caller */
}

/* ---------------------------------------------------------- delivering -- */

static int exit_code_for(int sig)
{
    /* What Ctrl+C, SYS_KILL and a task manager's End always gave. */
    if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT || sig == SIGHUP)
        return EXIT_KILLED;
    return EXIT_SIGNALED(sig);
}

/* Take the lowest pending signal of `allowed` (p's lock held): 0 if none.
 * Delivery allows what t does not block; SIGNAL_WAIT its set. */
static int take_locked(struct process *p, struct thread *t, uint64_t allowed,
                       struct signal_info *info)
{
    uint64_t mine = t->signals.pending & allowed;
    uint64_t shared = p->signals.pending & allowed;
    if ((mine | shared) == 0)
        return 0;
    int sig = __builtin_ctzll(mine | shared) + 1;
    uint64_t bit = SIGNAL_BIT(sig);
    memset(info, 0, sizeof *info);
    /* The next one queued behind it (K98) becomes the pending one. */
    struct signal_info next;
    if (mine & bit) {
        bool kernel = (t->signals.pending_from_kernel & bit) != 0;
        /* Its info is a record (a value, K238) - unless a change to
         * IGNORE threw the records away meanwhile. */
        if (!(t->signals.pending_queued & bit) || !queue_take_locked(p, t, sig, info))
            thread_signal_info(p, sig, kernel, info);
        t->signals.pending &= ~bit;
        t->signals.pending_from_kernel &= ~bit;
        t->signals.pending_queued &= ~bit;
        struct signal_queued *q = queue_peek_locked(p, t, sig);
        if (q != NULL) {
            t->signals.pending |= bit;
            if (q->info.code == SIGNAL_FROM_QUEUE) {
                t->signals.pending_queued |= bit;   /* stays: it holds the value */
            } else {
                if (q->info.code == SIGNAL_FROM_KERNEL)
                    t->signals.pending_from_kernel |= bit;
                queue_release_locked(p, q);
            }
        }
    } else {
        p->signals.pending &= ~bit;
        *info = p->signals.info[sig];
        if (queue_take_locked(p, NULL, sig, &next)) {
            p->signals.pending |= bit;
            p->signals.info[sig] = next;
        }
    }
    return sig;
}

/* Is `sp` on the calling thread's alternate stack (K96)? */
static bool on_alt_stack(const struct thread *t, uint64_t sp)
{
    return t->signals.alt_size != 0 && sp - t->signals.alt_base < t->signals.alt_size;
}

/* The FPU image (fpu.h: fpu_state_size() bytes) starts at context.fpu
 * and may go on past the frame (abi/signal.h, THE FPU IMAGE). */
#define SIGNAL_FPU_AT (offsetof(struct signal_frame, context) + \
                       offsetof(struct signal_context, fpu))
_Static_assert(SIGNAL_FPU_AT == 200, "fpu_at");

size_t signal_frame_size(void)
{
    return SIGNAL_FPU_AT + fpu_state_size() + 64;   /* (64: the alignment below) */
}

/* Build the handler's frame on the program's stack - or at the top of the
 * thread's alternate stack (SIGNAL_ONSTACK, K96) - and point `frame` at
 * the handler. False if the stack can't take it. */
static bool push_frame(struct interrupt_frame *frame, int sig, const struct signal_info *info,
                       const struct signal_action *action, uint64_t old_blocked)
{
    struct thread *t = thread_current();
    uint64_t sp = frame->rsp;
    uint64_t floor = PAGE_SIZE;         /* the lowest byte the frame may use */
    uint64_t skip = RED_ZONE;           /* the interrupted code's red zone   */
    if (on_alt_stack(t, sp)) {
        /* A handler is running on it: further down, never from its top
         * again (that would overwrite the running handler). */
        floor = t->signals.alt_base;
    } else if ((action->flags & SIGNAL_ONSTACK) && t->signals.alt_size != 0) {
        floor = t->signals.alt_base;
        sp = t->signals.alt_base + t->signals.alt_size;
        skip = 0;                       /* nobody's red zone up there */
    }
    /* The FPU image is put on a 64-byte boundary, which leaves rsp 8
     * past a 16-byte one, as after a call. signal_frame_size() is what
     * this takes, at most (AT_MINSIGSTKSZ). */
    const uint64_t fpu_at = SIGNAL_FPU_AT;
    _Static_assert((0u - 200u) % 16u == 8u, "rsp + 8 stays 16-byte aligned");
    const uint64_t image = fpu_state_size();
    if (sp > USER_SPACE_END || sp < floor + skip + signal_frame_size())
        return false;
    sp = ((sp - skip - image) & ~63ull) - fpu_at;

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
     * uses the FPU, and a thread switch saves and reloads them. Saved into
     * the thread's own area, which is what a switch would do too: if one
     * comes while the frame is copied out, it saves the same registers
     * again. */
    preempt_disable();
    fpu_save(t->fpu_state);
    preempt_enable();
    memcpy(c->fpu, t->fpu_state, FPU_LEGACY_SIZE);
    struct signal_fpu_info fi;
    memset(&fi, 0, sizeof fi);
    fi.magic = SIGNAL_FPU_MAGIC;
    fi.size = (uint32_t)image;
    fi.features = fpu_xcr0();
    fi.format = fpu_xsave_enabled() ? SIGNAL_FPU_XSAVE : SIGNAL_FPU_FXSAVE;
    memcpy(c->fpu + SIGNAL_FPU_INFO_OFFSET, &fi, sizeof fi);

    if (copy_to_user((void *)sp, &f, sizeof f) < 0)
        return false;
    if (image > FPU_LEGACY_SIZE &&
        copy_to_user((uint8_t *)sp + sizeof f, (const uint8_t *)t->fpu_state + FPU_LEGACY_SIZE,
                     image - FPU_LEGACY_SIZE) < 0)
        return false;
    /* The handler starts with a clean FPU (as after a reset: default
     * control word and MXCSR, every register zero), as a freshly called
     * function may expect; SIGNAL_RETURN puts the program's back. Loaded
     * from the clean image, never from the thread's area (fpu.c, THE
     * XSAVEOPT RULE). */
    preempt_disable();
    fpu_restore_clean();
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
        int sig = take_locked(p, t, ~effective_blocked(t), &info);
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
            if (interrupted && t->signals.syscall != SYS_EXIT) {
                restart(t, frame);
                t->signals.restart_armed = true;    /* no handler: next call */
            }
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
    if (frame->vector == 14) {
        /* K1243: what was tried (the CPU's error code), and whether a
         * mapping is there that refuses it (SEGV_ACCERR) or none
         * (SEGV_MAPERR). */
        bool write = (frame->error_code & SIGNAL_FAULT_WRITE) != 0;
        bool fetch = (frame->error_code & SIGNAL_FAULT_FETCH) != 0;
        info.fault_flags = (uint32_t)frame->error_code &
                           (SIGNAL_FAULT_PRESENT | SIGNAL_FAULT_WRITE | SIGNAL_FAULT_FETCH);
        if (process_fault_refused_by_protection(p, fault_address, write, fetch))
            info.fault_flags |= SIGNAL_FAULT_PROTECTION;
    }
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

/* A signal frame's FPU image was tampered with: never loaded, the
 * program ends. */
__attribute__((noreturn)) static void bad_fpu_image(struct process *p, const char *why)
{
    klog_warn("'%s' (process %ld): a signal handler returned with a damaged FPU image (%s): "
              "ended", p->name, process_pid(p), why);
    process_exit(EXIT_SIGNALED(SIGSEGV));
}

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
    /* The FPU image (abi/signal.h, THE FPU IMAGE). A program may change
     * the registers in it, never what it is: its description must be the
     * one the kernel wrote, and fpu_check_user_image refuses whatever
     * would make the restore fault in the kernel (reserved MXCSR bits are
     * cut; with XSAVE, a header naming a component that is not enabled,
     * XCOMP_BV or reserved bytes set). A frame that fails is not loaded:
     * the program ends, as for a broken stack pointer. */
    const size_t image = fpu_state_size();
    struct signal_fpu_info fi;
    memcpy(&fi, c->fpu + SIGNAL_FPU_INFO_OFFSET, sizeof fi);
    uint32_t reserved = 0;
    for (size_t i = 0; i < sizeof fi.reserved / sizeof fi.reserved[0]; i++)
        reserved |= fi.reserved[i];
    if (fi.magic != SIGNAL_FPU_MAGIC || fi.size != image || fi.features != fpu_xcr0() ||
        fi.format != (fpu_xsave_enabled() ? SIGNAL_FPU_XSAVE : SIGNAL_FPU_FXSAVE) ||
        reserved != 0)
        bad_fpu_image(p, "its description was changed");
    /* Copied in and checked in a buffer of its own: the thread's area
     * can't take it while the copy may sleep (a switch would save the
     * registers over it). Then, with preemption off, into the thread's
     * area and loaded from there - so the registers always come from the
     * thread's own area or the clean image (fpu.c, THE XSAVEOPT RULE;
     * a freed buffer must never be the last one loaded from). */
    uint8_t *fpu = kmalloc(image);
    if (fpu == NULL)
        return -ENOMEM;                 /* nothing changed yet */
    memcpy(fpu, c->fpu, FPU_LEGACY_SIZE);
    const char *why = "";
    if (image > FPU_LEGACY_SIZE &&
        copy_from_user(fpu + FPU_LEGACY_SIZE, (const uint8_t *)at + sizeof f,
                       image - FPU_LEGACY_SIZE) < 0) {
        why = "its extended part can't be read";
    } else if (fpu_check_user_image(fpu, image, &why) == 0) {
        preempt_disable();
        memcpy(t->fpu_state, fpu, image);
        if (fpu_restore_user(t->fpu_state) == 0) {
            why = NULL;
        } else {
            /* Refused all the same: never leave that in the area (the
             * next switch-in would load it). */
            why = "the processor refused it";
            fpu_init_state(t->fpu_state);
            fpu_restore(t->fpu_state);
        }
        preempt_enable();
    }
    kfree(fpu);
    if (why != NULL)
        bad_fpu_image(p, why);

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
    /* Back at a call cut short with SIGNAL_RESTART: it is the next one. */
    if (t->signals.restart_pending && frame->rip == t->signals.restart_rip &&
        frame->rsp == t->signals.restart_rsp)
        t->signals.restart_armed = true;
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
        if (ignored(p, (int)sig)) {
            p->signals.pending &= ~SIGNAL_BIT(sig);
            queue_drop_locked(p, NULL, true, (int)sig);     /* the threads' too */
        }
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

/*
 * SYS_HANDLE_WAIT with signals (K239, K245; abi/syscall.h, struct
 * handle_wait_signals). Begin: the mask, if one is given, replaces the
 * thread's for the wait in the same step as the wait starts (ppoll's
 * atomic swap: no signal can come between "mask set" and "asleep"), and
 * the `watch` set makes its signals - blocked ones too - wake the thread
 * as SIGNAL_WAIT's set does (`waiting`), without being taken.
 */
void signal_handle_wait_begin(bool set_mask, uint64_t mask, uint64_t watch)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t old = t->signals.blocked;
    if (set_mask) {
        t->signals.saved_blocked = old;
        t->signals.has_saved_blocked = true;
        t->signals.blocked = mask & ~KILL_BIT;
    }
    t->signals.waiting = watch & ~KILL_BIT;
    bool retarget = (p->signals.pending & t->signals.blocked & ~old) != 0;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
}

/* Of `watch`, the signals pending for the calling thread now. */
uint64_t signal_handle_wait_watched(uint64_t watch)
{
    return signal_pending_current() & watch & ~KILL_BIT;
}

/*
 * End: the watch is over. The mask goes back now - unless the call
 * returns -EINTR (`interrupted`): then the signal that ended the wait is
 * delivered under the wait's mask and the old one is back when its
 * handler returns (or at once if it needed nothing), as for
 * SIGNAL_SUSPEND (signal_deliver).
 */
void signal_handle_wait_end(bool interrupted)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    uint64_t watched = t->signals.waiting;
    t->signals.waiting = 0;
    uint64_t before = t->signals.blocked;
    if (t->signals.has_saved_blocked && !interrupted) {
        t->signals.blocked = t->signals.saved_blocked;
        t->signals.has_saved_blocked = false;
    }
    /* A process-wide signal now blocked here, or one that was watched
     * here: another thread that does not block it may take it. */
    recompute_locked(p, t);
    /* Interrupted, but the signal that woke it was taken meanwhile by
     * another thread of the program: nothing is left to deliver, so
     * signal_deliver (which restores the saved mask) won't run on the way
     * out. Restore the mask here, or the program would go on with the
     * wait's mask (review of K239). The call still answers -EINTR. */
    if (interrupted && t->signals.has_saved_blocked && !t->signal_pending) {
        t->signals.blocked = t->signals.saved_blocked;
        t->signals.has_saved_blocked = false;
        recompute_locked(p, t);
    }
    bool retarget = (p->signals.pending & ((t->signals.blocked & ~before) | watched)) != 0;
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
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

/*
 * SIGNAL_WAIT (K238): take a signal of *set_user without delivering it
 * (abi/signal.h, WAITING FOR A SIGNAL). The thread's `waiting` set makes
 * such a signal wake it (recompute_locked) and makes send_locked pick it
 * and keep the signal even if ignored; the mask itself never changes, so
 * nothing needs putting back on any way out.
 */
static int64_t signal_wait(uint64_t set_user, uint64_t info_user, uint64_t timeout_ns)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    uint64_t set;
    if (copy_from_user(&set, (const void *)set_user, sizeof set) < 0)
        return -EFAULT;
    set &= ~KILL_BIT;               /* (an empty set: a wait for another signal or the time) */
    if (info_user != 0 && !user_range_ok(info_user, sizeof(struct signal_info)))
        return -EFAULT;
    /* Made again after a signal that needed nothing: until the deadline
     * the first call computed. */
    uint64_t deadline;
    if (!signal_restart_deadline(&deadline))
        deadline = timeout_ns == TIMEOUT_FOREVER ? WAIT_FOREVER : timer_deadline_ns(timeout_ns);

    struct wait_queue never = WAIT_QUEUE_INIT(never, "signal wait");
    struct signal_info info;
    int64_t result;
    uint64_t flags = spin_lock_irqsave(&p->signals.lock);
    t->signals.waiting = set;
    for (;;) {
        int sig = take_locked(p, t, set, &info);
        if (sig != 0) {
            result = sig;
            break;
        }
        /* Another signal to deliver: the call ends, its handler runs. */
        if ((t->signals.pending | p->signals.pending) & ~effective_blocked(t)) {
            result = -EINTR;
            break;
        }
        /* Nothing for us yet: the flag says so, so only a signal sent
         * from now on (or a stop) ends the wait early. The signal lock
         * is let go only once the thread is asleep (sched/wait.h). */
        recompute_locked(p, t);
        int woken = wait_queue_wait_interruptible_ns(&never, &p->signals.lock, deadline);
        if (woken == 0)
            continue;
        /* Interrupted (a signal of the set, another one, or a stop) or
         * timed out: one last look. -EINTR with nothing to deliver is
         * made again unnoticed (signal_deliver); a stop ends the thread. */
        sig = take_locked(p, t, set, &info);
        result = sig != 0 ? sig : woken == -ETIMEDOUT ? -EAGAIN : -EINTR;
        break;
    }
    t->signals.waiting = 0;
    /* A process-wide signal of the set still pending was meant for this
     * thread: another that does not block it may take it now. */
    bool retarget = (p->signals.pending & set) != 0;
    recompute_locked(p, t);
    spin_unlock_irqrestore(&p->signals.lock, flags);
    if (retarget)
        process_with_lock(p, retarget_locked, NULL);
    if (result == -EINTR)
        signal_note_restart_deadline(deadline);
    if (result > 0 && info_user != 0 &&
        copy_to_user((void *)info_user, &info, sizeof info) < 0)
        return -EFAULT;                 /* (checked above: only if unmapped since) */
    return result;
}

/* SIGNAL_ALTSTACK (K96). Only the calling thread uses these fields. */
static int64_t signal_altstack(uint64_t new_user, uint64_t old_user)
{
    struct thread *t = thread_current();
    bool on_it = t->signals.frame != NULL && on_alt_stack(t, t->signals.frame->rsp);
    struct signal_stack old = {
        .base = t->signals.alt_base, .size = t->signals.alt_size,
        .flags = t->signals.alt_size == 0 ? SIGNAL_STACK_DISABLE
               : on_it                    ? SIGNAL_STACK_ONSTACK : 0,
    };
    struct signal_stack new_stack;
    if (new_user != 0 &&
        copy_from_user(&new_stack, (const void *)new_user, sizeof new_stack) < 0)
        return -EFAULT;
    if (old_user != 0 && !user_range_ok(old_user, sizeof old))
        return -EFAULT;
    if (new_user != 0) {
        /* Not from under a handler running on it (POSIX). */
        if (on_it)
            return -EPERM;
        if (new_stack.flags != 0 && new_stack.flags != SIGNAL_STACK_ONSTACK &&
            new_stack.flags != SIGNAL_STACK_DISABLE)
            return -EINVAL;
        if (new_stack.flags == SIGNAL_STACK_DISABLE) {
            new_stack.base = 0;
            new_stack.size = 0;
        } else {
            if (new_stack.size < SIGNAL_STACK_MIN)
                return -ENOMEM;
            if (new_stack.base == 0 || new_stack.base >= USER_SPACE_END ||
                new_stack.size > USER_SPACE_END - new_stack.base)
                return -EINVAL;
        }
    }
    if (old_user != 0 && copy_to_user((void *)old_user, &old, sizeof old) < 0)
        return -EFAULT;
    if (new_user != 0) {
        t->signals.alt_base = new_stack.base;
        t->signals.alt_size = new_stack.size;
    }
    return 0;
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
    case SIGNAL_SEND_VALUE:
        return send_from_program(p, (int64_t)a, b, op == SIGNAL_SEND_VALUE, c);
    case SIGNAL_SEND_TREE:
    case SIGNAL_SEND_ALL:
        return send_to_many(p, a, op == SIGNAL_SEND_ALL);
    case SIGNAL_WAIT:
        return signal_wait(a, b, c);
    case SIGNAL_SEND_THREAD:
    case SIGNAL_SEND_THREAD_VALUE: {
        if (b > SIGNAL_MAX)
            return -EINVAL;
        /* SIGKILL ends the whole program, as everywhere: look the thread
         * up (it must exist), then kill. */
        struct thread_send_request r = { .thread_id = a, .result = -ESRCH };
        int sig = b == SIGKILL ? 0 : (int)b;
        if (op == SIGNAL_SEND_THREAD_VALUE) {
            r.info = program_signal_info(p, (uint64_t)sig, true, c);
        } else {
            thread_signal_info(p, sig, false, &r.info);
        }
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
    case SIGNAL_ALTSTACK:
        return signal_altstack(a, b);
    default:
        return -EINVAL;
    }
}
