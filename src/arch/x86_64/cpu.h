/*
 * cpu.h - instructions that control the CPU itself.
 *
 * THE INTERRUPT FLAG (IF)
 * Bit 9 of the CPU's RFLAGS register decides whether hardware interrupts
 * (timer, keyboard, ...) are allowed in. "cli" clears it (interrupts wait),
 * "sti" sets it (interrupts come in). CPU exceptions ignore this flag.
 *
 * SAVE / RESTORE INSTEAD OF ON / OFF
 * Imagine function A disables interrupts and calls B. If B does "cli ...
 * sti", B would switch interrupts back ON while A still needs them OFF - a
 * nasty bug. So the safe pattern is:
 *
 *     uint64_t flags = irq_save();    // remember old state, then cli
 *     ... critical work ...
 *     irq_restore(flags);             // put back whatever it was before
 */
#ifndef ARCH_X86_64_CPU_H
#define ARCH_X86_64_CPU_H

#include <stdint.h>
#include <stdbool.h>

#define RFLAGS_IF (1ul << 9)    /* the interrupt flag */

/* Allow interrupts (STI = "set interrupt flag"). */
static inline void interrupts_enable(void)  { __asm__ volatile ("sti" ::: "memory"); }

/* Block interrupts (CLI = "clear interrupt flag"). */
static inline void interrupts_disable(void) { __asm__ volatile ("cli" ::: "memory"); }

/* Sleep until the next interrupt arrives (saves CPU power). */
static inline void cpu_halt(void)           { __asm__ volatile ("hlt" ::: "memory"); }

/* Tell the CPU we are in a spin-wait loop: saves power, helps hyperthreads. */
static inline void cpu_relax(void)          { __asm__ volatile ("pause" ::: "memory"); }

static inline uint64_t read_rflags(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq\n"
                      "pop %0" : "=r"(flags) : : "memory");
    return flags;
}

static inline bool interrupts_enabled(void)
{
    return (read_rflags() & RFLAGS_IF) != 0;
}

/* Remember whether interrupts were on, then switch them off. */
static inline uint64_t irq_save(void)
{
    uint64_t flags = read_rflags();
    interrupts_disable();
    return flags;
}

/* Switch interrupts back on ONLY if they were on when irq_save() ran. */
static inline void irq_restore(uint64_t flags)
{
    if (flags & RFLAGS_IF)
        interrupts_enable();
}

/*
 * Enable interrupts and sleep until one arrives - as ONE atomic step.
 *
 * Why not just "sti" then "hlt"? Consider a driver waiting for a key:
 *     if (buffer is empty)       <- interrupt arrives HERE, adds a key...
 *         hlt;                   <- ...and we sleep anyway, maybe forever
 * The x86 has a special rule: "sti" only takes effect AFTER the next
 * instruction. So "sti; hlt" cannot be interrupted in between: either the
 * interrupt arrives before (interrupts still off -> it waits) or it wakes
 * the hlt. Call this with interrupts DISABLED, right after checking your
 * condition. Interrupts are enabled when it returns.
 */
static inline void cpu_enable_interrupts_and_halt(void)
{
    __asm__ volatile ("sti\n"
                      "hlt" ::: "memory");
}

/* Stop this CPU forever (used after a fatal error). */
__attribute__((noreturn)) static inline void cpu_halt_forever(void)
{
    for (;;) {
        interrupts_disable();
        cpu_halt();
    }
}

/* Read the CR2 register: after a page fault, it holds the faulting address. */
static inline uint64_t read_cr2(void)
{
    uint64_t value;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(value));
    return value;
}

#endif
