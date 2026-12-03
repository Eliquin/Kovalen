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
 * Today there is one CPU, and invalidating means one instruction. With
 * several CPUs, every OTHER CPU that may have the translation cached must
 * be told too (an inter-processor interrupt, "TLB shootdown"), and must
 * have finished before the old physical page is reused. Keeping all
 * invalidations behind these few functions means that change happens in
 * ONE place, and no caller can forget it: callers say WHAT changed (a page
 * of some address space, a whole address space, everything), never HOW.
 *
 * The contract callers must keep, now and with SMP:
 *   - invalidate AFTER the page-table entry has been changed;
 *   - do not free (or reuse) the physical page until the call returned.
 */
#ifndef ARCH_X86_64_TLB_H
#define ARCH_X86_64_TLB_H

#include <stdbool.h>
#include <stdint.h>
#include "arch/x86_64/cpu.h"

/*
 * One page's mapping changed or went away.
 *  `shared`   true for kernel-half addresses: they are the same in every
 *             address space (global pages), so they must go even if the
 *             changed space is not the active one.
 *  `active`   true if the changed address space is loaded in CR3 now.
 * A lower-half change in a space that is NOT active needs nothing on one
 * CPU: loading CR3 for it later empties all its non-global entries anyway.
 */
static inline void tlb_invalidate_page(uintptr_t va, bool shared, bool active)
{
    if (shared || active)
        invlpg(va);
    /* SMP: send the same request to every other CPU that may cache it
     * (all CPUs for `shared`, those running this space otherwise), and
     * wait for their acknowledgement. */
}

/* Every non-global translation of the active address space (the user
 * half). Reloading CR3 does exactly this. */
static inline void tlb_invalidate_address_space(void)
{
    write_cr3(read_cr3());
}

/* Everything, global (kernel) entries included: switching CR4.PGE off and
 * on again flushes the whole TLB. Only if global pages are in use (PGE
 * on); otherwise there are no global entries and a CR3 reload suffices. */
static inline void tlb_invalidate_everything(void)
{
    uint64_t cr4 = read_cr4();
    if (cr4 & CR4_PGE) {
        write_cr4(cr4 & ~CR4_PGE);
        write_cr4(cr4);
    } else {
        write_cr3(read_cr3());
    }
}

#endif
