/*
 * abi/volume.h - SYS_VOLUME: the drives, and ejecting them safely.
 *
 *   op              a                          b             returns
 *   VOLUME_LIST     struct volume_device *out  max entries   how many there are
 *   VOLUME_EJECT    const char *path           0             0
 *   VOLUME_MOUNT    const char *device         char *path_out 0
 *                                              (FILE_PATH_MAX bytes, or 0)
 *
 * VOLUME_LIST describes every disk and partition that holds a file system
 * Kovalen can read (FAT32, NTFS, exFAT), mounted or not: its device name
 * ("usb0p1"), the disk's model, the kind, where it is mounted ("" if it
 * isn't) and VOLUME_* flags. max = 0 just counts.
 *
 * VOLUME_EJECT unmounts the volume mounted at `path` (a disk's mount
 * point, "/disk1"): its data is written out first, and the disk is marked
 * clean, so a USB drive can then be pulled out safely. It stays
 * unmounted - plugging in another drive won't bring it back - until it is
 * mounted again (VOLUME_MOUNT, the shell's `mount`) or plugged in again.
 *   -EBUSY    a program has files open there, or it holds the logged-in
 *             person's home folder
 *   -EINVAL   nothing ejectable is mounted there (/, /bin, /tmp, ...)
 *   -EPERM    see below
 *
 * VOLUME_MOUNT mounts a device's file system at the first free /diskN and
 * writes that path to path_out.
 *   -ENODEV   no such device       -EBUSY  already mounted (or in use)
 *   -EMEDIUMTYPE-like errors come from the file system (bad volume)
 *
 * WHO MAY: root, any drive. The person logged in (or anyone, while nobody
 * is): REMOVABLE drives only - their USB sticks, not the computer's own
 * disks, which only root unmounts. Listing is open to every program.
 */
#ifndef ABI_VOLUME_H
#define ABI_VOLUME_H

#include <stdint.h>

#define VOLUME_LIST   0u
#define VOLUME_EJECT  1u
#define VOLUME_MOUNT  2u

/* volume_device.flags */
#define VOLUME_MOUNTED    (1u << 0)
#define VOLUME_REMOVABLE  (1u << 1)     /* a USB drive                       */
#define VOLUME_READ_ONLY  (1u << 2)     /* the device, or the file system    */
#define VOLUME_EJECTED    (1u << 3)     /* ejected, not plugged in again     */

struct volume_device {
    char     name[16];                  /* "usb0p1", "sata0p2", "nvme0"      */
    char     model[48];                 /* the disk's, "SanDisk Cruzer"      */
    char     kind[16];                  /* "FAT32", "NTFS", "exFAT"          */
    char     path[256];                 /* where mounted; "" if not          */
    uint32_t flags;                     /* VOLUME_*                          */
    uint32_t reserved;                  /* 0                                 */
    uint64_t bytes;                     /* the device's size                 */
};

#endif
