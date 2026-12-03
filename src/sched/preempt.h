/*
 * preempt.h - "don't switch threads right now".
 *
 * PREEMPTION
 * The scheduler can take the CPU away from a thread at (almost) any moment:
 * when the timer interrupt says its time slice is used up, the interrupted
 * thread is put aside and another one runs. That is "preemption".
 *
 * THE PROBLEM IT CAUSES
 * Suppose thread A holds a spinlock and is preempted. Thread B now wants
 * the same lock and spins... but A can't release it, because A isn't
 * running. B wastes its whole time slice - or, if B spins with interrupts
 * off, the machine hangs forever.
 *
 * THE RULE
 * While a thread holds ANY spinlock, it must not be switched out. So every
 * spin_lock() increments `preempt_count` and every spin_unlock() decrements
 * it; the scheduler only preempts when the count is 0. If the timer wanted
 * to switch while the count was above 0, it leaves a note (`need_resched`)
 * and the switch happens as soon as the count drops back to 0.
 *
 * The same counter lets the scheduler catch a classic bug: going to sleep
 * (blocking) while holding a spinlock. schedule() checks the count is 0.
 *
 * ONE COUNTER PER CPU
 * The counter and the note live in the CPU's own data (percpu.h), not in
 * the thread: a thread is never switched out with a non-zero count, so
 * the count of a CPU always belongs to the thread running on it. While
 * the count is zero, the thread may move to another CPU at any moment -
 * whose count is zero too (every CPU's count is zero at a switch), so the
 * thread can't tell the difference. Each change is ONE instruction
 * ("incl %gs:24"), so an interrupt - and with it a switch to another CPU -
 * can never fall between reading the old value and writing the new one.
 */
#ifndef SCHED_PREEMPT_H
#define SCHED_PREEMPT_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"

/* Out-of-line helpers (sched.c), kept out of this header so it doesn't
 * pull in the whole scheduler. */
__attribute__((noreturn)) void preempt_count_underflow(void);
void sched_preempt(void);

static inline void preempt_disable(void)
{
    /* One instruction ("incl"), so an interrupt can't split it. The
     * "memory" clobber in the barrier stops the compiler from moving
     * protected memory accesses to before this point. */
    this_cpu_preempt_inc();             /* includes the compiler barrier */
}

/* Re-allow preemption, but don't switch here even if a switch is due. */
static inline void preempt_enable_no_resched(void)
{
    __asm__ volatile ("" ::: "memory");
    if (__builtin_expect(this_cpu_preempt_count() == 0, 0))
        preempt_count_underflow();          /* more enables than disables */
    this_cpu_preempt_dec();
}

/* If a switch was postponed and is now allowed, do it. */
static inline void preempt_check_resched(void)
{
    if (__builtin_expect(this_cpu_need_resched(), 0) && this_cpu_preempt_count() == 0 &&
        interrupts_enabled())
        sched_preempt();
}

static inline void preempt_enable(void)
{
    preempt_enable_no_resched();
    preempt_check_resched();
}

#endif
