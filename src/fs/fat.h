/*
 * fat.h - the FAT32 filesystem: what USB sticks, SD cards and many disks
 * use, readable and writable by Windows, Linux and macOS alike. Its older
 * forms, FAT16 and FAT12 (small sticks, camera cards, floppy images), are
 * read and written too; see "FAT12 AND FAT16" below.
 *
 * A FAT32 VOLUME (a partition, or a whole disk without partitions) is:
 *
 *   | reserved sectors | FAT #1 | FAT #2 | data area: cluster 2, 3, 4, ... |
 *     boot sector (BPB),
 *     FSInfo, backup boot
 *
 *  - The data area is cut into CLUSTERS (512 B .. 32 KiB each). A file's
 *    data lives in a chain of clusters.
 *  - The FAT (File Allocation Table) is an array with one 32-bit entry per
 *    cluster: 0 = free, otherwise the number of the next cluster of the
 *    chain, or "end of chain". There are normally two identical copies.
 *  - A DIRECTORY is a file made of 32-byte entries: an 8.3 "short" name
 *    (README.TXT), attributes, times, the first cluster and the size. Long
 *    names ("My notes.txt", up to 255 characters, any language) are stored
 *    in extra "LFN" entries just before the short entry.
 *
 * What this driver does:
 *  - reads and writes files and directories, with long names (UTF-8 in,
 *    UTF-16 on disk) and Windows-compatible short aliases (MYNOTE~1.TXT);
 *  - keeps both FAT copies identical, updates FSInfo (the free-space hint);
 *  - marks the volume "dirty" while mounted and "clean" when unmounted, so
 *    Windows and our fsck can tell if the computer was switched off without
 *    shutting down;
 *  - formats a device as FAT32 (fat_format) the way Windows would;
 *  - checks and repairs a volume (fat_check).
 * Sectors must be 512 bytes (true for practically every SATA disk).
 *
 * FAT12 AND FAT16 differ in three ways: the FAT's entries are 16 bits, or
 * 12 (two entries packed into three bytes, so one can straddle two
 * sectors); the root directory is a fixed region between the FATs and
 * cluster 2, so it holds a set number of entries and never grows; and
 * there is no FSInfo (the free space is counted from the FAT). Which of
 * the three a volume is follows from its number of clusters (Microsoft's
 * rule: under 4085 FAT12, under 65525 FAT16), never from the "FAT16"
 * text in the boot sector. Files, folders, long names, the clean bit
 * (FAT16 has one, FAT12 not) and fat_check work as on FAT32. Formatting
 * and resizing are FAT32 only.
 */
#ifndef FS_FAT_H
#define FS_FAT_H

#include <stdint.h>
#include <stdbool.h>
#include "fs/vfs.h"

struct block_device;

/* Does `dev` start with a FAT12, FAT16 or FAT32 boot sector we can use? */
bool fat_probe(struct block_device *dev);
/* The same, saying which: 12, 16 or 32; 0 for none. */
uint32_t fat_probe_bits(struct block_device *dev);

/* Read the volume on `dev` and make a filesystem for vfs_mount(). The
 * device is marked "in use" until the filesystem is unmounted. */
int  fat_mount(struct block_device *dev, struct filesystem **out);

/* Erase `dev` and create an empty FAT32 volume on it (label: up to 11
 * characters, may be NULL). Refuses devices that are in use (-EBUSY) and
 * ones that are too small for FAT32, about 33 MiB (-ENOSPC). */
int  fat_format(struct block_device *dev, const char *label);

/*
 * Long operations (format, check) can tell how far they are, and a check
 * that only reads can be stopped. `report` gets 0-1000 and what is being
 * done; `cancelled` is asked now and then (NULL: can't be stopped).
 * `stop_repair` (NULL: never) is asked by a REPAIR, only where what it
 * fixed so far is whole - before each folder, and every 8192 clusters of
 * the allocation-table passes: true (the computer is shutting down, say)
 * and the repair stops there, writes what it fixed (fat_sync; the free
 * count in FSInfo as "unknown", to be counted again) and returns
 * -ECANCELED. The passes that need the whole tree (lost clusters) never
 * run after a stop, so nothing a file owns is freed. Each fix is a step
 * of its own: a stopped repair leaves the volume with fewer of the
 * problems it found and no new one, and the next repair goes on from
 * there. (The volume is mounted: its unmount marks it as it always
 * does.)
 */
struct fat_progress {
    void (*report)(void *context, uint32_t permille, const char *phase);
    bool (*cancelled)(void *context);
    void *context;
    bool (*stop_repair)(void *context);
};

/*
 * fat_format with room to GROW. A FAT32 volume can only use as many
 * clusters as its File Allocation Table has entries for, and the table
 * sits right before the data: making it bigger later would mean moving
 * every file. So when Kovalen formats a partition it gives the table room
 * for the volume to grow to `grow_limit` sectors (0: no extra room), but
 * never more than 1/128 of the volume per table copy (under 1.6% of the
 * space for both), and never beyond FAT32's limits. A table bigger than
 * the clusters need is valid FAT32 (the cluster count comes from the size
 * of the volume); Windows, Linux and fsck.fat accept it. fat_resize can
 * then grow the volume in place, safely. `progress` may be NULL.
 */
int  fat_format_ex(struct block_device *dev, const char *label, uint64_t grow_limit,
                   const struct fat_progress *progress);

/* Would fat_format fit on `sectors`? 0 or -ENOSPC (too small/too big). */
int  fat_format_fits(uint64_t sectors);

/* What is known about the FAT volume on `dev` without mounting it. */
struct fat_peek {
    char     label[12];
    uint32_t fat_bits;                  /* 12, 16 or 32                     */
    uint32_t cluster_size;              /* bytes                            */
    uint64_t total_sectors;             /* the volume's size                */
    uint64_t min_sectors;               /* smallest it can be (65525 clusters) */
    uint64_t max_sectors;               /* largest its FAT can describe     */
                                        /* (FAT12/16: both its own size)    */
    bool     clean;                     /* unmounted cleanly last time      */
};
/* 0, or -EINVAL if `dev` holds no FAT volume we can use. Only reads. */
int  fat_peek(struct block_device *dev, struct fat_peek *out);

/*
 * Change the size of the (unmounted) FAT32 volume on `dev` to `sectors`.
 *  GROW: the device must already be that big (grow the partition first).
 *        Allowed up to what the FAT can describe (fat_peek.max_sectors);
 *        the new clusters' FAT entries are made free (zero), written and
 *        synced, and only then is the size in the boot sector changed.
 *  SHRINK: only if every cluster past the new end is free - nothing is
 *        ever moved. Then the boot sector says the new size; the caller
 *        shrinks the partition afterwards.
 * At every moment the volume on disk is valid: before the boot sector
 * changes it is the old volume (with spare room after it), after, the new
 * one. Also refused: a volume not unmounted cleanly (check it first), and
 * FAT12/16 ones.
 * 0 or an error, with `why` (may be NULL) saying it in words.
 */
int  fat_resize(struct block_device *dev, uint64_t sectors, char *why, size_t size);

/* Give the unmounted FAT volume on `dev` a new label (up to 11
 * characters; "" removes it): in the root directory, where Windows reads
 * it, and in the boot sector and its backup. */
int  fat_set_label(struct block_device *dev, const char *label);

/* Mount the volume on `dev` privately - not in the VFS - e.g. to check it.
 * read_only: write nothing at all (not even the "in use" mark). Release it
 * with fat_unmount_private. */
int  fat_mount_private(struct block_device *dev, bool read_only, struct filesystem **out);
void fat_unmount_private(struct filesystem *fs);

/* What fat_check found. */
struct fat_check_report {
    uint32_t directories;       /* directories visited (including the root) */
    uint32_t files;
    uint32_t used_clusters;     /* clusters that belong to a file or dir    */
    uint32_t free_clusters;
    uint32_t lost_clusters;     /* marked used, but nobody owns them        */
    uint32_t bad_chains;        /* a chain pointing to a free/invalid cluster */
    uint32_t cross_links;       /* two files sharing a cluster              */
    uint32_t size_mismatches;   /* file size doesn't match its chain        */
    uint32_t fat_copies_differ; /* FAT sectors whose copies differ (a repair
                                 * writes the first copy over the others) */
    uint32_t repaired;          /* problems fixed (with repair)             */
    bool     free_count_wrong;  /* the free-cluster count was wrong: a check
                                 * only reports it, a repair corrects it   */
    bool     free_count_saved;  /* repair: FSInfo on the disk holds the
                                 * corrected count now (read back)         */
    bool     was_dirty;         /* not unmounted cleanly last time          */
};

/* Check the whole volume (fs must be a mounted FAT filesystem and its lock
 * held; see vfs_with_filesystem). Without `repair` nothing is changed -
 * not even the free count in memory, so no later sync writes what a check
 * found. With `repair`, fix what can be fixed safely: free lost clusters,
 * cut broken chains, correct sizes and the free count, make the FAT's
 * copies alike again (the first one, which the driver reads, over the
 * others), then sync.
 * Repairing needs no files open on the volume (-EBUSY). */
int  fat_check(struct filesystem *fs, bool repair, struct fat_check_report *out);
/* The same, reporting progress; a check without repair can be cancelled
 * (-ECANCELED; nothing was changed), a repair stopped (-ECANCELED; what
 * it fixed is written: struct fat_progress's stop_repair). */
int  fat_check_ex(struct filesystem *fs, bool repair, struct fat_check_report *out,
                  const struct fat_progress *progress);

/* Is this filesystem ours? */
bool fat_is_fat(const struct filesystem *fs);
/* The system disk keeps its last clusters for root and the services (only
 * they may take them: K1011); how many it keeps (0: none). */
void fat_reserve_for_system(struct filesystem *fs);
uint32_t fat_reserved_clusters(struct filesystem *fs);

/* For the tests: how many directory slots the volume has scanned since it
 * was mounted (readdir, look-ups, creates), and how many cluster-chain
 * links it has followed. false: not a FAT volume. */
bool fat_steps(struct filesystem *fs, uint64_t *slots_read, uint64_t *chain_steps);

#endif
