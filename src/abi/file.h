/*
 * abi/file.h - files and directories: the definitions shared by the kernel
 * (fs/vfs.h) and user programs (the SYS_FILE_* system calls).
 */
#ifndef ABI_FILE_H
#define ABI_FILE_H

#include <stdint.h>

#define FILE_PATH_MAX   256         /* a whole path, including the '\0'      */
#define FILE_NAME_MAX   256         /* one name (FAT allows 255 characters)  */

/* How to open (combine with |). */
#define FILE_READ       (1u << 0)
#define FILE_WRITE      (1u << 1)
#define FILE_CREATE     (1u << 2)   /* create the file if it doesn't exist   */
#define FILE_TRUNCATE   (1u << 3)   /* empty it first (needs FILE_WRITE)     */
#define FILE_APPEND     (1u << 4)   /* every write goes to the end           */
#define FILE_EXCLUSIVE  (1u << 5)   /* with FILE_CREATE: fail if it exists   */
#define FILE_DIRECTORY  (1u << 6)   /* it must be a directory (to list it)   */
#define FILE_OPEN_FLAGS 0x7Fu

#define FILE_TYPE_FILE  1
#define FILE_TYPE_DIR   2

#define FILE_ATTR_READ_ONLY (1u << 0)
#define FILE_ATTR_HIDDEN    (1u << 1)
#define FILE_ATTR_SYSTEM    (1u << 2)

/*
 * PERMISSIONS - the Unix way. Every file and directory has an OWNER (a
 * user id), a GROUP (a group id) and a MODE: three sets of three bits,
 *
 *        owner   group   others          e.g. 0644 = rw- r-- r--
 *        r w x   r w x   r w x                0755 = rwx r-x r-x
 *
 * r = read the file / list the directory
 * w = change the file / create, delete, rename entries in the directory
 * x = run the file as a program / make the directory the working one
 *
 * The first set that applies to a program counts: the owner's if it runs
 * as the owner, else the group's if it is in the group, else the others'.
 * root (user id 0) may read and write everything; it may run a file only
 * if some x bit is set. STICKY on a directory (like /tmp): anyone with w
 * may create entries, but only an entry's owner (or the directory's, or
 * root) may delete or rename it.
 *
 * Directories are passed through without checking their x bit on the way
 * (like Windows' "bypass traverse checking", given to everyone): only the
 * file asked for and the directory that holds it are checked.
 *
 * Where a filesystem can't store owners (FAT32), every file belongs to
 * the volume's owner, and only "read-only" (no w at all) is kept per file
 * - FAT's own read-only attribute, which Windows shows too.
 */
#define FILE_MODE_STICKY    01000u
#define FILE_MODE_OWNER_R   0400u
#define FILE_MODE_OWNER_W   0200u
#define FILE_MODE_OWNER_X   0100u
#define FILE_MODE_GROUP_R   0040u
#define FILE_MODE_GROUP_W   0020u
#define FILE_MODE_GROUP_X   0010u
#define FILE_MODE_OTHER_R   0004u
#define FILE_MODE_OTHER_W   0002u
#define FILE_MODE_OTHER_X   0001u
#define FILE_MODE_ALL_W     0222u
#define FILE_MODE_BITS      01777u      /* everything chmod may set       */

#define SEEK_SET 0                  /* from the start                        */
#define SEEK_CUR 1                  /* from the current position             */
#define SEEK_END 2                  /* from the end                          */

struct file_info {
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;              /* seconds since 1970 (0 = unknown)      */
    int64_t  created;
    uint32_t mode;                  /* FILE_MODE_* bits                      */
    uint32_t uid;                   /* owner                                 */
    uint32_t gid;                   /* group                                 */
    uint32_t reserved;
};

struct file_entry {                 /* one directory entry                   */
    char     name[FILE_NAME_MAX];
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;
    uint32_t mode;                  /* as in struct file_info                */
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
};

struct fs_info {
    char     type[16];              /* "fat32", "ramfs", ...                 */
    char     label[32];             /* volume label, if any                  */
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint32_t block_size;            /* allocation unit (FAT: the cluster)    */
    uint32_t read_only;
    char     device[16];            /* the disk it is on: "sata0p1", "usb0",
                                     * "nvme0"; "" for a volume in memory.
                                     * Says what KIND of drive it is (Files
                                     * calls a "usb..." one a USB drive)    */
};

#endif
