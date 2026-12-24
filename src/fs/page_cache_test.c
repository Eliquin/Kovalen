/*
 * page_cache_test.c - files keep their page cache after use (debt K91,
 * mm/page_cache.h), on a FAT32 RAM disk: a second read needs no file
 * system, and nothing cached ever shows what the file no longer says.
 *
 * page_cache_keeps_a_read_file_after_close
 *     A file read once is read again from RAM: no file system read at all
 *     (counted), the same bytes. The time of repeated reads both ways is
 *     logged.
 * page_cache_kept_pages_follow_writes_and_truncates
 *     write(), appending, truncating shorter and longer, opening with
 *     FILE_TRUNCATE: the next read shows the file as it is, never a kept
 *     page of before.
 * page_cache_kept_pages_go_with_delete_and_rename
 *     Deleting, renaming, renaming over, deleting by another spelling of
 *     the name: the kept caches go, a new file by the old name reads new.
 * page_cache_forgets_a_stick_pulled_out
 *     A USB stick (a RAM disk named so) pulled out and another put in,
 *     the same file name, size and place: the new one's bytes show.
 * page_cache_kept_files_stay_within_their_budget
 *     A small budget: the least recently used go first. And when the page
 *     allocator runs dry, the kept pages are given to it.
 * page_cache_a_volume_unmounted_while_every_cache_syncs (G1b)
 *     A thread runs page_cache_sync_all without a break while the volume
 *     is unmounted under it, again and again, each time just after a
 *     file's last open closed with changes in its cache: the unmount is
 *     refused (-EBUSY) while the sync holds the cache, then succeeds; the
 *     changes are on the disk; no sync fails or touches a gone volume.
 *     Every other round a sync hook holds the syncer in that window, so
 *     the refusal is certain on one CPU too (K451).
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "mm/kheap.h"
#include "sched/thread.h"

#define DISK_SECTORS (40u * 2048)                   /* 40 MiB */
#define PC_MOUNT     "/tmp/ktpc"

static struct block_device *pc_disk;
static struct filesystem *pc_fs;        /* (only compared: counts of it) */

static void pc_teardown(void);

static int pc_setup(void)
{
    /* A test that failed half-way left its disk: clear it, or every
     * later test here fails with -EEXIST as well. */
    if (pc_disk != NULL)
        pc_teardown();
    /* (Start from no kept caches: the counts below are then exact.) */
    page_cache_drop_idle(NULL, NULL, NULL);
    pc_disk = ramdisk_create("ktpc", DISK_SECTORS);
    if (pc_disk == NULL)
        return -ENOMEM;
    int err = block_register(pc_disk);
    if (err == 0)
        err = fat_format(pc_disk, "KTPC");
    if (err == 0)
        err = storage_mount(pc_disk, PC_MOUNT, NULL);
    pc_fs = vfs_mounted_at(PC_MOUNT);
    return err;
}

static void pc_teardown(void)
{
    storage_unmount(PC_MOUNT);
    vfs_rmdir(PC_MOUNT);
    block_unregister(pc_disk);
    ramdisk_destroy(pc_disk);
    pc_disk = NULL;
}

static uint8_t pattern(uint32_t seed, uint64_t i)
{
    return (uint8_t)(i * 31 + seed + (i >> 12));
}

/* Write `size` bytes of pattern `seed` as the whole file. */
static int put_pattern(const char *path, uint32_t seed, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    uint8_t chunk[512];
    for (size_t done = 0; done < size && err == 0;) {
        size_t n = size - done < sizeof chunk ? size - done : sizeof chunk;
        for (size_t i = 0; i < n; i++)
            chunk[i] = pattern(seed, done + i);
        if (vfs_write(f, chunk, n) != (long)n)
            err = -EIO;
        done += n;
    }
    vfs_close(f);
    return err;
}

/* Read the whole file (open, read, close) into a new buffer. */
static long read_all(const char *path, uint8_t **out)
{
    struct vfs_file *f;
    *out = NULL;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    struct file_info info;
    err = vfs_fstat(f, &info);
    uint8_t *buffer = err == 0 ? kmalloc(info.size + 1) : NULL;
    long n = err < 0 ? err : buffer == NULL ? -ENOMEM : vfs_read(f, buffer, info.size);
    vfs_close(f);
    if (n < 0) {
        kfree(buffer);
        return n;
    }
    *out = buffer;
    return n;
}

/* Is the file exactly `size` bytes of pattern `seed`? */
static bool reads_pattern(const char *path, uint32_t seed, size_t size)
{
    uint8_t *data;
    long n = read_all(path, &data);
    bool same = n == (long)size;
    for (size_t i = 0; same && i < size; i++)
        same = data[i] == pattern(seed, i);
    kfree(data);
    return same;
}

static bool reads_text(const char *path, const char *text)
{
    uint8_t *data;
    long n = read_all(path, &data);
    bool same = n == (long)strlen(text) && memcmp(data, text, (size_t)n) == 0;
    kfree(data);
    return same;
}

static int put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

/* ------------------------------------------------------------ reading -- */

#define BIG_SIZE (1024u * 1024 + 1234)

KTEST(page_cache_keeps_a_read_file_after_close)
{
    KCHECK_EQ(pc_setup(), 0);
    const char *path = PC_MOUNT "/big.bin";
    KCHECK_EQ(put_pattern(path, 7, BIG_SIZE), 0);
    size_t idle = page_cache_idle_count(pc_fs);

    uint64_t reads0 = vfs_file_system_reads();
    bool first = reads_pattern(path, 7, BIG_SIZE);
    uint64_t reads1 = vfs_file_system_reads();
    bool kept = page_cache_idle_count(pc_fs) == idle + 1;
    bool second = reads_pattern(path, 7, BIG_SIZE);
    uint64_t reads2 = vfs_file_system_reads();
    /* Read a part at an odd place: also all from RAM. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ, &f), 0);
    uint8_t part[5000];
    long n = vfs_pread(f, 300000, part, sizeof part);
    bool part_right = n == (long)sizeof part;
    for (size_t i = 0; part_right && i < sizeof part; i++)
        part_right = part[i] == pattern(7, 300000 + i);
    uint64_t reads3 = vfs_file_system_reads();

    /* The time of reading it again, 20 times: straight from the file
     * system (as every read was before) and through the kept cache. */
    uint8_t *buffer = kmalloc(BIG_SIZE);
    KCHECK(buffer != NULL);
    uint64_t t0 = timer_uptime_ns();
    for (int i = 0; i < 20; i++)
        vfs_pread_direct(f, 0, buffer, BIG_SIZE);
    uint64_t t1 = timer_uptime_ns();
    for (int i = 0; i < 20; i++)
        vfs_pread(f, 0, buffer, BIG_SIZE);
    uint64_t t2 = timer_uptime_ns();
    kprintf("page cache: 20 reads of 1 MiB on FAT32: %lu us from the file system, "
            "%lu us from kept pages\n", (unsigned long)((t1 - t0) / 1000),
            (unsigned long)((t2 - t1) / 1000));
    kfree(buffer);
    vfs_close(f);

    KCHECK(first);
    KCHECK(reads1 > reads0);
    KCHECK(kept);
    KCHECK(second);
    KCHECK_EQ(reads2, reads1);          /* not one file system read */
    KCHECK(part_right);
    KCHECK_EQ(reads3, reads2);
    /* Few, large reads to fill it, not one per page. */
    KCHECK(reads1 - reads0 <= BIG_SIZE / PAGE_SIZE / 8 + 4);
    KCHECK_EQ(vfs_unlink(path), 0);
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle);
    pc_teardown();
}

/* ------------------------------------------------------------ writing -- */

KTEST(page_cache_kept_pages_follow_writes_and_truncates)
{
    KCHECK_EQ(pc_setup(), 0);
    const char *path = PC_MOUNT "/w.bin";
    const size_t size = 5 * PAGE_SIZE + 100;
    KCHECK_EQ(put_pattern(path, 1, size), 0);
    KCHECK(reads_pattern(path, 1, size));               /* kept now */

    /* write() in the middle and past the end, through another open. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_seek(f, 2 * PAGE_SIZE + 10, SEEK_SET), (int64_t)(2 * PAGE_SIZE + 10));
    KCHECK_EQ(vfs_write(f, "MIDDLE", 6), 6);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_END), (int64_t)size);
    KCHECK_EQ(vfs_write(f, "TAIL", 4), 4);
    vfs_close(f);
    uint8_t *data;
    long n = read_all(path, &data);
    KCHECK_EQ(n, (long)(size + 4));
    bool right = memcmp(data + 2 * PAGE_SIZE + 10, "MIDDLE", 6) == 0 &&
                 memcmp(data + size, "TAIL", 4) == 0 && data[0] == pattern(1, 0) &&
                 data[size - 1] == pattern(1, size - 1);
    kfree(data);
    KCHECK(right);

    /* Shorter, then longer again: what was cut off reads as zeroes, not
     * as the kept bytes. */
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, PAGE_SIZE + 3), 0);
    vfs_close(f);
    KCHECK_EQ(read_all(path, &data), (long)(PAGE_SIZE + 3));
    right = data[PAGE_SIZE + 2] == pattern(1, PAGE_SIZE + 2);
    kfree(data);
    KCHECK(right);
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 3 * PAGE_SIZE), 0);
    vfs_close(f);
    KCHECK_EQ(read_all(path, &data), (long)(3 * PAGE_SIZE));
    bool zeroes = true;
    for (size_t i = PAGE_SIZE + 3; i < 3 * PAGE_SIZE && zeroes; i++)
        zeroes = data[i] == 0;
    kfree(data);
    KCHECK(zeroes);

    /* Emptied by its open and written anew. */
    KCHECK_EQ(put_text(path, "short and new"), 0);
    KCHECK(reads_text(path, "short and new"));
    /* Appending (FILE_APPEND) shows too. */
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_APPEND, &f), 0);
    KCHECK_EQ(vfs_write(f, "!", 1), 1);
    vfs_close(f);
    KCHECK(reads_text(path, "short and new!"));

    KCHECK_EQ(vfs_unlink(path), 0);
    pc_teardown();
}

/* ------------------------------------------------------------- names -- */

KTEST(page_cache_kept_pages_go_with_delete_and_rename)
{
    KCHECK_EQ(pc_setup(), 0);
    size_t idle = page_cache_idle_count(pc_fs);

    /* Deleted: its cache goes, and a new file by that name is new. */
    KCHECK_EQ(put_text(PC_MOUNT "/a.txt", "the first a"), 0);
    KCHECK(reads_text(PC_MOUNT "/a.txt", "the first a"));
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle + 1);
    KCHECK_EQ(vfs_unlink(PC_MOUNT "/a.txt"), 0);
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle);
    KCHECK_EQ(put_text(PC_MOUNT "/a.txt", "the other a"), 0);
    KCHECK(reads_text(PC_MOUNT "/a.txt", "the other a"));

    /* Deleted by another spelling of its name (FAT ignores case): busy
     * for the driver at first, then every kept cache of the volume goes. */
    KCHECK_EQ(vfs_unlink(PC_MOUNT "/A.TXT"), 0);
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle);
    KCHECK_EQ(vfs_stat(PC_MOUNT "/a.txt", &(struct file_info){0}), -ENOENT);

    /* Renamed: the cache goes; the name it had is free for a new file. */
    KCHECK_EQ(put_text(PC_MOUNT "/b.txt", "bbbb one"), 0);
    KCHECK(reads_text(PC_MOUNT "/b.txt", "bbbb one"));
    KCHECK_EQ(vfs_rename(PC_MOUNT "/b.txt", PC_MOUNT "/c.txt"), 0);
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle);
    KCHECK_EQ(put_text(PC_MOUNT "/b.txt", "bbbb two"), 0);
    KCHECK(reads_text(PC_MOUNT "/b.txt", "bbbb two"));
    KCHECK(reads_text(PC_MOUNT "/c.txt", "bbbb one"));

    /* Renamed over a kept file: the name shows the file moved there. */
    KCHECK_EQ(vfs_unlink(PC_MOUNT "/c.txt"), 0);
    KCHECK(reads_text(PC_MOUNT "/b.txt", "bbbb two"));  /* both kept */
    KCHECK_EQ(put_text(PC_MOUNT "/d.txt", "dddd new"), 0);
    KCHECK(reads_text(PC_MOUNT "/d.txt", "dddd new"));
    int moved = vfs_rename(PC_MOUNT "/d.txt", PC_MOUNT "/b.txt");
    if (moved == 0)
        KCHECK(reads_text(PC_MOUNT "/b.txt", "dddd new"));
    else
        KCHECK_EQ(moved, -EEXIST);      /* (FAT doesn't replace) */

    /* A folder renamed: the files inside lose their kept pages too. */
    KCHECK_EQ(vfs_mkdir(PC_MOUNT "/dir"), 0);
    KCHECK_EQ(put_text(PC_MOUNT "/dir/in.txt", "inside"), 0);
    KCHECK(reads_text(PC_MOUNT "/dir/in.txt", "inside"));
    size_t before = page_cache_idle_count(pc_fs);
    KCHECK_EQ(vfs_rename(PC_MOUNT "/dir", PC_MOUNT "/dir2"), 0);
    KCHECK_EQ(page_cache_idle_count(pc_fs), before - 1);
    KCHECK(reads_text(PC_MOUNT "/dir2/in.txt", "inside"));
    pc_teardown();
    KCHECK_EQ(page_cache_idle_count(pc_fs), idle);           /* unmounted: none */
}

/* --------------------------------------------------- pulled out, back -- */

/* A FAT32 "USB stick" holding /x.txt = text; mounted at *path. */
static struct block_device *stick(const char *text, char *path)
{
    struct block_device *disk = ramdisk_create("usbpc", DISK_SECTORS);
    if (disk == NULL)
        return NULL;
    char file[FILE_PATH_MAX];
    if (block_register(disk) < 0 || fat_format(disk, "STICK") < 0 ||
        storage_mount(disk, NULL, path) < 0 ||
        (size_t)ksnprintf(file, sizeof file, "%s/x.txt", path) >= sizeof file ||
        put_text(file, text) < 0) {
        storage_forget(disk);
        ramdisk_destroy(disk);
        return NULL;
    }
    return disk;
}

KTEST(page_cache_forgets_a_stick_pulled_out)
{
    char path[FILE_PATH_MAX], file[FILE_PATH_MAX];
    struct block_device *disk = stick("the first stick", path);
    KCHECK(disk != NULL);
    const struct filesystem *fs = vfs_mounted_at(path);
    ksnprintf(file, sizeof file, "%s/x.txt", path);
    KCHECK(reads_text(file, "the first stick"));
    KCHECK_EQ(page_cache_idle_count(fs), 1);

    /* Pulled out (what the USB driver does): unmounted, kept pages gone. */
    disk->detached = true;
    KCHECK_EQ(storage_forget(disk), 0);
    ramdisk_destroy(disk);
    KCHECK_EQ(page_cache_idle_count(fs), 0);

    /* Another stick, the same file name and size, at the same place. */
    char again[FILE_PATH_MAX];
    disk = stick("the other stick", again);
    KCHECK(disk != NULL);
    fs = vfs_mounted_at(again);
    ksnprintf(file, sizeof file, "%s/x.txt", again);
    KCHECK(reads_text(file, "the other stick"));
    KCHECK_EQ(page_cache_idle_count(fs), 1);
    /* And once more: ejected by the person. */
    KCHECK_EQ(storage_eject(again, true), 0);
    KCHECK_EQ(page_cache_idle_count(fs), 0);
    disk->detached = true;
    KCHECK_EQ(storage_forget(disk), 0);
    ramdisk_destroy(disk);
}

/* ------------------------------------------------------------ budget -- */

KTEST(page_cache_kept_files_stay_within_their_budget)
{
    KCHECK_EQ(pc_setup(), 0);
    static const char *const names[] = {
        PC_MOUNT "/1.bin", PC_MOUNT "/2.bin", PC_MOUNT "/3.bin",
    };
    for (int i = 0; i < 3; i++)
        KCHECK_EQ(put_pattern(names[i], (uint32_t)i, 8 * PAGE_SIZE), 0);

    /* Room for two files' pages: reading a third lets the oldest go. */
    page_cache_set_idle_budget_for_tests(17);
    for (int i = 0; i < 3; i++)
        KCHECK(reads_pattern(names[i], (uint32_t)i, 8 * PAGE_SIZE));
    size_t pages = page_cache_idle_pages(pc_fs);
    uint64_t r0 = vfs_file_system_reads();
    bool newest = reads_pattern(names[2], 2, 8 * PAGE_SIZE);
    uint64_t r1 = vfs_file_system_reads();
    bool oldest = reads_pattern(names[0], 0, 8 * PAGE_SIZE);
    uint64_t r2 = vfs_file_system_reads();
    size_t files = page_cache_idle_count(pc_fs);
    /* A smaller budget trims at once. */
    page_cache_set_idle_budget_for_tests(1);
    size_t trimmed = page_cache_idle_pages(pc_fs);
    page_cache_set_idle_budget_for_tests(0);
    KCHECK(pages <= 17);
    KCHECK(newest);
    KCHECK_EQ(r1, r0);                  /* kept */
    KCHECK(oldest);
    KCHECK(r2 > r1);                    /* had gone: read again */
    KCHECK_EQ(files, 2);
    KCHECK_EQ(trimmed, 0);

    /*
     * The page allocator runs dry: the kept pages are given to it before
     * it says no. Every free page is taken (as pmm_test does), then the
     * cache must have given its pages too.
     */
    KCHECK(reads_pattern(names[1], 1, 8 * PAGE_SIZE));
    size_t kept = page_cache_idle_pages(pc_fs);
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    uint64_t free_before = stats.free_pages;
    phys_addr_t list = PHYS_NULL;
    uint64_t taken = 0;
    for (;;) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
        taken++;
    }
    size_t left = page_cache_idle_pages(pc_fs);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    KCHECK_EQ(kept, 8);
    KCHECK_EQ(left, 0);
    /* Every page there was, the kept ones too - less a few others take
     * meanwhile: with the IOMMU on, a driver's mapping tables can take
     * dozens (one full run saw more than 2). `left == 0` above is the
     * strict part: the cache gave back all it kept. */
    KCHECK(taken + 64 >= free_before + kept);
    KCHECK(reads_pattern(names[1], 1, 8 * PAGE_SIZE));
    pc_teardown();
}

/* ---- unmounting while page_cache_sync_all runs (G1b) ------------------- */

static struct {
    bool stop;                          /* atomic */
    uint32_t rounds, failures;
} syncer;

static int sync_without_a_break(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&syncer.stop, __ATOMIC_ACQUIRE)) {
        if (page_cache_sync_all() < 0)
            syncer.failures++;
        __atomic_add_fetch(&syncer.rounds, 1, __ATOMIC_RELEASE);
        thread_yield();
    }
    return 0;
}

enum { UNMOUNT_ROUNDS = 24, UNMOUNT_PAGES = 8 };

/* K451: the busy window made certain. With one CPU the syncer runs only
 * when this thread yields, and a whole page_cache_sync_all fits between
 * two yields: the unmount never met a held cache. So in every other round
 * the sync hook (page_cache_set_sync_all_hook_for_tests) stops the syncer
 * right after it took every cache - this file's included, held by a
 * mapping's reference then - until the unmount has been refused once. */
static struct {
    bool armed;                         /* the next sync holding ours waits */
    bool holding;                       /* it does, now                     */
    bool release;                       /* go on                            */
} window;                               /* (all atomic)                     */

static void hold_while_held(size_t caches_of_ours_held)
{
    /* Only a sync that took our file's cache: one that took its list
     * before the file was opened (one CPU: it was switched out between
     * the two) holds nothing of this volume. */
    if (caches_of_ours_held == 0 || !__atomic_exchange_n(&window.armed, false, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&window.holding, true, __ATOMIC_RELEASE);
    uint64_t deadline = timer_uptime_ns() + 5000000000ull;      /* never for ever */
    while (!__atomic_load_n(&window.release, __ATOMIC_ACQUIRE) && timer_uptime_ns() < deadline)
        thread_sleep_ms(1);
    __atomic_store_n(&window.holding, false, __ATOMIC_RELEASE);
}

KTEST(page_cache_a_volume_unmounted_while_every_cache_syncs)
{
    KCHECK_EQ(pc_setup(), 0);
    static const char *const path = PC_MOUNT "/u.bin";
    uint8_t *changed = kmalloc(UNMOUNT_PAGES * PAGE_SIZE);
    KCHECK(changed != NULL);
    memset(&syncer, 0, sizeof syncer);
    memset(&window, 0, sizeof window);
    struct thread *t = thread_create("sync all", sync_without_a_break, NULL);
    KCHECK(t != NULL);

    /* No KCHECK until the syncer is stopped and the hook gone. */
    page_cache_set_sync_all_hook_for_tests(hold_while_held, NULL);
    int setup_failures = 0, refused = 0, unmounted = 0, remounted = 0, intact = 0;
    int held_rounds = 0, held_refused = 0;
    for (int round = 0; round < UNMOUNT_ROUNDS; round++) {
        struct vfs_file *f;
        if (put_pattern(path, (uint32_t)round, UNMOUNT_PAGES * PAGE_SIZE) < 0 ||
            vfs_open(path, FILE_READ | FILE_WRITE, &f) < 0) {
            setup_failures++;
            break;
        }
        /* What a shared mapping does: every page changed in the cache. */
        for (size_t i = 0; i < UNMOUNT_PAGES * PAGE_SIZE; i++)
            changed[i] = pattern((uint32_t)round + 1000, i);
        /* Every other round a mapping's reference too (what a shared
         * mapping holds while it lasts): without one the changes are
         * written back the moment write_mapped lets go of the cache, and
         * the cache is idle before any sync can take it. */
        struct page_cache *mapping = NULL;
        if ((round & 1) && page_cache_get(f, &mapping) < 0) {
            mapping = NULL;
            setup_failures++;
        }
        if (page_cache_write_mapped_for_tests(f, 0, changed, UNMOUNT_PAGES * PAGE_SIZE) < 0)
            setup_failures++;
        /* Every other round, the syncer holds every cache (the hook
         * above) while the mapping ends, the file closes and the unmount
         * comes. */
        bool held = false;
        if (mapping != NULL) {
            /* This round's volume: every round mounts it anew. */
            page_cache_set_sync_all_hook_for_tests(hold_while_held, f->fs);
            __atomic_store_n(&window.release, false, __ATOMIC_RELEASE);
            __atomic_store_n(&window.armed, true, __ATOMIC_RELEASE);
            uint64_t until = timer_uptime_ns() + 5000000000ull;
            while (!__atomic_load_n(&window.holding, __ATOMIC_ACQUIRE) &&
                   timer_uptime_ns() < until)
                thread_yield();
            held = __atomic_load_n(&window.holding, __ATOMIC_ACQUIRE);
            held_rounds += held;
            page_cache_put(mapping);    /* the mapping ends; the sync holds it */
        }
        vfs_close(f);
        /* The last open is gone: the cache goes once nobody holds it -
         * maybe the syncer, this moment. Until then: busy. */
        int err;
        bool counted = false;
        uint64_t deadline = timer_uptime_ns() + 5000000000ull;
        while ((err = storage_unmount(PC_MOUNT)) == -EBUSY && timer_uptime_ns() < deadline) {
            refused++;
            if (held && !counted) {
                held_refused++;
                counted = true;
            }
            __atomic_store_n(&window.release, true, __ATOMIC_RELEASE);
            thread_yield();
        }
        /* (Not refused while held: let the syncer go all the same.) */
        __atomic_store_n(&window.armed, false, __ATOMIC_RELEASE);
        __atomic_store_n(&window.release, true, __ATOMIC_RELEASE);
        if (err == 0)
            unmounted++;
        else
            break;
        if (storage_mount(pc_disk, PC_MOUNT, NULL) == 0)
            remounted++;
        else
            break;
        pc_fs = vfs_mounted_at(PC_MOUNT);
        /* The changes reached the disk before the volume went. */
        uint8_t *data;
        long n = read_all(path, &data);
        if (n == (long)(UNMOUNT_PAGES * PAGE_SIZE) &&
            memcmp(data, changed, UNMOUNT_PAGES * PAGE_SIZE) == 0)
            intact++;
        kfree(data);
    }
    __atomic_store_n(&window.armed, false, __ATOMIC_RELEASE);
    __atomic_store_n(&window.release, true, __ATOMIC_RELEASE);
    __atomic_store_n(&syncer.stop, true, __ATOMIC_RELEASE);
    if (t != NULL)
        thread_join(t);
    page_cache_set_sync_all_hook_for_tests(NULL, NULL);
    kfree(changed);
    kprintf("    %d rounds; %u syncs of every cache meanwhile; unmount refused %d time(s) "
            "while a sync held a cache (%d of the %d rounds it was made to hold one)\n    ",
            UNMOUNT_ROUNDS, syncer.rounds, refused, held_refused, held_rounds);

    KCHECK_EQ(setup_failures, 0);
    KCHECK_EQ(unmounted, UNMOUNT_ROUNDS);
    KCHECK_EQ(remounted, UNMOUNT_ROUNDS);
    KCHECK_EQ(intact, UNMOUNT_ROUNDS);
    KCHECK_EQ(syncer.failures, 0);
    KCHECK(syncer.rounds > 0);
    /* The window, every time it was made (K451): on any number of CPUs. */
    KCHECK_EQ(held_rounds, UNMOUNT_ROUNDS / 2);
    KCHECK_EQ(held_refused, UNMOUNT_ROUNDS / 2);
    KCHECK_EQ(page_cache_kept_pages(NULL), 0);
    vfs_unlink(path);
    pc_teardown();
}

/* The fresh review of K654: an evicted clean page went back to the page
 * allocator unwiped - an encrypted volume's plain text left in free RAM -
 * while destroy and truncation wiped. Eviction runs on every shortage
 * now, so it wipes too. (The freed frame may be taken again at once:
 * the check is that the file's bytes are gone, not that it is all zero.) */
KTEST(page_cache_wipes_an_evicted_page)
{
    KCHECK_EQ(pc_setup(), 0);
    const char *path = PC_MOUNT "/wipe.bin";
    KCHECK_EQ(put_pattern(path, 11, 4 * PAGE_SIZE), 0);
    KCHECK(reads_pattern(path, 11, 4 * PAGE_SIZE));
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ, &f), 0);
    uint8_t one[64];
    long n = vfs_pread(f, 0, one, sizeof one);
    uint64_t frame = 0;
    bool cached = page_cache_frame_for_tests(f, 0, &frame);
    vfs_close(f);
    size_t freed = page_cache_reclaim(SIZE_MAX);
    size_t same = 0;
    if (cached) {
        const uint8_t *bytes = phys_to_virt(frame);
        for (size_t i = 0; i < PAGE_SIZE; i++)
            same += bytes[i] == pattern(11, i);
    }
    KCHECK_EQ(n, (long)sizeof one);
    KCHECK(cached);
    KCHECK(freed > 0);
    KCHECK(same < PAGE_SIZE / 16);      /* the file's bytes are gone */
    KCHECK_EQ(vfs_unlink(path), 0);
    pc_teardown();
}
