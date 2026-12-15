/*
 * tree.h - deleting a folder and everything in it, safely and in linear
 * time (G8 item 5, PLAN.md). One helper for every place the kernel clears
 * a tree away: an account's home (session/homes.c), the logout's /tmp,
 * the old FAT32 folders the encrypted homes replaced (session/vault.c,
 * each file overwritten first), and the installed apps' folders
 * (security/apps.c).
 *
 * HOW (tree.c has the details)
 *  - In BATCHES: up to TREE_BATCH names of a folder are read in one pass,
 *    then deleted, and the folder is read again from its start, until it
 *    is empty. Deleting while reading one listing could skip names (a
 *    file system may move the rest up); one name per pass - what the
 *    three copies before did - reads the folder's start again for every
 *    name, which on FAT32 (deleted entries stay as marks) made a folder
 *    of n files cost n*n/2 entry reads.
 *  - NEVER FOLLOWING A LINK: every name below the folder is looked at and
 *    removed through a confined lookup below the folder (fs/vfs.h,
 *    vfs_stat_beneath, vfs_unlink_beneath ...), so a link is removed as
 *    itself and a folder swapped for a link meanwhile - by a program of
 *    the account whose files these are - makes the deletion fail rather
 *    than reach what the link leads to. A mount point inside: -EXDEV
 *    (another file system's files are never deleted through it).
 *  - BOUNDED: folders deeper than `max_depth` give -ENAMETOOLONG; a
 *    folder that keeps growing while it is deleted (more names deleted
 *    in it than twice what it held at the start, plus a batch) gives
 *    -EBUSY, with a line in the log, instead of running for ever.
 *
 * The path given is trusted: the caller built it (its parents are the
 * kernel's). The folder at it is opened without following a link (a link
 * there is deleted itself). Everything runs with the caller's
 * credentials and the usual permission checks.
 */
#ifndef FS_TREE_H
#define FS_TREE_H

#include <stdbool.h>
#include <stdint.h>

struct vfs_file;
struct file_info;

#define TREE_BATCH      64u     /* names read per pass                  */
#define TREE_DEPTH_MAX  32u     /* the default limit (homes, vault)     */

/* Called for each regular file before it is deleted, with the file open
 * for writing (vault.c overwrites it, then syncs it). A negative return
 * stops the deletion with that error; the file is still deleted. */
typedef int (*tree_file_fn)(struct vfs_file *file, const struct file_info *info, void *arg);

struct tree_delete {
    uint32_t     max_depth;     /* 0: TREE_DEPTH_MAX                    */
    tree_file_fn before_unlink; /* NULL: files are only deleted         */
    void        *arg;
    bool         keep_top;      /* empty the folder but keep it (/tmp)  */
};

/* Delete `path` (a folder and everything below it - with keep_top,
 * everything below it only - or a single file or link). `how` may be
 * NULL (the defaults). 0, -ENOENT if there is nothing at `path`, or the first error: -ENAMETOOLONG (too deep), -EBUSY (it
 * keeps growing; or a file in it is open), -EXDEV (a mount point inside,
 * or a link swapped in), -ENOMEM, a permission or file system error.
 * What was deleted before an error stays deleted. */
int tree_delete(const char *path, const struct tree_delete *how);

/* Counters for the tests: folder passes (listings read) and names
 * deleted, since boot. */
void tree_delete_counts(uint64_t *passes, uint64_t *deleted);

#endif
