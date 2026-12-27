/*
 * leakcheck.c - exact memory snapshots for leak tests. See leakcheck.h.
 */
#include <stdint.h>
#include "mm/leakcheck.h"
#include "mm/reclaim.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/page_cache.h"
#include "block/block.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "net/firewall.h"
#include "drivers/audio/audio.h"
#include "proc/process.h"
#include "lib/kprintf.h"

/* How long a snapshot waits for ended threads to be cleaned up. */
#define DEAD_THREADS_WAIT_MS 3000
#define STEADY_MS            100
/* How long it waits for programs being taken apart (K450). */
#define ENDING_WAIT_MS       3000

/* How many times the waits below ran (tests: mem_test_ended_work_waits). */
static uint64_t ended_work_waits;

uint64_t mem_test_ended_work_waits(void)
{
    return __atomic_load_n(&ended_work_waits, __ATOMIC_RELAXED);
}

void mem_wait_for_ended_work(void)
{
    __atomic_add_fetch(&ended_work_waits, 1, __ATOMIC_RELAXED);
    /* Background work an earlier test started and that allocates on its
     * own time: the firewall writes a saved rule in its thread after the
     * test that added it has returned (G7b; it moved the system-wide
     * counts of the memory tests, 16 December 2026). Waited for first. */
    firewall_test_settle(5000);
    /* A program's sound fades out after it has ended, and its stream is
     * freed only then (audio.c, audio_test_settle): the ABI probe's
     * AUDIO_PLAY stream, 2 heap objects, went during the next test's
     * count now and then (K510). */
    audio_test_settle(2000);
    /* Programs still being taken apart (K450, K590): an earlier test's
     * crashed or killed program gives its memory back on its own time -
     * a count taken meanwhile can never be matched again. At most
     * ENDING_WAIT_MS (a program killed while suspended may take longer:
     * the line below says so, and the count may then include its memory). */
    uint64_t ending_deadline = timer_deadline_ms(ENDING_WAIT_MS);
    size_t ending;
    while ((ending = process_ending_count()) != 0 && timer_ticks() < ending_deadline)
        thread_sleep_ms(2);
    if (ending != 0)
        kprintf("    (%zu program(s) still being taken apart after %u ms: the memory count "
                "may include theirs)\n", ending, (unsigned)ENDING_WAIT_MS);
    /* Ended threads still being cleaned up hold their stacks, FPU areas
     * and descriptors, and their programs' memory: a count taken then
     * includes memory that is about to come back, and a later count can
     * never match it again (the rare "+4 pages" of the futex test: one
     * thread stack). Wait for them first - until none is left, or the
     * number has not moved for STEADY_MS (a thread whose handle someone
     * keeps stays "dead, not freed" on purpose), at most 3 s. */
    uint64_t deadline = timer_deadline_ms(DEAD_THREADS_WAIT_MS);
    uint64_t dead = sched_dead_threads(), steady_since = timer_uptime_ms();
    while (dead != 0 && timer_ticks() < deadline &&
           timer_uptime_ms() - steady_since < STEADY_MS) {
        thread_sleep_ms(2);
        uint64_t now_dead = sched_dead_threads();
        if (now_dead != dead) {
            dead = now_dead;
            steady_since = timer_uptime_ms();
        }
    }
}

/* The counts alone, without the waits: mem_snapshot_now after them, and
 * settle_like's retries (the waits once per settle, not once per 20 ms
 * retry: each can take seconds, and a settle must keep to its time-out). */
static void snapshot_counts(struct mem_snapshot *out)
{
    /* The thread count first: a thread that ends between the two reads
     * then shows up as "one thread more than its memory says", which a
     * later mem_settle on this count waits out, never the other way. */
    out->threads = sched_thread_descriptors();
    page_cache_drop_idle(NULL, NULL, NULL);
    /* Buffers kept for reuse (reclaim.h, POOLS; K741): a pool an earlier
     * test - or this one - filled would otherwise make the counts depend
     * on which tests ran before. Emptied before the heap is trimmed. */
    reclaim_pools();
    kheap_trim();
    /* Freed kernel blocks waiting for their batched flush (leakcheck.h,
     * 8.): flushed now, so a flush between the counts below cannot move
     * a page table from one of them to another. */
    vmm_kva_purge();
    /* The caches in use (leakcheck.h, 6.) can grow or shrink while we
     * read the rest: read their page count before and after the other
     * counts, and again if it moved, so a page is not left out of one
     * count and kept in another. (A page half made or half freed at that
     * moment can still be; mem_settle_like measures again.) */
    /* The block cache's count the same way (leakcheck.h, 9.). */
    struct pmm_stats pages;
    struct kheap_stats heap;
    struct block_cache_stats blocks, blocks_again;
    uint64_t cached, tables, empty_tables, user_tables;
    for (int attempt = 0;; attempt++) {
        cached = page_cache_pages();
        user_tables = vmm_user_table_pages();
        block_cache_stats(&blocks);
        /* The free pages with the kernel tables, in one hold of the
         * kernel area's lock (vmm.h, K450). */
        vmm_kva_table_census(&tables, &empty_tables, &pages);
        kheap_get_stats(&heap);
        block_cache_stats(&blocks_again);
        if ((page_cache_pages() == cached && blocks_again.blocks == blocks.blocks &&
             vmm_user_table_pages() == user_tables) ||
            attempt == 9)
            break;
    }
    out->disk_cache_blocks = blocks.blocks;
    out->free_pages = pages.free_pages;
    out->cache_pages = cached;
    out->kernel_tables = tables;
    out->user_tables = user_tables;
    out->empty_kernel_tables = empty_tables;
    out->comparable_pages = out->free_pages + out->kernel_tables + user_tables +
                            heap.registry_pages + heap.slab_pages + cached;
    out->heap_allocations = heap.live_allocations - cached;
}

void mem_snapshot_now(struct mem_snapshot *out)
{
    mem_wait_for_ended_work();
    snapshot_counts(out);
}

void mem_drop_caches(void)
{
    /* Idle caches whole (5.), not only their pages: a cache a reclaim
     * emptied goes only at the next page_cache_put, with its heap blocks,
     * which could fall inside a measurement. */
    page_cache_drop_idle(NULL, NULL, NULL);
    page_cache_reclaim(SIZE_MAX);
    block_cache_drop_clean();
}

bool mem_settle(uint64_t threads, uint64_t timeout_ms, struct mem_snapshot *out)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    bool settled;
    while (!(settled = sched_thread_descriptors() <= threads) && timer_ticks() < deadline)
        thread_sleep_ms(5);
    mem_snapshot_now(out);
    return settled;
}

/* Do `a` and `b` agree, in the counts mem_settle_like compares? With
 * `apart_from_disk_cache`, the block cache's blocks are left out of both
 * (leakcheck.h, 9.). */
static bool alike(const struct mem_snapshot *a, const struct mem_snapshot *b,
                  bool apart_from_disk_cache)
{
    if (!apart_from_disk_cache)
        return a->comparable_pages == b->comparable_pages &&
               a->heap_allocations == b->heap_allocations;
    return mem_pages_apart_from_disk_cache(a) == mem_pages_apart_from_disk_cache(b) &&
           mem_heap_apart_from_disk_cache(a) == mem_heap_apart_from_disk_cache(b);
}

static bool settle_like(const struct mem_snapshot *before, uint64_t timeout_ms,
                        struct mem_snapshot *out, bool apart_from_disk_cache)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    bool settled = mem_settle(before->threads, timeout_ms, out);
    while (settled && timer_ticks() < deadline &&
           !alike(out, before, apart_from_disk_cache)) {
        thread_sleep_ms(20);
        snapshot_counts(out);
    }
    return settled;
}

bool mem_settle_like(const struct mem_snapshot *before, uint64_t timeout_ms,
                     struct mem_snapshot *out)
{
    return settle_like(before, timeout_ms, out, false);
}

bool mem_settle_like_apart_from_disk_cache(const struct mem_snapshot *before,
                                           uint64_t timeout_ms, struct mem_snapshot *out)
{
    return settle_like(before, timeout_ms, out, true);
}
