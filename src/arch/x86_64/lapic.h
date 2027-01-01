/*
 * lapic.h - the local APIC: every CPU's own interrupt controller.
 *
 * Each CPU core has a "local APIC" (Advanced Programmable Interrupt
 * Controller). Kovalen uses three of its abilities:
 *
 *   THE TIMER     a counter that interrupts its own CPU at a fixed rate.
 *                 The PIT (drivers/timer.c) reaches only the boot CPU; the
 *                 local timers give EVERY CPU its tick, for time slices.
 *   IPIs          "inter-processor interrupts": one CPU interrupts another
 *                 ("a thread is ready for you", "forget these address
 *                 translations", "stop: the system crashed").
 *   ITS ID        each local APIC has a number, which is how an IPI names
 *                 its target.
 *
 * It is used only when the machine has more than one CPU (smp.c). With a
 * single CPU, Kovalen runs exactly as before: the PIT, the 8259 PIC, and
 * no local APIC programming at all.
 *
 * Two ways to talk to it: memory-mapped registers at a physical address
 * ("xAPIC", every CPU since the Pentium Pro) or MSRs ("x2APIC", newer, and
 * required for APIC IDs above 255). The firmware or bootloader decides
 * which mode the CPUs are in; we use whichever is active.
 */
#ifndef ARCH_X86_64_LAPIC_H
#define ARCH_X86_64_LAPIC_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Boot CPU, once: is there a usable local APIC? Maps its registers (xAPIC
 * mode). False (with a reason) if there is none or it is switched off -
 * then the machine is used with one CPU.
 */
bool lapic_probe(const char **reason);

/* This CPU: switch its local APIC on (each CPU, once). The boot CPU keeps
 * the firmware's legacy wiring of the 8259 PIC (LINT0) intact. */
void lapic_enable(bool boot_cpu);

/* Has the boot CPU's local APIC been switched on (lapic_enable(true))?
 * Only then can it take interrupts by message (irq_vector.h). */
bool lapic_enabled_on_boot_cpu(void);

/* Does the 8259 PIC reach the boot CPU through its LINT0 pin ("virtual
 * wire mode A": LINT0 unmasked, ExtINT)? Then legacy interrupts never
 * travel as messages through the I/O APIC (drivers/iommu: K60). */
bool lapic_pic_through_lint0(void);

/* This CPU's APIC ID. */
uint32_t lapic_id(void);
bool     lapic_x2apic_mode(void);

/*
 * Boot CPU: measure how fast the local timers count, against now_us (a
 * clock in microseconds that the caller reads by polling - see timer.c).
 * Returns the counts per millisecond, 0 if the measurement made no sense.
 */
uint32_t lapic_timer_calibrate(uint64_t (*now_us)(void));

/* Or set the rate directly, when it is known from the CPU (CPUID). */
void lapic_timer_set_rate(uint32_t counts_per_ms);

/* This CPU: tick every millisecond on VECTOR_LAPIC_TIMER ("periodic"
 * mode, the fallback when one-shot events don't work - drivers/timer.c). */
void lapic_timer_start(void);

/*
 * ONE-SHOT EVENTS (drivers/timer.c, "PRECISE EVENTS"). Instead of firing
 * at a fixed rate, the timer can be told "interrupt me once, at this
 * moment", which is how a 500 us sleep can end after 500 us instead of at
 * the next millisecond tick. Two ways:
 *   LAPIC_TIMER_ONE_SHOT      count down from a number once (every local
 *                             APIC has it): lapic_timer_arm_counts()
 *   LAPIC_TIMER_TSC_DEADLINE  interrupt when this CPU's time-stamp counter
 *                             reaches a value (CPUID 1:ECX bit 24, newer
 *                             CPUs): lapic_timer_arm_tsc(). No conversion
 *                             through the APIC's own measured rate.
 * Arming again replaces the previous event; 0 cancels it.
 */
enum lapic_timer_mode {
    LAPIC_TIMER_PERIODIC,
    LAPIC_TIMER_ONE_SHOT,
    LAPIC_TIMER_TSC_DEADLINE,
};
bool lapic_timer_has_tsc_deadline(void);
/* This CPU: switch the timer into `mode` (unmasked, nothing armed yet;
 * PERIODIC means lapic_timer_start()). */
void lapic_timer_set_mode(enum lapic_timer_mode mode);
void lapic_timer_arm_counts(uint32_t counts);
void lapic_timer_arm_tsc(uint64_t tsc);
/* This CPU: mask the timer and cancel whatever is armed. */
void lapic_timer_stop(void);
/* Is a timer interrupt waiting to be taken on this CPU (its bit in the
 * Interrupt Request Register)? Used with interrupts off, to check that a
 * mode really fires before trusting it. */
bool lapic_timer_pending(void);

/* Tell this CPU's local APIC that the current interrupt is handled. */
void lapic_eoi(void);

/* Send `vector` to the CPU with APIC ID `apic_id` (interrupts may be on
 * or off). An NMI ignores the vector and can't be blocked by `cli`.
 * false: not sent - in xAPIC mode the previous IPI never left the ICR
 * (its "pending" bit stayed set for LAPIC_ICR_WAIT_US, by the TSC; before
 * the TSC's rate is known, for LAPIC_ICR_WAIT_POLLS polls); writing over
 * a command still being sent could garble both (K876), so nothing is
 * written and the time-out is counted (lapic_ipi_timeouts). */
#define LAPIC_ICR_WAIT_US    10000      /* 10 ms: lapic.c, send() says why */
#define LAPIC_ICR_WAIT_POLLS (1u << 18)
bool lapic_send_ipi(uint32_t apic_id, uint8_t vector);
bool lapic_send_nmi(uint32_t apic_id);
uint64_t lapic_ipi_timeouts(void);
/* For the tests: this CPU's ICR reads as still busy (true) or as it is;
 * with `no_clock`, the wait also acts as if the TSC's rate were unknown
 * (the poll count). */
void lapic_test_icr_busy(bool busy);
void lapic_test_icr_busy_no_clock(bool busy);
/* For the tests: an NMI straight into the ICR, touching no per-CPU data
 * (GS may be a program's: nmi_test.c). */
void lapic_test_send_nmi_raw(uint32_t apic_id);
/* Can lapic_id() be read yet (the registers are mapped, or x2APIC)? A
 * panic before that has no local APIC to name its CPU by. */
bool lapic_ready(void);

/* The measured timer speed after its divider (counts per millisecond, so
 * 1000 = 1 MHz), 0 if not measured. For the boot log. */
uint32_t lapic_timer_counts_per_ms(void);

#endif
