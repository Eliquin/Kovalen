/*
 * The host's stand-in for the kernel's sync/spinlock.h (tools/fuzz/net).
 *
 * The fuzzers run the network stack on one thread, so a lock only has to
 * be what the kernel's code expects to find - and it checks the one rule
 * a single thread can break: taking a lock that is already held (that is
 * a deadlock on the real machine) or letting go of one that isn't.
 */
#ifndef SYNC_SPINLOCK_H
#define SYNC_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>

struct spinlock {
    volatile uint32_t locked;
    volatile uint32_t holder;
    const char       *name;
};

#define SPINLOCK_INIT(lock_name) { .locked = 0, .holder = 0, .name = (lock_name) }

static inline void spinlock_init(struct spinlock *lock, const char *name)
{
    lock->locked = 0;
    lock->holder = 0;
    lock->name = name;
}

static inline void spin_lock(struct spinlock *lock)
{
    if (lock->locked) {
        fprintf(stderr, "fuzz: lock \"%s\" taken twice: a deadlock in the kernel\n", lock->name);
        abort();
    }
    lock->locked = 1;
}

static inline bool spin_trylock(struct spinlock *lock)
{
    if (lock->locked)
        return false;
    lock->locked = 1;
    return true;
}

static inline void spin_unlock(struct spinlock *lock)
{
    if (!lock->locked) {
        fprintf(stderr, "fuzz: lock \"%s\" released but not held\n", lock->name);
        abort();
    }
    lock->locked = 0;
}

static inline void raw_spin_lock(struct spinlock *lock) { spin_lock(lock); }
static inline void raw_spin_unlock(struct spinlock *lock) { spin_unlock(lock); }

static inline uint64_t spin_lock_irqsave(struct spinlock *lock)
{
    spin_lock(lock);
    return 0;
}

static inline void spin_unlock_irqrestore(struct spinlock *lock, uint64_t flags)
{
    (void)flags;
    spin_unlock(lock);
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return lock->locked != 0;
}

#endif
