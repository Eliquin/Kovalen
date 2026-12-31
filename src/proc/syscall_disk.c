/*
 * syscall_disk.c - SYS_DISK: describe the disks, start and follow the
 * jobs that change them (abi/disk.h). Only copying in and out happens
 * here; fs/diskman.c keeps the description and runs the jobs.
 *
 * WHO MAY
 * Looking (STATUS, LIST, LAYOUT, JOB, REFRESH, IO) is open to every program:
 * the description holds nothing private (no file names, only sizes and
 * labels). Changing (START, CANCEL) is for root alone, checked by
 * diskman_start / diskman_cancel with the caller's credentials - so the
 * rule holds for any way into the disk manager, not only this one.
 * The DISK_KEEP_* calls (session/keepfiles.h) likewise: KEEP_INFO for
 * anyone, the rest root's, checked there. The DISK_HOMES_* calls (`homes`,
 * G8d stage 4) are root's and never an agent's, checked in
 * session/homes_sys.c and keepfiles_setup_partition.
 */
#include "proc/syscall_disk.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "fs/diskman.h"
#include "session/keepfiles.h"
#include "session/homes_sys.h"
#include "lib/sha256.h"            /* secure_zero */
#include "block/block.h"
#include "abi/disk.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "mm/kheap.h"

static int64_t disk_list(uint64_t a, uint64_t b)
{
    if (b > DISK_MAX)
        b = DISK_MAX;
    if (b > 0 && !user_range_ok(a, b * sizeof(struct disk_info)))
        return -EFAULT;
    struct disk_info *list = kmalloc(DISK_MAX * sizeof *list);
    if (list == NULL)
        return -ENOMEM;
    size_t total = diskman_list(list, DISK_MAX);
    size_t filled = total < b ? total : b;
    int err = filled > 0 ? copy_to_user((void *)a, list, filled * sizeof *list) : 0;
    kfree(list);
    return err < 0 ? -EFAULT : (int64_t)total;
}

static int64_t disk_layout(uint64_t a, uint64_t b)
{
    char name[DISK_NAME_MAX];
    long got = copy_string_from_user(name, (const char *)a, sizeof name);
    if (got < 0)
        return got;
    if (!user_range_ok(b, sizeof(struct disk_layout)))
        return -EFAULT;
    struct disk_layout *l = kmalloc(sizeof *l);
    if (l == NULL)
        return -ENOMEM;
    int err = diskman_layout(name, l);
    if (err == 0 && copy_to_user((void *)b, l, sizeof *l) < 0)
        err = -EFAULT;
    kfree(l);
    return err;
}

/* DISK_IO: the whole disks' traffic counters (block_io_snapshot). The
 * copy is made in a kernel buffer first: user memory is never touched
 * while the block layer's device list is locked. */
static int64_t disk_io(uint64_t a, uint64_t b)
{
    if (b > DISK_MAX)
        b = DISK_MAX;
    if (b > 0 && !user_range_ok(a, b * sizeof(struct disk_io)))
        return -EFAULT;
    struct block_io_info *info = kmalloc(DISK_MAX * sizeof *info);
    if (info == NULL)
        return -ENOMEM;
    size_t total = block_io_snapshot(info, DISK_MAX);
    int64_t result = (int64_t)total;
    for (size_t i = 0; i < total && i < b; i++) {
        struct disk_io out;
        memset(&out, 0, sizeof out);        /* no stale kernel bytes */
        strlcpy(out.name, info[i].name, sizeof out.name);
        out.sectors = info[i].sectors;
        out.sectors_read = info[i].sectors_read;
        out.sectors_written = info[i].sectors_written;
        out.io_errors = info[i].io_errors;
        out.bus = info[i].bus == BLOCK_BUS_SATA   ? DISK_BUS_SATA
                : info[i].bus == BLOCK_BUS_NVME   ? DISK_BUS_NVME
                : info[i].bus == BLOCK_BUS_USB    ? DISK_BUS_USB
                : info[i].bus == BLOCK_BUS_MEMORY ? DISK_BUS_MEMORY : DISK_BUS_OTHER;
        out.flags = (info[i].read_only ? DISK_READ_ONLY : 0) |
                    (info[i].bus == BLOCK_BUS_USB ? DISK_REMOVABLE : 0) |
                    (info[i].waiting ? DISK_WAITING : 0);
        if (copy_to_user((struct disk_io *)a + i, &out, sizeof out) < 0) {
            result = -EFAULT;
            break;
        }
    }
    kfree(info);
    return result;
}

/* DISK_PLUG: the plug number of the disk named `a` now (block_device's
 * `plug`: new at every plug-in, never reused while Kovalen runs). */
static int64_t disk_plug(uint64_t a)
{
    char name[DISK_NAME_MAX];
    long got = copy_string_from_user(name, (const char *)a, sizeof name);
    if (got < 0)
        return got == -ENAMETOOLONG ? -ENODEV : got;
    struct block_device *dev = block_get(name);
    if (dev == NULL)
        return -ENODEV;
    uint64_t plug = dev->parent == NULL ? dev->plug : 0;
    block_put(dev);
    return plug != 0 && plug <= INT64_MAX ? (int64_t)plug : -ENODEV;
}

/* DISK_START with b = 0 (any disk of that name when the job runs) or the
 * plug number from DISK_PLUG (review r3, finding 16): that very disk, or
 * -ESTALE - now if the name already belongs to another disk, else as the
 * job's result if the disk is swapped before the job runs (diskman's
 * run_job checks under the storage lock). */
static int64_t disk_start(uint64_t a, uint64_t plug, const struct cred *who)
{
    if (!user_range_ok(a, sizeof(struct disk_request)))
        return -EFAULT;
    struct disk_request *req = kmalloc(sizeof *req);
    if (req == NULL)
        return -ENOMEM;
    int64_t result;
    if (copy_from_user(req, (const void *)a, sizeof *req) < 0) {
        result = -EFAULT;
    } else {
        uint64_t id = 0;
        char reply[sizeof req->reply];
        int err = 0;
        reply[0] = '\0';
        /* (Root's request, well formed: else diskman_start_on refuses it
         * with its own reason.) */
        if (plug != 0 && cred_is_root(who) && memchr(req->disk, '\0', sizeof req->disk)) {
            struct block_device *dev = block_get(req->disk);
            if (dev == NULL || dev->parent != NULL || dev->plug != plug) {
                err = -ESTALE;
                strlcpy(reply, "That disk is not plugged in any more (another one may have "
                        "its name now). Nothing was done.", sizeof reply);
            }
            block_put(dev);
        }
        if (err == 0)
            err = diskman_start_on(req, who, plug, &id, reply, sizeof reply);
        result = err < 0 ? err : (int64_t)id;
        /* Why it was refused, into the caller's request. */
        struct disk_request *user = (struct disk_request *)a;
        if (copy_to_user(user->reply, reply, sizeof reply) < 0)
            result = -EFAULT;
    }
    kfree(req);
    return result;
}

static int64_t keep_start(uint64_t a, const struct cred *who)
{
    if (!user_range_ok(a, sizeof(struct disk_keep_request)))
        return -EFAULT;
    struct disk_keep_request *req = kmalloc(sizeof *req);
    if (req == NULL)
        return -ENOMEM;
    int err = copy_from_user(req, (const void *)a, sizeof *req) < 0 ? -EFAULT
            : keepfiles_start(req, who);
    secure_zero(req, sizeof *req);
    kfree(req);
    return err;
}

static int64_t homes_setup_op(uint64_t a, const struct cred *who)
{
    if (!user_range_ok(a, sizeof(struct disk_homes_request)))
        return -EFAULT;
    struct disk_homes_request req;
    int err = copy_from_user(&req, (const void *)a, sizeof req) < 0 ? -EFAULT
            : keepfiles_setup_partition(&req, who);
    secure_zero(&req, sizeof req);
    return err;
}

static int64_t homes_status_op(uint64_t a, const struct cred *who)
{
    if (!user_range_ok(a, sizeof(struct disk_homes_status)))
        return -EFAULT;
    struct disk_homes_status *st = kmalloc(sizeof *st);
    if (st == NULL)
        return -ENOMEM;
    int err = homes_sys_status(who, st);
    if (err == 0 && copy_to_user((void *)a, st, sizeof *st) < 0)
        err = -EFAULT;
    kfree(st);
    return err;
}

static int64_t homes_recovery_op(uint64_t a, uint64_t b, const struct cred *who)
{
    struct disk_homes_request req;
    struct disk_homes_key key;
    memset(&key, 0, sizeof key);
    /* The answer's place is written BEFORE the key changes: a bad
     * pointer must not lose the new key after the old one stopped. */
    if (copy_to_user((void *)b, &key, sizeof key) < 0)
        return -EFAULT;
    if (copy_from_user(&req, (const void *)a, sizeof req) < 0) {
        secure_zero(&req, sizeof req);  /* a copy that faulted part way */
        return -EFAULT;
    }
    int err = homes_sys_recovery(who, &req, &key);
    secure_zero(&req, sizeof req);
    if (err == 0 && copy_to_user((void *)b, &key, sizeof key) < 0)
        err = -EFAULT;      /* the page went between: the program's own doing */
    secure_zero(&key, sizeof key);
    return err;
}

static int64_t homes_release_op(uint64_t a, const struct cred *who)
{
    if (a != 0 && !user_range_ok(a, sizeof(struct disk_homes_busy)))
        return -EFAULT;
    struct disk_homes_busy busy;
    int err = homes_sys_release(who, &busy);
    /* Released all the same when the copy fails: only the names are lost. */
    if (a != 0 && copy_to_user((void *)a, &busy, sizeof busy) < 0 && err == 0)
        err = -EFAULT;
    return err;
}

static int64_t homes_attach_op(uint64_t a, const struct cred *who)
{
    struct disk_homes_request req;
    if (copy_from_user(&req, (const void *)a, sizeof req) < 0) {
        secure_zero(&req, sizeof req);  /* a copy that faulted part way */
        return -EFAULT;
    }
    int err = homes_sys_attach(who, &req);
    secure_zero(&req, sizeof req);
    return err;
}

static int64_t keep_status(uint64_t a, const struct cred *who)
{
    if (!user_range_ok(a, sizeof(struct disk_keep_status)))
        return -EFAULT;
    struct disk_keep_status *out = kmalloc(sizeof *out);
    if (out == NULL)
        return -ENOMEM;
    int err = keepfiles_status(out, who);
    if (err == 0 && copy_to_user((void *)a, out, sizeof *out) < 0)
        err = -EFAULT;
    if (err == 0)
        keepfiles_recovery_key_delivered(out);  /* only now (G8) */
    secure_zero(out, sizeof *out);
    kfree(out);
    return err;
}

int64_t sys_disk(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5)
{
    if (a4 != 0 || a5 != 0)
        return -EINVAL;
    struct cred me = process_cred(process_current());
    switch (op) {
    case DISK_STATUS: {
        if (b != 0)
            return -EINVAL;
        struct disk_status status;
        diskman_status(&status);
        return copy_to_user((void *)a, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case DISK_LIST:
        return disk_list(a, b);
    case DISK_LAYOUT:
        return disk_layout(a, b);
    case DISK_START:
        return disk_start(a, b, &me);
    case DISK_PLUG:
        if (b != 0)
            return -EINVAL;
        return disk_plug(a);
    case DISK_JOB: {
        struct disk_job job;
        if (!user_range_ok(b, sizeof job))
            return -EFAULT;
        int err = diskman_job(a, &job);
        if (err == 0 && copy_to_user((void *)b, &job, sizeof job) < 0)
            err = -EFAULT;
        return err;
    }
    case DISK_CANCEL:
        if (b != 0)
            return -EINVAL;
        return diskman_cancel(a, &me);
    case DISK_IO:
        return disk_io(a, b);
    case DISK_REFRESH:
        if (a != 0 || b != 0)
            return -EINVAL;
        diskman_refresh();
        return 0;
    case DISK_KEEP_INFO: {
        if (b > 1 || !user_range_ok(a, sizeof(struct disk_keep_info)))
            return b > 1 ? -EINVAL : -EFAULT;
        struct disk_keep_info *info = kmalloc(sizeof *info);
        if (info == NULL)
            return -ENOMEM;
        keepfiles_info(info, &me, b == 1);
        int err = copy_to_user((void *)a, info, sizeof *info) < 0 ? -EFAULT : 0;
        kfree(info);
        return err;
    }
    case DISK_KEEP_CHOOSE:
        if (b != 0)
            return -EINVAL;
        return keepfiles_choose((uint32_t)a, &me);
    case DISK_KEEP_START:
        if (b != 0)
            return -EINVAL;
        return keep_start(a, &me);
    case DISK_KEEP_STATUS:
        if (b != 0)
            return -EINVAL;
        return keep_status(a, &me);
    case DISK_HOMES_STATUS:
        if (b != 0)
            return -EINVAL;
        return homes_status_op(a, &me);
    case DISK_HOMES_SETUP:
        if (b != 0)
            return -EINVAL;
        return homes_setup_op(a, &me);
    case DISK_HOMES_RECOVERY:
        return homes_recovery_op(a, b, &me);
    case DISK_HOMES_RELEASE:
        if (b != 0)
            return -EINVAL;
        return homes_release_op(a, &me);
    case DISK_HOMES_ATTACH:
        if (b != 0)
            return -EINVAL;
        return homes_attach_op(a, &me);
    default:
        return -EINVAL;
    }
}
