/*
 * user_memory.c - see user_memory.h.
 *
 * Every counter here is an atomic: promises are made and kept under each
 * process's own memory lock, and the page cache gives pages back under
 * its own locks, so there is no one lock they could share. The admission
 * check is therefore a snapshot (two programs mapping at the same moment
 * may both just fit); what keeps the machine safe is not the check but the
 * fault handler, which ends a program rather than ever touching the
 * kernel's reserve.
 */
#include "mm/user_memory.h"
#include "mm/pmm.h"
#include "mm/page_cache.h"
#include "proc/process.h"       /* USER_MEMORY_RESERVE_PAGES */
#include "lib/errno.h"
#include "lib/panic.h"

static uint64_t committed_total;
static uint64_t backed_total;
static uint64_t faults_total;
static uint64_t copies_total;
static uint64_t refused_atomic_total;
static uint64_t out_of_memory_total;

/* Pages that could be had right now: free RAM above the kernel's reserve,
 * plus clean page-cache pages (they can always be dropped and read again). */
static int64_t takeable_pages(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return (int64_t)stats.free_pages + (int64_t)page_cache_clean_pages() -
           (int64_t)USER_MEMORY_RESERVE_PAGES;
}

/* Promised but not yet backed by RAM (never below zero: the two counters
 * are read one after the other). */
static int64_t unbacked_pages(void)
{
    int64_t committed = (int64_t)__atomic_load_n(&committed_total, __ATOMIC_RELAXED);
    int64_t backed = (int64_t)__atomic_load_n(&backed_total, __ATOMIC_RELAXED);
    return committed > backed ? committed - backed : 0;
}

uint64_t user_memory_promised_pages(void)
{
    return (uint64_t)unbacked_pages();
}

int user_memory_commit(size_t *committed, size_t limit, size_t pages)
{
    if (pages == 0)
        return 0;
    if (pages > limit || *committed > limit - pages)
        return -ENOMEM;
    if (unbacked_pages() + (int64_t)pages > takeable_pages())
        return -ENOMEM;
    *committed += pages;
    __atomic_add_fetch(&committed_total, pages, __ATOMIC_RELAXED);
    return 0;
}

void user_memory_uncommit(size_t *committed, size_t pages)
{
    KASSERT(*committed >= pages);
    *committed -= pages;
    uint64_t before = __atomic_fetch_sub(&committed_total, pages, __ATOMIC_RELAXED);
    KASSERT(before >= pages);
}

void user_memory_backed(int64_t delta)
{
    if (delta >= 0)
        __atomic_add_fetch(&backed_total, (uint64_t)delta, __ATOMIC_RELAXED);
    else
        __atomic_sub_fetch(&backed_total, (uint64_t)-delta, __ATOMIC_RELAXED);
}

bool user_memory_can_take(size_t pages)
{
    return unbacked_pages() + (int64_t)pages <= takeable_pages();
}

/* Free RAM above the reserve, for one more page? */
static bool above_reserve(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages > USER_MEMORY_RESERVE_PAGES;
}

/* How many clean cache pages to drop at once when RAM runs short: enough
 * that the next few faults don't each have to come here again. */
#define RECLAIM_BATCH 32

phys_addr_t user_page_alloc(void)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        if (above_reserve()) {
            phys_addr_t frame = pmm_alloc_page_zeroed();
            if (frame != PHYS_NULL)
                return frame;
        }
        /* Short of RAM: clean page-cache pages are the one thing that can
         * be given back at once. Nothing more to drop - give up. */
        if (page_cache_reclaim(RECLAIM_BATCH) == 0)
            break;
    }
    return PHYS_NULL;
}

void user_memory_get_stats(struct user_memory_stats *out)
{
    out->committed = __atomic_load_n(&committed_total, __ATOMIC_RELAXED);
    out->backed = __atomic_load_n(&backed_total, __ATOMIC_RELAXED);
    out->faults = __atomic_load_n(&faults_total, __ATOMIC_RELAXED);
    out->copy_on_write = __atomic_load_n(&copies_total, __ATOMIC_RELAXED);
    out->refused_atomic = __atomic_load_n(&refused_atomic_total, __ATOMIC_RELAXED);
    out->out_of_memory = __atomic_load_n(&out_of_memory_total, __ATOMIC_RELAXED);
}

void user_memory_count_fault(void)
{
    __atomic_add_fetch(&faults_total, 1, __ATOMIC_RELAXED);
}

void user_memory_count_copy(void)
{
    __atomic_add_fetch(&copies_total, 1, __ATOMIC_RELAXED);
}

void user_memory_count_refused_atomic(void)
{
    __atomic_add_fetch(&refused_atomic_total, 1, __ATOMIC_RELAXED);
}

void user_memory_count_out_of_memory(void)
{
    __atomic_add_fetch(&out_of_memory_total, 1, __ATOMIC_RELAXED);
}
