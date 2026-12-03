/*
 * spinlock.c - what happens when a lock is stuck.
 * (Everything else about spinlocks is in spinlock.h, as fast inline code.)
 */
#include "sync/spinlock.h"
#include "lib/panic.h"

void spinlock_deadlock(struct spinlock *lock)
{
    /*
     * Most common causes:
     *  - the same code took the lock twice ("recursive locking")
     *  - someone returned without unlocking (an early `return` or error path)
     *  - an interrupt handler uses a lock taken WITHOUT spin_lock_irqsave()
     */
    panic("deadlock: spinlock '%s' has been held for too long",
          lock->name ? lock->name : "(unnamed)");
}
