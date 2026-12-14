/*
 * mutex.c - see mutex.h (including SPINNING FIRST).
 *
 * `owner`, `owner_cpu` and `queued` change only under m->lock, but
 * spinners read them without it, so every access to them is atomic (relaxed: the lock,
 * taken before a spinner acts on what it saw, orders everything else).
 */
#include <stdint.h>
#include "sync/mutex.h"
#include "sched/thread.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "drivers/timer.h"
#include "lib/panic.h"

static inline struct thread *owner_of(const struct mutex *m)
{
    return __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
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
    m->queued = 0;
    wait_queue_init(&m->waiters, name);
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

/*
 * SPINNING FIRST (mutex.h): while the owner runs elsewhere and nobody is
 * queued, watch for the mutex to come free, for at most MUTEX_SPIN_NS.
 * True if we took it. Called without m->lock, interrupts on.
 */
static bool spin_then_take(struct mutex *m, struct thread *self)
{
    if (!smp_active())
        return false;                   /* one processor: nobody else runs */
    uint64_t give_up = timer_uptime_ns() + MUTEX_SPIN_NS;
    for (unsigned i = 1;; i++) {
        if (__atomic_load_n(&m->queued, __ATOMIC_RELAXED) != 0)
            return false;               /* the hand-over goes to them */
        struct thread *owner = owner_of(m);
        if (owner == NULL) {
            uint64_t flags = spin_lock_irqsave(&m->lock);
            bool taken = m->owner == NULL && wait_queue_empty(&m->waiters);
            if (taken)
                set_owner(m, self, this_cpu_index());
            spin_unlock_irqrestore(&m->lock, flags);
            if (taken)
                return true;
            continue;                   /* someone else was quicker */
        }
        if (!owner_running(m, owner))
            return false;               /* it sleeps or moved: so do we */
        if ((i & 63) == 0 && timer_uptime_ns() > give_up)
            return false;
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
    if (m->owner == NULL) {
        set_owner(m, self, this_cpu_index());   /* free: take it */
        spin_unlock_irqrestore(&m->lock, flags);
        return;
    }
    spin_unlock_irqrestore(&m->lock, flags);

    if (spin_then_take(m, self))
        return;

    flags = spin_lock_irqsave(&m->lock);
    if (m->owner == NULL) {
        set_owner(m, self, this_cpu_index());   /* freed meanwhile */
    } else {
        /* Taken: sleep. mutex_unlock() makes us the owner before waking
         * us, so when the loop ends the mutex is already ours. */
        __atomic_store_n(&m->queued, m->queued + 1, __ATOMIC_RELAXED);
        while (m->owner != self)
            wait_queue_wait(&m->waiters, &m->lock, WAIT_FOREVER);
        __atomic_store_n(&m->queued, m->queued - 1, __ATOMIC_RELAXED);
        /* Now we know where the owner runs: others may spin on us. */
        __atomic_store_n(&m->owner_cpu, this_cpu_index(), __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_trylock(struct mutex *m)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->lock);
    bool acquired = m->owner == NULL;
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

    /* Hand it to the longest waiter (or nobody). The new owner hasn't run
     * yet: where it will is unknown, so nobody spins on it until it does. */
    set_owner(m, wait_queue_wake_one(&m->waiters), MUTEX_NO_CPU);
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_is_held_by_me(struct mutex *m)
{
    return owner_of(m) == thread_current();
}
