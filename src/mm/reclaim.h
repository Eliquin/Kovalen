/*
 * reclaim.h - giving back RAM that only holds copies (K654).
 *
 * Two caches keep copies of what is on the disks, in RAM nobody else is
 * using: the PAGE CACHE (mm/page_cache.h: file pages, kept after use for
 * the next read) and the BLOCK CACHE (block/block.h: disk blocks - FAT
 * tables, folders, ext4's metadata - for every file system). Their clean
 * pages can be dropped at any moment and read again later, so when RAM
 * runs short they are what is given back first - for every kind of
 * memory: a program's page (user_page_alloc), a file in /tmp (ramfs is
 * RAM), the kernel's own allocations (the page allocator's shortage
 * handler).
 *
 * Before K654 only the page cache was asked, and only by programs and
 * the kernel: the block cache (up to an eighth of RAM, twice that at its
 * hard cap) was never given back, and a ramfs write asked nobody - /tmp
 * was "full" while 45 MiB of clean cache sat in RAM, and Notepad's 50 MB
 * save into /tmp failed after the ~360 tests that filled both caches.
 *
 * ORDER: the page cache's clean pages first (idle caches' pages, then
 * pages nobody maps; mapped ones too only with RECLAIM_MAY_WAIT), then the
 * block cache's clean blocks, least recently used first, then the
 * buffer POOLS (below). Dirty data is never dropped and never written
 * from here (that would wait for a disk).
 *
 * POOLS (K741). A few places keep freed buffers for the next caller
 * instead of handing them back (the file calls' 16 KiB bounce buffers,
 * proc/syscall_file.c: allocating one maps pages). They hold no data
 * anyone needs, so they are given back too when RAM is short, and the
 * leak tests empty them before each count (mm/leakcheck.c): a pool that
 * one test filled must not count as another test's leak.
 */
#ifndef MM_RECLAIM_H
#define MM_RECLAIM_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum reclaim_how {
    /* Only TRY each lock, never sleep for one, and leave pages a program
     * maps alone: for a caller that may hold any lock of a file system,
     * a cache or the allocators' (ramfs's write, the page allocator). */
    RECLAIM_TRY,
    /* Wait for the page caches' list and take mapped clean pages too
     * (their mappings are removed; they fault back in): only for a
     * caller holding none of those locks (a program's page fault). */
    RECLAIM_MAY_WAIT,
    /* As RECLAIM_MAY_WAIT, and mapped pages a program used lately go too
     * (K845: they are kept otherwise): the fault path's last step before
     * a program is warned or ended. */
    RECLAIM_HARD,
};

/* Give back up to `want` clean pages; returns how many went back to the
 * page allocator. Thread context, may sleep (RECLAIM_TRY only when a
 * lock is free); 0 where the scheduler isn't running, interrupts are off
 * or a spinlock is held. */
size_t reclaim_clean_memory(size_t want, enum reclaim_how how);

/* How many pages reclaim_clean_memory could give back right now (a
 * snapshot: pages in use at this moment are counted too). */
size_t reclaim_clean_pages(void);

/* A pool's "give everything back" function: frees what the pool keeps
 * and returns how many pages that was (roughly: large heap blocks round
 * up). Thread context; it may take a spinlock but must not sleep. */
typedef size_t (*reclaim_pool_fn)(void);

/* Add a pool (once per pool; later calls with the same function do
 * nothing). Returns 0, or -ENOSPC beyond RECLAIM_POOLS_MAX - a build
 * error in practice, asserted by the tests. */
#define RECLAIM_POOLS_MAX 8
int reclaim_add_pool(reclaim_pool_fn give_back);

/* Empty every pool; returns the pages given back. */
size_t reclaim_pools(void);

/*
 * BACKGROUND RECLAIM (K834). Reclaim used to run only when an allocation
 * failed or a program's page would dip into the reserve: the program that
 * met the line paid for all of it, inside its fault. Now a kernel thread,
 * "memory keeper", keeps free RAM above a LOW mark: when free pages fall
 * below it (seen by user_page_alloc and the page cache on every page they
 * take, and by the thread itself each second) it gives back clean cache
 * pages - nobody's mapped ones - until free RAM is back at the HIGH mark,
 * or nothing more can go. Linux's kswapd does the same between its low
 * and high watermarks (mm/vmscan.c; read, not copied). The marks sit
 * above the reserve:
 *     low  = reserve + max(RAM / 256, 256 pages)
 *     high = low     + max(RAM / 256, 256 pages)
 * (16 GiB of RAM: 64 MiB, then 128 MiB above the reserve). Direct reclaim
 * stays as it was, for a burst faster than the thread.
 */
struct reclaim_stats {
    uint64_t low_mark;          /* pages                                  */
    uint64_t high_mark;
    uint64_t background_runs;   /* times the thread found free < low      */
    uint64_t background_pages;  /* pages it gave back                     */
    uint64_t direct_pages;      /* pages given back inside an allocation  */
    uint64_t wakes;             /* times the thread was woken (not polls) */
};
void reclaim_get_stats(struct reclaim_stats *out);

/* Free pages may have fallen below the low mark: wake the thread if so.
 * One lock-free read when they haven't; any thread context. */
void reclaim_note_taken(void);

/* Tests that count free pages exactly while draining RAM: hold the thread
 * still (true; returns once a run in progress has ended; at most 60 s) or
 * let it go. */
void reclaim_hold_keeper_for_tests(bool hold);

/* Tests: set the marks (0, 0: back to the defaults) and wake the thread. */
void reclaim_set_marks_for_tests(size_t low, size_t high);

/* Make reclaim_clean_memory(RECLAIM_TRY) the page allocator's shortage
 * handler (pmm_set_shortage_handler), work out the marks and start the
 * background thread. Once, at boot, after block_init. */
void reclaim_init(void);

#endif
