/*
 * fat.h - the FAT32 filesystem: what USB sticks, SD cards and many disks
 * use, readable and writable by Windows, Linux and macOS alike.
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
 */
#ifndef FS_FAT_H
#define FS_FAT_H

#include <stdint.h>
#include <stdbool.h>
#include "fs/vfs.h"

struct block_device;

/* Does `dev` start with a FAT32 boot sector we can use? */
bool fat_probe(struct block_device *dev);

/* Read the volume on `dev` and make a filesystem for vfs_mount(). The
 * device is marked "in use" until the filesystem is unmounted. */
int  fat_mount(struct block_device *dev, struct filesystem **out);

/* Erase `dev` and create an empty FAT32 volume on it (label: up to 11
 * characters, may be NULL). Refuses devices that are in use (-EBUSY) and
 * ones that are too small for FAT32, about 33 MiB (-ENOSPC). */
int  fat_format(struct block_device *dev, const char *label);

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
    uint32_t repaired;          /* problems fixed (with repair)             */
    bool     free_count_wrong;  /* FSInfo's free-cluster count was wrong    */
    bool     was_dirty;         /* not unmounted cleanly last time          */
};

/* Check the whole volume (fs must be a mounted FAT filesystem and its lock
 * held; see vfs_with_filesystem). With `repair`, fix what can be fixed
 * safely: free lost clusters, cut broken chains, correct sizes and the free
 * count. Repairing needs no files open on the volume (-EBUSY). */
int  fat_check(struct filesystem *fs, bool repair, struct fat_check_report *out);

/* Is this filesystem ours? */
bool fat_is_fat(const struct filesystem *fs);

#endif
