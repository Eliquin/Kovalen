/*
 * block.h - block devices: disks, partitions, RAM disks.
 *
 * WHAT IS A BLOCK DEVICE?
 * A disk is not like memory: you can't read one byte from it. You read
 * and write whole SECTORS of 512 bytes, by number ("LBA" - logical block
 * address: sector 0, 1, 2, ...). Every kind of disk looks the same from
 * here: a SATA disk, a partition of it, a disk made of RAM. Filesystems
 * (FAT32) are written against this one interface and work on all of them.
 *
 *     filesystem (FAT32)
 *          |  block_read / block_write (any sector range)
 *     block cache  (block.c: recently used disk data, kept in RAM)
 *          |  ops->read / ops->write (whole 4 KiB blocks)
 *     driver  (ahci.c: SATA disks, ramdisk.c: disks made of RAM)
 *
 * PARTITIONS
 * A disk is usually divided into partitions (see partition.c). A partition
 * is a block device too: "sata0p1" is sectors start..start+size-1 of the
 * disk "sata0". It has no driver of its own; its reads become reads of the
 * whole disk, so both share one cache.
 *
 * THE CACHE (WRITE-BACK)
 * Disk access is slow compared to RAM, so recently used blocks stay in
 * memory. Writes only change the cached copy and mark it "dirty"; the
 * data goes to the disk later - every few seconds (the "flusher" thread),
 * when the cache needs space, or on block_sync() / shutdown. Many small
 * writes to the same place (like the FAT table) thus cost one disk write.
 * The price: data written in the last few seconds is lost if the power
 * fails. That's the same trade-off every desktop OS makes; `sync` and a
 * clean shutdown make it safe.
 */
#ifndef BLOCK_BLOCK_H
#define BLOCK_BLOCK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"

#define SECTOR_SIZE         512
#define BLOCK_NAME_MAX      16
#define BLOCK_MODEL_MAX     48

struct block_device;

/* What a driver provides. Called with whole cache blocks (or the last,
 * shorter piece at the end of a disk), from thread context; may sleep. */
struct block_ops {
    int (*read)(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
    int (*write)(struct block_device *dev, uint64_t lba, size_t count, const void *buffer);
    /* Make the device's own write cache permanent (may be NULL). */
    int (*flush)(struct block_device *dev);
};

struct block_device {
    char     name[BLOCK_NAME_MAX];      /* "sata0", "sata0p1", "ram0"      */
    char     model[BLOCK_MODEL_MAX];    /* for listings                     */
    uint64_t sectors;                   /* size in 512-byte sectors         */
    bool     read_only;

    /* Whole disks: */
    const struct block_ops *ops;
    void    *driver_data;

    /* Partitions: */
    struct block_device *parent;        /* NULL for a whole disk            */
    uint64_t start;                     /* first sector on the parent       */
    int      partition_number;          /* 1, 2, ...                        */
    char     partition_type[24];        /* "FAT32", "EFI system", ...       */

    /* Bookkeeping (block.c). */
    struct list_node node;
    uint32_t users;                     /* mounted filesystems etc.         */
    uint64_t sectors_read, sectors_written;   /* at the driver level      */
    uint64_t io_errors;
    uint64_t read_ahead_next;           /* whole disks: block after the
                                         * last read (sequential hint)     */
    bool     unflushed;                 /* whole disks: written since the
                                         * last cache flush (cache_lock)   */
    bool     ejected;                   /* unmounted by the person: not
                                         * mounted again by itself (storage.c) */
};

/* Set up the cache and start the flusher thread. Needs the scheduler. */
void block_init(void);

/*
 * Make a whole disk known (its name must be unique). The caller keeps
 * ownership of `dev` and must not free it while it is registered.
 * Returns 0 or -EEXIST.
 */
int  block_register(struct block_device *dev);
/* Remove a disk (and its partitions). Its cached data is DISCARDED - call
 * block_sync first if it matters. -EBUSY if it or a partition is in use. */
int  block_unregister(struct block_device *dev);

/* Look up a device by name; NULL if none. */
struct block_device *block_find(const char *name);
/* For listings: the devices, disks each followed by their partitions. */
size_t block_list(struct block_device **out, size_t max);

/*
 * Read or write `count` sectors starting at `lba`, through the cache.
 * The range must lie inside the device. Returns 0, -EINVAL (outside the
 * device), -EROFS (read-only), or -EIO (the disk failed).
 * Thread context only (may sleep).
 */
int  block_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer);
int  block_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer);

/* Write every dirty block of `dev`'s disk (NULL: of all disks) and flush
 * the disks' own caches. 0 or -EIO if anything could not be written. */
int  block_sync(struct block_device *dev);

/*
 * The periodic flusher normally writes only the block cache. Filesystems
 * keep some state of their own in memory (FAT keeps its current FAT sector
 * and the free-cluster counters), which a plain cache flush would never
 * reach: after a power cut the directory entries would be on disk but the
 * FAT sectors that make them valid would not. So the layer above (the VFS)
 * registers its "sync everything" here, and the flusher calls it first;
 * the block layer itself stays unaware of filesystems.
 */
void block_set_sync_hook(int (*hook)(void));

/* Mark a device as in use (e.g. mounted) / no longer in use. A device in
 * use can't be unregistered, repartitioned or formatted. */
void block_get_user(struct block_device *dev);
void block_put_user(struct block_device *dev);
bool block_in_use(struct block_device *dev);   /* it, its disk or a partition */

/*
 * Partitions (partition.c). Read the partition table of a whole disk and
 * register a device for each partition: "<disk>p1", ... Existing
 * partition devices are removed first (-EBUSY if one is in use).
 * Returns the number of partitions found, or an error.
 */
int  block_scan_partitions(struct block_device *disk);
/* Log the partitions found on `disk` (after block_scan_partitions). */
void block_log_partitions(struct block_device *disk);
/* Remove a disk's partition devices (-EBUSY if one is in use). */
int  block_remove_partitions(struct block_device *disk);
/* Write a new partition table: ONE partition covering the whole disk
 * (from sector 2048 - 1 MiB, the usual alignment), with MBR type 0x0C
 * (FAT32). Destroys whatever was on the disk. Then rescans. */
int  block_create_single_partition(struct block_device *disk);

struct block_cache_stats {
    uint64_t blocks, max_blocks, dirty;
    uint64_t hits, misses, writebacks;
    uint64_t clustered_reads, clustered_writes;   /* multi-block commands */
};
void block_cache_stats(struct block_cache_stats *out);

/* Ramdisks (ramdisk.c): memory pages are only taken when written. */
struct block_device *ramdisk_create(const char *name, uint64_t sectors);
void ramdisk_destroy(struct block_device *dev);   /* after block_unregister */

#endif
