/*
 * reclaim.c - see reclaim.h: the page cache's and the block cache's clean
 * pages, and the buffer pools, given back when RAM runs short.
 */
#include <stdbool.h>
#include "mm/reclaim.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "block/block.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sync/spinlock.h"
#include "lib/errno.h"

/* The pools (reclaim.h, POOLS). Added at most RECLAIM_POOLS_MAX times,
 * never removed: read without the lock once `pool_count` is seen (the
 * slot is written before the count, under the lock, release order). */
static struct spinlock pools_lock = SPINLOCK_INIT("reclaim pools");
static reclaim_pool_fn pools[RECLAIM_POOLS_MAX];
static unsigned pool_count;

int reclaim_add_pool(reclaim_pool_fn give_back)
{
    int result = 0;
    uint64_t flags = spin_lock_irqsave(&pools_lock);
    bool known = false;
    for (unsigned i = 0; i < pool_count; i++)
        known = known || pools[i] == give_back;
    if (!known) {
        if (pool_count == RECLAIM_POOLS_MAX) {
            result = -ENOSPC;
        } else {
            pools[pool_count] = give_back;
            __atomic_store_n(&pool_count, pool_count + 1, __ATOMIC_RELEASE);
        }
    }
    spin_unlock_irqrestore(&pools_lock, flags);
    return result;
}

size_t reclaim_pools(void)
{
    size_t freed = 0;
    unsigned count = __atomic_load_n(&pool_count, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; i++)
        freed += pools[i]();
    return freed;
}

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
    if (freed < want)
        freed += reclaim_pools();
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
