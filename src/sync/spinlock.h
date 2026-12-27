/*
 * spinlock.h - protect shared data from being changed by two code paths at
 *              the same time.
 *
 * THE PROBLEM
 * The keyboard buffer is written by the keyboard interrupt and read by the
 * shell. If the interrupt fires in the middle of the shell updating the
 * buffer, the data can end up half-updated: a "race condition". Later, with
 * multiple threads (Stage 3) or CPU cores, the same problem appears
 * everywhere.
 *
 * THE SOLUTION
 * A lock: a variable that is 0 (free) or 1 (taken). Before touching the
 * shared data you "acquire" the lock; if it's taken, you wait ("spin") until
 * it's free. The test-and-set must be ATOMIC - one indivisible step - which
 * the CPU guarantees with special instructions (here via GCC's __atomic
 * built-ins, which become "xchg").
 *
 * INTERRUPTS
 * On one CPU, a plain spinlock is not enough: if code holding the lock is
 * interrupted and the interrupt handler tries to take the same lock, it
 * spins forever (the holder can't run until the handler finishes). So we
 * also block interrupts while holding the lock: spin_lock_irqsave().
 * USE spin_lock_irqsave() FOR ANY DATA AN INTERRUPT HANDLER TOUCHES.
 *
 * PREEMPTION
 * Holding a spinlock also blocks thread switches (see sched/preempt.h): a
 * thread must never be put aside while others may be spinning on its lock.
 * The flip side: NEVER sleep (block) while holding a spinlock. The
 * scheduler checks this and panics if you do.
 *
 * SEVERAL CPUS
 * With more than one CPU a lock really is contended: its holder runs on
 * another CPU and will be done soon, so waiting is right. Two details make
 * the waiting safe:
 *  - the wait first spins on a plain READ, and retries the atomic exchange
 *    only when the lock looks free: the exchange needs the cache line in
 *    exclusive state, and a crowd of CPUs exchanging in a loop would steal
 *    it from each other (and from the holder) all the time;
 *  - while it waits, a CPU still answers TLB shootdown requests (smp.c).
 *    The waiter usually has interrupts off; if the lock's holder is
 *    waiting for THIS CPU to confirm a TLB invalidation, and this CPU
 *    waited for the lock without answering, the two would wait for each
 *    other forever.
 *
 * DEADLOCK DETECTION
 * A lock that never becomes free is a kernel bug. Instead of freezing
 * silently, we panic with the lock's name, which CPU holds it (or that
 * the holder isn't recorded: it changes hands), how long we waited and
 * how many times we spun, so the bug can be found. Three cases are named
 * apart: one CPU (the holder was interrupted: certain at once), held by
 * this very CPU with several running (equally certain), and a wait longer
 * than the limit with several CPUs - 5 s, or the boot option
 * `spinlock_timeout=N` in seconds (spin_lock_contended in spinlock.c).
 *
 * CONTENTION is counted on the slow path only (sync/sync_stats.h).
 */
#ifndef SYNC_SPINLOCK_H
#define SYNC_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sched/preempt.h"

struct spinlock {
    volatile uint32_t locked;   /* 0 = free, 1 = taken                      */
    volatile uint32_t holder;   /* CPU index + 1 of the holder (diagnostics):
                                 * written right after the lock is won and
                                 * before it is let go, read by another
                                 * CPU's deadlock report - so atomically */
    const char       *name;     /* for error messages                       */
    const void       *taken_at; /* where the holder took it (a code address
                                 * in the function that took it; K527): read
                                 * by a waiter for the longest-wait record.
                                 * Written right after `holder`, never
                                 * cleared - a waiter that reads it in the
                                 * moment between a hand-over and the new
                                 * holder's store sees the last holder's */
};

#define SPINLOCK_INIT(lock_name) { .locked = 0, .holder = 0, .name = (lock_name) }

/* Record (or clear) the holder: see `holder`. */
static inline void spin_set_holder(struct spinlock *lock, uint32_t holder)
{
    __atomic_store_n(&lock->holder, holder, __ATOMIC_RELAXED);
}

/* The address of this instruction, in the function the inline code was
 * expanded into: one `lea`, no memory access (K527, `taken_at`). */
#define SPIN_HERE()                                                          \
    ({                                                                       \
        const void *here_;                                                   \
        __asm__("lea 0(%%rip), %0" : "=r"(here_));                           \
        here_;                                                               \
    })

/* Record the new holder: its CPU and where it took the lock. */
#define spin_set_taker(lock)                                                 \
    do {                                                                     \
        spin_set_holder((lock), this_cpu_index() + 1);                       \
        __atomic_store_n(&(lock)->taken_at, SPIN_HERE(), __ATOMIC_RELAXED);  \
    } while (0)

/* Why a wait was judged stuck (spinlock.c, HOW LONG IS "STUCK"?). */
enum spin_stuck_why {
    SPIN_STUCK_SINGLE_CPU,      /* one CPU runs: the holder can't go on   */
    SPIN_STUCK_SAME_CPU,        /* several run; this very CPU holds it    */
    SPIN_STUCK_TIME,            /* several run; over spinlock_timeout     */
    SPIN_STUCK_SPINS,           /* several run; the spin limit, the clock
                                   having hardly moved                    */
};

/* Called when a lock looks stuck: panics with spinlock_stuck_describe's
 * text. Defined in spinlock.c. */
__attribute__((noreturn)) void spinlock_stuck(struct spinlock *lock, uint64_t waited_ms,
                                              uint64_t spins, enum spin_stuck_why why);

/* The deadlock report's text, into out[size] (cut to fit; its length).
 * `holder` as struct spinlock keeps it (CPU index + 1, 0: not recorded),
 * `this_cpu` the waiting CPU's index, `limit_s` the multi-CPU limit. Apart
 * from the panic so the tests can read it. */
size_t spinlock_stuck_describe(char *out, size_t size, const char *name, uint32_t holder,
                               uint32_t this_cpu, uint64_t waited_ms, uint64_t spins,
                               enum spin_stuck_why why, uint32_t limit_s);

/* The multi-CPU limit (seconds) and its boot option `spinlock_timeout=`. */
#define SPINLOCK_TIMEOUT_DEFAULT_S 5
#define SPINLOCK_TIMEOUT_MIN_S     1
#define SPINLOCK_TIMEOUT_MAX_S     300

/* Read the option's value ("30"): true and *seconds for a whole number
 * from SPINLOCK_TIMEOUT_MIN_S to _MAX_S, false for anything else. */
bool spinlock_timeout_parse(const char *text, uint32_t *seconds);

/* At boot, before the other CPUs start: use `value` (the text after
 * "spinlock_timeout=", or NULL when the option isn't given). A refused
 * value is logged and the default kept. Returns the limit in effect. */
uint32_t spinlock_watchdog_configure(const char *value);
uint32_t spinlock_timeout_seconds(void);

/* The slow path: wait until the lock is ours (spinlock.c). Not inlined:
 * its return address names the code that waited (K527). */
__attribute__((noinline)) void spin_lock_contended(struct spinlock *lock);

/*
 * Take the lock WITHOUT touching the preemption counter. Only for code
 * that runs with interrupts off and accounts for preemption itself: the
 * scheduler's own lock, which is handed from one thread to the next
 * across a thread switch (sched.c).
 */
static inline void raw_spin_lock(struct spinlock *lock)
{
    /*
     * __atomic_exchange_n writes 1 and returns the OLD value in one atomic
     * step. Old value 0 = it was free and now it's ours. Old value 1 = it
     * was already taken: the slow path waits.
     * __ATOMIC_ACQUIRE: no memory access inside the locked region may be
     * moved (by the compiler or CPU) to before this point.
     */
    if (__builtin_expect(__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) != 0, 0))
        spin_lock_contended(lock);
    spin_set_taker(lock);
}

static inline void raw_spin_unlock(struct spinlock *lock)
{
    spin_set_holder(lock, 0);
    /* __ATOMIC_RELEASE: everything done inside the lock is visible to
     * others before they can see the lock as free. */
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

static inline void spin_lock(struct spinlock *lock)
{
    preempt_disable();
    raw_spin_lock(lock);
}

static inline bool spin_trylock(struct spinlock *lock)
{
    preempt_disable();
    /* A plain read first: don't take the cache line from a holder for an
     * exchange that is bound to fail. */
    if (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) == 0 &&
        __atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) == 0) {
        spin_set_taker(lock);
        return true;
    }
    preempt_enable();
    return false;
}

static inline void spin_unlock(struct spinlock *lock)
{
    raw_spin_unlock(lock);
    preempt_enable();
}

/* Lock + block interrupts. Returns the old interrupt state for unlock. */
static inline uint64_t spin_lock_irqsave(struct spinlock *lock)
{
    uint64_t flags = irq_save();
    spin_lock(lock);
    return flags;
}

static inline void spin_unlock_irqrestore(struct spinlock *lock, uint64_t flags)
{
    raw_spin_unlock(lock);
    preempt_enable_no_resched();
    irq_restore(flags);
    /* Only now, with interrupts back on, may a postponed switch happen. */
    preempt_check_resched();
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return __atomic_load_n(&lock->locked, __ATOMIC_ACQUIRE) != 0;
}

#endif
