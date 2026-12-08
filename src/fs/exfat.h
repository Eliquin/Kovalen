/*
 * exfat.h - exFAT volumes (USB drives, SD cards, external disks): read,
 * and written where writing is allowed. See exfat.c.
 *
 * Writing follows the same rule as FAT32: only on a device that is not
 * read-only (a USB disk needs the boot option usbdisk=rw, an NVMe SSD
 * nvme=rw). On top of that a volume stays read-only - with the reason in
 * the kernel log - when it uses something this driver doesn't write
 * (TexFAT, unknown flags or entries), when its boot region checksum, its
 * bitmap or its upcase table is wrong, or when it was not unmounted
 * cleanly. Files can be bigger than 4 GiB (sizes are 64-bit).
 */
#ifndef FS_EXFAT_H
#define FS_EXFAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct block_device;
struct filesystem;

/* Does the device hold an exFAT volume? (boot sector check only) */
bool exfat_probe(struct block_device *dev);

/* Mount it: *out is ready for vfs_mount(). Read-only unless the device
 * and the volume both allow writing (fs->read_only says which). Nothing is
 * written until the first change. */
int exfat_mount(struct block_device *dev, struct filesystem **out);

/* Expand the compressed upcase table (`units` 16-bit values) into a full
 * 65536-entry table. For the tests. */
int exfat_expand_upcase(const uint16_t *in, size_t units, uint16_t *table);

/* What exfat_check found. A consistent volume has only zeros in the
 * problem counts. */
struct exfat_check_report {
    uint32_t directories;       /* including the root                     */
    uint32_t files;
    uint32_t free_clusters;     /* free in the bitmap                     */
    uint32_t bad_sets;          /* wrong checksum, name hash or sizes     */
    uint32_t bad_chains;        /* a chain shorter or longer than its size,
                                   or clusters outside the volume         */
    uint32_t cross_links;       /* a cluster used twice                   */
    uint32_t lost_clusters;     /* used in the bitmap, owned by nothing   */
    uint32_t used_but_free;     /* owned by a file, free in the bitmap    */
    bool     free_count_wrong;  /* the driver's free count disagrees      */
    bool     marked_dirty;      /* VolumeDirty is set on the disk         */
};

/* Check a mounted exFAT volume (its lock held: see vfs_with_filesystem):
 * every entry set, chain and bitmap bit. Only reads. -EINVAL if `fs` is
 * not exFAT. */
int exfat_check(struct filesystem *fs, struct exfat_check_report *out);

#endif
