/*
 * storage.h - putting filesystems on disks where programs can find them.
 *
 * At boot, every FAT32 volume found (a partition, or a whole disk without
 * a partition table) is mounted: the first at /disk, the next at /disk1,
 * /disk2, ... The shell's mount/umount/format commands use the same
 * functions.
 */
#ifndef FS_STORAGE_H
#define FS_STORAGE_H

struct block_device;

/* Mount every FAT32 volume not mounted yet. Prints what it did. */
void storage_automount(void);

/* Mount the FAT32 volume on `dev` at `path` (made if missing; NULL: the
 * next free /disk, /disk1, ...). The chosen path is copied to path_out
 * (FILE_PATH_MAX bytes) if not NULL. */
int  storage_mount(struct block_device *dev, const char *path, char *path_out);

/* Unmount `path`, writing everything first; a /diskN directory made by
 * storage_mount is removed again. */
int  storage_unmount(const char *path);

/* Where is the filesystem on `dev` mounted? Copies the path; 0 or -ENOENT. */
int  storage_mount_point(const struct block_device *dev, char *path_out);

/* Write all cached data and unmount everything: before power-off. Returns
 * the number of filesystems that couldn't be unmounted (still in use);
 * their data is written anyway. */
int  storage_shutdown(void);

#endif
