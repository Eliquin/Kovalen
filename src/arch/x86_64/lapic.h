/*
 * lapic.h - the local APIC: every CPU's own interrupt controller.
 *
 * Each CPU core has a "local APIC" (Advanced Programmable Interrupt
 * Controller). LearnOS uses three of its abilities:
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
 * single CPU, LearnOS runs exactly as before: the PIT, the 8259 PIC, and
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

/* This CPU: tick every millisecond on VECTOR_LAPIC_TIMER. */
void lapic_timer_start(void);

/* Tell this CPU's local APIC that the current interrupt is handled. */
void lapic_eoi(void);

/* Send `vector` to the CPU with APIC ID `apic_id` (interrupts may be on
 * or off). An NMI ignores the vector and can't be blocked by `cli`. */
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);
void lapic_send_nmi(uint32_t apic_id);

/* The measured timer speed after its divider (counts per millisecond, so
 * 1000 = 1 MHz), 0 if not measured. For the boot log. */
uint32_t lapic_timer_counts_per_ms(void);

#endif
