/*
 * reclaim_test.c - the caches' clean pages are given back when RAM runs
 * short (mm/reclaim.h, K654).
 *
 * The full kernel test run found it: after ~360 tests the block cache
 * held 23 MiB and the page cache 23 MiB of clean copies, /tmp (a ramfs)
 * refused a write with free RAM at its reserve, and Notepad's 50 MB save
 * failed. These tests make the same situation small: clean blocks in the
 * cache, free RAM held down to just above ramfs's reserve, then a write
 * into /tmp that only fits if the cache gives its blocks back.
 * Also the buffer pools (K741): added once, emptied on request.
 */
#include <stdint.h>
#include "mm/reclaim.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "sync/spinlock.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

#define DISK_BLOCKS 512                 /* 2 MiB: 512 cache blocks       */

static uint64_t free_pages_now(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages;
}

static struct block_device *make_disk(const char *name)
{
    struct block_device *dev = ramdisk_create(name, DISK_BLOCKS * 8);
    if (dev != NULL && block_register(dev) < 0) {
        ramdisk_destroy(dev);
        dev = NULL;
    }
    return dev;
}

static void drop_disk(struct block_device *dev)
{
    block_remove_partitions(dev);
    block_unregister(dev);
    ramdisk_destroy(dev);
}

/* Write every block of dev (distinct bytes), sync, then read them all:
 * DISK_BLOCKS clean blocks in the cache. false if a call failed. */
static bool fill_cache(struct block_device *dev, uint8_t *buffer)
{
    for (uint64_t b = 0; b < DISK_BLOCKS; b++) {
        memset(buffer, (int)(b * 7 + 1), 4096);
        if (block_write(dev, b * 8, 8, buffer) < 0)
            return false;
    }
    if (block_sync(dev) < 0)
        return false;
    for (uint64_t b = 0; b < DISK_BLOCKS; b++)
        if (block_read(dev, b * 8, 8, buffer) < 0)
            return false;
    return true;
}

static bool disk_reads_back(struct block_device *dev, uint8_t *buffer)
{
    for (uint64_t b = 0; b < DISK_BLOCKS; b++) {
        if (block_read(dev, b * 8, 8, buffer) < 0)
            return false;
        if (buffer[0] != (uint8_t)(b * 7 + 1) || buffer[4095] != (uint8_t)(b * 7 + 1))
            return false;
    }
    return true;
}

KTEST(block_cache_gives_back_clean_blocks_and_keeps_dirty_ones)
{
    struct block_device *dev = make_disk("ktrecl0");
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(4096);
    if (buffer == NULL) {
        drop_disk(dev);
        KCHECK(buffer != NULL);
    }
    block_cache_drop_clean();
    bool filled = fill_cache(dev, buffer);
    /* Eight blocks changed and not written yet: never dropped. */
    memset(buffer, 0xD1, 4096);
    for (uint64_t b = 0; b < 8 && filled; b++)
        filled = block_write(dev, b * 8, 8, buffer) == 0;
    size_t clean = block_cache_clean_blocks();
    uint64_t free_before = free_pages_now();
    size_t freed = block_cache_reclaim(SIZE_MAX, true);
    uint64_t free_after = free_pages_now();
    struct block_cache_stats stats;
    block_cache_stats(&stats);
    bool dirty_kept = true;
    for (uint64_t b = 0; b < 8 && filled; b++)
        dirty_kept = dirty_kept && block_read(dev, b * 8, 8, buffer) == 0 &&
                     buffer[0] == 0xD1 && buffer[4095] == 0xD1;
    bool synced = block_sync(dev) == 0;
    /* Put the disk's first blocks back as fill_cache wrote them. */
    for (uint64_t b = 0; b < 8; b++) {
        memset(buffer, (int)(b * 7 + 1), 4096);
        synced = synced && block_write(dev, b * 8, 8, buffer) == 0;
    }
    bool reads_back = disk_reads_back(dev, buffer);
    /* Nothing to give back: 0, and asking for 0 is 0. */
    block_cache_drop_clean();
    size_t again = block_cache_reclaim(0, true);
    kfree(buffer);
    drop_disk(dev);

    KCHECK(filled);
    KCHECK(clean >= DISK_BLOCKS - 8);
    KCHECK(freed >= DISK_BLOCKS - 8);
    /* Each block's page went back to the page allocator (others may have
     * taken a few meanwhile: the margin). */
    KCHECK(free_after + 64 >= free_before + DISK_BLOCKS - 8);
    KCHECK(stats.dirty >= 8);
    KCHECK(dirty_kept);
    KCHECK(synced);
    KCHECK(reads_back);
    KCHECK_EQ(again, 0);
}

KTEST(reclaim_gives_nothing_where_it_may_not_sleep)
{
    struct block_device *dev = make_disk("ktrecl1");
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(4096);
    bool filled = buffer != NULL && fill_cache(dev, buffer);
    static struct spinlock lock = SPINLOCK_INIT("reclaim test");
    spin_lock(&lock);
    size_t under_spinlock = reclaim_clean_memory(64, RECLAIM_TRY);
    spin_unlock(&lock);
    size_t freed = reclaim_clean_memory(64, RECLAIM_TRY);
    kfree(buffer);
    drop_disk(dev);
    KCHECK(filled);
    KCHECK_EQ(under_spinlock, 0);
    KCHECK(freed > 0);
}

/*
 * The case Notepad met: free RAM down at ramfs's reserve, clean blocks in
 * the cache. A write of 1 MiB into /tmp takes them; before K654 it was a
 * short write (-ENOSPC) with 2 MiB of clean cache in RAM. And a program's
 * promise (user_memory) counts them as takeable.
 */
KTEST(tmp_takes_clean_cache_blocks_when_ram_is_short)
{
    struct block_device *dev = make_disk("ktrecl2");
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(4096);
    bool filled = buffer != NULL && fill_cache(dev, buffer);
    /* The page cache's clean pages first, so only the block cache can
     * give: what is measured is its part. */
    page_cache_reclaim(SIZE_MAX);
    size_t clean_blocks = block_cache_clean_blocks();

    /* Hold free RAM down to 128 pages above ramfs's reserve: less than
     * the 256 pages the write needs. (The pages are chained through
     * their own first word; the shortage handler stays: it is part of
     * what is tested, and it is only asked when RAM is out.) */
    phys_addr_t held = PHYS_NULL;
    uint64_t held_pages = 0;
    while (free_pages_now() > RAMFS_RESERVE_PAGES + 128) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = held;
        held = page;
        held_pages++;
    }
    uint64_t free_low = free_pages_now();
    struct fs_info info;
    int statfs_err = vfs_statfs("/tmp", &info);

    long written = -1;
    struct vfs_file *f;
    int open_err = vfs_open("/tmp/ktreclaim.bin", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (open_err == 0) {
        written = 0;
        for (int i = 0; i < 256 && filled; i++) {
            memset(buffer, i, 4096);
            long n = vfs_write(f, buffer, 4096);
            if (n != 4096)
                break;
            written += n;
        }
        vfs_close(f);
    }
    size_t clean_after = block_cache_clean_blocks();

    while (held != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(held);
        pmm_free_page(held);
        held = next;
    }
    int unlink_err = vfs_unlink("/tmp/ktreclaim.bin");
    kfree(buffer);
    drop_disk(dev);

    KCHECK(filled);
    KCHECK(clean_blocks >= DISK_BLOCKS);
    KCHECK(held_pages > 0 && free_low <= RAMFS_RESERVE_PAGES + 128);
    /* statfs says the clean blocks are room. */
    KCHECK_EQ(statfs_err, 0);
    KCHECK(info.free_bytes >= (uint64_t)(DISK_BLOCKS + 64) * 4096);
    KCHECK_EQ(open_err, 0);
    KCHECK_EQ(written, 256 * 4096);
    KCHECK(clean_after + 128 <= clean_blocks);
    KCHECK_EQ(unlink_err, 0);
}

/* The fresh review of K654: a program's page fault only TRIED the block
 * cache's lock, so a fault that was promised its page failed whenever
 * another CPU held the lock for a moment, with clean blocks in RAM. With
 * RECLAIM_MAY_WAIT it now waits; the allocator's own handler (RECLAIM_TRY)
 * still only tries. */
static volatile size_t waited_freed;

static int reclaim_waiting(void *argument)
{
    (void)argument;
    waited_freed = block_cache_reclaim(16, true);
    return 0;
}

KTEST(a_programs_reclaim_waits_for_the_block_cache_lock)
{
    struct block_device *dev = make_disk("ktrecl3");
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(4096);
    block_cache_drop_clean();
    bool filled = buffer != NULL && fill_cache(dev, buffer);
    waited_freed = 0;
    block_cache_hold_lock_for_tests(true);
    size_t tried = block_cache_reclaim(16, false);   /* busy: only tries  */
    size_t own = block_cache_reclaim(16, true);      /* ours: never waits */
    struct thread *t = thread_create("reclaim waiter", reclaim_waiting, NULL);
    thread_sleep_ms(20);
    size_t while_held = waited_freed;
    block_cache_hold_lock_for_tests(false);
    int joined = t != NULL ? thread_join(t) : -1;
    block_cache_drop_clean();
    kfree(buffer);
    drop_disk(dev);

    KCHECK(filled);
    KCHECK_EQ(tried, 0);
    KCHECK_EQ(own, 0);
    KCHECK(t != NULL);
    KCHECK_EQ(joined, 0);
    KCHECK_EQ(while_held, 0);
    KCHECK_EQ(waited_freed, 16);        /* it waited, then gave back */
}

/* The same review: reclaim took blocks strictly from the LRU tail and
 * passed by the CLOCK's `referenced` bit, so a block used again and again
 * (a FAT, a folder) went as soon as one read once. Now blocks hit lately
 * go last. */
KTEST(block_reclaim_keeps_blocks_hit_lately)
{
    struct block_device *dev = make_disk("ktrecl4");
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(4096);
    block_cache_drop_clean();
    /* Written, synced: clean, not hit; block 0 first, so at the tail. */
    bool ok = buffer != NULL;
    for (uint64_t b = 0; b < DISK_BLOCKS && ok; b++) {
        memset(buffer, (int)(b * 7 + 1), 4096);
        ok = block_write(dev, b * 8, 8, buffer) == 0;
    }
    ok = ok && block_sync(dev) == 0;
    ok = ok && block_read(dev, 0, 8, buffer) == 0;   /* hit: referenced */
    size_t freed = block_cache_reclaim(16, true);
    struct block_cache_stats before, after;
    block_cache_stats(&before);
    ok = ok && block_read(dev, 0, 8, buffer) == 0;
    block_cache_stats(&after);
    bool right = buffer != NULL && buffer[0] == 1 && buffer[4095] == 1;
    block_cache_drop_clean();
    kfree(buffer);
    drop_disk(dev);

    KCHECK(ok);
    KCHECK_EQ(freed, 16);
    KCHECK_EQ(after.hits, before.hits + 1);         /* still in the cache */
    KCHECK_EQ(after.misses, before.misses);
    KCHECK(right);
}

/* ------------------------------------------------ buffer pools (K741) -- */

static unsigned test_pool_calls;

/* Stays added for the rest of the boot (pools are never removed): it
 * frees nothing, so it says 0 - a shortage must not believe it got
 * pages from it. */
static size_t test_pool_give_back(void)
{
    test_pool_calls++;
    return 0;
}

KTEST(reclaim_empties_each_buffer_pool_once_per_call)
{
    test_pool_calls = 0;
    KCHECK_EQ(reclaim_add_pool(test_pool_give_back), 0);
    KCHECK_EQ(reclaim_add_pool(test_pool_give_back), 0);    /* known: no 2nd slot */
    reclaim_pools();
    KCHECK_EQ(test_pool_calls, 1);
    reclaim_clean_memory(SIZE_MAX, RECLAIM_TRY);    /* asks the pools last */
    KCHECK_EQ(test_pool_calls, 2);
}

/* ----------------------------------------- aging and background (K833-4) -- */

#define AGE_PAGES 64

/* A file of `pages` pages on the test disk, written, synced and opened
 * again read-only (its cache then reads from the disk); NULL without a
 * writable test disk. */
static struct vfs_file *disk_file(const char *path, size_t pages)
{
    struct fs_info info;
    if (vfs_mounted_at("/disk") == NULL || vfs_statfs("/disk", &info) < 0 || info.read_only)
        return NULL;
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return NULL;
    static uint8_t page[PAGE_SIZE];
    bool written = true;
    for (size_t n = 0; n < pages && written; n++) {
        memset(page, (int)(n + 1), sizeof page);
        written = vfs_write(f, page, PAGE_SIZE) == PAGE_SIZE;
    }
    written = written && vfs_file_sync(f) == 0;
    vfs_close(f);
    if (!written || vfs_open(path, FILE_READ, &f) < 0) {
        vfs_unlink(path);
        return NULL;
    }
    return f;
}

/* Read the whole file, a page per read (each read one use of its page). */
static bool read_through(struct vfs_file *f, size_t pages)
{
    static uint8_t page[PAGE_SIZE];
    for (size_t n = 0; n < pages; n++)
        if (vfs_pread(f, (uint64_t)n * PAGE_SIZE, page, PAGE_SIZE) != PAGE_SIZE ||
            page[0] != (uint8_t)(n + 1))
            return false;
    return true;
}

static size_t resident(struct vfs_file *f)
{
    struct page_cache *pc = page_cache_find(f);
    if (pc == NULL)
        return 0;
    size_t pages = page_cache_resident(pc);
    page_cache_put(pc);
    return pages;
}

/*
 * K833: pages are aged across files, and a page used twice outlives a
 * newer one used once. File A is read twice, then file B once; reclaim,
 * until B is gone, must leave A whole - with one list and no second
 * chance, A (the older) would go first.
 */
KTEST(reclaim_keeps_pages_used_twice_over_newer_pages_used_once)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                         /* no test disk on this machine */
    struct vfs_file *a = disk_file("/disk/ktage-a.tmp", AGE_PAGES);
    struct vfs_file *b = disk_file("/disk/ktage-b.tmp", AGE_PAGES);
    KCHECK(a != NULL && b != NULL);
    bool read = a != NULL && b != NULL && read_through(a, AGE_PAGES) &&
                read_through(a, AGE_PAGES) && read_through(b, AGE_PAGES);
    KCHECK(read);
    size_t a_before = read ? resident(a) : 0, b_before = read ? resident(b) : 0;
    /* One page per call, so the walk stops the moment B is gone (pages
     * after B - A's among them, once moved back - are not reached). */
    for (int round = 0; read && round < 65536 && resident(b) > 0; round++)
        if (page_cache_reclaim(1) == 0)
            break;
    size_t a_after = read ? resident(a) : 0, b_after = read ? resident(b) : 0;
    if (a != NULL) {
        vfs_close(a);
        vfs_unlink("/disk/ktage-a.tmp");
    }
    if (b != NULL) {
        vfs_close(b);
        vfs_unlink("/disk/ktage-b.tmp");
    }
    KCHECK_EQ(a_before, AGE_PAGES);
    KCHECK_EQ(b_before, AGE_PAGES);
    KCHECK_EQ(b_after, 0);
    KCHECK_EQ(a_after, AGE_PAGES);
}

/*
 * K834: below the low mark the memory keeper gives back clean cache by
 * itself, up to the high mark - no allocation has to fail or dip into
 * the reserve first. The marks are set just above free RAM now; a file's
 * clean pages are there to give.
 */
KTEST(the_memory_keeper_gives_back_cache_below_the_low_mark)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                         /* no test disk on this machine */
    struct vfs_file *f = disk_file("/disk/ktkeep.tmp", 4 * AGE_PAGES);
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    KCHECK(read_through(f, 4 * AGE_PAGES));
    struct reclaim_stats before, after;
    reclaim_get_stats(&before);
    size_t now = (size_t)pmm_free_pages_now();
    reclaim_set_marks_for_tests(now + AGE_PAGES, now + 2 * AGE_PAGES);
    for (int waited = 0; waited < 300; waited++) {
        reclaim_get_stats(&after);
        if (after.background_pages - before.background_pages >= AGE_PAGES)
            break;
        thread_sleep_ms(10);
    }
    reclaim_set_marks_for_tests(0, 0);
    reclaim_get_stats(&after);
    vfs_close(f);
    vfs_unlink("/disk/ktkeep.tmp");
    KCHECK(after.background_runs > before.background_runs);
    KCHECK(after.background_pages - before.background_pages >= AGE_PAGES);
    /* Back to the boot marks: above the reserve, in order. */
    KCHECK(after.low_mark > USER_MEMORY_RESERVE_PAGES);
    KCHECK(after.high_mark > after.low_mark);
}

/*
 * Review of K833: a small file read whole again and again starts each
 * read on the page the last one used - and was counted as used once,
 * so it went before a newer file read only once. A read that starts
 * anywhere but where the last one stopped is a new use.
 */
KTEST(a_small_file_read_whole_twice_outlives_a_newer_one_read_once)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                         /* no test disk on this machine */
    struct vfs_file *a = disk_file("/disk/ktage-s.tmp", 1);
    struct vfs_file *b = disk_file("/disk/ktage-t.tmp", 8);
    KCHECK(a != NULL && b != NULL);
    bool read = a != NULL && b != NULL && read_through(a, 1) && read_through(a, 1) &&
                read_through(b, 8);
    KCHECK(read);
    for (int round = 0; read && round < 65536 && resident(b) > 0; round++)
        if (page_cache_reclaim(1) == 0)
            break;
    size_t a_after = read ? resident(a) : 0, b_after = read ? resident(b) : 0;
    if (a != NULL) {
        vfs_close(a);
        vfs_unlink("/disk/ktage-s.tmp");
    }
    if (b != NULL) {
        vfs_close(b);
        vfs_unlink("/disk/ktage-t.tmp");
    }
    KCHECK_EQ(b_after, 0);
    KCHECK_EQ(a_after, 1);
}

/*
 * Review of K834: with nothing clean left to give back (RAM full of
 * programs' pages), the memory keeper was still woken for every page a
 * program took. After a run that gave back nothing, a second passes
 * before it is woken again. (Marks above all RAM: nothing can reach
 * them, so the run ends with nothing more to give.)
 */
KTEST(the_memory_keeper_is_not_woken_again_while_nothing_is_left)
{
    struct reclaim_stats before, after;
    reclaim_get_stats(&before);
    size_t all = (size_t)pmm_total_pages();
    reclaim_set_marks_for_tests(all, all);
    /* Wait for the run to end with nothing more to give (each step gives
     * nothing twice in a row at the end: the runs counter moves once). */
    uint64_t pages = before.background_pages;
    for (int waited = 0; waited < 300; waited++) {
        thread_sleep_ms(10);
        reclaim_get_stats(&after);
        if (after.background_runs > before.background_runs && after.background_pages == pages)
            break;
        pages = after.background_pages;
    }
    thread_sleep_ms(20);
    reclaim_get_stats(&before);
    for (int i = 0; i < 100; i++)
        reclaim_note_taken();
    reclaim_get_stats(&after);
    reclaim_set_marks_for_tests(0, 0);
    KCHECK_EQ(after.wakes, before.wakes);
}

/*
 * K845: a mapped page a running program keeps using is kept; mapped pages
 * nobody uses go. maptest maps a 64-page file and keeps reading its first
 * 16 pages; reclaim then runs a page at a time (mapped pages allowed)
 * until the other 48 are gone. After every step none of the 16 may be
 * missing - without the accessed bits, the oldest mapped pages (the hot
 * ones, read first) were taken first, and the program read them back.
 */
#define HOT_FILE  "/disk/kthot.tmp"
#define HOT_READY "/tmp/kthot.ready"
#define HOT_PAGES 64
#define HOT_USED  16

/* Reads of the hot pages (page n holds the byte n + 1 throughout). */
static volatile size_t hot_reads;

static long count_hot_reads(void *bytes, long read)
{
    const uint8_t *b = bytes;
    if (read == PAGE_SIZE && b[0] >= 1 && b[0] <= HOT_USED && b[PAGE_SIZE - 1] == b[0])
        __atomic_add_fetch(&hot_reads, 1, __ATOMIC_RELAXED);
    return read;
}

static size_t hot_present(struct page_cache *pc, uint64_t from, uint64_t to)
{
    size_t n = 0;
    for (uint64_t i = from; i < to; i++)
        n += page_cache_has(pc, i);
    return n;
}

KTEST(reclaim_keeps_mapped_pages_a_program_uses_and_takes_the_rest)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                         /* no test disk on this machine */
    struct vfs_file *f = disk_file(HOT_FILE, HOT_PAGES);
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    vfs_unlink(HOT_READY);
    const char *argv[] = { "maptest", "hot", HOT_FILE, "64", "16", HOT_READY };
    /* As root: the test disk's folder is root's (the account is not what
     * this test is about). */
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    int spawned = process_spawn_as("maptest", argv, 6, NULL, "/", 0, &root, &p);
    struct file_info info;
    uint64_t deadline = timer_deadline_ms(10000);
    while (spawned == 0 && vfs_stat(HOT_READY, &info) < 0 && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool ready = spawned == 0 && vfs_stat(HOT_READY, &info) == 0;
    if (!ready && p != NULL) {
        int code = -99999;
        if (process_wait(p, &code, true, 0) >= 0)
            kprintf("    maptest hot ended early: exit code %d\n", code);
    }
    thread_sleep_ms(50);                /* (its loop under way) */

    struct page_cache *pc = page_cache_find(f);
    size_t cold_before = pc != NULL ? hot_present(pc, HOT_USED, HOT_PAGES) : 0;
    size_t lost = 0;                    /* steps after which a hot page was gone */
    int rounds = 0;
    /* A step at a time, each followed by 2 ms - twice the program's round
     * - so a page it uses is always used between two looks at it (a page
     * looked at again before its program could touch it is rightly seen
     * as unused). At most 60 s. */
    uint64_t give_up = timer_deadline_ms(60000);
    for (; ready && pc != NULL && timer_ticks() < give_up &&
           hot_present(pc, HOT_USED, HOT_PAGES) > 0; rounds++) {
        /* A call may meet only pages programs use (their code too) and
         * free nothing; it moved them up, so the next call goes further -
         * as a real caller asks again. */
        (void)page_cache_reclaim(1);
        if (hot_present(pc, 0, HOT_USED) < HOT_USED)
            lost++;
        thread_sleep_ms(2);
    }
    kprintf("    %d steps, a used page missing after %lu of them\n", rounds,
            (unsigned long)lost);
    size_t cold_after = pc != NULL ? hot_present(pc, HOT_USED, HOT_PAGES) : HOT_PAGES;
    size_t hot_after = pc != NULL ? hot_present(pc, 0, HOT_USED) : 0;
    /* The last resort before a program is warned or ended takes them too
     * (review K845-4): the program reads them back. */
    hot_reads = 0;
    page_cache_set_read_hook_for_tests(count_hot_reads);
    if (ready && pc != NULL)
        page_cache_reclaim_hard(SIZE_MAX);
    thread_sleep_ms(200);               /* its rounds read them again */
    page_cache_set_read_hook_for_tests(NULL);
    size_t read_back = hot_reads;
    if (pc != NULL)
        page_cache_put(pc);
    if (p != NULL) {
        int code;
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
    }
    vfs_close(f);
    vfs_unlink(HOT_FILE);
    vfs_unlink(HOT_READY);

    KCHECK_EQ(spawned, 0);
    KCHECK(ready);
    KCHECK_EQ(cold_before, HOT_PAGES - HOT_USED);
    KCHECK_EQ(cold_after, 0);           /* the unused mapped pages went */
    KCHECK_EQ(lost, 0);                 /* the used ones never did */
    KCHECK_EQ(hot_after, HOT_USED);
    KCHECK(read_back > 0);
}
