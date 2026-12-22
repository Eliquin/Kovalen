/*
 * tlb_stats.h - where TLB invalidations come from, and what they cost
 * (PLAN.md K254). Read tlb.h first.
 *
 * Every invalidation names its cause. Each CPU counts, per cause, the
 * invalidations it asked for (struct cpu.tlb_counts, written only by that
 * CPU with interrupts off, so no atomics are needed): all of them, those
 * that had other CPUs to tell, the interrupts that sent, the notes left
 * to lazy (sleeping) CPUs instead, and the lazy CPUs interrupted anyway
 * because page tables were freed. Kernel-half changes also remember WHO
 * asked: the chain of calls that led to vmm_free or vmm_unmap_physical
 * (tlb.c). The shell's `cpus tlb` prints it all.
 */
#ifndef ARCH_X86_64_TLB_STATS_H
#define ARCH_X86_64_TLB_STATS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* What an invalidation is for. */
enum tlb_cause {
    TLB_CAUSE_KERNEL_FREE,      /* vmm_free: the batched flush of freed kernel
                                   blocks (large heap blocks, thread stacks;
                                   vmm.c, "DEFERRED FREES"), or a block too
                                   big to defer                               */
    TLB_CAUSE_KERNEL_FREE_LOCAL,/* vmm_free: one block, deferred - only the
                                   freeing CPU forgets it at once; the others
                                   wait for the batch (never "to others")    */
    TLB_CAUSE_KERNEL_DEVICE,    /* vmm_unmap_physical: device and firmware
                                   mappings (ACPI, SMBIOS, drivers)           */
    TLB_CAUSE_KERNEL_OTHER,     /* other kernel-half changes (a failed mapping
                                   undone, a direct unmap)                    */
    TLB_CAUSE_USER_UNMAP,       /* a program's pages unmapped                  */
    TLB_CAUSE_USER_REPLACE,     /* a program's page replaced (copy-on-write)   */
    TLB_CAUSE_USER_PROTECT,     /* a program's pages' rights changed           */
    TLB_CAUSE_USER_DIRTY,       /* dirty bits collected (shared file pages)    */
    TLB_CAUSE_LEAVE_SPACE,      /* an address space destroyed (smp.c)          */
    TLB_CAUSES
};

/* One CPU's counts for one cause (struct cpu.tlb_counts). */
struct tlb_cause_counts {
    uint64_t changes;           /* invalidations asked for                     */
    uint64_t remote;            /* ...that other CPUs may have cached          */
    uint64_t ipis;              /* interrupts sent for them                    */
    uint64_t deferred;          /* lazy CPUs given a note instead              */
    uint64_t forced;            /* lazy CPUs interrupted anyway (tables freed) */
};

/*
 * May sleeping CPUs be lazy (tlb.h)? On by default; the boot option
 * `lazytlb=off` turns it off (every shootdown interrupts, as before K254),
 * and the tests switch it to measure both ways. Changing it at any time
 * is safe: it only decides whether the NEXT sleep is lazy.
 */
extern bool tlb_lazy_allowed;
void tlb_lazy_allow(bool allowed);

/* "kernel free", "user unmap", ... */
const char *tlb_cause_name(enum tlb_cause cause);

/* All CPUs' counts summed, per cause; `lazy_flushes`: the whole-TLB
 * flushes lazy CPUs did on waking. */
void tlb_stats_total(struct tlb_cause_counts out[TLB_CAUSES], uint64_t *lazy_flushes);

/*
 * A kernel-half block is being unmapped (vmm_free, vmm_unmap_physical):
 * remember who asked. `rbp` is the frame pointer of the vmm function, so
 * the chain starts with its caller. Takes a spinlock; never sleeps.
 */
void tlb_note_kernel_caller(enum tlb_cause cause, uint64_t rbp);

/* The kernel callers noted so far, most frequent first: up to `max`
 * entries; each `from` is the chain of return addresses, innermost first
 * (0 = shorter chain). Returns how many. */
#define TLB_CALLER_DEPTH 3
struct tlb_caller {
    uint64_t from[TLB_CALLER_DEPTH];
    uint64_t count;
    enum tlb_cause cause;
};
size_t tlb_callers(struct tlb_caller *out, size_t max);

/* Print the counts and the callers (the shell's `cpus tlb`, the tests). */
void tlb_stats_print(void (*print)(const char *format, ...));

#endif
