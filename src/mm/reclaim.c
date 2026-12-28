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
#include "sync/mutex.h"
#include "sched/wait.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "lib/errno.h"
#include "lib/panic.h"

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

/* ------------------------------------------------ background (K834) -- */

static size_t low_mark, high_mark;          /* pages; set once at boot   */
static size_t default_low, default_high;
static uint64_t background_runs, background_pages, direct_pages;
static uint64_t wakes;                      /* under keeper_lock          */
static struct spinlock keeper_lock = SPINLOCK_INIT("memory keeper");
static struct wait_queue keeper_queue = WAIT_QUEUE_INIT(keeper_queue, "memory keeper");
static bool keeper_woken;                   /* under keeper_lock          */
static bool keeper_running;
/* Tests that count free pages exactly while they drain RAM hold the keeper
 * still (reclaim_hold_keeper_for_tests) until this uptime (ms; 0 not
 * held) - a deadline, so a test that ends early (a failed check returns)
 * can't hold it for good. A run in progress holds keeper_run. */
static uint64_t keeper_held_until;
static struct mutex keeper_run = MUTEX_INIT(keeper_run, "memory keeper run");
/* When a run last found nothing clean to give back (ms; 0 none): RAM full
 * of programs' pages. The next wake-up is then left for the 1 s poll -
 * else every page a program takes would start another walk for nothing. */
static uint64_t futile_at;                  /* written by the keeper only;
                                             * read by reclaim_note_taken */

/* At most this many pages per step: the locks are let go between steps,
 * so a program's fault never waits behind a long walk. */
#define KEEPER_STEP 64

void reclaim_note_taken(void)
{
    if (!__atomic_load_n(&keeper_running, __ATOMIC_ACQUIRE) ||
        pmm_free_pages_now() >= __atomic_load_n(&low_mark, __ATOMIC_RELAXED))
        return;
    /* Its last run found nothing to give back less than a second ago: RAM
     * is full of programs' pages, and the 1 s poll will look again. No
     * wake-up (and no context switch) for every page taken meanwhile. */
    uint64_t futile = __atomic_load_n(&futile_at, __ATOMIC_RELAXED);
    if (futile != 0 && timer_uptime_ms() - futile < 1000)
        return;
    uint64_t flags = spin_lock_irqsave(&keeper_lock);
    if (!keeper_woken) {
        keeper_woken = true;
        wakes++;
        wait_queue_wake_one(&keeper_queue);
    }
    spin_unlock_irqrestore(&keeper_lock, flags);
}

/* Give back clean pages until free RAM is at the high mark, or nothing
 * more can go: the page cache's unmapped pages, the block cache's clean
 * blocks (waiting for its lock: this thread holds none), the pools. False
 * when it had to stop with free RAM still under the high mark. */
static bool keep_free_memory(void)
{
    if (pmm_free_pages_now() >= __atomic_load_n(&low_mark, __ATOMIC_RELAXED))
        return true;
    __atomic_add_fetch(&background_runs, 1, __ATOMIC_RELAXED);
    while (pmm_free_pages_now() < __atomic_load_n(&high_mark, __ATOMIC_RELAXED)) {
        size_t freed = page_cache_reclaim_unmapped(KEEPER_STEP);
        if (freed < KEEPER_STEP)
            freed += block_cache_reclaim(KEEPER_STEP - freed, true);
        if (freed < KEEPER_STEP)
            freed += reclaim_pools();
        /* Nothing clean left: programs' cold pages are compressed (K851).
         * The first walk only clears the accessed bits; a later one, a
         * quarter of a second on, finds which stayed clear. */
        if (freed == 0)
            freed = process_compress_memory(KEEPER_STEP, false);
        __atomic_add_fetch(&background_pages, freed, __ATOMIC_RELAXED);
        if (freed == 0 && pmm_free_pages_now() < __atomic_load_n(&low_mark, __ATOMIC_RELAXED)) {
            /* Before programs are told to give memory back, compress
             * whatever wasn't used since the bits were cleared - even if
             * that was just now (review K851-10: the first walk alone
             * compresses nothing). */
            freed = process_compress_memory(KEEPER_STEP, true);
            __atomic_add_fetch(&background_pages, freed, __ATOMIC_RELAXED);
        }
        if (freed == 0) {
            /* Nothing clean left: ask the programs to give back what
             * they can before an allocation fails (K835). */
            size_t low = __atomic_load_n(&low_mark, __ATOMIC_RELAXED);
            size_t early = low > USER_MEMORY_RESERVE_PAGES
                         ? USER_MEMORY_RESERVE_PAGES + (low - USER_MEMORY_RESERVE_PAGES) / 2
                         : low;
            if (pmm_free_pages_now() < early)
                process_memory_notice();
            return false;           /* direct reclaim's and the out-of-
                                     * memory path's turn */
        }
    }
    return true;
}

static int keeper_main(void *unused)
{
    (void)unused;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&keeper_lock);
        if (!keeper_woken)          /* idle: not hung while nothing to do */
            wait_queue_wait_idle(&keeper_queue, &keeper_lock, timer_deadline_ms(1000));
        keeper_woken = false;
        spin_unlock_irqrestore(&keeper_lock, flags);
        if (futile_at != 0 && timer_uptime_ms() - futile_at < 1000)
            continue;
        mutex_lock(&keeper_run);
        if (timer_uptime_ms() >= __atomic_load_n(&keeper_held_until, __ATOMIC_RELAXED))
            __atomic_store_n(&futile_at, keep_free_memory() ? 0 : timer_uptime_ms(),
                             __ATOMIC_RELAXED);
        mutex_unlock(&keeper_run);
    }
    return 0;                           /* (never: it runs until power-off) */
}

void reclaim_get_stats(struct reclaim_stats *out)
{
    out->low_mark = __atomic_load_n(&low_mark, __ATOMIC_RELAXED);
    out->high_mark = __atomic_load_n(&high_mark, __ATOMIC_RELAXED);
    out->background_runs = __atomic_load_n(&background_runs, __ATOMIC_RELAXED);
    out->background_pages = __atomic_load_n(&background_pages, __ATOMIC_RELAXED);
    out->direct_pages = __atomic_load_n(&direct_pages, __ATOMIC_RELAXED);
    out->wakes = __atomic_load_n(&wakes, __ATOMIC_RELAXED);
}

void reclaim_hold_keeper_for_tests(bool hold)
{
    __atomic_store_n(&keeper_held_until, hold ? timer_uptime_ms() + 60000 : 0,
                     __ATOMIC_RELAXED);
    mutex_lock(&keeper_run);            /* a run already going ends first */
    mutex_unlock(&keeper_run);
}

void reclaim_set_marks_for_tests(size_t low, size_t high)
{
    KASSERT(low <= high);
    __atomic_store_n(&high_mark, low == 0 ? default_high : high, __ATOMIC_RELAXED);
    __atomic_store_n(&low_mark, low == 0 ? default_low : low, __ATOMIC_RELAXED);
    __atomic_store_n(&futile_at, 0, __ATOMIC_RELAXED);     /* (a new start) */
    reclaim_note_taken();
}

size_t reclaim_clean_memory(size_t want, enum reclaim_how how)
{
    /* Both caches take a mutex (at least try one) and free heap blocks:
     * never with a spinlock held or interrupts off (inside the kernel
     * heap's own allocation, for instance), never before the scheduler. */
    if (want == 0 || !sched_started() || !interrupts_enabled() ||
        this_cpu_preempt_count() != 0)
        return 0;
    size_t freed = how == RECLAIM_HARD     ? page_cache_reclaim_hard(want)
                 : how == RECLAIM_MAY_WAIT ? page_cache_reclaim(want)
                                           : page_cache_shrink(want);
    if (freed < want)
        freed += block_cache_reclaim(want - freed, how != RECLAIM_TRY);
    if (freed < want)
        freed += reclaim_pools();
    __atomic_add_fetch(&direct_pages, freed, __ATOMIC_RELAXED);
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
    size_t step = pmm_total_pages() / 256;
    if (step < 256)
        step = 256;
    default_low = USER_MEMORY_RESERVE_PAGES + step;
    default_high = default_low + step;
    low_mark = default_low;
    high_mark = default_high;
    struct thread *t = thread_create("memory keeper", keeper_main, NULL);
    if (t == NULL)
        panic("reclaim_init: can't start the memory keeper thread");
    thread_detach(t);
    __atomic_store_n(&keeper_running, true, __ATOMIC_RELEASE);
}
