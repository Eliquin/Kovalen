/*
 * abi/volume.h - SYS_VOLUME: the drives, and ejecting them safely.
 *
 *   op              a                          b             returns
 *   VOLUME_LIST     struct volume_device *out  max entries   how many there are
 *   VOLUME_EJECT    const char *path           0             0
 *   VOLUME_MOUNT    const char *device         char *path_out 0
 *                                              (FILE_PATH_MAX bytes, or 0)
 *   VOLUME_MOUNTS   struct volume_mount *out   max entries   how many there are
 *   VOLUME_MOUNT_AT const char *device         const char *path  0
 *   VOLUME_UNMOUNT  const char *path           0             0
 *
 * VOLUME_LIST describes every disk and partition that holds a file system
 * Kovalen can read (FAT32, NTFS, exFAT, ext4), mounted or not: its device name
 * ("usb0p1"), the disk's model, the kind, where it is mounted ("" if it
 * isn't) and VOLUME_* flags. max = 0 just counts. At most
 * VOLUME_LIST_MAX entries are filled by one call (a bigger max is cut to
 * it); the count returned is always every volume there is, so a caller
 * sizes its list from a first call with max = 0 (K1434; it was 32).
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
 * A volume mounted by hand after it was ejected goes back to the folder
 * it was last mounted at, if that folder is free (until it is unplugged).
 *
 * VOLUME_MOUNTS (anyone, as `df` always was) lists what is mounted where:
 * every file system's mount point with its device ("" for one in memory),
 * then every bind mount (VOLUME_MOUNT_BIND: `shows` is the folder it
 * shows). With SYS_FS_INFO on each path, that is `df` (G8d stage 4).
 * max = 0 just counts.
 *
 * VOLUME_MOUNT_AT (root only: -EPERM; never an agent: -EACCES) mounts a
 * device's file system at `path`, an existing empty folder or a new
 * /NAME (fs/storage.c's rules), for root's `mount DEVICE DIRECTORY`.
 * VOLUME_UNMOUNT (root only, never an agent) unmounts whatever file
 * system is mounted at `path`, and it stays unmounted (automount skips
 * the device) until it is mounted again or plugged in again - what a
 * person who typed `umount` expects (fs/storage.c storage_unmount): -EBUSY files
 * open there or the logged-in person's home, -EINVAL nothing mounted
 * there.
 *
 * WHO MAY: root, any drive. The person logged in (or anyone, while nobody
 * is): REMOVABLE drives only - their USB sticks, not the computer's own
 * disks, which only root unmounts. Listing is open to every program.
 *
 * THE DISK SERVICE (diskk, docs/SERVICES.md section 15) has four more
 * operations, refused (-EPERM) to every other program, root too: only the
 * process process 1 started with PROCESS_SPAWN_DISK_SERVICE may use them,
 * and only one attaches at a time.
 *
 *   DISK_SVC_ATTACH   0                          0                0
 *       Become the disk service (-EBUSY while another one is). From now
 *       on the kernel mounts plugged-in volumes only when diskk asks.
 *   DISK_SVC_WAIT     uint64_t timeout_ms        0                1 / 0
 *       1 when the volumes changed since the last WAIT (or the ATTACH): a
 *       stick plugged in or pulled out, a volume mounted, unmounted or
 *       ejected - then VOLUME_LIST tells what is there now. 0: nothing
 *       within the timeout. -EINTR.
 *   DISK_SVC_MOUNT    const struct disk_svc_mount *in   char *path_out   0
 *       Mount volume `device` - only while its `plug` number is still the
 *       one diskk saw (-ESTALE: pulled out, or a new stick under the same
 *       name) - at the next free /diskN (place "") or at `place`: one new
 *       name directly under / (letters, digits, '-', '_'; at most 32),
 *       not /disk or /diskN, not one of the system's folders, and not
 *       existing yet (-EINVAL otherwise; -EEXIST if it exists). The kernel
 *       makes the folder and removes it at unmount. DISK_SVC_READ_ONLY
 *       marks the device read-only until it is unplugged: mounts by hand
 *       are read-only too. -EBUSY mounted, in use or being changed;
 *       -EACCES ejected (only a person mounts an ejected volume again).
 *   DISK_SVC_RULES    char *out                  size_t max       bytes
 *       Root's rules file, /home/root/Settings/disks.conf, at most
 *       DISK_SVC_RULES_MAX bytes: how many were copied. -ENOENT none,
 *       -EFBIG bigger than max or DISK_SVC_RULES_MAX.
 *   DISK_SVC_IDENTITY struct disk_svc_identity *io  0                0
 *       Who the hardware says a volume's disk is (K1436), for rules bound
 *       to a whole identity: in, `device` and `plug` as VOLUME_LIST gave
 *       them (-ESTALE: pulled out, or another stick now; -EINVAL no NUL
 *       in device); out, DISK_SVC_IDENTITY_USB and the USB vendor and
 *       product ids, and the disk's serial number exactly as it sent it
 *       (USB: its iSerialNumber string's UTF-16LE code units). A disk
 *       that isn't on USB, or has no serial number: flags 0 or
 *       serial_length 0 - it has no identity a rule can name. A device
 *       built to copy another's ids and serial still passes: this is
 *       stronger than a volume's 32-bit serial, not proof.
 */
#ifndef ABI_VOLUME_H
#define ABI_VOLUME_H

#include <stdint.h>

#define VOLUME_LIST   0u
#define VOLUME_EJECT  1u
#define VOLUME_MOUNT  2u

#define VOLUME_MOUNTS   3u
#define VOLUME_MOUNT_AT 4u
#define VOLUME_UNMOUNT  5u

#define VOLUME_LIST_MAX 512u            /* entries VOLUME_LIST fills at most */

#define VOLUME_MOUNT_BIND (1u << 0)     /* volume_mount: a bind mount        */

struct volume_mount {
    char     path[256];                 /* where: "/", "/disk1", "/tmp"      */
    char     shows[256];                /* BIND: the folder shown there      */
    char     device[16];                /* the device ("usb0p1"), "" if none */
    uint32_t flags;                     /* VOLUME_MOUNT_*                    */
    uint32_t reserved;
};
_Static_assert(sizeof(struct volume_mount) == 536, "struct volume_mount is ABI");

#define DISK_SVC_ATTACH  64u
#define DISK_SVC_WAIT    65u
#define DISK_SVC_MOUNT   66u
#define DISK_SVC_RULES   67u
#define DISK_SVC_IDENTITY 68u

#define DISK_SVC_RULES_MAX  8192u
#define DISK_SVC_PLACE_MAX  33u         /* "/" + 32 characters, with the NUL: */
                                        /* see DISK_SVC_MOUNT                 */
#define DISK_SVC_READ_ONLY  (1u << 0)

struct disk_svc_mount {
    char     device[16];                /* volume_device.name                */
    uint64_t plug;                      /* volume_device.plug                */
    char     place[DISK_SVC_PLACE_MAX + 1];   /* "" or "/backup"             */
    uint32_t flags;                     /* DISK_SVC_READ_ONLY                */
};

#define DISK_SVC_IDENTITY_USB        (1u << 0)
#define DISK_SVC_IDENTITY_SERIAL_MAX 252u

struct disk_svc_identity {
    char     device[16];                /* in: volume_device.name            */
    uint64_t plug;                      /* in: volume_device.plug            */
    uint32_t flags;                     /* out: DISK_SVC_IDENTITY_*          */
    uint16_t usb_vendor, usb_product;   /* out: the USB ids                  */
    uint32_t serial_length;             /* out: bytes in serial (0: none)    */
    uint8_t  serial[DISK_SVC_IDENTITY_SERIAL_MAX];   /* out                  */
};

/* volume_device.flags */
#define VOLUME_MOUNTED    (1u << 0)
#define VOLUME_REMOVABLE  (1u << 1)     /* a USB drive                       */
#define VOLUME_READ_ONLY  (1u << 2)     /* the device, or the file system    */
#define VOLUME_EJECTED    (1u << 3)     /* ejected, not plugged in again     */

struct volume_device {
    char     name[16];                  /* "usb0p1", "sata0p2", "nvme0"      */
    char     model[48];                 /* the disk's, "SanDisk Cruzer"      */
    char     kind[16];                  /* "FAT32", "NTFS", "exFAT", "ext4"  */
    char     path[256];                 /* where mounted; "" if not          */
    uint32_t flags;                     /* VOLUME_*                          */
    uint32_t serial;                    /* the volume's serial number, as
                                         * Windows shows it ("1A2B-3C4D" is
                                         * 0x1A2B3C4D); 0 if it has none     */
    uint64_t bytes;                     /* the device's size                 */
    uint64_t plug;                      /* a number new at every plug-in (and
                                         * partition table read): the same
                                         * name with another number is
                                         * another stick                     */
};

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct disk_svc_mount) == 64, "ABI");
_Static_assert(sizeof(struct volume_device) == 360, "ABI");
_Static_assert(sizeof(struct disk_svc_identity) == 288, "ABI");

#endif
