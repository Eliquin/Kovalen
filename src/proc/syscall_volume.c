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
 *
 * AGENTS (audit 9, K1010): an agent acting for the person may not eject or
 * mount a drive (-EACCES; no grant kind covers drives - the person does
 * it, in Files), and its list carries no serial or plug numbers (they
 * identify the person's devices; vfs_volume_serial answers an agent only
 * for places its grants cover).
 */
#include "proc/syscall_volume.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "session/session.h"
#include "fs/storage.h"
#include "fs/diskservice.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "lib/string.h"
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

#define MOUNTS_MAX 64

/* VOLUME_MOUNTS: the file systems, then the bind mounts (df). A
 * snapshot taken under the storage lock (nothing is mounted or unmounted
 * meanwhile, so a file system's device stays valid), copied out after. */
static int64_t mounts_op(uint64_t user_out, uint64_t max)
{
    if (max > MOUNTS_MAX)
        max = MOUNTS_MAX;
    if (max > 0 && !user_range_ok(user_out, max * sizeof(struct volume_mount)))
        return -EFAULT;
    struct volume_mount *list = kzalloc((max > 0 ? max : 1) * sizeof *list);
    if (list == NULL)
        return -ENOMEM;
    size_t total = 0;
    struct filesystem *fs;
    char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
    storage_lock();
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++, total++) {
        if (total >= max)
            continue;
        strlcpy(list[total].path, path, sizeof list[total].path);
        if (fs != NULL && fs->device != NULL)
            strlcpy(list[total].device, fs->device->name, sizeof list[total].device);
    }
    for (size_t i = 0; vfs_bind_at_index(i, path, target); i++, total++) {
        if (total >= max)
            continue;
        strlcpy(list[total].path, path, sizeof list[total].path);
        strlcpy(list[total].shows, target, sizeof list[total].shows);
        list[total].flags = VOLUME_MOUNT_BIND;
    }
    storage_unlock();
    size_t filled = total < max ? total : max;
    int64_t err = filled > 0 && copy_to_user((void *)user_out, list, filled * sizeof *list) < 0
                      ? -EFAULT : (int64_t)total;
    kfree(list);
    return err;
}

/* VOLUME_MOUNT_AT and VOLUME_UNMOUNT: root's, never an agent's. */
static int64_t root_mount_op(uint64_t op, uint64_t a, uint64_t b, const struct cred *me)
{
    if (me->agent != 0)
        return -EACCES;
    if (!cred_is_root(me))
        return -EPERM;
    char first[FILE_PATH_MAX];
    long got = copy_string_from_user(first, (const char *)a, sizeof first);
    if (got < 0)
        return got;
    if (op == VOLUME_UNMOUNT)
        return b != 0 ? -EINVAL : storage_unmount(first);
    char path[FILE_PATH_MAX];
    got = copy_string_from_user(path, (const char *)b, sizeof path);
    if (got < 0)
        return got;
    if (path[0] != '/')
        return -EINVAL;
    return storage_mount_named_at(first, path, NULL);
}

int64_t sys_volume(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5)
{
    if (a4 != 0 || a5 != 0)
        return -EINVAL;
    if (op >= DISK_SVC_ATTACH && op <= DISK_SVC_IDENTITY)
        return disk_service_op(op, a, b);   /* the disk service only */
    struct cred me = process_cred(process_current());
    switch (op) {
    case VOLUME_LIST: {
        if (b > VOLUME_LIST_MAX)
            b = VOLUME_LIST_MAX;        /* the count returned is still all */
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
        for (size_t i = 0; me.agent != 0 && i < filled; i++) {
            list[i].serial = 0;
            list[i].plug = 0;
        }
        int err = filled > 0 ? copy_to_user((void *)a, list, filled * sizeof *list) : 0;
        kfree(list);
        return err < 0 ? -EFAULT : (int64_t)total;
    }
    case VOLUME_EJECT:
    case VOLUME_MOUNT: {
        if (me.agent != 0)
            return -EACCES;             /* the person's to do (K1010) */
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
    case VOLUME_MOUNTS:
        return mounts_op(a, b);
    case VOLUME_MOUNT_AT:
    case VOLUME_UNMOUNT:
        return root_mount_op(op, a, b, &me);
    default:
        return -EINVAL;
    }
}
