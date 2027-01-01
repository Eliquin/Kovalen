/*
 * storage.h - putting filesystems on disks where programs can find them.
 *
 * At boot, the system disk is mounted at /disk - only a FAT32 volume on
 * the disk Kovalen proved it started from (storage.c, "THE SYSTEM DISK").
 * Every other FAT32, NTFS, exFAT or ext4 volume found (a partition, or a
 * whole disk without a partition table) is mounted at /disk1, /disk2, ...
 * The shell's mount/umount/format commands use the same functions.
 */
#ifndef FS_STORAGE_H
#define FS_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct block_device;

/*
 * Who mounts what (docs/SERVICES.md section 15). The boot mounts only the
 * system disk - a writable FAT32 volume the system disk rule allows, at
 * /disk - before it
 * knows whether process 1 will run. Then either:
 *   storage_service_mode  process 1 runs: the disk service (diskk)
 *                         mounts the rest, and what is plugged in later
 *   storage_automount     no disk service (initk=off, the rescue console,
 *                         the kernel's tests): mount every volume (FAT32,
 *                         NTFS, exFAT) now and on plug-in, as the kernel
 *                         always did. Prints what it did.
 * storage_fallback_mode switches to the second without mounting (tests).
 */
void storage_mount_system_disk(void);

/* The system disk's place. Only storage_mount_system_disk mounts there by
 * itself; every other volume gets /disk1, /disk2, ... */
#define SYSTEM_DISK_PATH "/disk"

/* May the volume on `dev` hold the system disk (be mounted at /disk, hold
 * the security store, the accounts, /config and /home)? Only a volume on
 * the disk Kovalen proved it started from (storage.c, "THE SYSTEM DISK").
 * If not, *why (may be NULL) says why, for people. */
bool storage_system_disk_allowed(const struct block_device *dev, const char **why);
/* The same, and the first volume allowed is pinned for the rest of the
 * boot (storage.c, "THE PIN"): what mounts at /disk and the homes ask. */
bool storage_system_disk_take(const struct block_device *dev, const char **why);
/* Why the rule refused volumes this boot (K1412 L4): the STORAGE_REFUSED_*
 * bits, only ever added. The login screen says the strongest when the
 * accounts are in memory (session.c, LOGIN_FLAG_DISK_*). */
#define STORAGE_REFUSED_TWINS     1u    /* two disks carry the boot disk's id */
#define STORAGE_REFUSED_SWAPPED   2u    /* not the volume this boot pinned    */
#define STORAGE_REFUSED_UNKNOWN   4u    /* the boot disk isn't known (network,
                                         * the boot loader didn't say)       */
#define STORAGE_REFUSED_ELSEWHERE 8u    /* not on the disk Kovalen started
                                         * from                              */
#define STORAGE_REFUSED_OUTSIDE   16u   /* a CD/DVD start: not a disk inside
                                         * the computer                      */
uint32_t storage_system_disk_refusals(void);
/* Tests only: begin - the pin, the boot's twin mark and the refusals are
 * put aside (cleared); end - put back. */
void storage_test_identity(bool begin);
void storage_service_mode(void);
void storage_automount(void);
void storage_fallback_mode(void);

/* A disk was plugged in: mount what is on it (fallback), or tell the disk
 * service (service mode), or nothing yet (booting: found later). */
void storage_hotplug(void);

/* DISK_SVC_MOUNT (abi/volume.h): mount `device` - if its plug number is
 * still `plug` - at `place` ("" = the next /diskN), read-only if asked,
 * after checking the volume and the place. */
int  storage_mount_service(const char *device, uint64_t plug, const char *place, bool read_only,
                           char *path_out);
/* May the disk service name this place? (One new name under /, ...) */
bool storage_place_allowed(const char *place);

/* Mount the volume on `dev` at `path` (made if missing; NULL: the
 * next free /disk1, /disk2, ... - or /disk, if it is free and the volume a
 * writable FAT32 one the system disk rule allows: the boot stick that came
 * late; /disk only for a volume the rule allows, else -EPERM). The chosen path is copied to path_out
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
 * files there are still open (try again later). BLOCK_UNREGISTER_LATER
 * (positive) when a reference wasn't given back in time and the driver
 * frees the disk through ops->release (K1174); 0 when done. */
int  storage_forget(struct block_device *disk);
/* The serial number of the volume on DEV, as Windows shows it in two
 * halves (1A2B-3C4D); 0 if it has none or isn't a volume we can read. */
uint32_t storage_volume_serial(struct block_device *dev);
/* Is it a BitLocker volume (Windows' encryption, which Kovalen can't
 * read)? By its first sector. */
bool storage_is_bitlocker(struct block_device *dev);
bool storage_is_bitlocker_named(const char *name);
/* SYS_HWINFO HWINFO_DRIVERS: the file systems' entries get the volumes
 * mounted with them now, by their folders. */
struct hwinfo_drivers;
void storage_driver_report(struct hwinfo_drivers *out);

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
/* The file system on `dev`: "FAT32", "FAT16", "FAT12", "NTFS", "exFAT", "ext4"
 * or NULL. *writable (may be NULL): Kovalen can write that kind (FAT, exFAT,
 * ext4; an exFAT or ext4 volume may still mount read-only - fs/exfat.h,
 * fs/ext4.h). Reads the disk. */
const char *storage_kind(struct block_device *dev, bool *writable);
/* A USB drive or one of its partitions? */
bool storage_removable(const struct block_device *dev);

/* Write all cached data and unmount everything: before power-off. Returns
 * the number of filesystems that couldn't be unmounted (still in use);
 * their data is written anyway, where the disk takes it. */
int  storage_shutdown(void);
/*
 * The same in two steps (shell/power.c, audit 13): _begin writes and
 * unmounts every volume but the kept log's (fs/logkeep.h) and returns how
 * many stay in use, so the shutdown can log that and its timings - and
 * write its record (K1105) - while the log's volume can still be written;
 * _end writes the log's last lines, then unmounts the rest: the final
 * count of volumes still in use.
 * WHAT WAS WRITTEN (K1104): each step fills `report` (may be NULL; _end
 * adds to what _begin found): `busy` as returned, and `unwritten` when a
 * write failed - a volume's sync, a disk's sync (block_sync), or a disk
 * still holding failed or lost writes (WHEN WRITES FAIL, block.h) - with
 * those disks' names in `disks`. Then the data is NOT all on the disks,
 * and the shutdown says so instead of "written".
 */
struct storage_shutdown_report {
    int  busy;                          /* writable volumes still in use    */
    bool unwritten;                     /* not everything could be written  */
    char disks[44];                     /* the disks that refused ("" none) */
};
int  storage_shutdown_begin(struct storage_shutdown_report *report);
int  storage_shutdown_end(struct storage_shutdown_report *report);
/* _begin's last step, which the tests also run alone: every disk synced
 * (block_sync(NULL)); a failure, or a disk still holding failed or lost
 * writes, sets report->unwritten and names the disks (said in the log). */
void storage_shutdown_check_disks(struct storage_shutdown_report *report);

#endif
