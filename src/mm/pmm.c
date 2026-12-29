/*
 * pmm.c - Physical Memory Manager.
 *
 * THE BITMAP
 * We need to remember, for every 4 KiB page of RAM, whether it is free or in
 * use. The most compact way is one BIT per page:
 *
 *     bit = 0  ->  page is free
 *     bit = 1  ->  page is in use (or doesn't exist / isn't usable RAM)
 *
 * 256 MiB of RAM = 65536 pages = 65536 bits = just 8 KiB of bookkeeping.
 * The bits are stored in an array of 64-bit words ("bitmap"), so page N is
 * bit (N % 64) of word (N / 64).
 *
 * WHERE DOES THE BITMAP LIVE?
 * Chicken-and-egg problem: we need memory to store the bitmap, but the
 * bitmap is what tells us which memory is free. Solution: before setting
 * anything up, pick a usable region big enough, put the bitmap at its
 * start, and mark those pages as "in use".
 *
 * SPEED
 *  - Finding a free page: we look at 64 pages at once. A word equal to
 *    0xFFFF...FFFF is completely full and is skipped in one step. In a
 *    word with a free page, the CPU instruction "tzcnt" (via the GCC
 *    built-in __builtin_ctzll, "count trailing zeros") finds the first
 *    free bit in one instruction.
 *  - We remember where the last free page was found ("search_hint"), so
 *    the next search usually succeeds immediately instead of walking past
 *    thousands of full words at the start of memory.
 *
 * SAFETY
 *  - Every free() is validated: alignment, range, and that every page was
 *    really allocated. Double frees are caught instead of silently handing
 *    the same page to two users later (one of the nastiest bug types).
 *  - Page 0 is never handed out, so PHYS_NULL (0) can mean "failed".
 *  - All bitmap access happens under an interrupt-safe spinlock.
 *
 * PER-CPU PAGE CACHES (PLAN.md K356)
 * With one lock for the whole bitmap, four CPUs taking single pages spent
 * most of their time waiting for each other (QEMU, 4 CPUs: 4.6 million
 * pages a second from one thread, 2.2 million from four). So each CPU
 * keeps a small stash of free single pages (Linux's per-CPU page lists do
 * the same): pmm_alloc_page and pmm_free_page use only the CPU's own
 * stash, under its own lock, which no other CPU takes in the normal case.
 * The stash is filled from the bitmap and emptied into it PCP_BATCH pages
 * at a time, under pmm_lock - one global lock round trip per batch
 * instead of per page. Runs (pmm_alloc_pages/pmm_free_pages of more than
 * one page) still go to the bitmap directly.
 *
 *  - A page in a stash is "used" in the bitmap, and marked in a second
 *    bitmap, `cached_map`. The free checks treat it as free: freeing it
 *    again is a double free (PMM_FREE_NOT_ALLOCATED), even though the
 *    page is still taken in the main bitmap. The marks change only with
 *    atomic read-modify-write operations, so a double free of the same
 *    page on two CPUs at once is still caught (see free_page_cached).
 *  - free_pages counts the bitmap's free pages; a stash's pages count as
 *    free in the statistics (pmm_get_stats adds them up), so the numbers
 *    tests compare stay exact whatever the stashes hold.
 *  - Running out: when the bitmap has no free page, every CPU's stash is
 *    emptied into it before an allocation fails (pmm_drain_cpu_caches),
 *    and a run that doesn't fit is retried after the same.
 *  - Locks: a stash's lock is taken with interrupts off (allocations from
 *    interrupt handlers stay safe) and always BEFORE pmm_lock; the
 *    statistics and the consistency check take every stash's lock in CPU
 *    order, then pmm_lock, so they see the stashes and the bitmap at one
 *    moment.
 *  - The stashes are static arrays indexed by CPU number: usable as soon
 *    as the CPU has its per-CPU data (its GS base, set before it takes any
 *    lock), on the boot CPU from the first allocation on.
 *  - Counters (G1b), to check the stash sizes with numbers: per stash,
 *    under its lock (no atomics, no shared line), summed by
 *    pmm_get_stats - single-page allocations served from the stash
 *    (hits) or that found it empty (misses), batches taken from the
 *    bitmap (refills) and given back to it (drains: a full stash on a
 *    free, or one emptied by pmm_drain_cpu_caches).
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/pmm.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"

/* Usable regions, after cleanup (pmm_layout_build): page aligned, sorted,
 * non-overlapping. `end` is EXCLUSIVE (the first byte after the region). */
static struct pmm_layout layout;

static uint64_t *bitmap;        /* virtual address of the bitmap           */
static uint64_t *cached_map;    /* 1 bit per page: in a CPU's stash. Right
                                 * after `bitmap`, in the same pages; only
                                 * changed with atomic operations         */
static uint64_t  bitmap_words;  /* number of 64-bit words in each map      */
static uint64_t  page_count;    /* pages covered by the bitmap             */
static phys_addr_t bitmap_phys; /* physical location of the bitmap         */
static uint64_t  bitmap_pages;  /* pages both maps occupy                  */

static uint64_t  total_pages;   /* pages we hand out (excl. bitmap, page 0)*/
static uint64_t  free_pages;
/* Allocated, but counted as free in the stats: frames of freed kernel
 * blocks waiting for their batched TLB flush (pmm.h, DEFERRED PAGES).
 * Written under pmm_lock (atomic stores: relieve_shortage peeks without
 * it). */
static uint64_t  deferred_pages;
/* For the statistics (`mem`, crash reports): the most pages ever in use
 * at once since the boot, and how many requests could not be met. Both
 * under pmm_lock. (Counted as used pages, not as a low point of
 * free_pages: reclaiming the bootloader's memory raises the total.) */
static uint64_t  peak_used_pages;
static uint64_t  failed_requests;

/* After free_pages went down: remember a new peak. */
static inline void note_low_water(void)
{
    uint64_t used = total_pages - free_pages;
    if (used > peak_used_pages)
        peak_used_pages = used;
}
static uint64_t  lost_pages;    /* usable but ignored (pmm_layout_build)   */
static uint64_t  waiting_pages; /* "reclaim later" pages not yet reclaimed */
static uint64_t  search_hint;   /* word index where the next search starts */

static bool initialized;
static struct spinlock pmm_lock = SPINLOCK_INIT("pmm");

#define WORD_FULL (~0ull)

/*
 * One CPU's stash of free single pages (PER-CPU PAGE CACHES above).
 * PCP_PAGES at most (256 KiB a CPU); when it is empty PCP_BATCH pages come
 * from the bitmap, when it is full PCP_BATCH go back - half, so a CPU that
 * alternates between taking and giving at the edge doesn't go to the
 * bitmap every time. Own cache line: the CPUs don't share one.
 */
#define PCP_PAGES 64
#define PCP_BATCH 32
struct pcp {
    struct spinlock lock;
    uint32_t        count;
    /* The counters (above), under `lock`. */
    uint64_t        hits, misses, refills, drains;
    phys_addr_t     pages[PCP_PAGES];
} __attribute__((aligned(64)));
static struct pcp pcps[MAX_CPUS];

/* ------------------------------------------------------- bitmap helpers -- */

static inline bool page_is_used(uint64_t page)
{
    return (bitmap[page / 64] >> (page % 64)) & 1;
}

/* The same, read once and whole: for the checks made without pmm_lock,
 * while another CPU may change other bits of the word. */
static inline bool page_is_used_unlocked(uint64_t page)
{
    return (__atomic_load_n(&bitmap[page / 64], __ATOMIC_SEQ_CST) >> (page % 64)) & 1;
}

static inline bool page_is_cached(uint64_t page)
{
    return (__atomic_load_n(&cached_map[page / 64], __ATOMIC_SEQ_CST) >> (page % 64)) & 1;
}

/* Set or clear a page's "in a stash" mark; returns whether it was set
 * before. Atomic: other CPUs change other bits of the word without
 * pmm_lock (SEQ_CST: also a full barrier, see free_page_cached). */
static inline bool cached_mark(uint64_t page, bool set)
{
    uint64_t bit = 1ull << (page % 64);
    uint64_t old = set ? __atomic_fetch_or(&cached_map[page / 64], bit, __ATOMIC_SEQ_CST)
                       : __atomic_fetch_and(&cached_map[page / 64], ~bit, __ATOMIC_SEQ_CST);
    return (old & bit) != 0;
}

/* Mark `count` pages starting at `first` as used (true) or free (false).
 * Whole aligned words are written in one go, which is 64x faster. */
static void mark_pages(uint64_t first, uint64_t count, bool used)
{
    uint64_t page = first;
    uint64_t end = first + count;

    while (page < end) {
        if (page % 64 == 0 && end - page >= 64) {
            bitmap[page / 64] = used ? WORD_FULL : 0;
            page += 64;
            continue;
        }
        uint64_t bit = 1ull << (page % 64);
        if (used)
            bitmap[page / 64] |= bit;
        else
            bitmap[page / 64] &= ~bit;
        page++;
    }
}

/* ---------------------------------------------------------------- init -- */

/*
 * value rounded UP to a multiple of `alignment` (a power of two), without
 * wrapping around: false if the result would not fit in 64 bits. (The
 * ALIGN_UP macro adds alignment-1 first, which wraps for values near
 * 2^64 - harmless for sane memory maps, but this code must not rely on
 * the map being sane.)
 */
static bool align_up_checked(uint64_t value, uint64_t alignment, uint64_t *result)
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0)
        return false;
    uint64_t remainder = value & (alignment - 1);
    uint64_t adjustment = remainder != 0 ? alignment - remainder : 0;
    if (value > UINT64_MAX - adjustment)
        return false;
    *result = value + adjustment;
    return true;
}

static uint64_t region_pages(const struct pmm_layout_region *r)
{
    return (r->end - r->base) / PAGE_SIZE;
}

/*
 * Sort-insert one clean region into work[0..*count) (room for one more
 * than the limit), then merge touching regions of the same kind. Regions
 * of DIFFERENT kinds (free now vs. reclaim later) are kept apart, so
 * pmm_reclaim() knows exactly what to free; overlapping ones mean a broken
 * memory map: we can't know which is right, and guessing could hand out
 * memory that is in use.
 */
static void insert_and_merge(struct pmm_layout_region *work, size_t *count,
                             struct pmm_layout_region add, struct pmm_layout *out)
{
    size_t i = *count;
    while (i > 0 && work[i - 1].base > add.base) {
        work[i] = work[i - 1];
        i--;
    }
    work[i] = add;
    (*count)++;

    size_t kept = 0;
    for (size_t j = 1; j < *count; j++) {
        struct pmm_layout_region *prev = &work[kept];
        if (work[j].base < prev->end && work[j].waiting != prev->waiting && !out->conflict) {
            out->conflict = true;
            out->conflict_a = *prev;
            out->conflict_b = work[j];
        }
        if (work[j].base <= prev->end && work[j].waiting == prev->waiting) {
            if (work[j].end > prev->end)
                prev->end = work[j].end;
        } else {
            work[++kept] = work[j];
        }
    }
    *count = kept + 1;
}

bool pmm_layout_build(const struct pmm_region *input, size_t input_count,
                      struct pmm_layout *out)
{
    memset(out, 0, sizeof *out);
    /* One slot more than the limit: a new region is always inserted and
     * merged FIRST, so one that merges into a neighbour never costs a
     * slot - only a true surplus is dropped. Static: 6 KiB is too much
     * for a thread's stack (only pmm_init and the tests call this, one at
     * a time). */
    static struct pmm_layout_region work[PMM_MAX_REGIONS + 1];
    size_t count = 0;

    for (size_t i = 0; i < input_count; i++) {
        if (input[i].length == 0)
            continue;
        /* Clamp the end to what fits in 64 bits, then to what x86-64 can
         * address at all. */
        uint64_t raw_end = input[i].length > UINT64_MAX - input[i].base
                               ? UINT64_MAX : input[i].base + input[i].length;
        uint64_t base;
        if (!align_up_checked(input[i].base, PAGE_SIZE, &base) || base >= PMM_PHYS_LIMIT) {
            if (!input[i].reclaim_later)
                out->lost_pages += input[i].length / PAGE_SIZE;
            continue;
        }
        if (raw_end > PMM_PHYS_LIMIT) {
            if (!input[i].reclaim_later)
                out->lost_pages += (raw_end - PMM_PHYS_LIMIT) / PAGE_SIZE;
            raw_end = PMM_PHYS_LIMIT;
        }
        uint64_t end = ALIGN_DOWN(raw_end, PAGE_SIZE);
        if (end <= base)
            continue;               /* less than one whole page */

        struct pmm_layout_region add = { base, end, input[i].reclaim_later };
        insert_and_merge(work, &count, add, out);

        /* Still one too many: leave out the smallest region. We don't
         * fail (VMware reports ~10 regions; QEMU's test image over 256 since TK10): that memory is
         * simply not used, and the statistics say so. */
        if (count > PMM_MAX_REGIONS) {
            size_t smallest = 0;
            for (size_t j = 1; j < count; j++)
                if (region_pages(&work[j]) < region_pages(&work[smallest]))
                    smallest = j;
            if (!work[smallest].waiting)
                out->lost_pages += region_pages(&work[smallest]);
            for (size_t j = smallest; j + 1 < count; j++)
                work[j] = work[j + 1];
            count--;
        }
    }
    memcpy(out->regions, work, count * sizeof work[0]);
    out->count = count;
    return !out->conflict;
}

void pmm_init(const struct pmm_region *input, size_t input_count)
{
    KASSERT(!initialized);

    if (input == NULL && input_count != 0)
        panic("pmm: no memory map (NULL with %lu entries)", (uint64_t)input_count);

    /* 1. Clean up the regions: only whole pages, sorted, merged. The
     * boot side has already cut overlapping entries of different types
     * back (boot_memory_map_trim, K882), so a conflict here is a kernel
     * bug, not a firmware's broken map. */
    if (!pmm_layout_build(input, input_count, &layout))
        panic("pmm: memory map has overlapping regions of different types "
              "(0x%lx-0x%lx and 0x%lx-0x%lx)",
              layout.conflict_a.base, layout.conflict_a.end,
              layout.conflict_b.base, layout.conflict_b.end);
    lost_pages = layout.lost_pages;
    if (layout.count == 0)
        panic("pmm: the bootloader reported no usable memory");
    /* (Whether any of it is free right now is checked in step 4.) */

    /* 2. How big must the bitmap be? One bit per page up to the highest
     *    usable address. (Holes in between cost a few bits; that's fine.) */
    page_count = layout.regions[layout.count - 1].end / PAGE_SIZE;
    bitmap_words = (page_count + 63) / 64;
    /* Two maps of that size: "used" and "in a CPU's stash". */
    bitmap_pages = ALIGN_UP(2 * bitmap_words * sizeof(uint64_t), PAGE_SIZE) / PAGE_SIZE;

    /* 3. Find a place for it: the first FREE region big enough. Never use
     *    physical page 0 (see PHYS_NULL in memory.h). */
    bitmap_phys = PHYS_NULL;
    for (size_t i = 0; i < layout.count; i++) {
        if (layout.regions[i].waiting)
            continue;
        phys_addr_t start = layout.regions[i].base < PAGE_SIZE ? PAGE_SIZE
                                                               : layout.regions[i].base;
        if (start < layout.regions[i].end &&
            (layout.regions[i].end - start) / PAGE_SIZE >= bitmap_pages) {
            bitmap_phys = start;
            break;
        }
    }
    if (bitmap_phys == PHYS_NULL)
        panic("pmm: no region is large enough for the %lu-page bitmap", bitmap_pages);
    bitmap = phys_to_virt(bitmap_phys);

    /* 4. Start with EVERYTHING marked used, then free only what is usable.
     *    Anything we forget about stays "used" - the safe default. */
    memset(bitmap, 0xFF, bitmap_words * sizeof(uint64_t));
    cached_map = bitmap + bitmap_words;
    memset(cached_map, 0, bitmap_words * sizeof(uint64_t));
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        pcps[i].lock = (struct spinlock)SPINLOCK_INIT("pmm cpu cache");
        pcps[i].count = 0;
    }

    uint64_t usable_pages = 0;
    for (size_t i = 0; i < layout.count; i++) {
        uint64_t first = layout.regions[i].base / PAGE_SIZE;
        uint64_t count = (layout.regions[i].end - layout.regions[i].base) / PAGE_SIZE;
        if (layout.regions[i].waiting) {
            /* Stays "used" until pmm_reclaim() - which never frees page 0
             * (PHYS_NULL), so it isn't counted as waiting either. */
            waiting_pages += first == 0 ? count - 1 : count;
            continue;
        }
        mark_pages(first, count, false);
        usable_pages += count;
    }
    if (usable_pages == 0)
        panic("pmm: the bootloader reported no usable memory");

    /* 5. Reserve the bitmap's own pages and page 0. */
    mark_pages(bitmap_phys / PAGE_SIZE, bitmap_pages, true);
    uint64_t reserved = bitmap_pages;
    if (layout.regions[0].base == 0 && !layout.regions[0].waiting) {
        mark_pages(0, 1, true);
        reserved++;
    }

    total_pages = usable_pages - reserved;
    free_pages = total_pages;
    search_hint = 0;
    initialized = true;
}

uint64_t pmm_reclaim(void)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    uint64_t reclaimed = 0;
    for (size_t i = 0; i < layout.count; i++) {
        if (!layout.regions[i].waiting)
            continue;
        phys_addr_t base = layout.regions[i].base;
        /* Page 0 is never handed out (see PHYS_NULL). */
        if (base == 0)
            base = PAGE_SIZE;
        if (base < layout.regions[i].end) {
            uint64_t count = (layout.regions[i].end - base) / PAGE_SIZE;
            mark_pages(base / PAGE_SIZE, count, false);
            reclaimed += count;
        }
        /* Atomic: the free checks made without pmm_lock read it
         * (page_status_unlocked). */
        __atomic_store_n(&layout.regions[i].waiting, false, __ATOMIC_RELEASE);
    }
    /* Atomic: pmm_total_pages reads it without the lock. */
    __atomic_store_n(&total_pages, total_pages + reclaimed, __ATOMIC_RELAXED);
    free_pages += reclaimed;
    waiting_pages = 0;

    spin_unlock_irqrestore(&pmm_lock, flags);
    return reclaimed;
}

/* ---------------------------------------------------------- allocation -- */

/* Pages to ask the shortage handler for beyond what a request needs, so
 * the next allocations don't each come back to it. */
#define SHORTAGE_BATCH 32

static pmm_shortage_handler shortage_handler;
static pmm_deferred_flush deferred_flush;

pmm_shortage_handler pmm_set_shortage_handler(pmm_shortage_handler handler)
{
    return __atomic_exchange_n(&shortage_handler, handler, __ATOMIC_ACQ_REL);
}

void pmm_set_deferred_flush(pmm_deferred_flush flush)
{
    __atomic_store_n(&deferred_flush, flush, __ATOMIC_RELEASE);
}

/* Memory is full: could the deferred frames (pmm.h) or the handler give
 * some back? The deferred ones first: they are free already in all but
 * name, while the handler drops cached file data. */
static bool relieve_shortage(size_t pages)
{
    pmm_deferred_flush flush = __atomic_load_n(&deferred_flush, __ATOMIC_ACQUIRE);
    if (flush != NULL && __atomic_load_n(&deferred_pages, __ATOMIC_RELAXED) > 0 &&
        flush() > 0)
        return true;
    pmm_shortage_handler handler = __atomic_load_n(&shortage_handler, __ATOMIC_ACQUIRE);
    return handler != NULL && handler(pages + SHORTAGE_BATCH) > 0;
}

/*
 * Take one free page from the bitmap (page number). The caller holds
 * pmm_lock and has checked free_pages > 0.
 */
static uint64_t take_page_locked(void)
{
    /* Look at every word once, starting at the hint and wrapping around. */
    uint64_t word = search_hint;
    for (uint64_t checked = 0; checked < bitmap_words; checked++) {
        if (bitmap[word] != WORD_FULL) {
            /* ~word has a 1 where the page is free; ctz finds the lowest. */
            uint64_t bit = (uint64_t)__builtin_ctzll(~bitmap[word]);
            uint64_t page = word * 64 + bit;

            /* Bits past page_count are always 1 (set in pmm_init), so a
             * free bit must be a real page. Check anyway: cheap insurance. */
            KASSERT(page < page_count);

            bitmap[word] |= 1ull << bit;
            free_pages--;
            search_hint = word;
            return page;
        }
        if (++word == bitmap_words)
            word = 0;
    }

    /* free_pages said there was a free page, but the bitmap has none:
     * our bookkeeping is corrupted. Stop before anything worse happens. */
    panic("pmm: free page counter (%lu) disagrees with the bitmap", free_pages);
}

/* One page straight from the bitmap, past the stashes: used once they
 * are empty (pmm_alloc_page), so it also counts the refusals. */
static phys_addr_t alloc_page_once(void)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    if (free_pages == 0) {
        failed_requests++;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }
    uint64_t page = take_page_locked();
    note_low_water();
    spin_unlock_irqrestore(&pmm_lock, flags);
    return page * PAGE_SIZE;
}

/*
 * Fill an empty stash with up to PCP_BATCH pages from the bitmap. The
 * caller holds the stash's lock (interrupts off). The pages stay "used"
 * in the bitmap and get their stash mark; for the peak, they count as in
 * use from here on (an over-estimate by at most the stashes' pages).
 */
static void pcp_refill(struct pcp *c)
{
    spin_lock(&pmm_lock);
    uint32_t want = free_pages < PCP_BATCH ? (uint32_t)free_pages : PCP_BATCH;
    for (uint32_t i = 0; i < want; i++) {
        uint64_t page = take_page_locked();
        /* A page free in the bitmap can't be in a stash: if it is
         * marked, a free of it raced with this (a double free) or the
         * marks are damaged. */
        if (cached_mark(page, true)) {
            spin_unlock(&pmm_lock);
            panic("pmm: page 0x%lx is free in the bitmap but marked as in a CPU's "
                  "cache (double free?)", page * PAGE_SIZE);
        }
        c->pages[c->count++] = page * PAGE_SIZE;
    }
    if (want > 0) {
        note_low_water();
        c->refills++;
    }
    spin_unlock(&pmm_lock);
}

/* Give the stash's last `n` pages back to the bitmap. The caller holds
 * the stash's lock and pmm_lock. */
static void pcp_drain_locked(struct pcp *c, uint32_t n)
{
    KASSERT(n <= c->count);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t page = c->pages[--c->count] / PAGE_SIZE;
        /* "used" off first, then the mark: a free of this page racing
         * with us sees one or the other (free_page_cached). */
        bitmap[page / 64] &= ~(1ull << (page % 64));
        if (!cached_mark(page, false))
            panic("pmm: page 0x%lx in a CPU's cache had lost its mark (damaged cache)",
                  page * PAGE_SIZE);
        free_pages++;
        if (page / 64 < search_hint)
            search_hint = page / 64;
    }
}

void pmm_drain_cpu_caches(void)
{
    if (!initialized)
        return;
    uint32_t cpus = cpu_count();
    for (uint32_t i = 0; i < cpus; i++) {
        struct pcp *c = &pcps[i];
        /* A plain look first: an empty stash needs no locks. (A page put
         * into it just after the look stays there; the caller only asks
         * for what the stashes held when it ran out.) */
        if (__atomic_load_n(&c->count, __ATOMIC_RELAXED) == 0)
            continue;
        uint64_t flags = spin_lock_irqsave(&c->lock);
        spin_lock(&pmm_lock);
        if (c->count > 0)
            c->drains++;
        pcp_drain_locked(c, c->count);
        spin_unlock(&pmm_lock);
        spin_unlock_irqrestore(&c->lock, flags);
    }
}

phys_addr_t pmm_alloc_page(void)
{
    KASSERT(initialized);
    /* Interrupts off BEFORE asking which CPU this is: from here on the
     * thread can't move to another one. */
    uint64_t flags = irq_save();
    struct pcp *c = &pcps[this_cpu_index()];
    spin_lock(&c->lock);
    if (c->count == 0) {
        c->misses++;
        pcp_refill(c);
    } else {
        c->hits++;
    }
    if (c->count > 0) {
        phys_addr_t page = c->pages[--c->count];
        if (!cached_mark(page / PAGE_SIZE, false)) {
            spin_unlock_irqrestore(&c->lock, flags);
            panic("pmm: page 0x%lx in this CPU's cache had lost its mark (damaged cache)",
                  page);
        }
        spin_unlock_irqrestore(&c->lock, flags);
        return page;
    }
    spin_unlock_irqrestore(&c->lock, flags);

    /* The bitmap is empty - but other CPUs' stashes may hold pages. */
    pmm_drain_cpu_caches();
    phys_addr_t page = alloc_page_once();
    if (page == PHYS_NULL && relieve_shortage(1))
        page = alloc_page_once();
    return page;
}

phys_addr_t pmm_alloc_page_zeroed(void)
{
    phys_addr_t page = pmm_alloc_page();
    if (page != PHYS_NULL)
        memset(phys_to_virt(page), 0, PAGE_SIZE);
    return page;
}

static phys_addr_t alloc_pages_once(size_t count, bool count_failure, uint64_t to);

/*
 * Pages below `limit` (a physical address; K824): first fit in the bitmap
 * below it, never from a CPU's stash (a stashed page can be anywhere), with
 * the same retries as pmm_alloc_pages. For devices that reach only low
 * memory (a 32-bit DMA engine).
 */
phys_addr_t pmm_alloc_pages_below(size_t count, phys_addr_t limit)
{
    KASSERT(initialized);
    uint64_t to = limit / PAGE_SIZE;    /* any page below; the last bitmap word in
                                         * part (K855: it once rounded down to a
                                         * whole word, losing up to 63 pages) */
    if (to > page_count)
        to = page_count;
    if (count == 0 || count > to)
        return PHYS_NULL;
    phys_addr_t first = alloc_pages_once(count, false, to);
    if (first == PHYS_NULL) {
        pmm_drain_cpu_caches();
        first = alloc_pages_once(count, true, to);
    }
    if (first == PHYS_NULL && relieve_shortage(count))
        first = alloc_pages_once(count, true, to);
    KASSERT(first == PHYS_NULL || first + count * PAGE_SIZE <= limit);
    return first;
}

/*
 * ALIGNED RUNS (K838, K842): `count` pages (a power of two, 2-64) at a
 * multiple of `count` - the heap's medium slabs, 8 pages at 32 KiB. Such a
 * run is an all-free field of one bitmap word, found without looking at
 * each field (aligned_field). Where the search looks:
 *  - HIGH MEMORY FIRST: memory above 4 GiB, then below. Long-lived slabs
 *    don't settle where 32-bit DMA engines need room (pmm_alloc_pages_below).
 *  - FROM A HINT per zone: the word of the last run found there, around to
 *    the start. A first fit from word 0 walked every full word of low
 *    memory at every slab made.
 *  - AT MOST ALIGNED_CHUNK_WORDS words per hold of pmm_lock, then the
 *    lock is let go and taken again: other CPUs waiting for pmm_lock get
 *    in between chunks, and a caller that has interrupts on gets them
 *    back there too (the audit's MM-8 pattern). The heap, the one caller
 *    today, calls with interrupts already off (its per-CPU cache lock,
 *    kheap.c cache_refill -> slab_create), so for it the whole search is
 *    one stretch with interrupts off: a search that finds nothing on a
 *    16 GiB machine's bitmap measured 1.0 ms (p50; 1.25 ms
 *    at most; mm.pmm/aligned_8_search_miss_16gib, QEMU TCG); letting the heap refill with
 *    interrupts on is K912. The zone's range and starting word are
 *    fixed when its search begins, so a word is looked at once even if
 *    the hint moves meanwhile; a run freed behind the search is missed,
 *    as a run freed after any search is.
 * aligned_step is the whole search, without the lock: the allocator calls
 * it under pmm_lock, the tests on bitmaps of their own.
 */
#define ALIGNED_HIGH_WORD   (0x100000000ull / PAGE_SIZE / 64)   /* 4 GiB */
#define ALIGNED_CHUNK_WORDS 256     /* 16,384 pages looked at per lock hold */

static uint64_t aligned_hints[2];   /* pmm_lock: [0] high memory, [1] low */

/* The first all-free field of `count` bits (2-64, a power of two) at a
 * multiple of `count` in `word` (a set bit is a used page): its first bit,
 * or 64 if none. After the folds, bit i of `free` says bits i..i+count-1
 * are all free (the zeros shifted in at the top count as used, so no field
 * runs off the word); then only the field starts are kept. */
static inline unsigned aligned_field(uint64_t word, unsigned count)
{
    uint64_t free = ~word;
    for (unsigned width = 1; width < count; width <<= 1)
        free &= free >> width;
    uint64_t field = count == 64 ? ~0ull : (1ull << count) - 1;
    free &= ~0ull / field;          /* bits 0, count, 2 * count, ... */
    return free != 0 ? (unsigned)__builtin_ctzll(free) : 64;
}

struct aligned_search {
    int      zone;                  /* 0 high memory, 1 low, 2 finished   */
    bool     begun;                 /* this zone's range is fixed         */
    uint64_t lo, hi, start;         /* its words [lo, hi), the first look */
    uint64_t done;                  /* words of it looked at so far       */
};

/*
 * Go on with search `s` (zeroed to begin) over map[0, words) for at most
 * `budget` words. True when it is over: *page is the run's first page,
 * hints[] updated, or UINT64_MAX (none anywhere). False: the budget ran
 * out; call again (the map may have changed in between).
 */
static bool aligned_step(struct aligned_search *s, const uint64_t *map, uint64_t words,
                         uint64_t high_word, uint64_t *hints, unsigned count,
                         uint64_t budget, uint64_t *page)
{
    while (s->zone < 2) {
        if (!s->begun) {
            uint64_t split = high_word < words ? high_word : words;
            s->lo = s->zone == 0 ? split : 0;
            s->hi = s->zone == 0 ? words : split;
            uint64_t hint = hints[s->zone];
            s->start = hint >= s->lo && hint < s->hi ? hint : s->lo;
            s->done = 0;
            s->begun = true;
        }
        uint64_t span = s->hi - s->lo;
        while (s->done < span) {
            if (budget == 0)
                return false;
            budget--;
            uint64_t w = s->start + s->done++;
            if (w >= s->hi)
                w -= span;              /* around to the zone's start */
            if (map[w] == WORD_FULL)
                continue;
            unsigned bit = aligned_field(map[w], count);
            if (bit < 64) {
                hints[s->zone] = w;
                *page = w * 64 + bit;
                return true;
            }
        }
        s->zone++;
        s->begun = false;
    }
    *page = UINT64_MAX;
    return true;
}

uint64_t pmm_aligned_search_for_tests(const uint64_t *map, uint64_t words, uint64_t high_word,
                                      uint64_t *hints, unsigned count, uint64_t budget)
{
    struct aligned_search s = { 0 };
    uint64_t page = UINT64_MAX;
    if (budget == 0)
        return UINT64_MAX;
    while (!aligned_step(&s, map, words, high_word, hints, count, budget, &page))
        ;
    return page;
}

static phys_addr_t alloc_aligned_once(size_t count, bool count_failure)
{
    struct aligned_search s = { 0 };
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&pmm_lock);
        uint64_t first = UINT64_MAX;
        bool over = count > free_pages ||
                    aligned_step(&s, bitmap, ALIGN_UP(page_count, 64) / 64, ALIGNED_HIGH_WORD,
                                 aligned_hints, (unsigned)count, ALIGNED_CHUNK_WORDS, &first);
        if (over && first != UINT64_MAX) {
            mark_pages(first, count, true);     /* bits past page_count are set */
            free_pages -= count;
            note_low_water();
            spin_unlock_irqrestore(&pmm_lock, flags);
            return first * PAGE_SIZE;
        }
        if (over)
            failed_requests += count_failure;
        spin_unlock_irqrestore(&pmm_lock, flags);
        if (over)
            return PHYS_NULL;
        /* Interrupts may come in here, between two chunks. */
    }
}

phys_addr_t pmm_alloc_pages_aligned(size_t count)
{
    KASSERT(initialized);
    if (count < 2 || count > 64 || (count & (count - 1)) != 0)
        return PHYS_NULL;
    phys_addr_t first = alloc_aligned_once(count, false);
    if (first == PHYS_NULL) {
        pmm_drain_cpu_caches();
        first = alloc_aligned_once(count, true);
    }
    if (first == PHYS_NULL && relieve_shortage(count))
        first = alloc_aligned_once(count, true);
    KASSERT(first % (count * PAGE_SIZE) == 0);
    return first;
}

uint64_t pmm_page_limit(void)
{
    return page_count;
}

phys_addr_t pmm_alloc_pages(size_t count)
{
    KASSERT(initialized);
    if (count == 0)
        return PHYS_NULL;
    if (count == 1)
        return pmm_alloc_page();
    /* The first try doesn't count as a refusal: the same request may
     * still be met once the stashes are emptied. */
    phys_addr_t first = alloc_pages_once(count, false, page_count);
    if (first == PHYS_NULL) {
        /* Pages in the CPUs' stashes may be what is missing - in number,
         * or the ones that would join two free stretches into a run. */
        pmm_drain_cpu_caches();
        first = alloc_pages_once(count, true, page_count);
    }
    if (first == PHYS_NULL && relieve_shortage(count))
        first = alloc_pages_once(count, true, page_count);
    return first;
}

/*
 * The free runs inside one bitmap word that is neither all used nor all
 * free (a set bit is a used page), in address order, without looking at
 * each bit (audit MM-8: the scans that went bit by bit with interrupts
 * off cost up to 64 steps per word of a fragmented bitmap). Each run is
 * (first bit, length); `low` is the run that starts at bit 0 (it joins
 * the run carried from the words before), `high` the one that ends at
 * bit 63 (it is carried into the next word); the others lie between.
 * The caller handles the all-used and all-free words itself.
 */
struct word_runs {
    unsigned low;               /* free bits at the bottom (0-63)            */
    unsigned high;              /* free bits at the top (0-63)               */
    uint64_t middle;            /* the free bits between the two, as a mask  */
};

static inline struct word_runs word_runs(uint64_t word)
{
    struct word_runs r;
    KASSERT(word != 0);         /* all free: the caller's case (ctz of 0 is undefined) */
    r.low = (unsigned)__builtin_ctzll(word);
    r.high = (unsigned)__builtin_clzll(word);
    uint64_t free = ~word;
    /* Take the low and high runs out of the free mask (each < 64 bits:
     * the word has a used bit). */
    free &= ~((1ull << r.low) - 1);
    if (r.high > 0)
        free &= ~(~0ull << (64 - r.high));
    r.middle = free;
    return r;
}

/* The next run of `middle` (non-zero): its first bit and its length; the
 * run is taken out of *middle. A middle run never reaches bit 63. */
static inline unsigned next_middle_run(uint64_t *middle, unsigned *length)
{
    unsigned first = (unsigned)__builtin_ctzll(*middle);
    uint64_t rest = ~(*middle >> first);                  /* != 0: bit 63 used */
    *length = (unsigned)__builtin_ctzll(rest);
    *middle &= ~(((1ull << *length) - 1) << first);
    return first;
}

/*
 * The first run of `count` free pages (first fit), as a page index, or
 * UINT64_MAX. Whole words are taken in one step - all used, all free -
 * and a mixed word by its runs (word_runs): with interrupts off, on a
 * 16 GiB machine that is at most 65536 words instead of 4 million bits.
 * The bits past page_count are always set, so every word is whole.
 * [from, to): `from` a multiple of 64, `to` any page count (a partial
 * last word is masked at `to`, K855): the whole bitmap, a limit, or a
 * test's block. Caller holds pmm_lock.
 */
static uint64_t first_fit_locked(uint64_t count, uint64_t from, uint64_t to)
{
    uint64_t run_start = 0, run_length = 0;
    for (uint64_t page = from; page < to; page += 64) {
        uint64_t word = bitmap[page / 64];
        if (to - page < 64)                     /* the last word, in part:  */
            word |= ~0ull << (to - page);       /* pages from `to` on count */
                                                /* as taken (K855)          */
        if (word == WORD_FULL) {                /* breaks any run */
            run_length = 0;
            continue;
        }
        if (word == 0) {                        /* adds 64 to the run */
            if (run_length == 0)
                run_start = page;
            if (count - run_length <= 64)
                return run_start;
            run_length += 64;
            continue;
        }
        /* A mixed word: its free runs, lowest first. */
        struct word_runs r = word_runs(word);
        if (r.low > 0 && run_length == 0)
            run_start = page;
        run_length += r.low;
        if (run_length >= count)
            return run_start;
        while (r.middle != 0) {
            unsigned length;
            unsigned first = next_middle_run(&r.middle, &length);
            if (length >= count)
                return page + first;
        }
        run_length = r.high;
        run_start = page + 64 - r.high;
        if (run_length >= count)
            return run_start;
    }
    return UINT64_MAX;
}

/* The longest run of free pages in [from, to), the same way. Caller
 * holds pmm_lock. */
static uint64_t largest_run_locked(uint64_t from, uint64_t to)
{
    uint64_t best = 0, run = 0;
    for (uint64_t page = from; page < to; page += 64) {
        uint64_t word = bitmap[page / 64];
        if (word == WORD_FULL) {
            run = 0;
            continue;
        }
        if (word == 0) {
            run += 64;
            if (run > best)
                best = run;
            continue;
        }
        struct word_runs r = word_runs(word);
        run += r.low;
        if (run > best)
            best = run;
        while (r.middle != 0) {
            unsigned length;
            next_middle_run(&r.middle, &length);
            if (length > best)
                best = length;
        }
        run = r.high;
        if (run > best)
            best = run;
    }
    return best;
}

/* A run of `count` in [0, to) of the bitmap (`to`: any page count up
 * to page_count). */
static phys_addr_t alloc_pages_once(size_t count, bool count_failure, uint64_t to)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    if (count > free_pages) {
        failed_requests += count_failure;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }
    uint64_t first = first_fit_locked(count, 0, to);
    if (first == UINT64_MAX) {
        /* Enough free pages exist, but not next to each other ("fragmented"). */
        failed_requests += count_failure;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }
    mark_pages(first, count, true);
    free_pages -= count;
    note_low_water();
    spin_unlock_irqrestore(&pmm_lock, flags);
    return first * PAGE_SIZE;
}

uint64_t pmm_largest_free_run(void)
{
    if (!initialized)
        return 0;
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    uint64_t best = largest_run_locked(0, page_count);
    spin_unlock_irqrestore(&pmm_lock, flags);
    return best;
}

/*
 * For a test (audit MM-8): the word-wise searches against a plain bit-by-
 * bit walk of the same bitmap, over the whole words around [first, first
 * + pages) (a test's own block: over all of RAM the answers are decided
 * by big free areas elsewhere), under one hold of the lock. True when the
 * largest run agrees and, for each of `counts`, the first fit agrees.
 */
bool pmm_runs_agree_for_tests(phys_addr_t first, size_t pages, const uint64_t *counts,
                              size_t n)
{
    uint64_t from = (first / PAGE_SIZE) & ~63ull;
    uint64_t to = ALIGN_UP(first / PAGE_SIZE + pages, 64);
    if (pages == 0 || to > ALIGN_UP(page_count, 64))
        return false;
    if (to > page_count)
        to = page_count;
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    uint64_t best = 0, run = 0;
    for (uint64_t page = from; page < to; page++) {
        run = page_is_used(page) ? 0 : run + 1;
        if (run > best)
            best = run;
    }
    bool agree = largest_run_locked(from, to) == best;
    /* Word by word too: a word whose longest run lies between used pages
     * is decided by that middle run alone. */
    for (uint64_t word = from; word < to && agree; word += 64) {
        uint64_t end = word + 64 < to ? word + 64 : to, one = 0;
        run = 0;
        for (uint64_t page = word; page < end; page++) {
            run = page_is_used(page) ? 0 : run + 1;
            if (run > one)
                one = run;
        }
        agree = largest_run_locked(word, end) == one;
    }
    for (size_t i = 0; i < n && agree; i++) {
        uint64_t expect = UINT64_MAX;
        run = 0;
        for (uint64_t page = from; page < to && expect == UINT64_MAX; page++) {
            run = page_is_used(page) ? 0 : run + 1;
            if (run == counts[i])
                expect = page + 1 - counts[i];
        }
        agree = first_fit_locked(counts[i], from, to) == expect;
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    return agree;
}

/* ------------------------------------------------------------- freeing -- */

bool pmm_layout_covers(const struct pmm_layout *l, phys_addr_t first, phys_addr_t end)
{
    /* The range may span several regions that touch: once the "reclaim
     * later" memory is reclaimed, a run pmm_alloc_pages finds can cross
     * from one region into the next (the layout keeps the kinds apart). */
    /* Start at the last region beginning at or below `first` (binary
     * search: the regions are sorted and don't overlap, so every one
     * before it ends at or below `first`). A linear walk from the start
     * cost up to 1024 steps per freed page under pmm_lock with interrupts
     * off - 1152 frames in one deferred purge (audit MM-13). */
    size_t lo = 0, hi = l->count;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        if (l->regions[mid].base <= first)
            lo = mid;
        else
            hi = mid;
    }
    phys_addr_t covered = first;
    for (size_t i = lo; i < l->count && covered < end; i++) {
        if (l->regions[i].end <= covered)
            continue;
        if (l->regions[i].base > covered || l->regions[i].waiting)
            return false;
        covered = l->regions[i].end;
    }
    return covered >= end;
}

/* The real check. The caller must hold pmm_lock. */
static enum pmm_free_status check_free_locked(phys_addr_t first, size_t count)
{
    if (count == 0 || count > (UINT64_MAX - first) / PAGE_SIZE)
        return PMM_FREE_INVALID_COUNT;
    if (!IS_ALIGNED(first, PAGE_SIZE))
        return PMM_FREE_MISALIGNED;

    phys_addr_t end = first + count * PAGE_SIZE;

    /* The whole range must lie in regions already handed over to us. */
    if (first == 0 || !pmm_layout_covers(&layout, first, end))
        return PMM_FREE_NOT_MANAGED;

    /* ...and must not touch the bitmap itself. */
    phys_addr_t bitmap_end = bitmap_phys + bitmap_pages * PAGE_SIZE;
    if (first < bitmap_end && end > bitmap_phys)
        return PMM_FREE_NOT_MANAGED;

    /* Every page must currently be allocated - and not be waiting in a
     * CPU's stash, which is free too (PER-CPU PAGE CACHES). */
    uint64_t first_page = first / PAGE_SIZE;
    for (uint64_t p = first_page; p < first_page + count; p++) {
        if (!page_is_used(p) || page_is_cached(p))
            return PMM_FREE_NOT_ALLOCATED;
    }
    return PMM_FREE_OK;
}

/*
 * The same check for ONE page, without pmm_lock: for the free into a
 * stash, and for the heap's kfree (pmm_check_free_page_unlocked). What it
 * reads is stable while the page is really allocated: the layout changes
 * only once, when the bootloader's memory is reclaimed (before that, no
 * page of it can have been handed out), and the page's own bits change
 * only when it is allocated or freed - which its owner is doing now.
 */
static enum pmm_free_status page_status_unlocked(phys_addr_t addr)
{
    if (!IS_ALIGNED(addr, PAGE_SIZE))
        return PMM_FREE_MISALIGNED;
    uint64_t page = addr / PAGE_SIZE;
    if (page == 0 || page >= page_count)
        return PMM_FREE_NOT_MANAGED;
    /* The region holding it: the last one starting at or below it
     * (binary search; the regions are sorted and don't overlap). */
    size_t lo = 0, hi = layout.count;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        if (layout.regions[mid].base <= addr)
            lo = mid;
        else
            hi = mid;
    }
    const struct pmm_layout_region *r = &layout.regions[lo];
    if (addr < r->base || addr >= r->end ||
        __atomic_load_n(&r->waiting, __ATOMIC_ACQUIRE))
        return PMM_FREE_NOT_MANAGED;
    if (addr >= bitmap_phys && addr < bitmap_phys + bitmap_pages * PAGE_SIZE)
        return PMM_FREE_NOT_MANAGED;
    if (!page_is_used_unlocked(page) || page_is_cached(page))
        return PMM_FREE_NOT_ALLOCATED;
    return PMM_FREE_OK;
}

enum pmm_free_status pmm_check_free_page_unlocked(phys_addr_t page)
{
    KASSERT(initialized);
    return page_status_unlocked(page);
}

enum pmm_free_status pmm_check_free(phys_addr_t first, size_t count)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    enum pmm_free_status status = check_free_locked(first, count);
    spin_unlock_irqrestore(&pmm_lock, flags);
    return status;
}

const char *pmm_free_status_name(enum pmm_free_status status)
{
    switch (status) {
    case PMM_FREE_OK:            return "ok";
    case PMM_FREE_INVALID_COUNT: return "invalid page count";
    case PMM_FREE_MISALIGNED:    return "address not page aligned";
    case PMM_FREE_NOT_MANAGED:   return "address not managed by the PMM";
    case PMM_FREE_NOT_ALLOCATED: return "page already free (double free?)";
    }
    return "unknown";
}

/*
 * Free one page into this CPU's stash. The page is checked first, without
 * pmm_lock (page_status_unlocked); then its stash mark is set with one
 * atomic step that also says whether it was set already - a page already
 * in some stash is a double free. Then "used" is read once more: a page
 * given back to the bitmap meanwhile (by a stash being emptied, or by
 * pmm_free_pages) has it off. Those paths clear "used" BEFORE they look
 * at the mark, and this one sets the mark BEFORE it looks at "used"
 * (both SEQ_CST): of two frees of one page at the same moment, at least
 * one sees the other's step and panics, as with the single lock.
 */
static void free_page_cached(phys_addr_t page)
{
    uint64_t flags = irq_save();
    struct pcp *c = &pcps[this_cpu_index()];
    spin_lock(&c->lock);
    enum pmm_free_status status = page_status_unlocked(page);
    if (status == PMM_FREE_OK && cached_mark(page / PAGE_SIZE, true))
        status = PMM_FREE_NOT_ALLOCATED;
    else if (status == PMM_FREE_OK && !page_is_used_unlocked(page / PAGE_SIZE))
        status = PMM_FREE_NOT_ALLOCATED;
    if (status != PMM_FREE_OK) {
        spin_unlock_irqrestore(&c->lock, flags);
        panic("pmm: invalid free of 1 page at 0x%lx: %s", page,
              pmm_free_status_name(status));
    }
    if (c->count == PCP_PAGES) {
        spin_lock(&pmm_lock);
        pcp_drain_locked(c, PCP_BATCH);
        spin_unlock(&pmm_lock);
        c->drains++;
    }
    c->pages[c->count++] = page;
    spin_unlock_irqrestore(&c->lock, flags);
}

void pmm_free_pages(phys_addr_t first, size_t count)
{
    KASSERT(initialized);
    if (count == 1) {
        free_page_cached(first);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    enum pmm_free_status status = check_free_locked(first, count);
    if (status != PMM_FREE_OK) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        panic("pmm: invalid free of %zu page(s) at 0x%lx: %s",
              count, first, pmm_free_status_name(status));
    }

    mark_pages(first / PAGE_SIZE, count, false);
    /* A free of one of these pages into a stash at this very moment (a
     * double free) set its mark before it looked at "used": now that
     * "used" is off, look at the marks (see free_page_cached). */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint64_t p = first / PAGE_SIZE; p < first / PAGE_SIZE + count; p++) {
        if (page_is_cached(p)) {
            spin_unlock_irqrestore(&pmm_lock, flags);
            panic("pmm: page 0x%lx was freed twice at the same time", p * PAGE_SIZE);
        }
    }
    free_pages += count;

    /* Point the next search at the freed area: it's known to be free. */
    uint64_t word = (first / PAGE_SIZE) / 64;
    if (word < search_hint)
        search_hint = word;

    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_free_page(phys_addr_t page)
{
    pmm_free_pages(page, 1);
}

void pmm_note_deferred(size_t count)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    /* Allocated pages only: more deferred than in use is corruption. */
    KASSERT(count <= total_pages - free_pages - deferred_pages);
    __atomic_store_n(&deferred_pages, deferred_pages + count, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_undo_deferred(size_t count)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    KASSERT(count <= deferred_pages);
    __atomic_store_n(&deferred_pages, deferred_pages - count, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_free_deferred(const phys_addr_t *frames, size_t count)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    if (count > deferred_pages) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        panic("pmm: %zu deferred pages freed, only %lu were noted", count, deferred_pages);
    }
    for (size_t i = 0; i < count; i++) {
        enum pmm_free_status status = check_free_locked(frames[i], 1);
        if (status != PMM_FREE_OK) {
            spin_unlock_irqrestore(&pmm_lock, flags);
            panic("pmm: invalid free of deferred page 0x%lx: %s", frames[i],
                  pmm_free_status_name(status));
        }
        mark_pages(frames[i] / PAGE_SIZE, 1, false);
        uint64_t word = (frames[i] / PAGE_SIZE) / 64;
        if (word < search_hint)
            search_hint = word;
    }
    /* As in pmm_free_pages: a free of one of these frames into a stash at
     * this very moment (a double free) set its mark before it looked at
     * "used"; now that "used" is off, the marks show it (audit MM-14:
     * without this, the frame was silently free twice). */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (size_t i = 0; i < count; i++) {
        if (page_is_cached(frames[i] / PAGE_SIZE)) {
            spin_unlock_irqrestore(&pmm_lock, flags);
            panic("pmm: deferred page 0x%lx was freed twice at the same time", frames[i]);
        }
    }
    /* In one step under the lock: the stats never see a page twice or
     * not at all (free + deferred is unchanged). */
    free_pages += count;
    __atomic_store_n(&deferred_pages, deferred_pages - count, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

/* ----------------------------------------------------------- statistics -- */

/*
 * Take every CPU's stash lock, in CPU order, then pmm_lock: the stashes
 * and the bitmap at one moment (statistics, consistency check). Returns
 * the interrupt state for unlock_everything; *cpus gets how many stashes
 * were locked (a CPU started later has an empty one).
 */
static uint64_t lock_everything(uint32_t *cpus)
{
    uint64_t flags = irq_save();
    *cpus = cpu_count();
    for (uint32_t i = 0; i < *cpus; i++)
        spin_lock(&pcps[i].lock);
    spin_lock(&pmm_lock);
    return flags;
}

static void unlock_everything(uint32_t cpus, uint64_t flags)
{
    raw_spin_unlock(&pmm_lock);
    preempt_enable_no_resched();
    for (uint32_t i = cpus; i-- > 0;) {
        raw_spin_unlock(&pcps[i].lock);
        preempt_enable_no_resched();
    }
    irq_restore(flags);
    preempt_check_resched();
}

uint64_t pmm_free_pages_now(void)
{
    if (!initialized)
        return 0;
    /* Each count is written under its own lock; read here one by one
     * without them. A page moving between the bitmap and a stash at the
     * same moment can be seen in both or neither: a page or a batch off,
     * which a snapshot check can live with. */
    uint64_t pages = __atomic_load_n(&free_pages, __ATOMIC_RELAXED) +
                     __atomic_load_n(&deferred_pages, __ATOMIC_RELAXED);
    uint32_t cpus = cpu_count();
    for (uint32_t i = 0; i < cpus; i++)
        pages += __atomic_load_n(&pcps[i].count, __ATOMIC_RELAXED);
    return pages;
}

uint64_t pmm_total_pages(void)
{
    return __atomic_load_n(&total_pages, __ATOMIC_RELAXED);
}

void pmm_get_stats(struct pmm_stats *stats)
{
    /* All zeros before pmm_init: crash reports may ask that early. */
    if (!initialized) {
        memset(stats, 0, sizeof *stats);
        return;
    }
    /* During a panic, read without the locks: the crash may have happened
     * while one was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress();
    uint32_t cpus = cpu_count();
    uint64_t flags = locked ? lock_everything(&cpus) : 0;
    uint64_t cached = 0;
    stats->cpu_cache_hits = stats->cpu_cache_misses = 0;
    stats->cpu_cache_refills = stats->cpu_cache_drains = 0;
    for (uint32_t i = 0; i < cpus; i++) {
        cached += pcps[i].count;
        stats->cpu_cache_hits += pcps[i].hits;
        stats->cpu_cache_misses += pcps[i].misses;
        stats->cpu_cache_refills += pcps[i].refills;
        stats->cpu_cache_drains += pcps[i].drains;
    }
    stats->total_pages = total_pages;
    /* A page in a stash is free for everyone who asks (PER-CPU PAGE
     * CACHES), and so is a deferred one (vmm's DEFERRED FREES): both
     * counted as free, so the number doesn't depend on where the free
     * pages sit. */
    stats->free_pages = free_pages + cached + deferred_pages;
    stats->cpu_cached_pages = cached;
    stats->deferred_pages = deferred_pages;
    stats->bitmap_pages = bitmap_pages;
    stats->region_count = layout.count;
    stats->lost_pages = lost_pages;
    stats->waiting_pages = waiting_pages;
    /* The peak counts stashed pages as used (pcp_refill): >= the truth. */
    stats->peak_used_pages = peak_used_pages > total_pages - free_pages
                             ? peak_used_pages : total_pages - free_pages;
    stats->failed_requests = failed_requests;
    if (locked)
        unlock_everything(cpus, flags);
}

/* ------------------------------------------------------ self-check -- */

/* The number of 1 bits in a word. Written out: baseline x86-64 has no
 * POPCNT instruction, and the compiler's fallback lives in libgcc, which
 * the kernel doesn't link. (The classic "SWAR" method: add bits in pairs,
 * then nibbles, then bytes, and sum the bytes with one multiply.) */
static unsigned count_ones(uint64_t x)
{
    x = x - ((x >> 1) & 0x5555555555555555ull);
    x = (x & 0x3333333333333333ull) + ((x >> 2) & 0x3333333333333333ull);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0Full;
    return (unsigned)((x * 0x0101010101010101ull) >> 56);
}

/*
 * The stashes against the marks (part 4 of the check below; everything
 * locked). Every stashed page must be a managed page, "used" in the
 * bitmap and marked; no page may be in two stashes or twice in one; and
 * no page may be marked without being in a stash. The marks are only
 * READ (K827: clearing them for a moment made the lockless
 * page_status_unlocked that kfree reads call a stashed page allocated).
 * Duplicates are looked for directly, entry against entry (quadratic in
 * the stashed pages - a few hundred - and only in this check); then every
 * entry is marked, no page twice, and exactly as many marks as entries
 * means no mark lies outside the stashes.
 */
static bool stashed_anywhere(uint32_t cpus, uint64_t page, uint32_t *times)
{
    *times = 0;
    for (uint32_t i = 0; i < cpus; i++)
        for (uint32_t k = 0; k < pcps[i].count && k < PCP_PAGES; k++)
            if (pcps[i].pages[k] / PAGE_SIZE == page)
                (*times)++;
    return *times != 0;
}

/* Tests only (K827): run inside the check, everything locked, after the
 * stashes were looked at; it may read the lockless page status. */
static void (*check_hook_for_tests)(void);

void pmm_set_check_hook_for_tests(void (*hook)(void))
{
    check_hook_for_tests = hook;
}

static bool check_stashes_locked(uint32_t cpus, char *problem, size_t size)
{
    uint64_t entries = 0;
    for (uint32_t i = 0; i < cpus; i++) {
        const struct pcp *c = &pcps[i];
        if (c->count > PCP_PAGES) {
            ksnprintf(problem, size, "CPU %u's page cache claims %u pages (at most %u)",
                      i, c->count, PCP_PAGES);
            return false;
        }
        for (uint32_t k = 0; k < c->count; k++) {
            phys_addr_t addr = c->pages[k];
            uint64_t page = addr / PAGE_SIZE;
            if (!IS_ALIGNED(addr, PAGE_SIZE) || page == 0 || page >= page_count ||
                !pmm_layout_covers(&layout, addr, addr + PAGE_SIZE) ||
                (addr >= bitmap_phys && addr < bitmap_phys + bitmap_pages * PAGE_SIZE)) {
                ksnprintf(problem, size, "CPU %u's page cache holds 0x%lx, not a managed page",
                          i, addr);
                return false;
            }
            if (!page_is_used(page)) {
                ksnprintf(problem, size, "page 0x%lx is in CPU %u's cache and free in "
                          "the bitmap", addr, i);
                return false;
            }
            if (!page_is_cached(page)) {
                ksnprintf(problem, size, "page 0x%lx is in CPU %u's cache without its mark",
                          addr, i);
                return false;
            }
            entries++;
        }
    }
    for (uint32_t i = 0; i < cpus; i++) {
        for (uint32_t k = 0; k < pcps[i].count; k++) {
            uint64_t page = pcps[i].pages[k] / PAGE_SIZE;
            uint32_t times;
            stashed_anywhere(cpus, page, &times);
            if (times > 1) {
                ksnprintf(problem, size, "page 0x%lx is in the CPUs' caches %u times",
                          page * PAGE_SIZE, times);
                return false;
            }
        }
    }
    if (check_hook_for_tests != NULL)
        check_hook_for_tests();
    uint64_t marks = 0;
    for (uint64_t w = 0; w < bitmap_words; w++)
        marks += count_ones(__atomic_load_n(&cached_map[w], __ATOMIC_RELAXED));
    if (marks == entries)
        return true;
    /* Find the culprit: a marked page in no stash, or one in two. */
    for (uint64_t w = 0; w < bitmap_words; w++) {
        uint64_t left = __atomic_load_n(&cached_map[w], __ATOMIC_RELAXED);
        while (left != 0) {
            uint64_t page = w * 64 + (uint64_t)__builtin_ctzll(left);
            left &= left - 1;
            uint32_t times;
            if (!stashed_anywhere(cpus, page, &times)) {
                ksnprintf(problem, size, "page 0x%lx is marked as cached but is in no "
                          "CPU's cache", page * PAGE_SIZE);
                return false;
            }
        }
    }
    ksnprintf(problem, size, "%lu pages marked as cached, %lu in the CPUs' caches",
              marks, entries);
    return false;
}

bool pmm_check_consistency(char *problem, size_t size)
{
    if (!initialized) {
        ksnprintf(problem, size, "not initialised");
        return false;
    }
    uint32_t cpus;
    uint64_t flags = lock_everything(&cpus);
    bool ok = true;

    /* 1. Count every free (0) bit. */
    uint64_t free_bits = 0;
    for (uint64_t w = 0; w < bitmap_words; w++)
        free_bits += 64 - count_ones(bitmap[w]);

    /* 2. The bits past the last page must be "used", or a search could
     *    hand out a page that doesn't exist. */
    uint64_t tail_bits = bitmap_words * 64 - page_count;
    uint64_t tail_mask = tail_bits == 0 ? 0 : ~0ull << (64 - tail_bits);

    if (free_bits != free_pages) {
        ksnprintf(problem, size, "%lu free bits in the bitmap, but free_pages says %lu",
                  free_bits, free_pages);
        ok = false;
    } else if (free_pages > total_pages) {
        ksnprintf(problem, size, "free_pages %lu exceeds total_pages %lu",
                  free_pages, total_pages);
        ok = false;
    } else if (bitmap_words > 0 && (bitmap[bitmap_words - 1] & tail_mask) != tail_mask) {
        ksnprintf(problem, size, "a bit past the last page (%lu) is marked free", page_count);
        ok = false;
    } else if (!page_is_used(0)) {
        ksnprintf(problem, size, "page 0 (PHYS_NULL) is marked free");
        ok = false;
    } else {
        /* 3. The bitmap must never be handed out: it would overwrite itself. */
        uint64_t first = bitmap_phys / PAGE_SIZE;
        for (uint64_t pg = first; pg < first + bitmap_pages; pg++) {
            if (!page_is_used(pg)) {
                ksnprintf(problem, size, "the bitmap's own page %lu is marked free", pg);
                ok = false;
                break;
            }
        }
    }
    /* 4. The CPUs' stashes against their marks. */
    if (ok)
        ok = check_stashes_locked(cpus, problem, size);
    unlock_everything(cpus, flags);
    if (ok && size > 0)
        problem[0] = '\0';
    return ok;
}
