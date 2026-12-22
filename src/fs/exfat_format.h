/*
 * exfat_format.h - the layout and the sectors of a new, empty exFAT
 *                  volume (PLAN.md K492). See exfat_format.c.
 *
 * Pure code: no device, no allocation, no clock. The kernel's
 * exfat_format (fs/exfat.h, exfat_mkfs.c) plans a volume for a device
 * and has these functions write it through block_write; the host check
 * (tests/host/exfat_format_test.c) writes image files with them and has
 * exfatprogs' fsck.exfat judge the result.
 */
#ifndef FS_EXFAT_FORMAT_H
#define FS_EXFAT_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Every sector is 512 bytes here (as everywhere in the block layer). */
#define EXFAT_FORMAT_SECTOR         512u
/* The smallest volume the specification allows: 1 MiB. */
#define EXFAT_FORMAT_MIN_SECTORS    2048u
/* The largest cluster it allows: 32 MiB. */
#define EXFAT_FORMAT_MAX_CLUSTER    (32u << 20)
/* The most clusters a volume may have (2^32 - 11). */
#define EXFAT_FORMAT_MAX_CLUSTERS   0xFFFFFFF5u
/* The scratch buffer exfat_format_write needs: 64 KiB, a multiple of
 * the sector, at least the 12 sectors of a boot region. */
#define EXFAT_FORMAT_BUFFER         (128u * EXFAT_FORMAT_SECTOR)
/* The recommended up-case table, compressed (the specification, 7.2.5.1):
 * 2918 entries, its TableChecksum E619D30Dh. */
#define EXFAT_UPCASE_ENTRIES        2918u
#define EXFAT_UPCASE_CHECKSUM       0xE619D30Du
extern const uint16_t exfat_recommended_upcase[EXFAT_UPCASE_ENTRIES];

/* Where everything goes. Sectors count from the volume's first. */
struct exfat_format_plan {
    uint64_t volume_sectors;    /* VolumeLength: the whole device         */
    uint32_t fat_offset;        /* FatOffset (one FAT: no TexFAT)         */
    uint32_t fat_length;        /* FatLength, in sectors                  */
    uint32_t heap_offset;       /* ClusterHeapOffset                      */
    uint32_t cluster_count;     /* ClusterCount                           */
    uint32_t cluster_shift;     /* log2 of the cluster's size in bytes    */
    /* The heap's first clusters, in this order: */
    uint32_t bitmap_cluster;    /* 2: the allocation bitmap               */
    uint32_t bitmap_clusters;
    uint64_t bitmap_bytes;      /* ceil(cluster_count / 8)                */
    uint32_t upcase_cluster;    /* then the up-case table                 */
    uint32_t upcase_clusters;
    uint32_t root_cluster;      /* then the root directory: one cluster   */
    uint32_t used_clusters;     /* all three: the rest is free            */
};

/*
 * Plan a volume of `sectors` sectors. `cluster_bytes` 0 picks the size
 * Windows picks for exFAT (4 KiB below 256 MiB, 32 KiB below 32 GiB, else
 * 128 KiB - and larger where the volume would have too many clusters);
 * otherwise a power of two from 512 bytes to 32 MiB. 0, -EINVAL (a bad
 * cluster size, or one that would make too many clusters), -ENOSPC (under
 * 1 MiB, or no room for the bitmap, up-case table and root) or -EFBIG
 * (too big for any exFAT cluster size).
 */
int exfat_format_plan(uint64_t sectors, uint32_t cluster_bytes, struct exfat_format_plan *out);

/* May `label` be an exFAT volume label as Kovalen writes them: up to 11
 * printable ASCII characters, none of " * / : < > ? \ | (the characters
 * the specification forbids in names)? NULL and "" are (no label). */
bool exfat_format_label_ok(const char *label);

/* How the volume reaches its device. Every function returns 0 or a
 * negative error, which ends the format with that error. */
struct exfat_format_io {
    int  (*write)(void *context, uint64_t sector, uint32_t count, const void *data);
    /* Everything written so far is on the medium (a cache flush): the
     * order of the steps below depends on it. */
    int  (*flush)(void *context);
    /* How far it is: 0-1000 and what it does now. May be NULL. */
    void (*progress)(void *context, uint32_t permille, const char *phase);
    void *context;
};

/*
 * Write the volume `plan` describes. `label` as exfat_format_label_ok
 * allows (-EINVAL otherwise), `serial` the VolumeSerialNumber,
 * `partition_offset` the volume's first sector on its disk (0: unknown),
 * `oem` the 512 bytes of OEM Parameters to keep from the volume that was
 * there (the specification, 3.3: a format keeps them) or NULL for none,
 * `buffer` EXFAT_FORMAT_BUFFER bytes of scratch. -EIO if the compiled
 * up-case table is not the specification's (its checksum).
 *
 * The order makes a cut-off format harmless: first the old boot regions
 * are cleared and flushed (whatever was there is gone, and nothing says
 * exFAT yet), then the FAT, bitmap, up-case table and root, the backup
 * boot region, a flush, and the main boot region last, its first sector
 * the very last write, then a final flush. Until that write lands the
 * volume is unformatted, never a half-made exFAT.
 */
int exfat_format_write(const struct exfat_format_plan *plan, const char *label, uint32_t serial,
                       uint64_t partition_offset, const uint8_t *oem,
                       const struct exfat_format_io *io, uint8_t *buffer);

/* The boot checksum over a boot region's first 11 sectors (VolumeFlags
 * and PercentInUse left out), and the TableChecksum of `size` bytes. */
uint32_t exfat_boot_checksum(const uint8_t *region);
uint32_t exfat_table_checksum(const uint8_t *data, size_t size);

#endif
