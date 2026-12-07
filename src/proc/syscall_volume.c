/*
 * syscall_volume.c - SYS_VOLUME: list the drives, eject one, mount it
 * again (abi/volume.h; fs/storage.c does the work).
 *
 * WHO MAY (volume_may_change)
 * Root may eject or mount any drive. The person logged in - every program
 * running as them, the Files app above all - may eject and mount their
 * REMOVABLE drives (USB): taking out a stick safely is theirs to do, the
 * computer's own disks are not. With nobody logged in (the console, the
 * kernel's tests) the same: removable drives only. Other accounts can't
 * (-EPERM). Listing is harmless and open to all.
 */
#include "proc/syscall_volume.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "session/session.h"
#include "fs/storage.h"
#include "fs/diskservice.h"
#include "abi/volume.h"
#include "abi/file.h"
#include "lib/errno.h"
#include "mm/kheap.h"

int volume_rights(const struct cred *who)
{
    if (cred_is_root(who))
        return VOLUME_RIGHTS_ALL;
    struct cred session;
    if (!session_user(NULL, 0, &session) || session.uid == who->uid)
        return VOLUME_RIGHTS_REMOVABLE;
    return VOLUME_RIGHTS_NONE;
}

#define LIST_MAX 32

int64_t sys_volume(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5)
{
    if (a4 != 0 || a5 != 0)
        return -EINVAL;
    if (op >= DISK_SVC_ATTACH && op <= DISK_SVC_RULES)
        return disk_service_op(op, a, b);   /* the disk service only */
    struct cred me = process_cred(process_current());
    switch (op) {
    case VOLUME_LIST: {
        if (b > LIST_MAX)
            b = LIST_MAX;
        if (b > 0 && !user_range_ok(a, b * sizeof(struct volume_device)))
            return -EFAULT;
        struct volume_device *list = NULL;
        if (b > 0) {
            list = kmalloc(b * sizeof *list);
            if (list == NULL)
                return -ENOMEM;
        }
        size_t total = storage_list(list, b);
        size_t filled = total < b ? total : b;
        int err = filled > 0 ? copy_to_user((void *)a, list, filled * sizeof *list) : 0;
        kfree(list);
        return err < 0 ? -EFAULT : (int64_t)total;
    }
    case VOLUME_EJECT:
    case VOLUME_MOUNT: {
        int rights = volume_rights(&me);
        if (rights == VOLUME_RIGHTS_NONE)
            return -EPERM;
        char name[FILE_PATH_MAX];
        long got = copy_string_from_user(name, (const char *)a, sizeof name);
        if (got < 0)
            return got;
        bool removable_only = rights != VOLUME_RIGHTS_ALL;
        if (op == VOLUME_EJECT) {
            if (b != 0)
                return -EINVAL;
            return storage_eject(name, removable_only);
        }
        if (b != 0 && !user_range_ok(b, FILE_PATH_MAX))
            return -EFAULT;
        char path[FILE_PATH_MAX] = { 0 };   /* copied out whole: no stack bytes */
        int err = storage_mount_named(name, removable_only, path);
        if (err == 0 && b != 0 && copy_to_user((void *)b, path, FILE_PATH_MAX) < 0)
            return -EFAULT;
        return err;
    }
    default:
        return -EINVAL;
    }
}
