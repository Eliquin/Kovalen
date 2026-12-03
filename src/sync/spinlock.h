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
 * DEADLOCK DETECTION
 * A lock that never becomes free is a kernel bug. Instead of freezing
 * silently, we panic with the lock's name after spinning for a very long
 * time, so the bug can be found (see SPINLOCK_SPIN_LIMIT).
 */
#ifndef SYNC_SPINLOCK_H
#define SYNC_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"
#include "sched/preempt.h"

struct spinlock {
    volatile uint32_t locked;   /* 0 = free, 1 = taken                      */
    const char       *name;     /* for error messages                       */
};

#define SPINLOCK_INIT(lock_name) { .locked = 0, .name = (lock_name) }

/* Called when a lock looks stuck. Defined in spinlock.c. */
__attribute__((noreturn)) void spinlock_deadlock(struct spinlock *lock);

/*
 * How long to spin before calling it a deadlock.
 *
 * The kernel runs on ONE CPU. A holder cannot be switched out (holding a
 * lock disables preemption) and cannot sleep, so the only way to find a
 * lock taken is that the code holding it was INTERRUPTED and the interrupt
 * handler (or exception path) now wants the same lock. The holder can
 * never run again until we give up: on one CPU, any contended spin is a
 * certain deadlock, and waiting longer only delays the report. 2^24 pause
 * iterations is between tens of milliseconds and about a second (PAUSE
 * takes 10 to 140 cycles depending on the CPU generation) - long enough
 * never to trigger on a merely slow emulator, short enough that the panic
 * message appears at once instead of after a minute of frozen screen.
 *
 * SMP: with several CPUs a holder on another core makes real progress, and
 * this limit must grow back to seconds (and be measured in time, not
 * iterations).
 */
#define SPINLOCK_SPIN_LIMIT (1ull << 24)

static inline void spin_lock(struct spinlock *lock)
{
    uint64_t spins = 0;
    preempt_disable();
    /*
     * __atomic_exchange_n writes 1 and returns the OLD value in one atomic
     * step. Old value 0 = it was free and now it's ours. Old value 1 = it
     * was already taken; we wait and try again.
     * __ATOMIC_ACQUIRE: no memory access inside the locked region may be
     * moved (by the compiler or CPU) to before this point.
     */
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) != 0) {
        /* Spin on a plain read until it LOOKS free, then retry the
         * exchange. Cheaper for the CPU's caches than exchanging in a loop. */
        while (lock->locked) {
            cpu_relax();
            if (++spins > SPINLOCK_SPIN_LIMIT)
                spinlock_deadlock(lock);
        }
    }
}

/* Take the lock only if it is free right now; never waits. */
static inline bool spin_trylock(struct spinlock *lock)
{
    preempt_disable();
    if (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) == 0)
        return true;
    preempt_enable();
    return false;
}

static inline void spin_unlock(struct spinlock *lock)
{
    /* __ATOMIC_RELEASE: everything done inside the lock is visible to
     * others before they can see the lock as free. */
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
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
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    preempt_enable_no_resched();
    irq_restore(flags);
    /* Only now, with interrupts back on, may a postponed switch happen. */
    preempt_check_resched();
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return lock->locked != 0;
}

#endif
