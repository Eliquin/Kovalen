/*
 * block_test.c - tests for the block cache, the RAM disk and partition
 * tables. Everything runs on RAM disks, so no real disk is needed.
 */
#include "test/ktest.h"
#include "block/block.h"
#include "block/crypt.h"
#include "arch/x86_64/cpu.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "sched/rgroup.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "fs/diskman.h"
#include "fs/storage.h"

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

/* K442: the tables are constants written out in lib/crc32_table.h.
 * Rebuild every entry from its polynomial and compare. Entry b shows
 * through the API as one byte b: crc32 from ~0 leaves ~crc32_table[b],
 * crc32c_raw from 0 leaves crc32c_table[b]. */
KTEST(crc32_tables_match_their_polynomials)
{
    for (uint32_t b = 0; b < 256; b++) {
        uint32_t c = b, cc = b;
        for (int bit = 0; bit < 8; bit++) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            cc = (cc & 1) ? 0x82F63B78u ^ (cc >> 1) : cc >> 1;
        }
        uint8_t byte = (uint8_t)b;
        KCHECK_EQ(~crc32(~0u, &byte, 1), c);
        KCHECK_EQ(crc32c_raw(0, &byte, 1), cc);
    }
    /* CRC-32C's standard check value (RFC 3720 B.4's polynomial). */
    KCHECK_EQ(~crc32c_raw(~0u, "123456789", 9), 0xE3069283u);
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

/* A disk written through the cache but never registered (a format that
 * failed) is freed with nothing of it left in the cache: its blocks would
 * point into freed memory, and a new disk at the same address would get
 * their data. */
KTEST(block_unregistered_disk_leaves_no_block_behind)
{
    struct block_device *dev = ramdisk_create("ktnoreg", 64);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    uint8_t sector[SECTOR_SIZE];
    memset(sector, 0x5a, sizeof sector);
    KCHECK_EQ(block_write(dev, 0, 1, sector), 0);       /* dirty, cached */
    KCHECK_EQ(block_write(dev, 16, 1, sector), 0);
    uint8_t back[SECTOR_SIZE];
    KCHECK_EQ(block_read(dev, 40, 1, back), 0);          /* clean, cached */
    KCHECK(block_cache_blocks_of(dev) >= 3);
    ramdisk_destroy(dev);
    /* (Only compared with the blocks' disk pointers: never followed.) */
    KCHECK_EQ(block_cache_blocks_of(dev), 0);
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

/* K1174: a disk whose driver can be told later (ops->release). */
static const struct block_ops *orphan_ram_ops;
static struct block_ops orphan_ops;
static uint32_t orphan_releases;        /* __atomic */

static void orphan_release(struct block_device *dev)
{
    (void)dev;
    __atomic_add_fetch(&orphan_releases, 1, __ATOMIC_RELEASE);
}

static int leaky_holder(void *argument)
{
    /* Takes a reference and ends without giving it back: a leak. */
    struct block_device **out = argument;
    *out = block_get("ktorph0p1");
    return 0;
}

/*
 * K1174: a reference that is never given back doesn't hang the unplug.
 * block_unregister stops waiting at its bound and names the holder in the
 * log; the disk is off the list; its memory stays (the driver isn't told
 * yet) until the last reference comes back - then its cached blocks go
 * and the driver's release is called, once.
 */
KTEST(block_unregister_is_bounded_and_names_the_holder_that_leaked)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct block_device *disk = ramdisk_create("ktorph0", 80 * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    orphan_ram_ops = disk->ops;
    orphan_ops = *disk->ops;
    orphan_ops.release = orphan_release;
    disk->ops = &orphan_ops;
    __atomic_store_n(&orphan_releases, 0, __ATOMIC_RELEASE);
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(block_create_single_partition(disk), 0);
    uint8_t sector[SECTOR_SIZE];
    memset(sector, 0x5A, sizeof sector);
    struct block_device *part = block_get("ktorph0p1");
    KCHECK(part != NULL);
    if (part != NULL)
        KCHECK_EQ(block_write(part, 7, 1, sector), 0);
    block_put(part);

    struct block_device *leaked = NULL;
    struct thread *t = thread_create("kt leaky holder", leaky_holder, &leaked);
    KCHECK(t != NULL);
    if (t != NULL)
        thread_join(t);
    KCHECK(leaked != NULL);

    block_test_unregister_wait(300);
    uint64_t position = klog_stream_position();
    uint64_t start = timer_uptime_ms();
    int result = block_unregister(disk);
    uint64_t took = timer_uptime_ms() - start;
    block_test_unregister_wait(0);
    bool listed = block_exists("ktorph0") || block_exists("ktorph0p1");
    thread_sleep_ms(100);
    uint32_t released_early = __atomic_load_n(&orphan_releases, __ATOMIC_ACQUIRE);
    bool live = leaked != NULL && kheap_check(leaked) == KHEAP_OK &&
                strcmp(leaked->name, "ktorph0p1") == 0 && leaked->unregistered;
    static char text[4096];
    size_t n = klog_stream_read(&position, text, sizeof text - 1, NULL);
    text[n] = '\0';
    /* The last reference comes back (from another thread than took it). */
    block_put(leaked);
    for (int i = 0; i < 400 && __atomic_load_n(&orphan_releases, __ATOMIC_ACQUIRE) == 0; i++)
        thread_sleep_ms(5);
    thread_sleep_ms(50);
    uint32_t released = __atomic_load_n(&orphan_releases, __ATOMIC_ACQUIRE);
    disk->ops = orphan_ram_ops;
    if (released == 1)
        ramdisk_destroy(disk);

    KCHECK_EQ(result, BLOCK_UNREGISTER_LATER);
    KCHECK(took >= 300 && took < 3000);
    KCHECK(!listed);
    KCHECK_EQ(released_early, 0);
    KCHECK(live);
    KCHECK(strstr(text, "ktorph0: removed, but 1 reference(s)") != NULL);
    KCHECK(strstr(text, "held by kt leaky holder x1") != NULL);
    KCHECK_EQ(released, 1);
    /* The partition, the disk's cached blocks and the RAM disk: all gone. */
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

/* -------------------------------------- failed writes are kept (G5) -- */

/*
 * A RAM disk whose writes fail on demand (fault injection): its ops are a
 * copy of the RAM disk's with `write` (and, for the hard cap, `read`)
 * swapped out. One such disk at a time per test.
 */
static const struct block_ops *ram_ops;
static struct block_ops flaky_ops;
static bool flaky_fail;                 /* __atomic */
static uint64_t flaky_attempts;         /* __atomic: write calls */
static uint64_t flaky_multi;            /* __atomic: those of more than one block */
static bool gate_closed;                /* __atomic: reads wait while set */
static uint32_t gate_waiting;           /* __atomic: reads waiting */
static uint64_t flaky_reads;            /* __atomic: read calls */

static int flaky_write(struct block_device *dev, uint64_t lba, size_t count,
                       const void *buffer)
{
    __atomic_add_fetch(&flaky_attempts, 1, __ATOMIC_RELAXED);
    if (count > 8)                      /* a cluster (write_cluster): blocks of 8 sectors */
        __atomic_add_fetch(&flaky_multi, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&flaky_fail, __ATOMIC_ACQUIRE))
        return -EIO;
    return ram_ops->write(dev, lba, count, buffer);
}

static int gated_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    __atomic_add_fetch(&flaky_reads, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gate_closed, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&gate_waiting, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 20000 && __atomic_load_n(&gate_closed, __ATOMIC_ACQUIRE); i++)
            thread_sleep_ms(1);
        __atomic_sub_fetch(&gate_waiting, 1, __ATOMIC_RELAXED);
    }
    return ram_ops->read(dev, lba, count, buffer);
}

static struct block_device *make_flaky(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    ram_ops = dev->ops;
    flaky_ops = *ram_ops;
    flaky_ops.write = flaky_write;
    flaky_ops.read = gated_read;
    dev->ops = &flaky_ops;
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gate_closed, false, __ATOMIC_RELEASE);
    int err = block_register(dev);
    if (err < 0) {
        kprintf("      (%s: block_register: %s)\n", name, error_name(err));
        dev->ops = ram_ops;
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

/* Unregister it (losing what is kept, loudly), give the RAM disk back. */
static void drop_flaky(struct block_device *dev)
{
    if (dev == NULL)
        return;
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gate_closed, false, __ATOMIC_RELEASE);
    block_remove_partitions(dev);
    int err = block_unregister(dev);
    if (err < 0)
        kprintf("      (%s: block_unregister: %s)\n", dev->name, error_name(err));
    dev->ops = ram_ops;
    ramdisk_destroy(dev);
}

static void fill(uint8_t *buffer, size_t sectors, uint8_t seed)
{
    for (size_t i = 0; i < sectors * SECTOR_SIZE; i++)
        buffer[i] = (uint8_t)(seed + i * 13);
}

static bool same_as(const uint8_t *buffer, size_t sectors, uint8_t seed)
{
    for (size_t i = 0; i < sectors * SECTOR_SIZE; i++)
        if (buffer[i] != (uint8_t)(seed + i * 13))
            return false;
    return true;
}

static uint64_t failed_of(const char *name)
{
    struct block_io_info info;
    return io_of(name, &info) ? info.failed_blocks : UINT64_MAX;
}

/*
 * The owner's policy (G5): writes that keep failing are KEPT - in the
 * cache, readable, the disk read-only - not retried by any writeback, and
 * every sync of the disk fails while they are there. A retry while the
 * disk still fails keeps them; one after it recovered writes them and
 * makes it writable again; a discard drops them, counted as lost.
 */
KTEST(block_failed_writes_are_kept_until_retried_or_discarded)
{
    struct block_device *dev = make_flaky("ktkeep0", 4096);
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(32 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    if (dev == NULL || buffer == NULL) {
        kfree(buffer);
        drop_flaky(dev);
        return;
    }
    struct block_cache_stats before, now;
    block_cache_stats(&before);

    /* 4 blocks dirty, then the disk fails: kept, read-only, syncs fail. */
    fill(buffer, 32, 0x31);
    KCHECK_EQ(block_write(dev, 0, 32, buffer), 0);
    __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
    KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK_EQ(dev->failed_blocks, 4);
    KCHECK_EQ(failed_of("ktkeep0"), 4);
    KCHECK(dev->read_only && dev->write_failed && dev->write_failed_ro);
    KCHECK(strstr(dev->read_only_reason, "unwritten data is kept") != NULL);
    KCHECK_EQ(dev->lost_writes, 0);
    block_cache_stats(&now);
    KCHECK(now.failed >= before.failed + 4);
    KCHECK_EQ(block_write(dev, 100, 1, buffer), -EROFS);    /* nothing new piles up */

    /* Readable from the cache: what was written, not the disk's zeros. */
    memset(buffer, 0, 32 * SECTOR_SIZE);
    KCHECK_EQ(block_read(dev, 0, 32, buffer), 0);
    KCHECK(same_as(buffer, 32, 0x31));

    /* No writeback tries them again: neither a sync nor the flusher. */
    uint64_t attempts = __atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED);
    KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK_EQ(block_sync(NULL), -EIO);
    thread_sleep_ms(5500);                              /* a flusher round */
    KCHECK_EQ(__atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED), attempts);

    /* A retry while it still fails: each tried once, all still kept. */
    KCHECK_EQ(block_retry_failed(dev), -EIO);
    KCHECK_EQ(__atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED), attempts + 4);
    KCHECK_EQ(dev->failed_blocks, 4);
    KCHECK(dev->read_only && dev->write_failed);

    /* The disk recovered: written, on the disk itself, writable again. */
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    KCHECK_EQ(block_retry_failed(dev), 0);
    KCHECK_EQ(dev->failed_blocks, 0);
    KCHECK(!dev->read_only && !dev->write_failed && !dev->write_failed_ro);
    KCHECK_EQ(dev->read_only_reason[0], '\0');
    KCHECK_EQ(block_sync(dev), 0);
    memset(buffer, 0, 32 * SECTOR_SIZE);
    KCHECK_EQ(block_read_device(dev, 0, 32, buffer), 0);
    KCHECK(same_as(buffer, 32, 0x31));
    KCHECK_EQ(block_retry_failed(dev), 0);              /* nothing left: fine */

    /* Failing again, then discarded: lost, counted, said; read-only. */
    fill(buffer, 8, 0x77);
    KCHECK_EQ(block_write(dev, 40, 8, buffer), 0);
    __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
    KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK_EQ(dev->failed_blocks, 1);
    uint64_t position = klog_stream_position();
    KCHECK_EQ(block_discard_failed(dev), 8);
    static char text[4096];
    size_t n = klog_stream_read(&position, text, sizeof text - 1, NULL);
    text[n] = '\0';
    KCHECK(strstr(text, "ktkeep0: 8 sectors (4 KiB) that could not be written were discarded")
           != NULL);
    KCHECK_EQ(dev->failed_blocks, 0);
    KCHECK_EQ(dev->lost_writes, 1);
    KCHECK(dev->read_only);
    KCHECK(strstr(dev->read_only_reason, "was lost") != NULL);
    KCHECK_EQ(block_sync(dev), -EIO);                   /* lost: syncs keep failing */
    KCHECK_EQ(block_discard_failed(dev), 0);
    /* A retry now writes nothing and leaves it read-only. */
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    KCHECK_EQ(block_retry_failed(dev), 0);
    KCHECK(dev->read_only);
    /* The disk has what it had before: the dropped block never got there. */
    memset(buffer, 0xEE, 8 * SECTOR_SIZE);
    KCHECK_EQ(block_read(dev, 40, 8, buffer), 0);
    KCHECK_EQ(buffer[0], 0);
    KCHECK_EQ(buffer[8 * SECTOR_SIZE - 1], 0);
    block_cache_stats(&now);
    KCHECK_EQ(now.failed, before.failed);

    dev->read_only = false;
    dev->write_failed = false;
    dev->write_failed_ro = false;
    dev->lost_writes = 0;
    dev->read_only_reason[0] = '\0';
    kfree(buffer);
    drop_flaky(dev);
}

/* The checks of the test below, with the cache at 16 blocks; a failed
 * KCHECK returns from here and the test puts everything back. */
static void eviction_body(struct ktest_context *ktest_ctx, struct block_device *dev,
                          struct block_device *other, uint8_t *buffer, uint64_t live0)
{
    struct block_cache_stats st;
    for (uint64_t b = 0; b < 8; b++) {
        fill(buffer, 8, (uint8_t)b);
        KCHECK_EQ(block_write(dev, b * 8, 8, buffer), 0);
    }
    __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
    uint64_t attempts = __atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED);
    uint64_t multi = __atomic_load_n(&flaky_multi, __ATOMIC_RELAXED);
    /* Far more than the cache's 16 blocks of another disk: every one of
     * the 8 failing blocks comes up as the victim. */
    bool read_all = true;
    for (uint64_t b = 0; b < 400; b++)
        read_all = read_all && block_read(other, b * 8, 1, buffer) == 0;
    KCHECK(read_all);
    /* The flusher may be writing one of them back right now (its users
     * keep it from being a victim meanwhile): it quarantines it too,
     * within its three tries. */
    for (int i = 0; i < 1000 && __atomic_load_n(&dev->failed_blocks, __ATOMIC_RELAXED) < 8; i++)
        thread_sleep_ms(1);
    KCHECK_EQ(dev->failed_blocks, 8);
    /* Each block on its own at most MAX_WRITE_FAILURES (3) times. The
     * flusher may first try a run of them as one cluster: a failed
     * cluster counts for none of its blocks (they are then tried one at a
     * time, which pins the error), and comes at most once before each of
     * those single tries - bounded too, never a spin. */
    uint64_t multi_now = __atomic_load_n(&flaky_multi, __ATOMIC_RELAXED) - multi;
    uint64_t single = __atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED) - attempts - multi_now;
    KCHECK(single <= 8 * 3);
    KCHECK(multi_now <= 8 * 3);
    /* Blocks were reused, not added: the cache stayed at its size (or
     * at what it held before, if that was more). */
    block_cache_stats(&st);
    KCHECK(st.blocks - st.failed <= (live0 > 16 ? live0 : 16) + 8);
    /* Still all there, still readable, never evicted. */
    bool kept = true;
    for (uint64_t b = 0; b < 8; b++) {
        memset(buffer, 0, 8 * SECTOR_SIZE);
        kept = kept && block_read(dev, b * 8, 8, buffer) == 0 && same_as(buffer, 8, (uint8_t)b);
    }
    KCHECK(kept);
}

/*
 * Making room never spins on a block that can't be written: a dirty victim
 * whose writes fail is tried MAX_WRITE_FAILURES times, then quarantined
 * (off the LRU list) and never chosen again; its data stays readable.
 */
/*
 * K1104: the shutdown's last check of the disks says when a write failed
 * and names the disk - kept failed writes, then lost ones - instead of
 * the shutdown saying "data written" regardless. Clean again once the
 * disk is gone.
 */
KTEST(the_shutdown_check_names_a_disk_whose_writes_failed)
{
    struct storage_shutdown_report clean, failed, lost, gone;
    memset(&clean, 0, sizeof clean);
    memset(&failed, 0, sizeof failed);
    memset(&lost, 0, sizeof lost);
    storage_shutdown_check_disks(&clean);
    struct block_device *dev = make_flaky("ktshut0", 4096);
    KCHECK(dev != NULL);
    uint8_t *buffer = kmalloc(8 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    char cut[6];
    size_t count = 0;
    int64_t discarded = 0;
    if (dev != NULL && buffer != NULL) {
        fill(buffer, 8, 0x42);
        KCHECK_EQ(block_write(dev, 0, 8, buffer), 0);
        __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
        storage_shutdown_check_disks(&failed);
        count = block_unwritten_disks(cut, sizeof cut);
        discarded = block_discard_failed(dev);
        storage_shutdown_check_disks(&lost);
    }
    kfree(buffer);
    drop_flaky(dev);
    memset(&gone, 0, sizeof gone);
    storage_shutdown_check_disks(&gone);

    KCHECK(!clean.unwritten);
    KCHECK(failed.unwritten);
    KCHECK(strstr(failed.disks, "ktshut0") != NULL);
    KCHECK_EQ(count, 1);
    KCHECK_STR_EQ(cut, "...");                  /* the name doesn't fit whole */
    KCHECK_EQ(discarded, 8);
    KCHECK(lost.unwritten);                     /* lost: still not written */
    KCHECK(strstr(lost.disks, "ktshut0") != NULL);
    KCHECK(!gone.unwritten);
    KCHECK_EQ(gone.disks[0], '\0');
}

KTEST(block_eviction_skips_failed_blocks_and_does_not_spin)
{
    struct block_device *dev = make_flaky("ktkeep1", 2048);
    struct block_device *other = make_disk("ktkeep1b", 400 * 8);
    uint8_t *buffer = kmalloc(8 * SECTOR_SIZE);
    KCHECK(dev != NULL && other != NULL && buffer != NULL);
    if (dev == NULL || other == NULL || buffer == NULL) {
        kfree(buffer);
        drop_flaky(dev);
        if (other != NULL)
            drop_disk(other);
        return;
    }
    block_sync(NULL);                   /* (its result: other tests' disks) */
    block_cache_drop_clean();
    struct block_cache_stats st;
    block_cache_stats(&st);
    uint64_t live0 = st.blocks - st.failed;
    uint64_t old = block_cache_set_limit(16);           /* cap 32 */
    eviction_body(ktest_ctx, dev, other, buffer, live0);
    /* Put back before anything else, whatever the body got to: a cache
     * left at 16 blocks fails the block and crypt tests after this one. */
    block_cache_set_limit(old);
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    int retried = block_retry_failed(dev);
    bool writable = !dev->read_only;
    kfree(buffer);
    drop_flaky(dev);
    drop_disk(other);
    KCHECK_EQ(retried, 0);
    KCHECK(writable);
}

/* A disk that goes away with data it could not write: lost, said loudly,
 * and every block of it freed. */
KTEST(block_unregister_with_failed_blocks_says_the_data_is_lost)
{
    /* (Earlier tests' disks: the disk watcher describes their going
     * first, or its memory would move during the count.) */
    diskman_settle(2000);
    struct block_cache_stats st0, st1;
    block_cache_stats(&st0);
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct block_device *dev = make_flaky("ktkeep2", 2048);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    uint8_t buffer[SECTOR_SIZE];
    memset(buffer, 0x42, sizeof buffer);
    KCHECK_EQ(block_write(dev, 3, 1, buffer), 0);
    KCHECK_EQ(block_write(dev, 1000, 1, buffer), 0);
    __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
    KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK_EQ(dev->failed_blocks, 2);
    struct block_cache_stats f0;
    block_cache_stats(&f0);
    uint64_t position = klog_stream_position();
    KCHECK_EQ(block_unregister(dev), 0);
    static char text[4096];
    size_t n = klog_stream_read(&position, text, sizeof text - 1, NULL);
    text[n] = '\0';
    KCHECK(strstr(text, "ktkeep2: removed with 16 sectors (8 KiB) that could not be written")
           != NULL);
    block_cache_stats(&st1);
    KCHECK_EQ(st1.failed, f0.failed - 2);
    dev->ops = ram_ops;
    ramdisk_destroy(dev);
    mem_settle_like(&before, 2000, &after);
    /* Every heap object made for it is gone. (The cache's own blocks
     * come and go with whatever else reads meanwhile - an earlier test
     * emptied it - so they are left out of the count.) */
    block_cache_stats(&st1);
    KCHECK_EQ(after.heap_allocations - st1.blocks, before.heap_allocations - st0.blocks);
}

/* ----------------------------------------------------- the hard cap -- */

struct pinner {
    struct block_device *dev;
    uint64_t             block;
    int                  result;
    bool                 right;         /* read what the disk holds */
};

static int pinner_main(void *argument)
{
    struct pinner *p = argument;
    uint8_t sector[SECTOR_SIZE];
    p->result = block_read(p->dev, p->block * 8, 1, sector);
    p->right = p->result == 0 && same_as(sector, 1, (uint8_t)p->block);
    return 0;
}

/*
 * When every block is in use the cache grows past max_blocks, but only to
 * twice that: past it a thread waits until a block is given back, then
 * carries on. Here 12 threads each pin a block (their reads are held at
 * the driver) with a cache of 4 blocks: no more than 8 are made, the rest
 * wait, and all finish with the right data when the reads are let go.
 */
KTEST(block_cache_hard_cap_waits_for_blocks_to_be_given_back)
{
    enum { THREADS = 12, SPACING = 20 };
    struct block_device *dev = make_flaky("ktcap0", (THREADS + 1) * SPACING * 8);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    /* What the disk holds, put there around the cache. */
    uint8_t sector[SECTOR_SIZE];
    for (uint64_t i = 1; i <= THREADS; i++) {
        fill(sector, 1, (uint8_t)(i * SPACING));
        KCHECK_EQ(ram_ops->write(dev, i * SPACING * 8, 1, sector), 0);
    }
    block_sync(NULL);
    block_cache_drop_clean();
    struct block_cache_stats st0, st;
    block_cache_stats(&st0);
    __atomic_store_n(&gate_closed, true, __ATOMIC_RELEASE);
    uint64_t old = block_cache_set_limit(4);
    uint64_t live0 = st0.blocks - st0.failed;

    static struct pinner pinners[THREADS];
    struct thread *threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
        /* Blocks far apart, none at 0: no read is "sequential" (the
         * read-ahead hint starts at block 0), none reads ahead. */
        pinners[i] = (struct pinner){ dev, (uint64_t)(i + 1) * SPACING, 1, false };
        threads[i] = thread_create("kt pinner", pinner_main, &pinners[i]);
        KCHECK(threads[i] != NULL);
    }
    /* Wait until every thread is either at the driver or at the cap. */
    uint32_t at_driver = 0;
    for (int i = 0; i < 2000; i++) {
        block_cache_stats(&st);
        at_driver = __atomic_load_n(&gate_waiting, __ATOMIC_RELAXED);
        if (at_driver + st.waiting >= THREADS)
            break;
        thread_sleep_ms(1);
    }
    block_cache_stats(&st);
    uint64_t live = st.blocks - st.failed;
    kprintf("      (cache before: %lu blocks; now %lu, %u reads pinned, %lu waiting)\n",
            live0, live, at_driver, st.waiting);
    /* The cache made no more than the cap's 8 blocks (blocks it already
     * held - which the sync and the drop above leave few of - were reused
     * first, and count against the cap too); every reader has a block at
     * the driver or waits at the cap. */
    uint64_t cap = live0 > 8 ? live0 : 8;
    KCHECK(live <= cap);
    KCHECK(at_driver <= cap);
    KCHECK(at_driver + st.waiting >= THREADS);
    KCHECK(live0 >= THREADS || st.waiting >= THREADS - cap);
    KCHECK(live0 >= THREADS || st.cap_waits > st0.cap_waits);

    __atomic_store_n(&gate_closed, false, __ATOMIC_RELEASE);
    for (int i = 0; i < THREADS; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);
    block_cache_set_limit(old);
    bool all = true;
    for (int i = 0; i < THREADS; i++)
        all = all && pinners[i].result == 0 && pinners[i].right;
    KCHECK(all);
    block_cache_stats(&st);
    KCHECK_EQ(st.waiting, 0);
    drop_flaky(dev);
}

/* ----------------------------------------- charging resource groups -- */

struct reader_job {
    struct block_device *dev;
    uint64_t             sectors;
    int                  result;
};

static int reader_main(void *argument)
{
    struct reader_job *job = argument;
    uint8_t *buffer = kmalloc(64 * SECTOR_SIZE);
    job->result = buffer == NULL ? -ENOMEM : 0;
    for (uint64_t at = 0; job->result == 0 && at < job->sectors; at += 64)
        job->result = block_read(job->dev, at, 64, buffer);
    if (job->result == 0) {
        memset(buffer, 0x5C, 8 * SECTOR_SIZE);
        job->result = block_write(job->dev, 0, 8, buffer);
    }
    kfree(buffer);
    return 0;
}

/*
 * docs/AI.md FR-08 / FR-13: a resource group is charged for the disk
 * bytes its processes read (from the disk, not hits) and write (when they
 * hand them over). A thread of a process in a group reads 1 MiB of an
 * uncached RAM disk and writes 4 KiB: the group's numbers grow by that;
 * reading it again (all hits) adds nothing.
 */
KTEST(rgroup_is_charged_for_the_block_reads_and_writes_of_its_process)
{
    struct rgroup *g = rgroup_create("test disk");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    struct block_device *dev = make_disk("ktchg0", 2048);
    const char *argv[] = { "spin", "sleep" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK(dev != NULL);
    KCHECK_EQ(process_spawn_grouped("spin", argv, 2, NULL, "/", 0, &root, NULL, NULL, g, &p),
              0);
    if (dev == NULL || p == NULL) {
        if (dev != NULL)
            drop_disk(dev);
        rgroup_put(g);
        return;
    }
    /* Let it settle into its sleep: the program's own loading is charged
     * to the group too (from the disk, when it is not cached) - wait until
     * that stopped. */
    struct rgroup_stats a, b, c;
    rgroup_get_stats(g, &a);
    for (int quiet = 0, i = 0; quiet < 5 && i < 100; i++) {
        thread_sleep_ms(100);
        rgroup_get_stats(g, &b);
        quiet = b.disk_read_bytes == a.disk_read_bytes ? quiet + 1 : 0;
        a = b;
    }
    /* Uncached, as said: the disk watcher reads the first block of a new
     * disk (and the 64 KiB read-ahead after it) to describe it - charged
     * to nobody, but cached, and a hit costs the reader nothing. */
    diskman_settle(2000);
    block_cache_drop_clean();
    struct reader_job job = { dev, 2048, 1 };
    struct thread *t = thread_create_for_process("kt reader", reader_main, &job, p);
    KCHECK(t != NULL);
    if (t != NULL)
        thread_join(t);
    KCHECK_EQ(job.result, 0);
    rgroup_get_stats(g, &b);
    KCHECK_EQ(b.disk_read_bytes - a.disk_read_bytes, 2048 * SECTOR_SIZE);
    KCHECK_EQ(b.disk_written_bytes - a.disk_written_bytes, 8 * SECTOR_SIZE);
    /* Again: every block is cached now - no disk read, nothing charged. */
    job.result = 1;
    t = thread_create_for_process("kt reader", reader_main, &job, p);
    KCHECK(t != NULL);
    if (t != NULL)
        thread_join(t);
    rgroup_get_stats(g, &c);
    KCHECK_EQ(c.disk_read_bytes, b.disk_read_bytes);
    /* A kernel thread's (this test's) I/O is no group's. */
    uint8_t sector[SECTOR_SIZE];
    KCHECK_EQ(block_read_device(dev, 0, 1, sector), 0);
    rgroup_get_stats(g, &b);
    KCHECK_EQ(b.disk_read_bytes, c.disk_read_bytes);
    process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    drop_disk(dev);
    rgroup_put(g);
}

/* ------------------------------------ clustering under pressure (G5) -- */

/*
 * K377: an encrypted volume's read-ahead reaches the disk under it in
 * clustered commands. Until G5 round 2 the volume's read-ahead held the
 * one staging buffer while its driver read the disk under it through the
 * cache, so that inner read went 4 KiB at a time: 256 commands for a MiB.
 * Now the volume reads its data past the cache (K378, block_read_direct)
 * and a stacked disk's inner cached reads take a staging buffer of their
 * own nesting level; either way about 16 commands a MiB.
 */
KTEST(block_volume_reads_cluster_on_the_disk_under_it)
{
    enum { MIB_SECTORS = 2048, CALL = 128 };
    struct block_device *under = make_flaky("ktk377", 8 * MIB_SECTORS);
    uint8_t *buffer = kmalloc(MIB_SECTORS * SECTOR_SIZE);
    KCHECK(under != NULL && buffer != NULL);
    if (under == NULL || buffer == NULL) {
        kfree(buffer);
        drop_flaky(under);
        return;
    }
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(under, "root", "pw", CRYPT_MIN_ITERATIONS, "ktk377v", &v), 0);
    if (v == NULL) {
        kfree(buffer);
        drop_flaky(under);
        return;
    }
    struct block_device *vol = crypt_device(v);
    fill(buffer, MIB_SECTORS, 0x5A);
    bool read = block_write(vol, 4 * MIB_SECTORS, MIB_SECTORS, buffer) == 0;
    int synced = block_sync(vol);
    block_cache_drop_clean();

    /* Front to back in 64 KiB calls, nothing cached. */
    uint64_t reads0 = __atomic_load_n(&flaky_reads, __ATOMIC_RELAXED);
    memset(buffer, 0, MIB_SECTORS * SECTOR_SIZE);
    for (uint64_t at = 0; at < MIB_SECTORS; at += CALL)
        read = read && block_read(vol, 4 * MIB_SECTORS + at, CALL,
                                  buffer + at * SECTOR_SIZE) == 0;
    uint64_t commands = __atomic_load_n(&flaky_reads, __ATOMIC_RELAXED) - reads0;
    read = read && synced == 0;
    kprintf("      (1 MiB through the volume: %lu read commands to the disk under it)\n",
            commands);
    bool right = read && same_as(buffer, MIB_SECTORS, 0x5A);
    int closed = crypt_close(v);
    kfree(buffer);
    if (closed == 0)
        drop_flaky(under);              /* (else in use: left, reported) */
    KCHECK_EQ(closed, 0);
    KCHECK(right);
    KCHECK(commands <= 2 * (MIB_SECTORS / CALL));       /* 4 KiB each: 256 */
}

struct sync_job {
    struct block_device *dev;
    uint32_t            *start;         /* __atomic: go when it reaches 0 */
    int                  result;
};

static int sync_main(void *argument)
{
    struct sync_job *job = argument;
    __atomic_sub_fetch(job->start, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(job->start, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
    job->result = block_sync(job->dev);
    return 0;
}

/*
 * K379: syncs that meet keep the writes clustered. Before, two syncs of
 * one disk at once took turns block by block (each found the next block
 * locked by the other, or the one staging buffer busy) and a pass of a
 * MiB became hundreds of commands. Now one pass runs at a time per disk;
 * the other waits, then writes what is left. Four syncs start together
 * on 2 MiB of dirty blocks: 32 commands of 64 KiB, a few more at most.
 */
KTEST(block_concurrent_syncs_keep_writes_clustered)
{
    enum { SECTORS = 4096, SYNCS = 4 };
    struct block_device *dev = make_flaky("ktk379", SECTORS);
    uint8_t *buffer = kmalloc(SECTORS * SECTOR_SIZE);
    KCHECK(dev != NULL && buffer != NULL);
    if (dev == NULL || buffer == NULL) {
        kfree(buffer);
        drop_flaky(dev);
        return;
    }
    bool written = true, clustered = true, right = true;
    for (int round = 0; round < 3; round++) {
        fill(buffer, SECTORS, (uint8_t)(0x20 + round));
        written = written && block_write(dev, 0, SECTORS, buffer) == 0;
        uint64_t writes0 = __atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED);
        static struct sync_job jobs[SYNCS];
        struct thread *threads[SYNCS];
        uint32_t start = SYNCS;
        for (int i = 0; i < SYNCS; i++) {
            jobs[i] = (struct sync_job){ dev, &start, 1 };
            threads[i] = thread_create("kt sync", sync_main, &jobs[i]);
            written = written && threads[i] != NULL;
            if (threads[i] == NULL)
                __atomic_sub_fetch(&start, 1, __ATOMIC_ACQ_REL);
        }
        bool all = true;
        for (int i = 0; i < SYNCS; i++)
            if (threads[i] != NULL) {
                thread_join(threads[i]);
                all = all && jobs[i].result == 0;
            }
        uint64_t commands = __atomic_load_n(&flaky_attempts, __ATOMIC_RELAXED) - writes0;
        kprintf("      (round %d: 2 MiB written by %d syncs at once in %lu commands)\n",
                round, SYNCS, commands);
        written = written && all;
        clustered = clustered && commands <= SECTORS / 128 + 8;
        memset(buffer, 0, SECTORS * SECTOR_SIZE);
        right = right && block_read_device(dev, 0, SECTORS, buffer) == 0 &&
                same_as(buffer, SECTORS, (uint8_t)(0x20 + round));
    }
    kfree(buffer);
    drop_flaky(dev);
    KCHECK(written);
    KCHECK(clustered);
    KCHECK(right);
}

/* --------------------------------------------------- SMP stress (G5) -- */

/*
 * Several threads hammer one disk through a cache of 16 blocks (a hard
 * cap of 32) while its writes fail now and then: reads, writes of any
 * sector range (partial blocks too), syncs of the disk and of all disks,
 * emptying the cache - the eviction, writeback, quarantine, retry and
 * hard-cap paths all at once, on every processor. Each thread owns a
 * range of the disk and remembers what each of its sectors must hold,
 * so every read is checked exactly; at the end the disk itself must hold
 * it all, and the memory must be back where it was: cache blocks, pages
 * and heap objects, exactly.
 */
#define STRESS_THREADS          4
#define STRESS_SECTORS          (48 * 8)        /* each thread's range   */
#define STRESS_ROUNDS           160             /* fault injection rounds */

struct stress_worker {
    struct block_device *dev;
    uint64_t             first;                 /* its first sector      */
    uint8_t              version[STRESS_SECTORS];
    uint64_t             random;
    bool                *stop;                  /* __atomic              */
    uint64_t             reads, writes, refused, syncs, drops;
    int                  problem;               /* 0, or the error       */
    bool                 wrong_data;            /* a read gave other data */
    uint64_t             problem_sector;
};

static uint8_t stress_byte(uint64_t sector, size_t offset, uint8_t version)
{
    return (uint8_t)(sector * 31 + offset * 7 + version * 101 + 1);
}

static uint64_t stress_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *state = x;
}

/* Does `buffer` hold sectors [at, at + count) of `w`'s range as they must
 * be? Notes the first wrong one. */
static bool stress_check(struct stress_worker *w, uint64_t at, uint64_t count,
                         const uint8_t *buffer)
{
    for (uint64_t s = 0; s < count; s++) {
        uint8_t v = w->version[at + s];
        uint64_t sector = w->first + at + s;
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            if (buffer[s * SECTOR_SIZE + i] != stress_byte(sector, i, v)) {
                w->problem_sector = sector;
                return false;
            }
    }
    return true;
}

static int stress_main(void *argument)
{
    struct stress_worker *w = argument;
    uint8_t *buffer = kmalloc(32 * SECTOR_SIZE);
    if (buffer == NULL) {
        w->problem = -ENOMEM;
        return 0;
    }
    while (w->problem == 0 && !w->wrong_data && !__atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
        uint64_t r = stress_next(&w->random);
        unsigned what = (unsigned)(r % 100);
        uint64_t count = 1 + (r >> 8) % 32;
        uint64_t at = (r >> 16) % STRESS_SECTORS;
        if (at + count > STRESS_SECTORS)
            count = STRESS_SECTORS - at;
        if (what < 40) {
            /* A write of any range: partial blocks are read first. */
            uint8_t v = (uint8_t)(r >> 40);
            for (uint64_t s = 0; s < count; s++)
                for (size_t i = 0; i < SECTOR_SIZE; i++)
                    buffer[s * SECTOR_SIZE + i] = stress_byte(w->first + at + s, i, v);
            int err = block_write(w->dev, w->first + at, count, buffer);
            if (err == 0) {
                memset(w->version + at, v, count);
                w->writes++;
            } else if (err == -EROFS) {
                w->refused++;           /* held read-only: nothing changed */
            } else {
                w->problem = err;
            }
        } else if (what < 92) {
            int err = block_read(w->dev, w->first + at, count, buffer);
            if (err < 0)
                w->problem = err;
            else if (!stress_check(w, at, count, buffer))
                w->wrong_data = true;
            w->reads++;
        } else if (what < 96) {
            int err = block_sync(w->dev);
            if (err < 0 && err != -EIO)
                w->problem = err;
            w->syncs++;
        } else if (what < 98) {
            int err = block_sync(NULL);
            if (err < 0 && err != -EIO)
                w->problem = err;
            w->syncs++;
        } else {
            block_cache_drop_clean();
            w->drops++;
        }
    }
    kfree(buffer);
    return 0;
}

/* Every block written, nothing failed: retry until the disk took it all. */
static bool stress_settle(struct block_device *dev)
{
    for (int i = 0; i < 20; i++) {
        if (__atomic_load_n(&dev->failed_blocks, __ATOMIC_RELAXED) == 0 &&
            block_sync(dev) == 0)
            return true;
        block_retry_failed(dev);
    }
    return false;
}

KTEST(block_cache_smp_stress_with_failing_writes)
{
    /* A quiet start: earlier tests' disks described, the cache empty of
     * everything clean, so the counts below compare exactly. */
    diskman_settle(2000);
    block_sync(NULL);
    block_cache_drop_clean();
    struct block_cache_stats st0, st;
    block_cache_stats(&st0);
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);

    struct block_device *dev = make_flaky("ktstress", STRESS_THREADS * STRESS_SECTORS);
    uint8_t *buffer = kmalloc(STRESS_SECTORS * SECTOR_SIZE);
    KCHECK(dev != NULL && buffer != NULL);
    if (dev == NULL || buffer == NULL) {
        kfree(buffer);
        drop_flaky(dev);
        return;
    }
    /* Every sector starts known: version 0, written around the cache.
     * From here on every result is noted and checked only after the
     * clean-up, so a failure leaves no disk, thread or cache limit behind
     * for the tests after it. */
    static struct stress_worker workers[STRESS_THREADS];
    bool stop = false, setup = true;
    for (int t = 0; t < STRESS_THREADS; t++) {
        struct stress_worker *w = &workers[t];
        memset(w, 0, sizeof *w);
        w->dev = dev;
        w->first = (uint64_t)t * STRESS_SECTORS;
        w->random = 0x9E3779B97F4A7C15ull * (uint64_t)(t + 1);
        w->stop = &stop;
        for (uint64_t s = 0; s < STRESS_SECTORS; s++)
            for (size_t i = 0; i < SECTOR_SIZE; i++)
                buffer[s * SECTOR_SIZE + i] = stress_byte(w->first + s, i, 0);
        setup = setup && ram_ops->write(dev, w->first, STRESS_SECTORS, buffer) == 0;
    }
    uint64_t old = block_cache_set_limit(16);

    struct thread *threads[STRESS_THREADS];
    bool started = true;
    for (int t = 0; t < STRESS_THREADS; t++) {
        threads[t] = setup ? thread_create("kt stress", stress_main, &workers[t]) : NULL;
        started = started && threads[t] != NULL;
    }
    /* Meanwhile, the disk fails for a few milliseconds now and then; a
     * person retries what was kept each time (WHEN WRITES FAIL). */
    uint64_t random = 0xD1B54A32D192ED03ull, kept_rounds = 0;
    bool retries = true;
    for (int round = 0; started && round < STRESS_ROUNDS; round++) {
        thread_sleep_ms(2 + stress_next(&random) % 8);
        __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
        thread_sleep_ms(1 + stress_next(&random) % 3);
        __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
        if (__atomic_load_n(&dev->failed_blocks, __ATOMIC_RELAXED) > 0) {
            kept_rounds++;
            int err = block_retry_failed(dev);
            retries = retries && (err == 0 || err == -EIO);  /* -EIO: failed in the window */
        }
    }
    __atomic_store_n(&stop, true, __ATOMIC_RELEASE);
    for (int t = 0; t < STRESS_THREADS; t++)
        if (threads[t] != NULL)
            thread_join(threads[t]);
    block_cache_set_limit(old);

    uint64_t reads = 0, writes = 0, refused = 0, syncs = 0;
    bool fine = true;
    for (int t = 0; t < STRESS_THREADS; t++) {
        struct stress_worker *w = &workers[t];
        reads += w->reads;
        writes += w->writes;
        refused += w->refused;
        syncs += w->syncs;
        if (w->problem != 0) {
            kprintf("      (thread %d: %s)\n", t, error_name(w->problem));
            fine = false;
        }
        if (w->wrong_data) {
            kprintf("      (thread %d: wrong data read at sector %lu)\n", t, w->problem_sector);
            fine = false;
        }
    }
    block_cache_stats(&st);
    kprintf("      (%lu reads, %lu writes, %lu refused, %lu syncs; %lu rounds kept data; "
            "%lu waits at the cap)\n", reads, writes, refused, syncs, kept_rounds,
            st.cap_waits - st0.cap_waits);
    bool nobody_waits = st.waiting == 0;

    /* Everything reaches the disk, and the disk holds exactly what each
     * thread last wrote; read back through the cache too. */
    bool settled = stress_settle(dev);
    bool writable = !dev->read_only && !dev->write_failed;
    bool clean = dev->cache_dirty_blocks == 0;
    bool on_disk = true, in_cache = true;
    for (int t = 0; t < STRESS_THREADS; t++) {
        struct stress_worker *w = &workers[t];
        on_disk = on_disk && block_read_device(dev, w->first, STRESS_SECTORS, buffer) == 0 &&
                  stress_check(w, 0, STRESS_SECTORS, buffer);
        in_cache = in_cache && block_read(dev, w->first, STRESS_SECTORS, buffer) == 0 &&
                   stress_check(w, 0, STRESS_SECTORS, buffer);
    }
    kfree(buffer);
    drop_flaky(dev);
    diskman_settle(2000);               /* the disk watcher saw it go */

    KCHECK(setup && started && retries);
    KCHECK(fine);
    KCHECK(writes > 0 && reads > 0);
    KCHECK(nobody_waits);
    KCHECK(settled && writable && clean);
    KCHECK(on_disk);
    KCHECK(in_cache);

    /* Back to where it was: the cache's blocks (after the same emptying
     * as at the start), its failed and dirty counts, pages and heap. */
    for (int i = 0; i < 200; i++) {
        block_sync(NULL);
        block_cache_drop_clean();
        block_cache_stats(&st);
        if (st.blocks == st0.blocks)
            break;
        thread_sleep_ms(10);
    }
    KCHECK_EQ(st.blocks, st0.blocks);
    KCHECK_EQ(st.failed, st0.failed);
    KCHECK_EQ(st.dirty, st0.dirty);
    mem_settle_like(&before, 2000, &after);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
}

/* ------------------------------------------------- past the cache -- */

/* How many blocks the cache holds now (after block_cache_drop_clean, a
 * test's own reads are what it gains: nothing else runs meanwhile). */
static uint64_t cached_blocks(void)
{
    struct block_cache_stats s;
    block_cache_stats(&s);
    return s.blocks;
}

/*
 * block_read_direct / block_write_direct (K378, for encrypted volumes):
 * whole blocks go to the driver and no copy stays cached; a block the
 * cache does hold is kept coherent - a dirty one is read over the disk's
 * data and never written back over newer data, a clean one never stays
 * older than the disk; a failed write leaves no cached block claiming
 * what the disk may not hold; ranges that aren't whole blocks (and the
 * short last block of a disk) are still exact; the gates are
 * block_write's.
 */
KTEST(block_direct_io_leaves_no_copy_and_stays_coherent)
{
    const uint64_t sectors = 4093;          /* the last block: 5 sectors */
    struct block_device *dev = make_flaky("ktdirect0", sectors);
    uint8_t *buffer = kmalloc(256 * SECTOR_SIZE), *back = kmalloc(256 * SECTOR_SIZE);
    KCHECK(dev != NULL && buffer != NULL && back != NULL);
    if (dev == NULL || buffer == NULL || back == NULL) {
        kfree(buffer);
        kfree(back);
        drop_flaky(dev);
        return;
    }

    /* 256 sectors (two commands): on the disk, nothing cached. */
    block_cache_drop_clean();
    uint64_t before = cached_blocks();
    fill(buffer, 256, 0x11);
    KCHECK_EQ(block_write_direct(dev, 64, 256, buffer), 0);
    KCHECK_EQ(ram_ops->read(dev, 64, 256, back), 0);
    KCHECK(same_as(back, 256, 0x11));
    memset(back, 0, 256 * SECTOR_SIZE);
    KCHECK_EQ(block_read_direct(dev, 64, 256, back), 0);
    KCHECK(same_as(back, 256, 0x11));
    KCHECK(cached_blocks() <= before + 1);  /* (32 if they were cached) */

    /* A dirty cached block wins a read; a direct write over it leaves it
     * clean with the new data - a sync doesn't put the old one back. */
    fill(buffer, 8, 0x22);
    KCHECK_EQ(block_write(dev, 64, 8, buffer), 0);      /* dirty, cached */
    KCHECK_EQ(block_read_direct(dev, 64, 16, back), 0);
    KCHECK(same_as(back, 8, 0x22));
    fill(buffer, 16, 0x11);             /* the next block: the disk's */
    KCHECK(memcmp(back + 8 * SECTOR_SIZE, buffer + 8 * SECTOR_SIZE, 8 * SECTOR_SIZE) == 0);
    fill(buffer, 8, 0x33);
    KCHECK_EQ(block_write_direct(dev, 64, 8, buffer), 0);
    KCHECK_EQ(block_sync(dev), 0);
    KCHECK_EQ(ram_ops->read(dev, 64, 8, back), 0);
    KCHECK(same_as(back, 8, 0x33));
    KCHECK_EQ(block_read(dev, 64, 8, back), 0);
    KCHECK(same_as(back, 8, 0x33));

    /* A clean cached block is never left older than the disk. */
    KCHECK_EQ(block_read(dev, 128, 8, back), 0);        /* cached: 0x11's */
    fill(buffer, 8, 0x44);
    KCHECK_EQ(block_write_direct(dev, 128, 8, buffer), 0);
    KCHECK_EQ(block_read(dev, 128, 8, back), 0);
    KCHECK(same_as(back, 8, 0x44));

    /* A failed write: the cached clean copy isn't taken for the disk's. */
    KCHECK_EQ(block_read(dev, 256, 8, back), 0);
    fill(buffer, 8, 0x55);
    __atomic_store_n(&flaky_fail, true, __ATOMIC_RELEASE);
    KCHECK_EQ(block_write_direct(dev, 256, 8, buffer), -EIO);
    __atomic_store_n(&flaky_fail, false, __ATOMIC_RELEASE);
    KCHECK_EQ(block_read(dev, 256, 8, back), 0);
    KCHECK_EQ(ram_ops->read(dev, 256, 8, buffer), 0);
    KCHECK(memcmp(back, buffer, 8 * SECTOR_SIZE) == 0);
    KCHECK(!dev->read_only);            /* one failed command isn't WHEN WRITES FAIL */

    /* Not whole blocks: through the cache, exact all the same. */
    fill(buffer, 5, 0x66);
    KCHECK_EQ(block_write_direct(dev, 3, 5, buffer), 0);
    KCHECK_EQ(block_read_direct(dev, 3, 5, back), 0);
    KCHECK(same_as(back, 5, 0x66));
    KCHECK_EQ(block_sync(dev), 0);
    KCHECK_EQ(ram_ops->read(dev, 3, 5, back), 0);
    KCHECK(same_as(back, 5, 0x66));

    /* The disk's short last block, whole: past the cache. */
    fill(buffer, 13, 0x77);
    KCHECK_EQ(block_write_direct(dev, sectors - 13, 13, buffer), 0);
    KCHECK_EQ(ram_ops->read(dev, sectors - 13, 13, back), 0);
    KCHECK(same_as(back, 13, 0x77));
    memset(back, 0, 13 * SECTOR_SIZE);
    KCHECK_EQ(block_read_direct(dev, sectors - 13, 13, back), 0);
    KCHECK(same_as(back, 13, 0x77));

    /* The contract's errors. */
    KCHECK_EQ(block_read_direct(dev, sectors, 1, back), -EINVAL);
    KCHECK_EQ(block_write_direct(dev, sectors - 8, 16, buffer), -EINVAL);
    KCHECK_EQ(block_write_direct(dev, UINT64_MAX - 7, 8, buffer), -EINVAL);
    KCHECK_EQ(block_read_direct(dev, 0, 0, back), 0);
    dev->read_only = true;
    KCHECK_EQ(block_write_direct(dev, 64, 8, buffer), -EROFS);
    KCHECK_EQ(block_write_direct(dev, 3, 5, buffer), -EROFS);
    dev->read_only = false;
    dev->boot_end = 72;                 /* the boot stick's boot partitions */
    KCHECK_EQ(block_write_direct(dev, 64, 8, buffer), -EROFS);
    dev->boot_end = 0;
    KCHECK_EQ(ram_ops->read(dev, 64, 8, back), 0);
    KCHECK(same_as(back, 8, 0x33));     /* none of them wrote */

    kfree(buffer);
    kfree(back);
    drop_flaky(dev);
}

/* FLUSH GENERATIONS (sync_disks): a sync that finds the disk's `unflushed`
 * clear while another sync's flush of it is still on its way waits for
 * that flush and takes its result - it does not say 0 at once (a USB disk
 * away for a moment holds a flush for up to ~38 s, K710). Two syncs, the
 * first one's flush held, then failing: both say -EIO. */
static struct block_ops held_flush_ops;
static bool flush_held;                 /* __atomic: the flush waits */
static bool flush_entered;              /* __atomic */

static int held_flush(struct block_device *dev)
{
    (void)dev;
    __atomic_store_n(&flush_entered, true, __ATOMIC_RELEASE);
    for (int i = 0; i < 20000 && __atomic_load_n(&flush_held, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(1);
    return -EIO;
}

struct flush_syncer {
    struct block_device *dev;
    volatile int result;
    volatile bool done;
};

static int flush_syncer_main(void *argument)
{
    struct flush_syncer *s = argument;
    s->result = block_sync(s->dev);
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

static bool wait_done(volatile bool *flag, int ms)
{
    for (int i = 0; i < ms && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(1);
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

KTEST(a_sync_waits_for_the_flush_another_sync_has_on_its_way)
{
    struct block_device *dev = ramdisk_create("ktflushgen", 64);
    KCHECK(dev != NULL);
    const struct block_ops *own = dev->ops;
    held_flush_ops = *own;
    held_flush_ops.flush = held_flush;
    dev->ops = &held_flush_ops;
    if (block_register(dev) < 0) {
        dev->ops = own;
        ramdisk_destroy(dev);
        KCHECK(false);
    }
    uint8_t buffer[8 * SECTOR_SIZE];
    fill(buffer, 8, 0x5C);
    bool ok = block_write(dev, 0, 8, buffer) == 0;
    __atomic_store_n(&flush_entered, false, __ATOMIC_RELEASE);
    __atomic_store_n(&flush_held, true, __ATOMIC_RELEASE);
    static struct flush_syncer a, b;
    a = (struct flush_syncer){ .dev = dev };
    b = (struct flush_syncer){ .dev = dev };
    struct thread *ta = ok ? thread_create("kt-flush-a", flush_syncer_main, &a) : NULL;
    if (ta != NULL)
        thread_detach(ta);
    bool entered = ta != NULL && wait_done(&flush_entered, 5000);
    /* The first sync's flush is on its way: the second must wait for it. */
    struct thread *tb = entered ? thread_create("kt-flush-b", flush_syncer_main, &b) : NULL;
    if (tb != NULL)
        thread_detach(tb);
    bool b_early = tb != NULL && wait_done(&b.done, 300);
    __atomic_store_n(&flush_held, false, __ATOMIC_RELEASE);
    bool a_done = ta == NULL || wait_done(&a.done, 30000);
    bool b_done = tb == NULL || wait_done(&b.done, 30000);
    if (a_done && b_done) {
        block_unregister(dev);
        dev->ops = own;
        ramdisk_destroy(dev);
    }
    KCHECK(ok && entered && tb != NULL);
    KCHECK(!b_early);                   /* it did not say 0 at once */
    KCHECK(a_done && b_done);
    KCHECK_EQ(a.result, -EIO);
    KCHECK_EQ(b.result, -EIO);
}
