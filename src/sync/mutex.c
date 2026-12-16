/*
 * mutex.c - see mutex.h (HOW IT IS FAST, FAIRNESS).
 *
 * THE WAITERS
 * Each sleeping thread has a struct mutex_waiter on its own stack, in the
 * mutex's list in arrival order, with a wait queue of its own to sleep on
 * (as futex.c does). It stays in the list - in its place - until it owns
 * the mutex, so being woken and finding the mutex taken again costs it
 * nothing but another sleep. An unlock wakes only the first waiter.
 *
 * WHO READS WHAT WITHOUT THE LOCK
 * `owner`, `owner_cpu` and `handoff` change only under m->lock; spinners
 * read them without it (to decide whether to keep spinning, never to
 * take the mutex: that is always done under the lock), so every access
 * to them is atomic - relaxed, because the lock orders everything a
 * decision rests on.
 */
#include <stdint.h>
#include "sync/mutex.h"
#include "sched/thread.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/tsc.h"
#include "drivers/timer.h"
#include "lib/panic.h"

struct mutex_waiter {
    struct list_node  node;         /* in m->waiters                      */
    struct thread    *thread;
    struct wait_queue queue;        /* only this waiter sleeps on it      */
    bool              handed;       /* unlock made it the owner (handoff) */
};

static inline struct thread *owner_of(const struct mutex *m)
{
    return __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
}

static inline bool handoff_asked(const struct mutex *m)
{
    return __atomic_load_n(&m->handoff, __ATOMIC_RELAXED);
}

/* Make `t` the owner (m->lock held); `cpu` is where it runs, if known. */
static inline void set_owner(struct mutex *m, struct thread *t, uint32_t cpu)
{
    __atomic_store_n(&m->owner_cpu, cpu, __ATOMIC_RELAXED);
    __atomic_store_n(&m->owner, t, __ATOMIC_RELAXED);
}

void mutex_init(struct mutex *m, const char *name)
{
    m->lock = (struct spinlock)SPINLOCK_INIT(name);
    m->owner = NULL;
    m->owner_cpu = MUTEX_NO_CPU;
    m->handoff = false;
    list_init(&m->waiters);
    m->name = name;
}

/*
 * Is `owner` running right now on the processor where it took the mutex?
 * Only that processor's `current` is read and compared - the owner itself
 * is never touched (it may have ended). A false "no" (it moved to another
 * processor) only makes us sleep instead of spin.
 */
static bool owner_running(const struct mutex *m, const struct thread *owner)
{
    uint32_t cpu = __atomic_load_n(&m->owner_cpu, __ATOMIC_RELAXED);
    if (cpu >= MAX_CPUS)
        return false;
    struct cpu *c = cpu_at(cpu);
    return c != NULL && __atomic_load_n(&c->current, __ATOMIC_RELAXED) == owner;
}

/* May a thread that is not the first waiter take the free mutex now?
 * (m->lock held.) Not while the first waiter asked for a handoff. */
static inline bool free_for_anyone(const struct mutex *m)
{
    return m->owner == NULL && !m->handoff;
}

/*
 * SPINNING (mutex.h): while the owner runs elsewhere and nobody asked for
 * a handoff, watch for the mutex to come free, for at most MUTEX_SPIN_NS.
 * True if we took it. Called without m->lock, interrupts on.
 */
static bool spin_then_take(struct mutex *m, struct thread *self)
{
    if (!smp_active())
        return false;                   /* one processor: nobody else runs */
    uint64_t give_up = timer_uptime_ns() + MUTEX_SPIN_NS;
    /* For the counters (sync_stats.h): every spin counted, one in
     * SYNC_TIME_EVERY timed. */
    bool timed = this_cpu_read_u64(sync.mutex_spins) % SYNC_TIME_EVERY == 0;
    this_cpu_add_u64(sync.mutex_spins, 1);
    uint64_t tsc_start = timed ? tsc_read_raw() : 0;
    for (unsigned i = 1;; i++) {
        if (handoff_asked(m))
            return false;               /* a starved waiter is next */
        struct thread *owner = owner_of(m);
        if (owner == NULL) {
            uint64_t flags = spin_lock_irqsave(&m->lock);
            bool taken = free_for_anyone(m);
            if (taken)
                set_owner(m, self, this_cpu_index());
            spin_unlock_irqrestore(&m->lock, flags);
            if (taken) {
                this_cpu_add_u64(sync.mutex_spin_taken, 1);
                if (timed) {
                    uint64_t spun = tsc_read_raw() - tsc_start;
                    this_cpu_add_u64(sync.mutex_spin_timed, 1);
                    this_cpu_add_u64(sync.mutex_spin_tsc, spun);
                    this_cpu_max_u64(sync.mutex_spin_tsc_max, spun);
                }
                return true;
            }
            continue;                   /* someone else was quicker */
        }
        if (!owner_running(m, owner))
            return false;               /* it sleeps or moved: so do we */
        if ((i & 63) == 0 && timer_uptime_ns() > give_up) {
            /* The budget ran out while the owner still ran: what tells
             * whether MUTEX_SPIN_NS is too short (sync_stats.h). */
            this_cpu_add_u64(sync.mutex_spin_budget_out, 1);
            return false;
        }
        cpu_relax();
    }
}

void mutex_lock(struct mutex *m)
{
    sched_assert_may_block();
    struct thread *self = thread_current();

    uint64_t flags = spin_lock_irqsave(&m->lock);
    if (m->owner == self)
        panic("mutex '%s' locked twice by thread '%s' (it would wait for itself forever)",
              m->name, self->name);
    if (free_for_anyone(m)) {
        set_owner(m, self, this_cpu_index());
        spin_unlock_irqrestore(&m->lock, flags);
        return;
    }
    spin_unlock_irqrestore(&m->lock, flags);

    if (spin_then_take(m, self))
        return;

    /* Sleep in line. */
    this_cpu_add_u64(sync.mutex_sleeps, 1);
    struct mutex_waiter w = { .thread = self, .handed = false };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, m->name);
    bool woken = false;
    flags = spin_lock_irqsave(&m->lock);
    list_push_back(&m->waiters, &w.node);
    for (;;) {
        if (w.handed)
            break;                      /* unlock made us the owner */
        bool first = m->waiters.next == &w.node;
        if (m->owner == NULL && (first || !m->handoff)) {
            set_owner(m, self, this_cpu_index());
            if (first)
                __atomic_store_n(&m->handoff, false, __ATOMIC_RELAXED);
            break;
        }
        /* The first waiter, woken and beaten to it once, asks to be next
         * (see FAIRNESS). */
        if (first && woken && !m->handoff)
            __atomic_store_n(&m->handoff, true, __ATOMIC_RELAXED);
        int result = wait_queue_wait(&w.queue, &m->lock, WAIT_FOREVER);
        KASSERT(result == 0);           /* uninterruptible, no deadline */
        woken = true;
    }
    list_remove(&w.node);
    /* Others may spin on us now that we know where we run. */
    __atomic_store_n(&m->owner_cpu, this_cpu_index(), __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_trylock(struct mutex *m)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->lock);
    bool acquired = free_for_anyone(m) && m->owner != self;
    if (acquired)
        set_owner(m, self, this_cpu_index());
    spin_unlock_irqrestore(&m->lock, flags);
    return acquired;
}

void mutex_unlock(struct mutex *m)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->lock);
    if (m->owner != self)
        panic("mutex '%s' unlocked by thread '%s', but %s", m->name, self->name,
              m->owner ? "another thread owns it" : "it isn't locked");

    if (list_empty(&m->waiters)) {
        set_owner(m, NULL, MUTEX_NO_CPU);
    } else {
        struct mutex_waiter *first = list_entry(m->waiters.next, struct mutex_waiter, node);
        /* Straight to the first waiter if it asked (FAIRNESS), and always
         * with one processor: there the woken waiter can't even try before
         * this thread's time slice ends (a woken thread of the same level
         * doesn't preempt), so freeing the mutex would only let this
         * thread take it back again and again (mutex.h). */
        if (m->handoff || !smp_active()) {
            /* It hasn't run yet, so where it will is unknown: nobody spins
             * meanwhile. */
            first->handed = true;
            this_cpu_add_u64(sync.mutex_handoffs, 1);
            set_owner(m, first->thread, MUTEX_NO_CPU);
            __atomic_store_n(&m->handoff, false, __ATOMIC_RELAXED);
        } else {
            set_owner(m, NULL, MUTEX_NO_CPU);   /* free: first come... */
        }
        wait_queue_wake_all(&first->queue);
    }
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_is_held_by_me(struct mutex *m)
{
    return owner_of(m) == thread_current();
}
