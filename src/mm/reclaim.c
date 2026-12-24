/*
 * reclaim.c - see reclaim.h: the page cache's and the block cache's clean
 * pages, given back when RAM runs short.
 */
#include <stdbool.h>
#include "mm/reclaim.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "block/block.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"

size_t reclaim_clean_memory(size_t want, enum reclaim_how how)
{
    /* Both caches take a mutex (at least try one) and free heap blocks:
     * never with a spinlock held or interrupts off (inside the kernel
     * heap's own allocation, for instance), never before the scheduler. */
    if (want == 0 || !sched_started() || !interrupts_enabled() ||
        this_cpu_preempt_count() != 0)
        return 0;
    size_t freed = how == RECLAIM_MAY_WAIT ? page_cache_reclaim(want)
                                           : page_cache_shrink(want);
    if (freed < want)
        freed += block_cache_reclaim(want - freed, how == RECLAIM_MAY_WAIT);
    return freed;
}

size_t reclaim_clean_pages(void)
{
    return page_cache_clean_pages() + block_cache_clean_blocks();
}

static size_t shortage(size_t want)
{
    return reclaim_clean_memory(want, RECLAIM_TRY);
}

void reclaim_init(void)
{
    pmm_set_shortage_handler(shortage);
}
