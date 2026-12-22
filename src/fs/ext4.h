/*
 * ext4.h - Linux ext4 volumes: read, and written with the journal. See
 * ext4.c (and ext4_internal.h for how the driver is split up).
 *
 * A volume is written only when everything about it is understood: an
 * ext4 volume with a journal, using only features the driver writes, not
 * marked as having errors, on a device that may be written. Anything else
 * (ext2, ext3, unknown features, a damaged journal...) is mounted
 * read-only, and ext4_why_read_only() says why in plain words.
 */
#ifndef FS_EXT4_H
#define FS_EXT4_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct block_device;
struct filesystem;

/* Does the device hold an ext2/3/4 volume? (superblock check only) */
bool ext4_probe(struct block_device *dev);

/* Mount it: *out is ready for vfs_mount(), read-only or writable (see
 * above; fs->read_only says which). A journal holding committed changes
 * is replayed first, if the device can be written. -ENOSYS for a volume
 * using something this driver can't read (the kernel log says what), -EIO
 * for a damaged one. */
int ext4_mount(struct block_device *dev, struct filesystem **out);

/* Make a new, empty ext4 volume on the device (see ext4_mkfs.c): 0,
 * -ENOSPC if it is too small (under 4 MiB), -EROFS, or an I/O error. */
int ext4_format(struct block_device *dev, const char *label);

/* How far the (unmounted) ext4 volume on `dev` can grow, from its
 * superblock alone (see ext4_grow.c). */
struct ext4_grow_info {
    uint64_t sectors;                   /* its size now                     */
    uint64_t max_sectors;               /* the most it can grow to          */
    char     why_not[200];              /* why not further, for people      */
};
/* 0, or -EINVAL if `dev` holds no ext4 volume. Only reads. */
int ext4_grow_peek(struct block_device *dev, struct ext4_grow_info *out);

/* Grow the unmounted ext4 volume on `dev` to `sectors` (the device must
 * be that big: grow the partition first), crash-safe through its journal.
 * Rounded down to whole blocks; a last block group too small to be worth
 * having is left out. 0 (also when there was too little new room to use
 * any), or an error with `why` saying why in plain words. */
int ext4_grow(struct block_device *dev, uint64_t sectors, char *why, size_t why_size);

/* Why a mounted ext4 volume is read-only, for people ("" if it isn't). */
const char *ext4_why_read_only(struct filesystem *fs);


/* What ext4_check found (see ext4_fsck.c). `problems` counts them all. */
struct ext4_check_report {
    uint32_t inodes, folders;           /* in use                          */
    uint64_t used_blocks, free_blocks;  /* as the files and bookkeeping use them */
    uint64_t free_inodes;
    uint32_t problems;
    uint32_t bad_inodes;                /* unreadable, or a broken extent tree */
    uint32_t bad_blocks;                /* block numbers outside the volume */
    uint32_t claimed_twice;             /* a block owned twice             */
    uint32_t used_but_free;             /* owned, but free in the bitmap   */
    uint32_t lost_blocks;               /* used in the bitmap, owned by nothing */
    uint32_t bad_counts;                /* a free count or block count wrong */
    uint32_t bad_links;                 /* a link count wrong              */
    uint32_t bad_entries;               /* an entry naming a free inode, or an
                                           unreadable folder              */
    bool     was_dirty;                 /* not unmounted cleanly (read-only) */
    bool     has_errors;                /* Linux marked it as having errors */
    bool     journal_pending;           /* its journal holds committed changes
                                           not replayed (damaged, or a disk
                                           that can't be written): what was
                                           checked is the volume without them */
};

/* Check a mounted ext4 volume (its lock held: see vfs_with_filesystem),
 * only reading: bitmaps against what the files own, every free count,
 * every link count. 0 (problems in the report), -EINVAL if `fs` is not
 * ext4, -EFBIG if the volume is too big to check in memory. */
int ext4_check(struct filesystem *fs, struct ext4_check_report *out);
/* For tests: `path`'s (relative to the volume) append-only flag on or
 * off, as another system's chattr would leave it; the volume's lock held
 * (vfs_with_filesystem). */
int ext4_test_set_append_only(struct filesystem *fs, const char *path, bool on);

/* The volume's serial number for the security policy: the first 32 bits
 * of its UUID (what fs->volume_serial says once mounted). 0 if none. */
uint32_t ext4_volume_serial(struct block_device *dev);

#endif
