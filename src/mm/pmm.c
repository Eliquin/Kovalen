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
#include "sync/spinlock.h"

/* Usable regions, after cleanup: page aligned, sorted, non-overlapping.
 * `end` is EXCLUSIVE (the first byte after the region). */
#define MAX_REGIONS 64
struct region {
    phys_addr_t base;
    phys_addr_t end;
    bool        waiting;    /* "reclaim later" and not reclaimed yet */
};

static struct region regions[MAX_REGIONS];
static size_t region_count;

static uint64_t *bitmap;        /* virtual address of the bitmap           */
static uint64_t  bitmap_words;  /* number of 64-bit words in it            */
static uint64_t  page_count;    /* pages covered by the bitmap             */
static phys_addr_t bitmap_phys; /* physical location of the bitmap         */
static uint64_t  bitmap_pages;  /* pages the bitmap occupies               */

static uint64_t  total_pages;   /* pages we hand out (excl. bitmap, page 0)*/
static uint64_t  free_pages;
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
static uint64_t  lost_pages;    /* usable but ignored (too many regions)   */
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
 * Insert a region into the sorted list, merging it with neighbours of the
 * same kind that it touches. Regions of DIFFERENT kinds (free now vs.
 * reclaim later) are kept apart, so pmm_reclaim() knows exactly what to free.
 */
static void add_region(phys_addr_t base, phys_addr_t end, bool waiting)
{
    if (region_count == MAX_REGIONS) {
        /* Extremely unlikely (VMware reports ~10 regions). We don't fail:
         * we just can't use this memory, and report it in the stats. */
        lost_pages += (end - base) / PAGE_SIZE;
        return;
    }

    /* Find the position that keeps the list sorted by base address. */
    size_t i = region_count;
    while (i > 0 && regions[i - 1].base > base) {
        regions[i] = regions[i - 1];
        i--;
    }
    regions[i].base = base;
    regions[i].end = end;
    regions[i].waiting = waiting;
    region_count++;

    /* Merge touching/overlapping regions of the same kind. Overlapping
     * regions of different kinds mean a broken memory map: we can't know
     * which is right, and guessing could hand out memory that is in use. */
    size_t out = 0;
    for (size_t j = 1; j < region_count; j++) {
        struct region *prev = &regions[out];
        if (regions[j].base < prev->end && regions[j].waiting != prev->waiting)
            panic("pmm: memory map has overlapping regions of different types "
                  "(0x%lx-0x%lx and 0x%lx-0x%lx)",
                  prev->base, prev->end, regions[j].base, regions[j].end);
        if (regions[j].base <= prev->end && regions[j].waiting == prev->waiting) {
            if (regions[j].end > prev->end)
                prev->end = regions[j].end;
        } else {
            regions[++out] = regions[j];
        }
    }
    region_count = out + 1;
}

void pmm_init(const struct pmm_region *input, size_t input_count)
{
    KASSERT(!initialized);

    /* 1. Clean up the regions: only whole pages, sorted, merged. */
    for (size_t i = 0; i < input_count; i++) {
        phys_addr_t base = ALIGN_UP(input[i].base, PAGE_SIZE);
        /* Guard against base + length overflowing past 2^64. */
        uint64_t raw_end = input[i].length > UINT64_MAX - input[i].base
                               ? UINT64_MAX
                               : input[i].base + input[i].length;
        phys_addr_t end = ALIGN_DOWN(raw_end, PAGE_SIZE);
        if (end > base)
            add_region(base, end, input[i].reclaim_later);
    }
    if (region_count == 0)
        panic("pmm: the bootloader reported no usable memory");
    /* (Whether any of it is free right now is checked in step 4.) */

    /* 2. How big must the bitmap be? One bit per page up to the highest
     *    usable address. (Holes in between cost a few bits; that's fine.) */
    page_count = regions[region_count - 1].end / PAGE_SIZE;
    bitmap_words = (page_count + 63) / 64;
    bitmap_pages = ALIGN_UP(bitmap_words * sizeof(uint64_t), PAGE_SIZE) / PAGE_SIZE;

    /* 3. Find a place for it: the first FREE region big enough. Never use
     *    physical page 0 (see PHYS_NULL in memory.h). */
    bitmap_phys = PHYS_NULL;
    for (size_t i = 0; i < region_count; i++) {
        if (regions[i].waiting)
            continue;
        phys_addr_t start = regions[i].base < PAGE_SIZE ? PAGE_SIZE : regions[i].base;
        if (start < regions[i].end &&
            (regions[i].end - start) / PAGE_SIZE >= bitmap_pages) {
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
    for (size_t i = 0; i < region_count; i++) {
        uint64_t first = regions[i].base / PAGE_SIZE;
        uint64_t count = (regions[i].end - regions[i].base) / PAGE_SIZE;
        if (regions[i].waiting) {
            waiting_pages += count;     /* stays "used" until pmm_reclaim() */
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
    if (regions[0].base == 0 && !regions[0].waiting) {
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
    for (size_t i = 0; i < region_count; i++) {
        if (!regions[i].waiting)
            continue;
        phys_addr_t base = regions[i].base;
        /* Page 0 is never handed out (see PHYS_NULL). */
        if (base == 0)
            base = PAGE_SIZE;
        if (base < regions[i].end) {
            uint64_t count = (regions[i].end - base) / PAGE_SIZE;
            mark_pages(base / PAGE_SIZE, count, false);
            reclaimed += count;
        }
        regions[i].waiting = false;
    }
    total_pages += reclaimed;
    free_pages += reclaimed;
    waiting_pages = 0;

    spin_unlock_irqrestore(&pmm_lock, flags);
    return reclaimed;
}

/* ---------------------------------------------------------- allocation -- */

phys_addr_t pmm_alloc_page(void)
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

phys_addr_t pmm_alloc_page_zeroed(void)
{
    phys_addr_t page = pmm_alloc_page();
    if (page != PHYS_NULL)
        memset(phys_to_virt(page), 0, PAGE_SIZE);
    return page;
}

phys_addr_t pmm_alloc_pages(size_t count)
{
    KASSERT(initialized);
    if (count == 0)
        return PHYS_NULL;
    if (count == 1)
        return pmm_alloc_page();

    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    if (count > free_pages) {
        failed_requests++;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return PHYS_NULL;
    }

    /* Walk the bitmap looking for `count` free pages in a row. */
    uint64_t run_start = 0;
    uint64_t run_length = 0;
    uint64_t page = 0;
    while (page < page_count) {
        /* A full word breaks any run; skip all 64 pages at once. */
        if (page % 64 == 0 && bitmap[page / 64] == WORD_FULL) {
            run_length = 0;
            page += 64;
            continue;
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

/* ------------------------------------------------------------- freeing -- */

/* The real check. The caller must hold pmm_lock. */
static enum pmm_free_status check_free_locked(phys_addr_t first, size_t count)
{
    if (count == 0 || count > (UINT64_MAX - first) / PAGE_SIZE)
        return PMM_FREE_INVALID_COUNT;
    if (!IS_ALIGNED(first, PAGE_SIZE))
        return PMM_FREE_MISALIGNED;

    phys_addr_t end = first + count * PAGE_SIZE;

    /* The whole range must lie inside ONE region that has already been
     * handed over to us (not one still waiting to be reclaimed). */
    bool inside = false;
    for (size_t i = 0; i < region_count; i++) {
        if (first >= regions[i].base && end <= regions[i].end) {
            inside = !regions[i].waiting;
            break;
        }
    }
    if (!inside || first == 0)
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
    stats->free_pages = free_pages;
    stats->bitmap_pages = bitmap_pages;
    stats->region_count = region_count;
    stats->lost_pages = lost_pages;
    stats->waiting_pages = waiting_pages;
    stats->peak_used_pages = peak_used_pages > total_pages - free_pages
                             ? peak_used_pages : total_pages - free_pages;
    stats->failed_requests = failed_requests;
    if (locked)
        spin_unlock_irqrestore(&pmm_lock, flags);
}
