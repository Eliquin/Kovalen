/*
 * tlb.h - every TLB invalidation the kernel does goes through here.
 *
 * WHAT THE TLB IS
 * The "translation lookaside buffer" is the CPU's cache of page-table
 * lookups. When the kernel CHANGES or REMOVES a mapping, the CPU may still
 * hold the old translation and keep using it - reading freed memory,
 * writing through a mapping that no longer exists. So every such change
 * must be followed by an invalidation. (ADDING a mapping needs none: the
 * CPU never caches "not present".)
 *
 * WHY A SEPARATE LAYER
 * With several CPUs, every OTHER CPU that may have the translation cached
 * must be told too (an inter-processor interrupt, "TLB shootdown", see
 * smp.c), and must have finished before the old physical page is reused.
 * Keeping all invalidations behind these few functions means no caller
 * can forget that: callers say WHAT changed, never HOW.
 *
 * WHO MAY HAVE A TRANSLATION CACHED
 *   - kernel-half addresses: every CPU (the kernel half is the same in
 *     every address space, and its entries are "global");
 *   - user-half addresses: only the CPUs that have that address space
 *     loaded in CR3 right now. Each address space keeps that set
 *     (`active_cpus`, maintained by vmm_activate); a CPU that loads it
 *     later starts with a clean TLB for it (loading CR3 flushes every
 *     non-global entry).
 *
 * The contract callers must keep:
 *   - invalidate AFTER the page-table entry has been changed;
 *   - do not free (or reuse) the physical page until the call returned.
 */
#ifndef ARCH_X86_64_TLB_H
#define ARCH_X86_64_TLB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"

#define TLB_PAGE_SIZE 4096
#define TLB_FULL_FLUSH_PAGES 32     /* more than this: flush everything */

/* Everything on THIS CPU, global (kernel) entries included: switching
 * CR4.PGE off and on again flushes the whole TLB. Only if global pages
 * are in use (PGE on); otherwise a CR3 reload is enough. */
static inline void tlb_flush_local_everything(void)
{
    uint64_t cr4 = read_cr4();
    if (cr4 & CR4_PGE) {
        write_cr4(cr4 & ~CR4_PGE);
        write_cr4(cr4);
    } else {
        write_cr3(read_cr3());
    }
}

/*
 * The mappings of pages [va, va + pages * 4 KiB) changed or went away.
 *  `shared`       true for kernel-half addresses (see the top);
 *  `active_cpus`  for user-half addresses: the changed address space's set
 *                 of CPUs that have it loaded.
 * Call with the page-table lock held (so the caller stays on this CPU).
 */
static inline void tlb_invalidate_range(uintptr_t va, size_t pages, bool shared,
                                        const volatile uint64_t *active_cpus)
{
    uint64_t me = 1ull << this_cpu_index();
    /* The entries were changed just before. A CPU that loads this address
     * space from now on sees the new entries; one that loaded it earlier
     * is in active_cpus. The full fence keeps the CPU from reading the set
     * BEFORE its own entry writes are visible to the others. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t holders = shared ? ~0ull : *active_cpus;

    if (holders & me) {
        if (pages > TLB_FULL_FLUSH_PAGES) {
            tlb_flush_local_everything();
        } else {
            for (size_t i = 0; i < pages; i++)
                invlpg(va + i * TLB_PAGE_SIZE);
        }
    }
    if (smp_active() && (holders & ~me) != 0)
        smp_tlb_shootdown(holders & ~me, va, pages);
}

static inline void tlb_invalidate_page(uintptr_t va, bool shared,
                                       const volatile uint64_t *active_cpus)
{
    tlb_invalidate_range(va, 1, shared, active_cpus);
}

/* Everything on this CPU (used while setting up a CPU's tables). */
static inline void tlb_invalidate_everything(void)
{
    tlb_flush_local_everything();
}

#endif
