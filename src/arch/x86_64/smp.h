/*
 * smp.h - several CPUs ("symmetric multiprocessing").
 *
 * The bootloader (Limine) starts every CPU and parks it in a loop, waiting
 * for an address to jump to. Kovalen takes them over in two steps:
 *
 *   1. smp_park_others(), early in the boot, while the bootloader's memory
 *      still exists: each CPU jumps into the kernel, onto its own stack and
 *      the kernel's page tables, loads its own segment tables, and waits.
 *      Until then they spin INSIDE the bootloader's memory - which is why
 *      this must happen before that memory is given back (pmm_reclaim).
 *   2. smp_start_others(), once the scheduler, the timer and interrupts
 *      work: every CPU switches its local APIC and timer on and starts
 *      running threads.
 *
 * From then on every CPU runs threads from its own run queue; idle ones
 * steal and busy ones balance (sched.c).
 * Device interrupts (the 8259 PIC: keyboard, mouse, timer, disks) keep
 * going to the boot CPU only; the others get their local timer ticks and
 * the messages CPUs send each other.
 *
 * A machine with one CPU (or where something is missing: no MP answer
 * from the bootloader, no usable local APIC) simply runs on the boot CPU,
 * exactly as before. Nothing here is required for Kovalen to work.
 */
#ifndef ARCH_X86_64_SMP_H
#define ARCH_X86_64_SMP_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/percpu.h"

/* True once more than one CPU runs threads. Read by hot paths. */
extern volatile bool smp_running;

/* The CPUs that have TLB requests to serve (smp.c's request slot). */
extern volatile uint64_t smp_requests_pending;

static inline bool smp_active(void)
{
    return smp_running;
}

/* Serve this CPU's pending TLB request, if any. Called from every busy
 * wait that may run with interrupts off (spinlock.c) - see "SEVERAL CPUS"
 * in spinlock.h for why. */
void smp_handle_requests(void);
static inline void smp_service_requests(void)
{
    if (__builtin_expect(smp_requests_pending != 0, 0) &&
        (smp_requests_pending & (1ull << this_cpu_index())))
        smp_handle_requests();
}

/* Boot step 1 (see the top). Returns false if a CPU did not arrive - then
 * the bootloader's memory must NOT be reclaimed (that CPU may still be
 * running code there). `found` receives how many CPUs the machine has. */
bool smp_park_others(uint32_t *found);

/* Processor `c`, which must be the caller, asks CPUID where it sits
 * (topology.h) and keeps the answer in c->topology. Each starting
 * processor does it itself; kmain does it for the boot processor. */
struct cpu;
void smp_identify_topology(struct cpu *c);

/* The processors running threads, counted by where they sit. */
struct smp_topology_counts {
    uint32_t threads, cores, packages;
    uint32_t performance_cores, efficient_cores;    /* hybrid parts only */
    uint8_t  source;            /* the weakest topology_source among them */
};
void smp_topology_count(struct smp_topology_counts *out);

/* "6 cores in 1 package, 12 threads (CPUID leaf 0x0B)", for the log. */
void smp_topology_text(char *out, size_t size);

/* Boot step 2. Returns how many CPUs run threads now (1 = only this one).
 * `problem` receives the reason when fewer than found are used. */
uint32_t smp_start_others(const char **problem);

/* The set of CPUs scheduling threads (bit = CPU index). */
uint64_t smp_online_cpus(void);

/* Ask CPU `index` to look at the run queue now (it may be idling).
 * False only if the interrupt could not be sent (lapic_send_ipi: the
 * ICR stayed busy); offline CPUs and this one need none (true). */
bool smp_kick(uint32_t index);

/*
 * TLB shootdown: make the CPUs in `targets` (this one is ignored) forget
 * the translations of pages [start, start + pages * 4 KiB), and wait until
 * they have. A target asleep in its idle thread gets a note instead of an
 * interrupt, unless `tables_freed` (tlb.h, LAZY CPUS). Counted under
 * `cause`. Interrupts may be on or off. A no-op with one CPU.
 */
void smp_tlb_shootdown(uint64_t targets, uintptr_t start, size_t pages,
                       enum tlb_cause cause, bool tables_freed);

/* Make the CPUs in `targets` stop using address space `space` (switch to
 * the kernel's if it is loaded there), and wait. For vmm_space_destroy. */
void smp_leave_space(uint64_t targets, const void *space);

/*
 * Make every other CPU stand still (smp.c, "PAUSING THE OTHERS") until
 * smp_resume_others(), e.g. to damage and repair a shared structure on
 * purpose (the heap's self-tests). Must be called from a thread that may
 * block; in between, the caller stays on its CPU and must not block. The
 * timer may not tick meanwhile (its interrupt goes to processor 0, which
 * may be paused): keep the paused stretch short. On one CPU these only
 * disable preemption.
 */
void smp_pause_others(void);
void smp_resume_others(void);
/* Is the calling thread between the two? (For the test runner.) */
bool smp_others_paused(void);
/* The end of a shutdown that could not switch the power off (shell/
 * power.c): every other CPU stops at a clean moment, as for a pause, and
 * halts for good - nothing runs there any more, at the least power. The
 * caller stays on its CPU and must not block afterwards. Never undone. */
void smp_halt_others(void);

/* After a fatal error: stop every other CPU (NMI), so nothing else runs
 * while the crash report is printed. Safe to call with anything held. */
void smp_stop_others(void);

/* The local timer's interrupt and the IPI handlers (idt.c calls them). */
struct interrupt_frame;
void smp_timer_interrupt(const struct interrupt_frame *frame);
void smp_reschedule_interrupt(void);
void smp_tlb_interrupt(void);

#endif
