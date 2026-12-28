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
#include "sched/rgroup.h"
#include "mm/pmm.h"
#include "mm/reclaim.h"
#include "proc/process.h"       /* USER_MEMORY_RESERVE_PAGES */
#include "mm/compressed.h"
#include "lib/errno.h"
#include "lib/panic.h"

static uint64_t committed_total;
static uint64_t backed_total;
static uint64_t faults_total;
static uint64_t copies_total;
static uint64_t refused_atomic_total;
static uint64_t out_of_memory_total;

/* Pages that could be had right now: free RAM above the kernel's reserve,
 * plus the page cache's and the block cache's clean pages (they can
 * always be dropped and read again: mm/reclaim.h). */
static int64_t takeable_pages(void)
{
    /* The lock-free count: this runs on every commit (audit MM-5). The
     * pool pages that compressed pages give back when they return count,
     * and by default half of what compression saves (K851, owner's
     * decision; not with strict promises: mm/compressed.h). */
    return (int64_t)pmm_free_pages_now() + (int64_t)reclaim_clean_pages() +
           (int64_t)compressed_counted_pages() - (int64_t)USER_MEMORY_RESERVE_PAGES;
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

int user_memory_commit(struct rgroup *group, size_t *committed, size_t limit, size_t pages)
{
    if (pages == 0)
        return 0;
    if (pages > limit || *committed > limit - pages)
        return -ENOMEM;
    /* The resource group's limit next (sched/rgroup.h), then the machine's
     * below; a refusal there gives the group its pages back. */
    if (group != NULL && rgroup_commit(group, pages) < 0)
        return -ENOMEM;
    /* The check and the promise are one step: two programs mapping at
     * the same moment on two processors must not both pass the check
     * with room for only one of them (each would then meet a refused
     * first touch later, the very thing the promise is for). A
     * compare-and-swap on the total either adds our pages to the total
     * we checked against, or sees that it moved and checks again. The
     * free RAM itself may still change meanwhile (the page cache, the
     * kernel), as it always could: what is promised never exceeds what
     * was takeable at the moment of some check. */
    int64_t takeable = takeable_pages();
    uint64_t total = __atomic_load_n(&committed_total, __ATOMIC_RELAXED);
    do {
        int64_t backed = (int64_t)__atomic_load_n(&backed_total, __ATOMIC_RELAXED);
        int64_t unbacked = (int64_t)total > backed ? (int64_t)total - backed : 0;
        if (unbacked + (int64_t)pages > takeable) {
            if (group != NULL)
                rgroup_uncommit(group, pages);
            return -ENOMEM;
        }
    } while (!__atomic_compare_exchange_n(&committed_total, &total, total + pages, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    *committed += pages;
    return 0;
}

void user_memory_uncommit(struct rgroup *group, size_t *committed, size_t pages)
{
    KASSERT(*committed >= pages);
    *committed -= pages;
    uint64_t before = __atomic_fetch_sub(&committed_total, pages, __ATOMIC_RELAXED);
    KASSERT(before >= pages);
    if (group != NULL)
        rgroup_uncommit(group, pages);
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
    /* On every user page fault: the lock-free count (audit MM-5). */
    return pmm_free_pages_now() > USER_MEMORY_RESERVE_PAGES;
}

/* How many clean cache pages to drop at once when RAM runs short: enough
 * that the next few faults don't each have to come here again. */
#define RECLAIM_BATCH 32

phys_addr_t user_page_alloc(void)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        if (above_reserve()) {
            phys_addr_t frame = pmm_alloc_page_zeroed();
            if (frame != PHYS_NULL) {
                reclaim_note_taken();   /* below the low mark? (K834) */
                return frame;
            }
        }
        /* Short of RAM: clean cache pages (the page cache's, then the
         * block cache's) are the one thing that can be given back at
         * once. Nothing more to drop - give up. */
        if (reclaim_clean_memory(RECLAIM_BATCH, RECLAIM_MAY_WAIT) == 0)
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
