/*
 * leakcheck.c - exact memory snapshots for leak tests. See leakcheck.h.
 */
#include "mm/leakcheck.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "sched/thread.h"
#include "drivers/timer.h"

void mem_snapshot_now(struct mem_snapshot *out)
{
    /* The thread count first: a thread that ends between the two reads
     * then shows up as "one thread more than its memory says", which a
     * later mem_settle on this count waits out, never the other way. */
    out->threads = sched_thread_descriptors();
    kheap_trim();
    struct pmm_stats pages;
    pmm_get_stats(&pages);
    struct kheap_stats heap;
    kheap_get_stats(&heap);
    out->free_pages = pages.free_pages;
    vmm_kva_table_census(&out->kernel_tables, &out->empty_kernel_tables);
    out->comparable_pages = out->free_pages + out->kernel_tables + heap.registry_pages;
    out->heap_allocations = heap.live_allocations;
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

bool mem_settle_like(const struct mem_snapshot *before, uint64_t timeout_ms,
                     struct mem_snapshot *out)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    bool settled = mem_settle(before->threads, timeout_ms, out);
    while (settled && timer_ticks() < deadline &&
           (out->comparable_pages != before->comparable_pages ||
            out->heap_allocations != before->heap_allocations)) {
        thread_sleep_ms(20);
        mem_snapshot_now(out);
    }
    return settled;
}
