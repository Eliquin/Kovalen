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

#define SEEK_SET 0                  /* from the start                        */
#define SEEK_CUR 1                  /* from the current position             */
#define SEEK_END 2                  /* from the end                          */

struct file_info {
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;              /* seconds since 1970 (0 = unknown)      */
    int64_t  created;
};

struct file_entry {                 /* one directory entry                   */
    char     name[FILE_NAME_MAX];
    uint32_t type;
    uint32_t attributes;
    uint64_t size;
    int64_t  modified;
};

struct fs_info {
    char     type[16];              /* "fat32", "ramfs", ...                 */
    char     label[32];             /* volume label, if any                  */
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint32_t block_size;            /* allocation unit (FAT: the cluster)    */
    uint32_t read_only;
};

#endif
