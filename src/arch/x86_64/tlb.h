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
 *   - do not free (or reuse) the physical page until the call returned;
 *   - say whether page TABLES were unlinked too (`tables_freed`), and
 *     free them only after the call returned as well.
 *
 * LAZY CPUS: NO INTERRUPT FOR A SLEEPING PROCESSOR (PLAN.md K254)
 * A shootdown interrupt wakes its target. A processor asleep in its idle
 * thread - in a deep C-state, on a laptop - would wake only to forget a
 * translation it is not using, and that costs power: on the Legion, at
 * idle, about 800 such interrupts a second. So a sleeping processor is
 * "lazy": instead of an interrupt it gets a note ("your TLB is stale"),
 * and reads it before it touches any memory whose mapping may change.
 *
 *   going to sleep   the idle thread, interrupts off, as its very last
 *                    step before hlt/mwait: tlb_lazy_enter() sets
 *                    TLB_LAZY_ASLEEP in its own word (struct cpu).
 *   a change         the requester, for each target that is ASLEEP,
 *                    sets STALE and adds one to the word's note count
 *                    (bits 2-63) with a compare-and-swap, and sends no
 *                    interrupt; a target that is not asleep gets the
 *                    interrupt as before (smp.c, tlb_lazy_note).
 *   waking up        FIRST thing in every interrupt (idt.c) and after the
 *                    sleep: tlb_lazy_leave() sets the word back to 0 with
 *                    a compare-and-swap; if STALE was set, it first
 *                    flushes its whole TLB, global entries included.
 *
 * Why no change can be missed: the requester's swap and the waking CPU's
 * swap to 0 are atomic operations on the SAME word, so one of them comes
 * first. Every note changes the word - the count goes up even when STALE
 * is set already - so a waking CPU that flushed for the word it read
 * fails its swap if a note came in during the flush, and flushes again.
 * (With only a STALE bit a second note wrote 3 over 3, the swap after
 * the flush succeeded, and that note was lost: found in G3's review.) If the requester's comes first, the waking CPU sees STALE and
 * flushes before it clears the word (and the changed entry was written
 * before the swap, so the flush finds it). If the waking CPU's comes
 * first, the requester's fails (the word is no longer ASLEEP) and it
 * sends the interrupt and waits for it, as always. A requester that read
 * the word as "awake" and interrupts a CPU that has gone to sleep
 * meanwhile is harmless: the interrupt wakes it and is served.
 *
 * Why the CPU may sleep with stale entries: between tlb_lazy_enter and
 * tlb_lazy_leave it runs only the end of the idle step, the sleep, and
 * the entry of an interrupt (interrupts.asm up to idt.c's first line).
 * Those touch only mappings that never change: the kernel image (code,
 * data, its own idle bookkeeping), its own struct cpu and its own stacks
 * (allocated once, never freed). A stale translation that is never used
 * does no harm, and the flush comes before anything else.
 *
 * What is never deferred: a change that also FREES page tables
 * (`tables_freed`). A processor keeps the upper levels of walks cached
 * ("paging-structure caches"); even while it only runs the few lines
 * above, speculative execution could walk through a cached pointer into a
 * page that is no longer a page table - and load what that garbage
 * points at, a device's registers perhaps. So those go to every holder,
 * asleep or not, as Linux does. Requests that must RUN on the target
 * (smp_leave_space) are never deferred either.
 *
 * WHERE THEY COME FROM: every invalidation names its cause (enum
 * tlb_cause), and kernel-half ones also the code that asked (tlb.c); the
 * shell's `cpus tlb` shows both, with the interrupts sent and the ones
 * the lazy CPUs saved.
 */
#ifndef ARCH_X86_64_TLB_H
#define ARCH_X86_64_TLB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tlb_stats.h"

#define TLB_PAGE_SIZE 4096
#define TLB_FULL_FLUSH_PAGES 32     /* more than this: flush everything */

/* Count one invalidation of this CPU's (tlb_stats.h). Interrupts off. */
static inline void tlb_count(enum tlb_cause cause, uint64_t remote, uint64_t ipis,
                             uint64_t deferred, uint64_t forced)
{
    /* Only this CPU writes its counts (interrupts off or the page-table
     * lock held); tlb_stats_total reads them from others. Relaxed atomic
     * loads and stores: no lock prefix, but no data race either. */
    struct tlb_cause_counts *n = &this_cpu()->tlb_counts[cause];
#define TLB_COUNT_ADD(field, v) \
    __atomic_store_n(&n->field, __atomic_load_n(&n->field, __ATOMIC_RELAXED) + (v), \
                     __ATOMIC_RELAXED)
    TLB_COUNT_ADD(changes, 1);
    TLB_COUNT_ADD(remote, remote);
    TLB_COUNT_ADD(ipis, ipis);
    TLB_COUNT_ADD(deferred, deferred);
    TLB_COUNT_ADD(forced, forced);
#undef TLB_COUNT_ADD
}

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

/* struct cpu.tlb_lazy (LAZY CPUS above). */
#define TLB_LAZY_ASLEEP 1ull
#define TLB_LAZY_STALE  2ull
#define TLB_LAZY_NOTE   4ull            /* one note: the count, bits 2-63 */

/*
 * A requester's note for a CPU whose word is `word`: true if the CPU was
 * asleep and now has the note (no interrupt needed), false if it is
 * awake (send one). `seen` is the value read before. Even an already
 * STALE word is written again, with a higher count: the waking CPU's
 * swap must fail if it read the word before this note (see above).
 */
static inline bool tlb_lazy_note(volatile uint64_t *word, uint64_t seen)
{
    while (seen & TLB_LAZY_ASLEEP) {
        if (__atomic_compare_exchange_n(word, &seen, (seen + TLB_LAZY_NOTE) | TLB_LAZY_STALE,
                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return true;
        /* A failed swap reloaded `seen`: a newer note, or awake now. */
    }
    return false;
}

/*
 * The waking CPU's part of tlb_lazy_leave, on its word: flush (with
 * `flush`) while notes are pending, then clear the word. The word goes
 * to 0 only after a flush covered every note in it; while the CPU
 * flushes it stays ASLEEP, so a requester meanwhile still leaves a note -
 * which changes the word, so the swap after the flush fails and the
 * loop flushes again. An interrupt or NMI that arrives anywhere in here
 * and runs this too finds either a non-zero word (and does the same
 * itself) or a 0 that is true. Returns the number of flushes. Apart from
 * tlb_lazy_leave, only the tests call it (with a flush that leaves a
 * note itself, to prove the loop).
 */
static inline uint64_t tlb_lazy_settle(volatile uint64_t *word, void (*flush)(void *context),
                                       void *context)
{
    uint64_t flushes = 0;
    /* Only this CPU makes the word non-zero, so 0 is a safe answer. */
    uint64_t seen = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    while (seen != 0) {
        if (seen & TLB_LAZY_STALE) {
            flush(context);
            flushes++;
            /* The notes up to `seen` are done; any newer one changed the
             * count and fails this. The count is kept, so it never
             * repeats an earlier value within one sleep. */
            uint64_t done = seen & ~TLB_LAZY_STALE;
            if (__atomic_compare_exchange_n(word, &seen, done, false, __ATOMIC_SEQ_CST,
                                            __ATOMIC_SEQ_CST))
                seen = done;
        } else if (__atomic_compare_exchange_n(word, &seen, 0, false, __ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST)) {
            break;                      /* awake, nothing left to forget */
        }
        /* A failed swap reloaded `seen` (a new note, or an NMI did it). */
    }
    return flushes;
}

/*
 * This CPU is about to sleep in its idle thread: from now on others may
 * leave it a note instead of an interrupt. Interrupts must be off, and
 * until tlb_lazy_leave() the CPU must touch only mappings that never
 * change (LAZY CPUS above).
 */
static inline void tlb_lazy_enter(void)
{
    if (__atomic_load_n(&tlb_lazy_allowed, __ATOMIC_RELAXED))
        __atomic_store_n(&this_cpu()->tlb_lazy, TLB_LAZY_ASLEEP, __ATOMIC_SEQ_CST);
}

/*
 * Awake: stop being lazy, and if a change was noted meanwhile, forget
 * every translation before anything else (tlb_lazy_settle). Cheap when
 * the CPU was not lazy (one load): idt.c calls it on every interrupt.
 */
static inline void tlb_lazy_flush_cb(void *context)
{
    (void)context;
    tlb_flush_local_everything();
}

static inline void tlb_lazy_leave(void)
{
    struct cpu *c = this_cpu();
    if (__atomic_load_n(&c->tlb_lazy, __ATOMIC_SEQ_CST) == 0)
        return;                         /* the common case: not lazy */
    uint64_t flushes = tlb_lazy_settle(&c->tlb_lazy, tlb_lazy_flush_cb, NULL);
    if (flushes > 0)                    /* only this CPU writes it */
        __atomic_store_n(&c->tlb_lazy_flushes,
                         __atomic_load_n(&c->tlb_lazy_flushes, __ATOMIC_RELAXED) + flushes,
                         __ATOMIC_RELAXED);
}

/*
 * The mappings of pages [va, va + pages * 4 KiB) changed or went away.
 *  `shared`       true for kernel-half addresses (see the top);
 *  `active_cpus`  for user-half addresses: the changed address space's set
 *                 of CPUs that have it loaded;
 *  `cause`        what it is for, for the counters (tlb.c);
 *  `tables_freed` page tables were unlinked too: never deferred to a lazy
 *                 CPU (LAZY CPUS above).
 * Call with the page-table lock held (so the caller stays on this CPU).
 */
static inline void tlb_invalidate_range(uintptr_t va, size_t pages, bool shared,
                                        const volatile uint64_t *active_cpus,
                                        enum tlb_cause cause, bool tables_freed)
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
        smp_tlb_shootdown(holders & ~me, va, pages, cause, tables_freed);
    else
        tlb_count(cause, 0, 0, 0, 0);
}

static inline void tlb_invalidate_page(uintptr_t va, bool shared,
                                       const volatile uint64_t *active_cpus,
                                       enum tlb_cause cause, bool tables_freed)
{
    tlb_invalidate_range(va, 1, shared, active_cpus, cause, tables_freed);
}

/* Everything on this CPU (used while setting up a CPU's tables). */
static inline void tlb_invalidate_everything(void)
{
    tlb_flush_local_everything();
}

#endif
