/*
 * spinlock_test.c - tests for sync/spinlock.h.
 */
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "test/ktest.h"

KTEST(spinlock_lock_and_unlock)
{
    struct spinlock lock = SPINLOCK_INIT("test");
    KCHECK(!spin_is_locked(&lock));
    spin_lock(&lock);
    KCHECK(spin_is_locked(&lock));
    spin_unlock(&lock);
    KCHECK(!spin_is_locked(&lock));
}

KTEST(spinlock_irqsave_restores_interrupt_state)
{
    struct spinlock lock = SPINLOCK_INIT("test");

    /* Tests run with interrupts enabled. */
    KCHECK(interrupts_enabled());

    uint64_t flags = spin_lock_irqsave(&lock);
    KCHECK(!interrupts_enabled());          /* off while locked */
    spin_unlock_irqrestore(&lock, flags);
    KCHECK(interrupts_enabled());           /* back on afterwards */

    /* Nested: an inner lock must NOT turn interrupts back on while the
     * outer one is still held. */
    struct spinlock inner = SPINLOCK_INIT("inner");
    uint64_t outer_flags = spin_lock_irqsave(&lock);
    uint64_t inner_flags = spin_lock_irqsave(&inner);
    spin_unlock_irqrestore(&inner, inner_flags);
    KCHECK(!interrupts_enabled());
    spin_unlock_irqrestore(&lock, outer_flags);
    KCHECK(interrupts_enabled());
}
