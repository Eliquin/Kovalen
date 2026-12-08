/*
 * ext4.h - reading Linux ext4 (and ext2, ext3) volumes, read-only. See
 * ext4.c.
 *
 * Nothing is ever written to the device - not even the mount count or
 * time Linux keeps in the superblock. Writing (with the journal) is a
 * later step: ext4 is to become Kovalen's home file system.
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

/* Mount it, read-only: *out is ready for vfs_mount(). -ENOSYS for a
 * volume using something this driver can't read (the kernel log says
 * what), -EIO for a damaged one. */
int ext4_mount(struct block_device *dev, struct filesystem **out);

/* The volume's serial number for the security policy: the first 32 bits
 * of its UUID (what fs->volume_serial says once mounted). 0 if none. */
uint32_t ext4_volume_serial(struct block_device *dev);

#endif
