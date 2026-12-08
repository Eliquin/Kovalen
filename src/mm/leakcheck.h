/*
 * leakcheck.h - measuring memory exactly, for tests that look for leaks.
 *
 * A leak test does some work (start programs, open files, run the system
 * call fuzzer) and then checks that the kernel got every page back. That
 * only works if "every page back" is a stable number. Five things used to
 * make it wobble even when nothing leaked (debt K11):
 *
 *   1. Clean-up that happens LATER. A finished thread's stack and
 *      descriptor are freed by the next thread on its CPU; a terminal's
 *      shell thread ends a moment after its window let go. A fixed sleep
 *      ("30 ms should do") is a guess that fails on a busy machine.
 *      Instead we wait until the number of thread descriptors is back to
 *      where it was (sched_thread_descriptors): then every thread the work
 *      caused is completely gone, stack and all.
 *   2. Caches that keep free memory on purpose. The kernel heap keeps one
 *      empty slab per size class for quick reuse; whether one is cached at
 *      the moment of measuring depends on the order of the last frees.
 *      kheap_trim() gives them back before each measurement.
 *   3. Kernel page tables. Each 2 MiB of the kernel's allocation area
 *      (thread stacks, large heap blocks) needs a page table while
 *      anything in it is mapped. They used to be kept forever once made
 *      (debt K6: up to 512 pages, more lost after every burst of
 *      allocations). vmm.c now frees each one when it empties - and
 *      `empty_kernel_tables` checks it really does. But how many exist at
 *      a given moment still depends on WHERE the live blocks lie: the same
 *      blocks spread over three 2 MiB stretches need three tables, packed
 *      into two need two. So those pages are counted as in use, not as
 *      free or lost: `comparable_pages` = free pages + kernel tables.
 *   4. The heap's register of large blocks (kheap.c). It is a hash table
 *      rebuilt when it fills, at a size set by how many large blocks are
 *      alive at THAT moment: 2 pages for up to 63 blocks, 3 for up to 127,
 *      and so on. A burst of work that happens to peak just over the
 *      line leaves it a page bigger, until a later rebuild
 *      at a quieter moment makes it smaller again. Its pages are counted
 *      like the kernel tables. The blocks themselves are still counted
 *      one by one (`heap_allocations`), so a lost large block still shows.
 *   5. Page caches nobody uses (mm/page_cache.h, debt K91): a file read
 *      once keeps its pages, an open and a few heap blocks, for the next
 *      read. Which files are kept depends on what ran before; they are
 *      all dropped before each measurement.
 *
 * What remains is exact: the same work, done again, must give back the
 * same number of comparable pages - not "about the same". A page that a
 * process, a thread, a heap block or a user page table really lost still
 * shows up as a difference.
 */
#ifndef MM_LEAKCHECK_H
#define MM_LEAKCHECK_H

#include <stdbool.h>
#include <stdint.h>

struct mem_snapshot {
    uint64_t free_pages;            /* page allocator: free right now        */
    uint64_t kernel_tables;         /* KVA page tables (vmm_kva_table_census) */
    uint64_t empty_kernel_tables;   /* of those, mapping nothing: must be 0   */
    uint64_t comparable_pages;      /* free_pages + kernel_tables + the heap
                                       register's pages (above)              */
    uint64_t heap_allocations;      /* kernel heap: live objects             */
    uint64_t threads;               /* thread descriptors that exist         */
};

/*
 * Wait until exactly `threads` thread descriptors exist (at most
 * `timeout_ms`), release the heap's cached empty slabs, and take the
 * snapshot. Returns false - with the snapshot still filled in - if the
 * threads did not go away in time: then the snapshot is not comparable,
 * and the caller should report a thread that never ended.
 * Pass the `threads` of an earlier snapshot to compare against it.
 */
bool mem_settle(uint64_t threads, uint64_t timeout_ms, struct mem_snapshot *out);

/*
 * mem_settle, then - if the comparable pages or the heap objects still
 * differ from `before` - measure again every 20 ms until they match or
 * `timeout_ms` has passed. Why: with several CPUs the rest of the kernel
 * keeps working while a test measures (a driver, the network stack, a
 * timer), and a page it holds for a moment looks like one page lost. A
 * real leak never comes back, so waiting for "equal" still catches it;
 * it only stops the test failing on memory that was merely busy.
 * Returns what mem_settle returned; the caller compares `out` itself.
 */
bool mem_settle_like(const struct mem_snapshot *before, uint64_t timeout_ms,
                     struct mem_snapshot *out);

/* The snapshot as it is now, after trimming the caches (no waiting): the
 * starting point, before the work. */
void mem_snapshot_now(struct mem_snapshot *out);

#endif
