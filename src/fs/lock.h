/*
 * lock.h - advisory file locks (SYS_LOCK; the rules for programs are in
 * abi/file.h, FILE LOCKS).
 *
 * A lock is held by an OPEN FILE (struct vfs_file), like Linux's "open
 * file description" locks: it goes when that open is closed (its last
 * reference: vfs.c's file_destroy calls vfs_lock_release_file) or when it
 * is unlocked. With FILE_LOCK_PROCESS (K237) it is held by the PROGRAM,
 * as POSIX's fcntl locks are: it goes when the program closes any handle
 * to the file (vfs_lock_release_process) or ends
 * (vfs_lock_release_program). Locks are advisory: nothing here is looked
 * at by read or write.
 *
 * WHICH FILE
 * Locks belong to the FILE, so every open of it sees them: the file is
 * named by (filesystem, vfs_file_identity) - the driver's node, which is
 * the same for every open of a file on FAT, exFAT, the RAM file system and
 * bootfs (as the page cache and the write-access table rely on), or
 * file->file_id where a driver loads a node per open (NTFS). A lock record
 * lives only while its open does, and the open keeps the node and the
 * filesystem alive, so a name is never reused while a record carries it,
 * and nothing can be unmounted with locks on it.
 */
#ifndef FS_LOCK_H
#define FS_LOCK_H

#include <stdint.h>
#include <stddef.h>
#include "abi/file.h"

struct vfs_file;
struct filesystem;

/*
 * Lock or unlock `lock`'s range for `file` (lock->type FILE_LOCK_UNLOCK,
 * SHARED or EXCLUSIVE). `op` is FILE_LOCK_TRY (-EAGAIN when another open
 * is in the way) or FILE_LOCK_WAIT: wait until the way is clear, at most
 * timeout_ms (0: no limit; -ETIMEDOUT), ending early with -EINTR (a
 * signal or a kill) or -EDEADLK (the wait would never end). Other errors:
 * -EBADF (shared needs FILE_READ, exclusive FILE_WRITE), -EISDIR,
 * -EINVAL, -ENOLCK, -ENOMEM. The lock is charged to the calling process
 * (FILE_LOCKS_PER_PROCESS) and the system (FILE_LOCKS_MAX).
 */
int  vfs_lock(struct vfs_file *file, uint32_t op, const struct file_lock *lock,
              uint64_t timeout_ms);

/* FILE_LOCK_QUERY: the first lock of ANOTHER open that would stop `lock`
 * (written over *lock), or lock->type = FILE_LOCK_UNLOCK. 0, -EINVAL,
 * -EISDIR. */
int  vfs_lock_query(struct vfs_file *file, struct file_lock *lock);

/* Drop every lock `file` holds and wake whoever waited for them. The
 * open's last reference is going (vfs.c). */
void vfs_lock_release_file(struct vfs_file *file);

/* Program `pid` closed a handle to `file`: drop its FILE_LOCK_PROCESS
 * locks on the file (POSIX) and wake their waiters. Cheap when no program
 * holds such a lock (every file handle close comes here). */
void vfs_lock_release_process(struct vfs_file *file, int64_t pid);

/* Program `p` ended (its handles closed): drop any FILE_LOCK_PROCESS
 * lock it still holds. */
struct process;
void vfs_lock_release_program(struct process *p);

/* Which file `file` is, for locks (see above). */
uint64_t vfs_file_identity(const struct vfs_file *file);

/* Lock records now: on filesystem `fs`, or everywhere (NULL). Threads
 * waiting for a lock now. (Tests; vfs_unmount checks there are none.) */
size_t   vfs_lock_count(const struct filesystem *fs);
uint32_t vfs_lock_waiters(void);

#endif
