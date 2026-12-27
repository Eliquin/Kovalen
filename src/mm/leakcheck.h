/*
 * leakcheck.h - measuring memory exactly, for tests that look for leaks.
 *
 * A leak test does some work (start programs, open files, run the system
 * call fuzzer) and then checks that the kernel got every page back. That
 * only works if "every page back" is a stable number. Ten things used to
 * make it wobble even when nothing leaked (debt K11; 6 and 7: K222; 8: K355;
 * 9: K375; 10: K450):
 *
 *   1. Clean-up that happens LATER. A finished thread's stack and
 *      descriptor are freed by the next thread on its CPU; a terminal's
 *      shell thread ends a moment after its window let go. A fixed sleep
 *      ("30 ms should do") is a guess that fails on a busy machine.
 *      Instead we wait until the number of thread descriptors is back to
 *      where it was (sched_thread_descriptors): then every thread the work
 *      caused is completely gone, stack and all. Background work that
 *      outlives the test that started it is waited for in each snapshot
 *      too: the firewall saving a rule, and the sound of a program that
 *      has ended fading out before its stream is freed (K510).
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
 *   6. The pages of page caches still IN USE: a file a live program maps
 *      (its own image above all) or someone has open. A program that
 *      lives through the measurement - a service such as accountk -
 *      brings a page of its code in when it runs that code, the first
 *      time or again after the page was taken back (page_cache_reclaim
 *      under memory pressure takes clean pages even from live mappings),
 *      and the page stays while it runs: memory in use, not lost. The
 *      fuzz test showed it with 4 processors: accountk answered one of
 *      the fuzzer's requests with its request loop's code page reclaimed
 *      since the warm-up, and the run ended one heap block (the page's
 *      record) "short" for good. Each cache page is exactly one heap
 *      block and one page, counted by the cache (page_cache_pages):
 *      `cache_pages`. They are left out of `heap_allocations` and
 *      counted as in use in `comparable_pages`.
 *      A cache that is never given back still shows: its own heap blocks
 *      (the cache, its open, its path) are counted as before.
 *   7. The heap's slab pages (pages cut into small objects). Like the
 *      kernel tables (3.), how many there are depends on WHERE the live
 *      objects lie: the same objects packed into fewer slabs, or spread
 *      over one more (as the 63 new records of a cache that just grew by 63
 *      pages may need), and empty ones go back at once (kheap_trim). So
 *      they are counted as in use; the objects in them are still
 *      counted one by one (`heap_allocations`), so a lost one shows.
 *
 *   8. Freed kernel blocks waiting for their batched TLB flush (vmm.c,
 *      "DEFERRED FREES", K355). Their frames count as free already
 *      (pmm.h, DEFERRED PAGES), but their page tables stay until the
 *      flush, which may come at any moment. Each snapshot runs that
 *      flush first.
 *
 *   9. The block cache (block/block.h): every disk block read or written
 *      stays cached, one heap block and one page each, until the cache
 *      (bounded: max_blocks, twice that at most) reuses it. The kernel's
 *      own disk work goes on during any test: the log keeper
 *      (fs/logkeep.h) writes the kernel log to the system disk every
 *      2 s, the disk flusher syncs every 5 s, and a FAT volume's sync
 *      reads its FSInfo sector. So a test whose programs merely LOG
 *      something (a crash report: crashme, ipcchild) can end with one
 *      more block cached than it began with, for good - K375, found with
 *      the heap's allocation record (kheap_track.h): +1 to 3 blocks from
 *      flusher_main -> vfs_sync_all -> fat_sync -> block_read -> new_block.
 *      The cache's block count is read with the other counts
 *      (`disk_cache_blocks`); a test that does no disk work of its own
 *      compares the counts apart from it (mem_heap_apart_from_disk_cache,
 *      mem_pages_apart_from_disk_cache, mem_settle_like_apart_from_disk_cache).
 *      The plain counts still include it: a test of the block layer
 *      itself sees a cache block it failed to free.
 *
 *  10. Two counts read apart (K450). A kernel block freed between the
 *      free-page count and the table census moved its page table from
 *      "table" to "free" between the two readings, so it was in neither
 *      (mm_stress: "tables 7/6, free pages equal"). Both are read in one
 *      hold of the kernel area's lock now (vmm_kva_table_census).
 *      And programs still being taken apart give their memory back on
 *      their own time: each snapshot waits for them first.
 *
 *  11. LIVE programs' page tables (K222). Reclaim (mm/reclaim.h) may take
 *      every mapped page of a 2 MiB range of a program that lives on -
 *      also one of an earlier test's - and then frees the page table that
 *      held them (vmm_unmap_if); it comes back only when the program
 *      touches the range again. Seen once in five 4-CPU runs of
 *      running_out_of_ram_at_first_touch_ends_only_that_program: one page
 *      more free, heap equal. Programs' table pages are counted as in use
 *      (`user_tables`, vmm_user_table_pages). A program that ends frees
 *      its tables with its space, so the count drops back; a lost address
 *      space still shows through its own pages and heap blocks.
 *
 * What remains is exact: the same work, done again, must give back the
 * same number of comparable pages - not "about the same". A page that a
 * process, a thread or a heap block really lost still shows up as a
 * difference.
 */
#ifndef MM_LEAKCHECK_H
#define MM_LEAKCHECK_H

#include <stdbool.h>
#include <stdint.h>

struct mem_snapshot {
    uint64_t free_pages;            /* page allocator: free right now        */
    uint64_t kernel_tables;         /* KVA page tables (vmm_kva_table_census) */
    uint64_t user_tables;           /* programs' page tables (11.)            */
    uint64_t empty_kernel_tables;   /* of those, mapping nothing: must be 0   */
    uint64_t comparable_pages;      /* free_pages + kernel_tables +
                                       user_tables + the heap
                                       register's and slab pages + the pages
                                       of caches in use (above)              */
    uint64_t heap_allocations;      /* kernel heap: live objects, but not the
                                       records of cache_pages (above)         */
    uint64_t cache_pages;           /* pages of page caches in use (6.)      */
    uint64_t threads;               /* thread descriptors that exist         */
    uint64_t disk_cache_blocks;     /* block cache blocks (9.): one heap
                                       object and one page each, both
                                       counted in the numbers above          */
};

/* The heap objects and comparable pages, the block cache left out (9.):
 * for tests that do no disk work themselves. */
static inline uint64_t mem_heap_apart_from_disk_cache(const struct mem_snapshot *s)
{
    return s->heap_allocations - s->disk_cache_blocks;
}

static inline uint64_t mem_pages_apart_from_disk_cache(const struct mem_snapshot *s)
{
    return s->comparable_pages + s->disk_cache_blocks;
}

/*
 * Empty both caches of disk copies: the page cache's clean pages and the
 * block cache's clean blocks. Since K654 both are given back when RAM runs
 * short (mm/reclaim.h), and both count as takeable for a program's
 * promise: a test that takes the RAM away (grab ... down to a reserve)
 * drops them first, or a program still gets pages out of them. The block
 * cache then fills again with whatever the system writes meanwhile (the
 * log keeper, 9.), so such a test compares apart from the disk cache.
 */
void mem_drop_caches(void);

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

/* mem_settle_like, but comparing the counts apart from the block cache
 * (9.): mem_heap_apart_from_disk_cache, mem_pages_apart_from_disk_cache. */
bool mem_settle_like_apart_from_disk_cache(const struct mem_snapshot *before,
                                           uint64_t timeout_ms, struct mem_snapshot *out);

/* Wait (bounded) for work earlier tests left running that gives memory
 * back on its own time: the firewall saving a rule, an ended program's
 * sound, programs being taken apart (K450), ended threads not yet
 * cleaned up. mem_snapshot_now does it first; tests that count memory
 * their own way (mm_stress) call it before each count. mem_settle_like
 * runs it once (in mem_settle), not at each of its retries. If programs
 * are still being taken apart when its wait runs out, it says so. */
void mem_wait_for_ended_work(void);

/* Tests: how many times mem_wait_for_ended_work has run. */
uint64_t mem_test_ended_work_waits(void);

/* The snapshot as it is now, after the waits above and trimming the
 * caches: the starting point, before the work. Free pages and kernel
 * tables are read in one hold of the kernel area's lock (vmm.h, K450). */
void mem_snapshot_now(struct mem_snapshot *out);

#endif
