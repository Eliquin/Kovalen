/*
 * storage.h - putting filesystems on disks where programs can find them.
 *
 * At boot, every FAT32, NTFS or exFAT volume found (a partition, or a whole disk without
 * a partition table) is mounted: the first at /disk, the next at /disk1,
 * /disk2, ... The shell's mount/umount/format commands use the same
 * functions.
 */
#ifndef FS_STORAGE_H
#define FS_STORAGE_H

#include <stdbool.h>
#include <stddef.h>

struct block_device;

/* Mount every volume (FAT32, NTFS, exFAT) not mounted yet. Prints what
 * it did. */
void storage_automount(void);

/* A disk was plugged in: mount what is on it - unless the system is still
 * booting (the boot's storage_automount will). */
void storage_hotplug(void);

/* Mount the volume on `dev` at `path` (made if missing; NULL: the
 * next free /disk, /disk1, ...). The chosen path is copied to path_out
 * (FILE_PATH_MAX bytes) if not NULL. */
int  storage_mount(struct block_device *dev, const char *path, char *path_out);

/* Unmount `path`, writing everything first; a /diskN directory made by
 * storage_mount is removed again. */
int  storage_unmount(const char *path);

/* SYS_VOLUME (abi/volume.h). Eject: unmount the disk volume at `path` and
 * keep it unmounted (automount skips it) until mounted again by hand or
 * plugged in again. -EINVAL if no disk volume is mounted exactly there.
 * `removable_only`: refuse (-EPERM) anything but a USB drive. */
int  storage_eject(const char *path, bool removable_only);
/* Mount `device` by name at the first free /diskN (clears "ejected"). */
int  storage_mount_named(const char *device, bool removable_only, char *path_out);
/* The same at `path` (NULL: the usual place), for the shell's mount. */
int  storage_mount_named_at(const char *device, const char *path, char *path_out);
/* Every device with a file system we can read, mounted or not. Fills up to
 * `max` (out may be NULL with max 0); returns how many there are. */
struct volume_device;
size_t storage_list(struct volume_device *out, size_t max);

/* Where is the filesystem on `dev` mounted? Copies the path; 0 or -ENOENT. */
int  storage_mount_point(const struct block_device *dev, char *path_out);

/* A disk is going away (unplugged): unmount everything on it and its
 * partitions, then unregister it (which waits for references to it to be
 * given back: call it holding none, see block_unregister). -EBUSY while
 * files there are still open (try again later). */
int  storage_forget(struct block_device *disk);

/*
 * For the disk manager (fs/diskman.c), which does several steps that must
 * not be interleaved with a mount or a hot-plug: it takes the lock itself
 * and uses the _locked variants inside.
 *   storage_mount_locked    at the first free /diskN; clears "ejected"
 *   storage_unmount_locked  like storage_unmount (marks it ejected)
 * Lock order: the disk manager's own locks, then this one, then the
 * VFS's and the block layer's.
 */
void storage_lock(void);
void storage_unlock(void);
int  storage_mount_locked(struct block_device *dev, char *path_out);
int  storage_unmount_locked(const char *path);
/* The file system on `dev`: "FAT32", "NTFS", "exFAT" or NULL. *writable
 * (may be NULL): Kovalen can write it (FAT32). Reads the disk. */
const char *storage_kind(struct block_device *dev, bool *writable);
/* A USB drive or one of its partitions? */
bool storage_removable(const struct block_device *dev);

/* Write all cached data and unmount everything: before power-off. Returns
 * the number of filesystems that couldn't be unmounted (still in use);
 * their data is written anyway. */
int  storage_shutdown(void);

#endif
