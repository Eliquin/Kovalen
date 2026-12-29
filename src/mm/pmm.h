/*
 * pmm.h - the Physical Memory Manager: hands out pages of RAM.
 *
 * Every other part of the kernel that needs memory (page tables, the heap,
 * thread stacks, disk buffers, the screen back buffer) ultimately gets it
 * from here, one or more 4 KiB pages at a time.
 *
 * All functions are safe to call from interrupt handlers and from several
 * CPUs at once: they use interrupt-safe spinlocks - one for the bitmap,
 * and one per CPU for its own cache of free single pages (pmm.c).
 */
#ifndef MM_PMM_H
#define MM_PMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/memory.h"

/* One area of RAM, as reported by the bootloader. */
struct pmm_region {
    phys_addr_t base;
    uint64_t    length;         /* in bytes */
    /*
     * false: free right away.
     * true:  RAM that is still in use during startup (the bootloader's
     *        data, page tables and stack). It is tracked from the start but
     *        only becomes free when pmm_reclaim() is called.
     */
    bool        reclaim_later;
};

struct pmm_stats {
    uint64_t total_pages;   /* pages the PMM manages (excluding its bitmap) */
    uint64_t free_pages;    /* pages available right now, `deferred_pages`
                             * included                                    */
    uint64_t deferred_pages;/* of those: frames of freed kernel blocks that
                             * wait for their batched TLB flush (vmm.c,
                             * "DEFERRED FREES"; at most a few MiB). An
                             * allocation that finds nothing else free
                             * forces that flush (pmm_set_deferred_flush) */
    uint64_t bitmap_pages;  /* pages used by the PMM's own bookkeeping      */
    uint64_t region_count;  /* number of separate usable RAM areas           */
    uint64_t lost_pages;    /* usable RAM we had to ignore (should be 0)     */
    uint64_t waiting_pages; /* "reclaim later" pages not yet reclaimed      */
    uint64_t peak_used_pages;   /* the most ever in use at the same time */
    uint64_t failed_requests;   /* allocations refused (out of memory, or
                                 * no free run long enough)             */
    uint64_t cpu_cached_pages;  /* of free_pages: in the CPUs' own caches
                                 * of single pages (pmm.c, PER-CPU PAGE
                                 * CACHES)                              */
    /* Those caches since the boot, all CPUs together (pmm.c, PER-CPU
     * PAGE CACHES): single-page allocations a CPU's cache served (hits)
     * or found empty (misses), and the batches it took from (refills) and
     * gave back to (drains) the shared bitmap. */
    uint64_t cpu_cache_hits;
    uint64_t cpu_cache_misses;
    uint64_t cpu_cache_refills;
    uint64_t cpu_cache_drains;
};

/*
 * Set up the PMM from the list of usable RAM regions. Must be called once,
 * before any other pmm_ function, on one CPU with nothing else running
 * (the statistics read `initialized` without the lock on that promise).
 * Panics if there's no usable memory or the list contradicts itself.
 *
 * Contract: every region must be reachable through the direct map
 * (phys_to_virt) - the bitmap is placed in one of them and written
 * through it. Limine's HHDM and our own (vmm_init maps every usable and
 * reclaimable region) both guarantee that.
 */
void pmm_init(const struct pmm_region *regions, size_t region_count);

/* ---------------------------------------------------------------------
 * The cleaned-up region list ("layout"), as pmm_init builds it. Public so
 * the tests can feed it impossible memory maps: pmm_init itself runs once.
 * ------------------------------------------------------------------- */
/* The bootloader's reclaimable memory sits between the files it loaded,
 * so the regions grow with the number of programs (64 overflowed at
 * about 55 files; 256 at 176, when TK10's C# test programs joined the
 * test image and one usable page was left out). As many as the boot side
 * keeps (BOOT_MAX_MEMORY_REGIONS), so this table is never the narrower
 * one: 24 KiB of static memory, and building it stays a few hundred
 * thousand steps at most, once, at boot. */
#define PMM_MAX_REGIONS 1024
/* The highest physical address x86-64 can ever have: 52 bits. Anything
 * above it in a memory map is nonsense and is ignored (counted as lost). */
#define PMM_PHYS_LIMIT  (1ull << 52)

struct pmm_layout_region {
    phys_addr_t base;           /* page aligned                          */
    phys_addr_t end;            /* page aligned, EXCLUSIVE               */
    bool        waiting;        /* "reclaim later" and not reclaimed yet */
};

struct pmm_layout {
    struct pmm_layout_region regions[PMM_MAX_REGIONS];
    size_t   count;             /* sorted by base, none touching the same kind */
    uint64_t lost_pages;        /* usable pages left out: too many regions,
                                 * or beyond PMM_PHYS_LIMIT              */
    /* Set if two regions of DIFFERENT kinds overlap (a broken map): */
    bool     conflict;
    struct pmm_layout_region conflict_a, conflict_b;
};

/*
 * Turn the bootloader's list into whole, sorted, merged pages: bases are
 * aligned UP and ends DOWN with overflow checks, empty and partial-page
 * regions vanish, touching regions of the same kind merge (also when the
 * table is full), and if there are still more than PMM_MAX_REGIONS, the
 * SMALLEST are left out (losing as little memory as possible). Returns
 * false if `conflict` was set.
 */
bool pmm_layout_build(const struct pmm_region *input, size_t input_count,
                      struct pmm_layout *out);

/* True when [first, end) lies wholly in regions of `l` that are not
 * waiting to be reclaimed; it may cross from one region into the next
 * where they touch. */
bool pmm_layout_covers(const struct pmm_layout *l, phys_addr_t first, phys_addr_t end);

/*
 * Walk the whole bitmap and compare it with the counters: the number of
 * free bits must equal free_pages, page 0, the bitmap's own pages and the
 * bits past the last page must be "used". Slow (reads every word): for
 * tests and debugging, not for every allocation. True if consistent;
 * otherwise false with a description in problem[size].
 */
bool pmm_check_consistency(char *problem, size_t size);

/*
 * Make all "reclaim later" regions free. Call this once the bootloader's
 * memory is no longer used (own page tables, own stack, boot info copied).
 * Returns the number of pages that became free.
 */
uint64_t pmm_reclaim(void);

/*
 * Allocate one page. Returns its physical address (always 4 KiB aligned),
 * or PHYS_NULL if memory is full. The content is NOT cleared.
 */
phys_addr_t pmm_alloc_page(void);

/* Like pmm_alloc_page(), but the page is filled with zeros. */
phys_addr_t pmm_alloc_page_zeroed(void);

/*
 * Allocate `count` pages that are next to each other in physical memory.
 * Needed for hardware that reads memory directly (DMA), e.g. disk
 * controllers, which don't understand virtual memory.
 * Returns PHYS_NULL if count is 0 or no free run is long enough.
 */
phys_addr_t pmm_alloc_pages(size_t count);

/* The same, but the whole run lies below the physical address `limit`
 * (for a device that reaches only low memory: DMA_32BIT). Even one page
 * comes from the bitmap, never a CPU's stash. PHYS_NULL if no such run
 * is free (K824). */
phys_addr_t pmm_alloc_pages_below(size_t count, phys_addr_t limit);

/* `count` pages (a power of two, 2 to 64) starting at a multiple of
 * `count` pages - 8 pages at a 32 KiB boundary - from the bitmap, with
 * the same retries as pmm_alloc_pages. For the kernel heap's medium slabs
 * (mm/kheap.c), found from any address inside by rounding it down.
 * Memory above 4 GiB first, from where the last run was found, holding
 * pmm_lock for a bounded stretch at a time (pmm.c, ALIGNED RUNS);
 * interrupts come in between stretches only if the caller has them on,
 * which the heap does not. */
phys_addr_t pmm_alloc_pages_aligned(size_t count);

/* Pages the bitmap covers: every page index is below this (fixed after
 * pmm_init). */
uint64_t pmm_page_limit(void);

/*
 * When memory is full, before an allocation fails, ask `handler` to give
 * back up to `pages` pages it keeps only as a cache (the page cache, debt
 * K91), then try once more. The handler is called with no lock of ours
 * held, from whatever context allocated: it must give up at once (return
 * 0) where it can't take its own locks (interrupts off, a spinlock held).
 * Returns how many pages it freed.
 */
typedef size_t (*pmm_shortage_handler)(size_t pages);
/* Returns the handler set before (tests put it back). */
pmm_shortage_handler pmm_set_shortage_handler(pmm_shortage_handler handler);

/*
 * DEFERRED PAGES (vmm.c, "DEFERRED FREES"). A freed kernel block's frames
 * may still be reachable through another CPU's stale TLB entry until a
 * batched flush; until then they stay allocated here, but are counted as
 * free in pmm_get_stats - they are free in every sense but "now", and an
 * allocation that finds no other page gets them by forcing the flush.
 * Counting them as free keeps "free pages before == free pages after"
 * exact for work that frees kernel blocks, whatever the flush's timing.
 *
 *   pmm_note_deferred(n)       n allocated pages are now held only until
 *                              a flush;
 *   pmm_free_deferred(f, n)    that flush has happened: free these n
 *                              frames (each one page, noted before), one
 *                              lock hold; panics like pmm_free_pages;
 *   pmm_set_deferred_flush(fn) before failing an allocation (and before
 *                              the shortage handler), call fn if pages
 *                              are deferred: it forces the flush where it
 *                              safely can (same rules as the shortage
 *                              handler) and returns the pages it freed.
 */
void pmm_note_deferred(size_t count);
/* n noted pages are in use again after all (never freed by a flush). */
void pmm_undo_deferred(size_t count);
void pmm_free_deferred(const phys_addr_t *frames, size_t count);
typedef size_t (*pmm_deferred_flush)(void);
void pmm_set_deferred_flush(pmm_deferred_flush flush);

/*
 * Give pages back. Freeing a page that isn't allocated (a "double free"),
 * isn't page aligned, or was never managed by the PMM is a kernel bug and
 * causes a panic - better than silently corrupting memory.
 */
void pmm_free_page(phys_addr_t page);
void pmm_free_pages(phys_addr_t first_page, size_t count);

/* Why a free would be rejected. pmm_check_free() lets tests check the
 * validation logic without triggering a panic. */
enum pmm_free_status {
    PMM_FREE_OK = 0,
    PMM_FREE_INVALID_COUNT,     /* count is 0, or the range overflows       */
    PMM_FREE_MISALIGNED,        /* address is not a multiple of 4096        */
    PMM_FREE_NOT_MANAGED,       /* not inside usable RAM we hand out        */
    PMM_FREE_NOT_ALLOCATED,     /* at least one page is already free        */
};
enum pmm_free_status pmm_check_free(phys_addr_t first_page, size_t count);
/* The same for one page, without the allocator's lock (the heap's kfree
 * asks it for every block). Exact for a page its caller owns; for any
 * other page an answer that may already be out of date. */
enum pmm_free_status pmm_check_free_page_unlocked(phys_addr_t page);

/*
 * Give the pages every CPU keeps for itself (pmm.c, PER-CPU PAGE CACHES)
 * back to the shared pool. The allocator does it on its own before it
 * refuses a request; tests use it to start from a known state.
 */
void pmm_drain_cpu_caches(void);
const char *pmm_free_status_name(enum pmm_free_status status);

/* Tests only (K827): `hook` runs inside pmm_check_consistency, with
 * everything locked, after the CPUs' stashes were looked at. NULL: none. */
void pmm_set_check_hook_for_tests(void (*hook)(void));

void pmm_get_stats(struct pmm_stats *stats);

/*
 * Free pages right now as pmm_get_stats counts them (the bitmap's, the
 * CPUs' stashes', the deferred ones), but read WITHOUT any lock: a
 * snapshot that may be a few pages off while other CPUs allocate. For the
 * admission checks on hot paths - a user page fault, a page-cache fill, a
 * commit - which were snapshots anyway; pmm_get_stats takes every stash
 * lock and pmm_lock with interrupts off, which serialised every CPU's
 * page faults (audit MM-5). Statistics and checks that need the exact
 * number keep pmm_get_stats.
 */
uint64_t pmm_free_pages_now(void);
/* Pages the allocator manages: set by pmm_init, grown once when the
 * boot-time regions are given back, never shrunk. Lock-free. */
uint64_t pmm_total_pages(void);

/*
 * The longest run of free pages right now: the largest block
 * pmm_alloc_pages could hand out in one piece. Next to free_pages it
 * shows FRAGMENTATION - 400 MiB free but at most 64 KiB in one piece
 * means many small holes. Scans the bitmap (whole free or used words at a
 * time: a few microseconds per GiB); for statistics, not for hot paths.
 * Pages in the CPUs' own caches count as used here (a request for a run
 * empties those caches before it fails, so it may find a little more).
 */
uint64_t pmm_largest_free_run(void);

/* For a test (audit MM-8): over the words around [first, first + pages),
 * the word-wise run searches agree with a plain bit-by-bit walk, for the
 * largest run and the first fit of each count. */
bool pmm_runs_agree_for_tests(phys_addr_t first, size_t pages, const uint64_t *counts,
                              size_t n);

/* For a test (K842): the aligned-run search (pmm.c, ALIGNED RUNS) over a
 * bitmap of the test's own of `words` words, high memory from word
 * `high_word` on, with the zones' hints in hints[2] (updated), `budget`
 * words per step (each step starts where the last stopped). The first
 * page of a free run of `count` pages at a multiple of `count`, or
 * UINT64_MAX. */
uint64_t pmm_aligned_search_for_tests(const uint64_t *map, uint64_t words, uint64_t high_word,
                                      uint64_t *hints, unsigned count, uint64_t budget);

#endif
