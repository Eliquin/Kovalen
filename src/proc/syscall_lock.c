/*
 * syscall_lock.c - SYS_LOCK (86): advisory file locks for programs.
 *
 *   SYS_LOCK(op, handle, struct file_lock *lock, timeout_ms)
 *
 * The rules are in abi/file.h (FILE LOCKS), the work in fs/lock.c. Here:
 * the arguments are checked and copied, and the handle must carry the
 * right the lock needs - a shared lock RIGHT_READ, an exclusive one
 * RIGHT_WRITE (-EBADF, as POSIX says for a descriptor not open for it).
 * A program can only lock a file it could open: there is no other way to
 * name one.
 */
#include "proc/syscall_lock.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "fs/vfs.h"
#include "fs/lock.h"
#include "lib/errno.h"

int64_t sys_lock(uint64_t op, uint64_t handle, uint64_t user_lock, uint64_t timeout_ms,
                 uint64_t a5)
{
    (void)a5;
    if (op > FILE_LOCK_QUERY)
        return -EINVAL;
    if (op != FILE_LOCK_WAIT && timeout_ms != 0)
        return -EINVAL;                     /* only a wait has a timeout */
    struct file_lock lock;
    if (copy_from_user(&lock, (const void *)user_lock, sizeof lock) < 0)
        return -EFAULT;
    uint32_t rights = 0;
    if (op != FILE_LOCK_QUERY)
        rights = lock.type == FILE_LOCK_SHARED ? RIGHT_READ :
                 lock.type == FILE_LOCK_EXCLUSIVE ? RIGHT_WRITE : 0;
    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(handle), KOBJECT_FILE,
                         rights, &object, NULL);
    if (err == -EPERM)
        err = -EBADF;                       /* not open for that kind of lock */
    if (err < 0)
        return err;
    struct vfs_file *file = vfs_file_from_object(object);
    if (op == FILE_LOCK_QUERY) {
        err = vfs_lock_query(file, &lock);
        if (err == 0 && copy_to_user((void *)user_lock, &lock, sizeof lock) < 0)
            err = -EFAULT;
    } else {
        err = vfs_lock(file, (uint32_t)op, &lock, timeout_ms);
    }
    vfs_close(file);
    return err;
}
