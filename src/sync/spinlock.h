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
 * DEADLOCK DETECTION
 * A lock that never becomes free is a kernel bug. Instead of freezing
 * silently, we panic with the lock's name after spinning for a very long
 * time (several seconds), so the bug can be found.
 */
#ifndef SYNC_SPINLOCK_H
#define SYNC_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"

struct spinlock {
    volatile uint32_t locked;   /* 0 = free, 1 = taken                      */
    const char       *name;     /* for error messages                       */
};

#define SPINLOCK_INIT(lock_name) { .locked = 0, .name = (lock_name) }

/* Called when a lock looks stuck. Defined in spinlock.c. */
__attribute__((noreturn)) void spinlock_deadlock(struct spinlock *lock);

/* Roughly a few seconds of spinning, depending on CPU speed. */
#define SPINLOCK_SPIN_LIMIT 2000000000ull

static inline void spin_lock(struct spinlock *lock)
{
    uint64_t spins = 0;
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

static inline void spin_unlock(struct spinlock *lock)
{
    /* __ATOMIC_RELEASE: everything done inside the lock is visible to
     * others before they can see the lock as free. */
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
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
    spin_unlock(lock);
    irq_restore(flags);
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return lock->locked != 0;
}

#endif
