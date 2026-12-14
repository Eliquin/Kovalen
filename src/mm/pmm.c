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
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/pmm.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "sync/spinlock.h"

/* Usable regions, after cleanup (pmm_layout_build): page aligned, sorted,
 * non-overlapping. `end` is EXCLUSIVE (the first byte after the region). */
static struct pmm_layout layout;

static uint64_t *bitmap;        /* virtual address of the bitmap           */
static uint64_t  bitmap_words;  /* number of 64-bit words in it            */
static uint64_t  page_count;    /* pages covered by the bitmap             */
static phys_addr_t bitmap_phys; /* physical location of the bitmap         */
static uint64_t  bitmap_pages;  /* pages the bitmap occupies               */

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

/* ------------------------------------------------------- bitmap helpers -- */

static inline bool page_is_used(uint64_t page)
{
    return (bitmap[page / 64] >> (page % 64)) & 1;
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
         * fail (VMware reports ~10 regions; QEMU with all our files ~70): that memory is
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

    /* 1. Clean up the regions: only whole pages, sorted, merged. */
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
    bitmap_pages = ALIGN_UP(bitmap_words * sizeof(uint64_t), PAGE_SIZE) / PAGE_SIZE;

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
        layout.regions[i].waiting = false;
    }
    total_pages += reclaimed;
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

static phys_addr_t alloc_page_once(void)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    if (free_pages == 0) {
        failed_requests++;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }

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
            note_low_water();
            search_hint = word;
            spin_unlock_irqrestore(&pmm_lock, flags);
            return page * PAGE_SIZE;
        }
        if (++word == bitmap_words)
            word = 0;
    }

    /* free_pages said there was a free page, but the bitmap has none:
     * our bookkeeping is corrupted. Stop before anything worse happens. */
    panic("pmm: free page counter (%lu) disagrees with the bitmap", free_pages);
}

phys_addr_t pmm_alloc_page(void)
{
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

static phys_addr_t alloc_pages_once(size_t count);

phys_addr_t pmm_alloc_pages(size_t count)
{
    KASSERT(initialized);
    if (count == 0)
        return PHYS_NULL;
    if (count == 1)
        return pmm_alloc_page();
    phys_addr_t first = alloc_pages_once(count);
    if (first == PHYS_NULL && relieve_shortage(count))
        first = alloc_pages_once(count);
    return first;
}

static phys_addr_t alloc_pages_once(size_t count)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    if (count > free_pages) {
        failed_requests++;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }

    /* Walk the bitmap looking for `count` free pages in a row. This runs
     * with interrupts off, so whole words are taken in one step: on a
     * 16 GiB machine that is 65536 words instead of 4 million bits. */
    uint64_t run_start = 0;
    uint64_t run_length = 0;
    uint64_t page = 0;
    while (page < page_count) {
        if (page % 64 == 0) {
            uint64_t word = bitmap[page / 64];
            /* A full word breaks any run; skip all 64 pages at once. */
            if (word == WORD_FULL) {
                run_length = 0;
                page += 64;
                continue;
            }
            /* An empty word adds 64 pages to the run. (The bits past
             * page_count are always set, so an empty word lies wholly
             * inside the bitmap; the check costs nothing.) */
            if (word == 0 && page + 64 <= page_count) {
                if (run_length == 0)
                    run_start = page;
                if (count - run_length <= 64) {
                    mark_pages(run_start, count, true);
                    free_pages -= count;
                    note_low_water();
                    spin_unlock_irqrestore(&pmm_lock, flags);
                    return run_start * PAGE_SIZE;
                }
                run_length += 64;
                page += 64;
                continue;
            }
        }
        if (page_is_used(page)) {
            run_length = 0;
            page++;
            continue;
        }
        if (run_length == 0)
            run_start = page;
        run_length++;
        page++;

        if (run_length == count) {
            mark_pages(run_start, count, true);
            free_pages -= count;
            note_low_water();
            spin_unlock_irqrestore(&pmm_lock, flags);
            return run_start * PAGE_SIZE;
        }
    }

    /* Enough free pages exist, but not next to each other ("fragmented"). */
    failed_requests++;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return PHYS_NULL;
}

uint64_t pmm_largest_free_run(void)
{
    if (!initialized)
        return 0;
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    uint64_t best = 0, run = 0, page = 0;
    while (page < page_count) {
        /* Whole words first: all used ends a run, all free adds 64. */
        if (page % 64 == 0 && page + 64 <= page_count) {
            uint64_t word = bitmap[page / 64];
            if (word == WORD_FULL) {
                run = 0;
                page += 64;
                continue;
            }
            if (word == 0) {
                run += 64;
                if (run > best)
                    best = run;
                page += 64;
                continue;
            }
        }
        if (page_is_used(page)) {
            run = 0;
        } else if (++run > best) {
            best = run;
        }
        page++;
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    return best;
}

/* ------------------------------------------------------------- freeing -- */

bool pmm_layout_covers(const struct pmm_layout *l, phys_addr_t first, phys_addr_t end)
{
    /* The range may span several regions that touch: once the "reclaim
     * later" memory is reclaimed, a run pmm_alloc_pages finds can cross
     * from one region into the next (the layout keeps the kinds apart). */
    phys_addr_t covered = first;
    for (size_t i = 0; i < l->count && covered < end; i++) {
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

    /* Every page must currently be allocated. */
    uint64_t first_page = first / PAGE_SIZE;
    for (uint64_t p = first_page; p < first_page + count; p++) {
        if (!page_is_used(p))
            return PMM_FREE_NOT_ALLOCATED;
    }
    return PMM_FREE_OK;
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

void pmm_free_pages(phys_addr_t first, size_t count)
{
    KASSERT(initialized);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    enum pmm_free_status status = check_free_locked(first, count);
    if (status != PMM_FREE_OK) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        panic("pmm: invalid free of %zu page(s) at 0x%lx: %s",
              count, first, pmm_free_status_name(status));
    }

    mark_pages(first / PAGE_SIZE, count, false);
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
    /* In one step under the lock: the stats never see a page twice or
     * not at all (free + deferred is unchanged). */
    free_pages += count;
    __atomic_store_n(&deferred_pages, deferred_pages - count, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

/* ----------------------------------------------------------- statistics -- */

void pmm_get_stats(struct pmm_stats *stats)
{
    /* All zeros before pmm_init: crash reports may ask that early. */
    if (!initialized) {
        memset(stats, 0, sizeof *stats);
        return;
    }
    /* During a panic, read without the lock: the crash may have happened
     * while it was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress();
    uint64_t flags = locked ? spin_lock_irqsave(&pmm_lock) : 0;
    stats->total_pages = total_pages;
    stats->free_pages = free_pages + deferred_pages;
    stats->deferred_pages = deferred_pages;
    stats->bitmap_pages = bitmap_pages;
    stats->region_count = layout.count;
    stats->lost_pages = lost_pages;
    stats->waiting_pages = waiting_pages;
    stats->peak_used_pages = peak_used_pages > total_pages - free_pages
                             ? peak_used_pages : total_pages - free_pages;
    stats->failed_requests = failed_requests;
    if (locked)
        spin_unlock_irqrestore(&pmm_lock, flags);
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

bool pmm_check_consistency(char *problem, size_t size)
{
    if (!initialized) {
        ksnprintf(problem, size, "not initialised");
        return false;
    }
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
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
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (ok && size > 0)
        problem[0] = '\0';
    return ok;
}
