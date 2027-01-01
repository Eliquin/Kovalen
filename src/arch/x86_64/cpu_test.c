/*
 * cpu_test.c - irq_save() and irq_restore() put back exactly the state
 * they found (cpu.h; PLAN.md K1732, the outside review's ARCH-01).
 *
 * irq_restore() used to switch interrupts back ON when the saved state was
 * on and do nothing at all when it was off. That is only right while the
 * code between the two calls leaves interrupts off - which is the rule,
 * but nothing enforced it: a section that enabled interrupts in between
 * (a wait, a handler called on the side) came back from its
 * irq_restore(off) with interrupts ON, and the caller, who had them off,
 * ran on with interrupts let in under its feet. Now the restore is
 * symmetric: "off" is put back as off. The checks run with every state
 * read into plain variables first and interrupts put right before any
 * KCHECK can return.
 */
#include <stdbool.h>
#include <stdint.h>
#include "test/ktest.h"
#include "arch/x86_64/cpu.h"
#include "sync/spinlock.h"

KTEST(irq_restore_puts_back_exactly_the_state_it_saved)
{
    KCHECK(interrupts_enabled());       /* tests run with interrupts on */

    /* On, saved, restored: on again; off in between. */
    uint64_t outer = irq_save();
    bool off_inside = !interrupts_enabled();
    /* A nested section saves "off" - and something in it enables them
     * (the case the old irq_restore got wrong). */
    uint64_t inner = irq_save();
    interrupts_enable();
    irq_restore(inner);
    bool nested_put_back_off = !interrupts_enabled();
    irq_restore(outer);
    bool outer_put_back_on = interrupts_enabled();

    /* A saved "off" restored while on, with nothing nested: off. */
    interrupts_disable();
    uint64_t saved_off = read_rflags();
    interrupts_enable();
    irq_restore(saved_off);
    bool plain_off = !interrupts_enabled();
    interrupts_enable();

    /* A saved "on" restored while off: on. */
    uint64_t saved_on = read_rflags();
    interrupts_disable();
    irq_restore(saved_on);
    bool plain_on = interrupts_enabled();
    interrupts_enable();

    KCHECK(off_inside);
    KCHECK(nested_put_back_off);
    KCHECK(outer_put_back_on);
    KCHECK(plain_off);
    KCHECK(plain_on);
}

/* The same through the spinlock calls, which end in irq_restore: a lock
 * taken with interrupts off inside another one's section gives them back
 * off, even if something turned them on while it was held. */
KTEST(spin_unlock_irqrestore_puts_back_off_as_off)
{
    static struct spinlock a = SPINLOCK_INIT("irq restore test a");
    static struct spinlock b = SPINLOCK_INIT("irq restore test b");
    KCHECK(interrupts_enabled());
    uint64_t fa = spin_lock_irqsave(&a);
    uint64_t fb = spin_lock_irqsave(&b);    /* saves "off" */
    interrupts_enable();                    /* what a broken section might do */
    spin_unlock_irqrestore(&b, fb);
    bool still_off = !interrupts_enabled();
    spin_unlock_irqrestore(&a, fa);
    bool on_at_the_end = interrupts_enabled();
    interrupts_enable();
    KCHECK(still_off);
    KCHECK(on_at_the_end);
}
