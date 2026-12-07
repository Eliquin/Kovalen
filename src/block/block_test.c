/*
 * block_test.c - tests for the block cache, the RAM disk and partition
 * tables. Everything runs on RAM disks, so no real disk is needed.
 */
#include "test/ktest.h"
#include "block/block.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "sched/thread.h"

/* A RAM disk registered under `name`, or NULL. */
static struct block_device *make_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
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

/* A byte that depends on the sector and the offset in it. */
static uint8_t sector_byte(uint64_t sector, size_t offset)
{
    return (uint8_t)(sector * 31 + offset * 7 + 1);
}

KTEST(crc32_matches_the_standard)
{
    KCHECK_EQ(crc32(0, "123456789", 9), 0xCBF43926);
    KCHECK_EQ(crc32(0, "", 0), 0);
    /* Computing in pieces gives the same result. */
    KCHECK_EQ(crc32(crc32(0, "1234", 4), "56789", 5), 0xCBF43926);
}

KTEST(ramdisk_reads_back_what_was_written)
{
    struct block_device *dev = make_disk("ktram0", 4096);
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(16 * SECTOR_SIZE);
    KCHECK(buffer != NULL);

    /* Never-written sectors read as zeros. */
    KCHECK_EQ(block_read(dev, 100, 2, buffer), 0);
    bool zero = true;
    for (size_t i = 0; i < 2 * SECTOR_SIZE; i++)
        zero = zero && buffer[i] == 0;
    KCHECK(zero);

    /* 13 sectors starting at 5: crosses two cache blocks (8 sectors each). */
    for (size_t s = 0; s < 13; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            buffer[s * SECTOR_SIZE + i] = sector_byte(5 + s, i);
    KCHECK_EQ(block_write(dev, 5, 13, buffer), 0);
    memset(buffer, 0, 16 * SECTOR_SIZE);
    KCHECK_EQ(block_read(dev, 4, 15, buffer), 0);
    for (size_t i = 0; i < SECTOR_SIZE; i++)
        KCHECK_EQ(buffer[i], 0);                        /* sector 4 untouched */
    for (size_t s = 1; s < 14; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i += 61)
            KCHECK_EQ(buffer[s * SECTOR_SIZE + i], sector_byte(4 + s, i));

    /* Out of range and empty requests. */
    KCHECK_EQ(block_read(dev, 4096, 1, buffer), -EINVAL);
    KCHECK_EQ(block_read(dev, 4090, 7, buffer), -EINVAL);
    KCHECK_EQ(block_write(dev, UINT64_MAX, 1, buffer), -EINVAL);
    KCHECK_EQ(block_sync(dev), 0);

    /* After the cache is flushed and dropped, the data is still there. */
    KCHECK_EQ(block_read(dev, 17, 1, buffer), 0);
    KCHECK_EQ(buffer[100], sector_byte(17, 100));
    kfree(buffer);
    drop_disk(dev);
}

/* The entry for `name` in a block_io_snapshot, or false. */
static bool io_of(const char *name, struct block_io_info *out)
{
    static struct block_io_info all[32];
    size_t count = block_io_snapshot(all, 32);
    for (size_t i = 0; i < count; i++)
        if (strcmp(all[i].name, name) == 0) {
            *out = all[i];
            return true;
        }
    return false;
}

KTEST(io_counters_count_driver_traffic_of_whole_disks)
{
    /* What a task manager's Disk page shows (SYS_DISK, DISK_IO): sectors
     * that really went to and came from the driver - not cache hits. */
    struct block_device *dev = make_disk("ktio0", 4096);
    KCHECK(dev != NULL);
    struct block_io_info a, b, c;
    KCHECK(io_of("ktio0", &a));
    KCHECK_EQ(a.sectors, 4096);
    KCHECK_EQ(a.bus, BLOCK_BUS_MEMORY);
    KCHECK(!a.read_only);

    uint8_t *buffer = kzalloc(8 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    KCHECK_EQ(block_write(dev, 16, 8, buffer), 0);
    KCHECK_EQ(block_sync(dev), 0);                  /* now it reached the driver */
    KCHECK(io_of("ktio0", &b));
    KCHECK(b.sectors_written >= a.sectors_written + 8);
    KCHECK_EQ(b.io_errors, 0);
    KCHECK_EQ(block_read_device(dev, 32, 8, buffer), 0);   /* around the cache */
    KCHECK(io_of("ktio0", &c));
    KCHECK(c.sectors_read >= b.sectors_read + 8);
    kfree(buffer);

    /* Partitions are counted with their disk, never listed themselves;
     * a buffer of one gets one; a disk that has gone is not listed. */
    struct block_io_info one[1];
    KCHECK_EQ(block_io_snapshot(one, 1), 1);
    KCHECK_EQ(block_io_snapshot(one, 0), 0);
    drop_disk(dev);
    KCHECK(!io_of("ktio0", &a));
}

KTEST(block_names_are_unique_and_read_only_is_enforced)
{
    struct block_device *dev = make_disk("ktram1", 64);
    KCHECK(dev != NULL);
    struct block_device *twin = ramdisk_create("ktram1", 64);
    KCHECK(twin != NULL);
    KCHECK_EQ(block_register(twin), -EEXIST);
    ramdisk_destroy(twin);
    struct block_device *found = block_get("ktram1");
    block_put(found);
    KCHECK(found == dev);

    uint8_t sector[SECTOR_SIZE] = { 1 };
    dev->read_only = true;
    KCHECK_EQ(block_write(dev, 0, 1, sector), -EROFS);
    dev->read_only = false;
    KCHECK_EQ(block_write(dev, 0, 1, sector), 0);

    /* A device in use can't be unregistered. */
    block_get_user(dev);
    KCHECK(block_in_use(dev));
    KCHECK_EQ(block_unregister(dev), -EBUSY);
    block_put_user(dev);
    KCHECK(!block_in_use(dev));
    drop_disk(dev);
    KCHECK(!block_exists("ktram1"));
}

/* Write far more than the cache holds, so dirty blocks must be written
 * back to make room, then check every byte. */
KTEST(block_cache_survives_eviction)
{
    struct block_cache_stats stats;
    block_cache_stats(&stats);
    uint64_t blocks = stats.max_blocks * 2 + 100;       /* 4 KiB each */
    struct block_device *dev = make_disk("ktram2", blocks * 8);
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(8 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    for (uint64_t b = 0; b < blocks; b++) {
        for (size_t i = 0; i < 8 * SECTOR_SIZE; i += 512)
            memset(buffer + i, (int)sector_byte(b * 8 + i / 512, 0), 512);
        if (block_write(dev, b * 8, 8, buffer) < 0)
            KCHECK(!"write failed");
    }
    block_cache_stats(&stats);
    KCHECK(stats.blocks <= stats.max_blocks);
    KCHECK(stats.writebacks > 0);
    for (uint64_t b = 0; b < blocks; b += 7) {
        KCHECK_EQ(block_read(dev, b * 8 + 3, 1, buffer), 0);
        KCHECK_EQ(buffer[0], sector_byte(b * 8 + 3, 0));
        KCHECK_EQ(buffer[511], sector_byte(b * 8 + 3, 0));
    }
    kfree(buffer);
    drop_disk(dev);
}

/* Large reads of uncached data and syncs of adjacent dirty blocks use
 * multi-block disk commands; the data must be exactly the same as with
 * single blocks - including a block whose cached copy is newer than the
 * disk, which read-ahead must not overwrite. */
KTEST(clustered_reads_and_writes_keep_data_exact)
{
    enum { BLOCKS = 40 };
    struct block_device *dev = make_disk("ktram3", BLOCKS * 8);
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(BLOCKS * 8 * SECTOR_SIZE);
    KCHECK(buffer != NULL);

    /* Straight onto the "disk", past the cache. */
    for (uint64_t s = 0; s < BLOCKS * 8; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            buffer[s * SECTOR_SIZE + i] = sector_byte(s, i);
    KCHECK_EQ(dev->ops->write(dev, 0, BLOCKS * 8, buffer), 0);

    /* Block 5 cached with NEWER (dirty) contents first. */
    static uint8_t newer[8 * SECTOR_SIZE];
    memset(newer, 0xA5, sizeof newer);
    KCHECK_EQ(block_write(dev, 5 * 8, 8, newer), 0);

    struct block_cache_stats before, after;
    block_cache_stats(&before);
    memset(buffer, 0, BLOCKS * 8 * SECTOR_SIZE);
    KCHECK_EQ(block_read(dev, 0, BLOCKS * 8, buffer), 0);
    block_cache_stats(&after);
    KCHECK(after.clustered_reads > before.clustered_reads);
    bool exact = true;
    for (uint64_t s = 0; s < BLOCKS * 8; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            exact = exact && buffer[s * SECTOR_SIZE + i] ==
                             (s / 8 == 5 ? 0xA5 : sector_byte(s, i));
    KCHECK(exact);

    /* Now dirty a run of adjacent blocks and sync: merged writes. */
    for (uint64_t s = 0; s < BLOCKS * 8; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            buffer[s * SECTOR_SIZE + i] = (uint8_t)~sector_byte(s, i);
    KCHECK_EQ(block_write(dev, 0, BLOCKS * 8, buffer), 0);
    block_cache_stats(&before);
    KCHECK_EQ(block_sync(dev), 0);
    block_cache_stats(&after);
    KCHECK(after.clustered_writes > before.clustered_writes);
    memset(buffer, 0, BLOCKS * 8 * SECTOR_SIZE);
    KCHECK_EQ(dev->ops->read(dev, 0, BLOCKS * 8, buffer), 0);     /* the disk */
    exact = true;
    for (uint64_t s = 0; s < BLOCKS * 8; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            exact = exact && buffer[s * SECTOR_SIZE + i] == (uint8_t)~sector_byte(s, i);
    KCHECK(exact);

    kfree(buffer);
    drop_disk(dev);
}

/* ------------------------------------------------------------ partitions -- */

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void mbr_entry(uint8_t *sector, int slot, uint8_t type, uint32_t start, uint32_t count)
{
    uint8_t *e = sector + 446 + slot * 16;
    e[4] = type;
    put32(e + 8, start);
    put32(e + 12, count);
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

KTEST(partitions_single_mbr)
{
    struct block_device *dev = make_disk("ktdisk0", 80 * 2048);   /* 80 MiB */
    KCHECK(dev != NULL);
    KCHECK_EQ(block_scan_partitions(dev), 0);           /* blank: none */
    KCHECK_EQ(block_create_single_partition(dev), 0);
    struct block_device *p = block_get("ktdisk0p1");
    KCHECK(p != NULL);
    KCHECK_EQ(p->start, 2048);
    KCHECK_EQ(p->sectors, 80 * 2048 - 2048);
    KCHECK(p->parent == dev);

    /* Partition sector 0 is disk sector 2048. */
    uint8_t a[SECTOR_SIZE], b[SECTOR_SIZE];
    memset(a, 0x5A, sizeof a);
    KCHECK_EQ(block_write(p, 0, 1, a), 0);
    KCHECK_EQ(block_read(dev, 2048, 1, b), 0);
    KCHECK_EQ(memcmp(a, b, sizeof a), 0);
    KCHECK_EQ(block_read(p, p->sectors, 1, b), -EINVAL);   /* can't leave it */

    /* A partition in use keeps the disk from being re-partitioned. */
    block_get_user(p);
    KCHECK_EQ(block_scan_partitions(dev), -EBUSY);
    block_put_user(p);
    block_put(p);
    drop_disk(dev);
    KCHECK(!block_exists("ktdisk0p1"));
}

KTEST(partitions_extended_mbr_chain)
{
    struct block_device *dev = make_disk("ktdisk1", 100000);
    KCHECK(dev != NULL);
    uint8_t s[SECTOR_SIZE];
    /* Primary FAT32 at 2048 (10000 sectors); extended at 20000 holding two
     * logical partitions, each described by an EBR. */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x0C, 2048, 10000);
    mbr_entry(s, 1, 0x0F, 20000, 60000);
    KCHECK_EQ(block_write(dev, 0, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x07, 63, 5000);                    /* logical 1 at 20063 */
    mbr_entry(s, 1, 0x05, 10000, 7000);                 /* next EBR at 30000  */
    KCHECK_EQ(block_write(dev, 20000, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 6000);                    /* logical 2 at 30063 */
    KCHECK_EQ(block_write(dev, 30000, 1, s), 0);

    /* Numbered like Linux: logical partitions from 5 on. */
    KCHECK_EQ(block_scan_partitions(dev), 3);
    struct block_device *p1 = block_get("ktdisk1p1"), *p2 = block_get("ktdisk1p5"),
                        *p3 = block_get("ktdisk1p6");
    KCHECK(p1 && p2 && p3);
    KCHECK_EQ(p1->start, 2048);
    KCHECK_EQ(p2->start, 20063);
    KCHECK_EQ(p2->sectors, 5000);
    KCHECK_EQ(p3->start, 30063);
    block_put(p1);
    block_put(p2);
    block_put(p3);

    /* An EBR chain that loops back on itself must not hang the scan. */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 6000);
    mbr_entry(s, 1, 0x05, 0, 1);                        /* "next" = itself */
    put32(s + 462 + 8, 10000);                           /* -> 30000 again */
    KCHECK_EQ(block_write(dev, 30000, 1, s), 0);
    KCHECK_EQ(block_scan_partitions(dev), 3);
    drop_disk(dev);
}

/* Write a GPT with two partitions (primary at LBA 1, backup at the end). */
static int write_gpt(struct block_device *dev, bool break_primary)
{
    uint64_t last = dev->sectors - 1;
    uint8_t *entries = kzalloc(32 * SECTOR_SIZE);       /* 128 entries x 128 bytes */
    uint8_t *h = kzalloc(SECTOR_SIZE);
    if (entries == NULL || h == NULL) {
        kfree(entries);
        kfree(h);
        return -ENOMEM;
    }
    static const uint8_t basic[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                       0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
    memcpy(entries, basic, 16);
    entries[16] = 1;                                    /* unique GUID */
    put64(entries + 32, 2048);
    put64(entries + 40, 4095);
    memcpy(entries + 128, basic, 16);
    entries[128 + 16] = 2;
    put64(entries + 128 + 32, 8192);
    put64(entries + 128 + 40, 16383);
    uint32_t entries_crc = crc32(0, entries, 128 * 128);

    int err = 0;
    for (int copy = 0; copy < 2 && err == 0; copy++) {
        uint64_t my = copy ? last : 1, other = copy ? 1 : last;
        uint64_t entries_lba = copy ? last - 32 : 2;
        memset(h, 0, SECTOR_SIZE);
        memcpy(h, "EFI PART", 8);
        put32(h + 8, 0x00010000);
        put32(h + 12, 92);
        put64(h + 24, my);
        put64(h + 32, other);
        put64(h + 40, 34);
        put64(h + 48, last - 33);
        h[56] = 0x42;                                   /* disk GUID */
        put64(h + 72, entries_lba);
        put32(h + 80, 128);
        put32(h + 84, 128);
        put32(h + 88, entries_crc);
        put32(h + 16, crc32(0, h, 92));
        if (copy == 0 && break_primary)
            h[30] ^= 1;                                 /* now the CRC is wrong */
        err = block_write(dev, my, 1, h);
        if (err == 0)
            err = block_write(dev, entries_lba, 32, entries);
    }
    /* Protective MBR. */
    memset(h, 0, SECTOR_SIZE);
    mbr_entry(h, 0, 0xEE, 1, (uint32_t)last);
    if (err == 0)
        err = block_write(dev, 0, 1, h);
    kfree(entries);
    kfree(h);
    return err;
}

KTEST(partitions_gpt_and_its_backup)
{
    struct block_device *dev = make_disk("ktdisk2", 40000);
    KCHECK(dev != NULL);
    KCHECK_EQ(write_gpt(dev, false), 0);
    KCHECK_EQ(block_scan_partitions(dev), 2);
    struct block_device *p2 = block_get("ktdisk2p2");
    KCHECK(p2 != NULL);
    KCHECK_EQ(p2->start, 8192);
    KCHECK_EQ(p2->sectors, 8192);
    block_put(p2);

    /* Damage the main header: the backup copy must be used. */
    KCHECK_EQ(write_gpt(dev, true), 0);
    KCHECK_EQ(block_scan_partitions(dev), 2);
    KCHECK(block_exists("ktdisk2p1"));

    /* Damage both: no partitions, no crash. */
    uint8_t zero[SECTOR_SIZE] = { 0 };
    KCHECK_EQ(block_write(dev, dev->sectors - 1, 1, zero), 0);
    KCHECK_EQ(block_scan_partitions(dev), 0);
    drop_disk(dev);
}

/* The RAM disk indexes its page array with the sector number: a request
 * past the end - even one that goes around the block layer's own check -
 * must be refused, not read or write memory past the array. */
KTEST(ramdisk_refuses_requests_past_its_end)
{
    struct block_device *d = ramdisk_create("rangetest", 12);   /* 1.5 pages */
    KCHECK(d != NULL);
    uint8_t *buffer = kzalloc(4 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    KCHECK_EQ(d->ops->write(d, 11, 1, buffer), 0);              /* the last one */
    KCHECK_EQ(d->ops->read(d, 10, 2, buffer), 0);
    KCHECK_EQ(d->ops->read(d, 12, 1, buffer), -EINVAL);
    KCHECK_EQ(d->ops->write(d, 11, 2, buffer), -EINVAL);
    KCHECK_EQ(d->ops->write(d, 16, 1, buffer), -EINVAL);        /* page 2: none */
    KCHECK_EQ(d->ops->read(d, UINT64_MAX, 2, buffer), -EINVAL); /* wraps around */
    kfree(buffer);
    ramdisk_destroy(d);
}

/* ------------------------------------------------- references (K16) -- */

struct unregister_job {
    struct block_device *disk;
    int                  result;
    bool                 done;          /* __atomic: set by the thread */
};

static int unregister_thread(void *argument)
{
    struct unregister_job *job = argument;
    job->result = block_unregister(job->disk);
    __atomic_store_n(&job->done, true, __ATOMIC_RELEASE);
    return 0;
}

static bool job_done(struct unregister_job *job)
{
    return __atomic_load_n(&job->done, __ATOMIC_ACQUIRE);
}

/*
 * K16: a device handed out by block_get stays valid until it is given
 * back, even when its disk is unregistered meanwhile (a USB stick pulled
 * out while the shell prints the list). Unregistering takes the disk and
 * its partitions off the list at once, but waits for the references: a
 * partition's reference counts on its disk too. Then everything - the
 * partition device, the cached blocks - is freed.
 */
KTEST(block_unregister_waits_for_the_last_reference)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct block_device *disk = make_disk("ktref0", 80 * 2048);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_create_single_partition(disk), 0);
    uint8_t sector[SECTOR_SIZE];
    memset(sector, 0xC3, sizeof sector);
    struct block_device *part = block_get("ktref0p1");
    struct block_device *held = block_get("ktref0");
    KCHECK(part != NULL && held == disk);
    KCHECK_EQ(block_write(part, 5, 1, sector), 0);

    struct unregister_job job = { disk, 1, false };
    struct thread *t = thread_create("kt unregister", unregister_thread, &job);
    KCHECK(t != NULL);
    /* Off the list at once: nobody can find either any more. */
    for (int i = 0; i < 200 && block_exists("ktref0"); i++)
        thread_sleep_ms(5);
    bool listed = block_exists("ktref0") || block_exists("ktref0p1");
    thread_sleep_ms(50);
    bool early = job_done(&job);
    /* Our references still work: the partition's memory is live, its
     * fields intact, and it can still be read. */
    bool live = kheap_check(part) == KHEAP_OK && strcmp(part->name, "ktref0p1") == 0 &&
                part->parent == disk && part->unregistered;
    memset(sector, 0, sizeof sector);
    bool readable = block_read(part, 5, 1, sector) == 0 && sector[0] == 0xC3 &&
                    sector[SECTOR_SIZE - 1] == 0xC3;
    /* The disk's own reference goes: the partition's still holds it. */
    block_put(held);
    thread_sleep_ms(50);
    bool early_after_disk = job_done(&job);
    /* The last one: the partition is freed and the unregister finishes. */
    block_put(part);
    for (int i = 0; i < 400 && !job_done(&job); i++)
        thread_sleep_ms(5);
    bool finished = job_done(&job);
    thread_join(t);
    KCHECK(!listed);
    KCHECK(!early);
    KCHECK(live);
    KCHECK(readable);
    KCHECK(!early_after_disk);
    KCHECK(finished);
    KCHECK_EQ(job.result, 0);
    ramdisk_destroy(disk);
    /* Every heap object made for it is gone: the partition device, the
     * cache blocks of the disk, the RAM disk. */
    mem_settle_like(&before, 2000, &after);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}

/* A partition removed by a rescan while referenced is freed by the last
 * block_put, not by the rescan. */
KTEST(block_rescan_defers_freeing_a_referenced_partition)
{
    struct block_device *disk = make_disk("ktref1", 80 * 2048);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_create_single_partition(disk), 0);
    struct block_device *old = block_get("ktref1p1");
    KCHECK(old != NULL);
    KCHECK_EQ(block_scan_partitions(disk), 1);          /* a new ktref1p1 */
    struct block_device *fresh = block_get("ktref1p1");
    bool replaced = fresh != NULL && fresh != old;
    bool kept = kheap_check(old) == KHEAP_OK && old->unregistered &&
                strcmp(old->name, "ktref1p1") == 0;
    block_put(fresh);
    block_put(old);
    KCHECK(replaced);
    KCHECK(kept);
    drop_disk(disk);
}

/* A disk whose writes all fail (a RAM disk with its write swapped out). */
static int broken_write(struct block_device *dev, uint64_t lba, size_t count,
                        const void *buffer)
{
    (void)dev; (void)lba; (void)count; (void)buffer;
    return -EIO;
}

/* The cache gives up on a block that can't be written: then the disk goes
 * read-only (nothing more is lost silently), and every sync of it fails -
 * also one after the flusher gave up, which found nothing left to write. */
KTEST(a_disk_that_loses_writes_turns_read_only_and_its_syncs_fail)
{
    struct block_device *dev = make_disk("ktram9", 64);
    KCHECK(dev != NULL);
    static struct block_ops broken;
    const struct block_ops *working = dev->ops;
    broken = *working;
    broken.write = broken_write;

    uint8_t sector[SECTOR_SIZE];
    memset(sector, 0x5a, sizeof sector);
    KCHECK_EQ(block_write(dev, 0, 1, sector), 0);       /* only cached */
    dev->ops = &broken;
    KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK(dev->lost_writes > 0);
    KCHECK(dev->read_only);
    KCHECK(dev->read_only_reason[0] != '\0');
    KCHECK_EQ(block_write(dev, 1, 1, sector), -EROFS);
    KCHECK_EQ(block_sync(dev), -EIO);                   /* nothing dirty, still */

    dev->ops = working;                                 /* to drop it */
    dev->read_only = false;
    dev->lost_writes = 0;
    dev->read_only_reason[0] = '\0';
    drop_disk(dev);
}
