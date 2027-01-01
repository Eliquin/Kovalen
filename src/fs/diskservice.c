/*
 * diskservice.c - the kernel's end of the channel to diskk, the disk
 * service (abi/volume.h, docs/SERVICES.md section 15).
 *
 * WHAT IS KEPT HERE: who the service is (one process, started with
 * SPAWN_DISK_SERVICE, attached and alive) and the block layer's
 * generation it last heard about. There is no queue of events: WAIT says
 * only "something changed", and diskk reads the whole state again with
 * VOLUME_LIST - so a change is never lost and never reported stale. A
 * stick pulled out and plugged in again between two looks has a new
 * `plug` number, so diskk sees it as the new stick it is.
 *
 * WHAT DISKK ASKS is checked as anything from a program is: fs/storage.c
 * checks the volume (still the same plug, not mounted, not ejected, not
 * being changed) and the folder (storage_mount_service).
 */
#include "fs/diskservice.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "abi/volume.h"
#include "abi/file.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/string.h"

#define RULES_PATH "/home/root/Settings/disks.conf"

static struct spinlock lock = SPINLOCK_INIT("disksvc");
static struct wait_queue changes = WAIT_QUEUE_INIT(changes, "disksvc");

/* --- under `lock` --- */
static struct process *attached;
static uint64_t heard;                  /* the generation diskk last heard */

bool disk_service_attached(void)
{
    return __atomic_load_n(&attached, __ATOMIC_ACQUIRE) != NULL;
}

static bool is_service(struct process *p)
{
    return p != NULL && __atomic_load_n(&attached, __ATOMIC_ACQUIRE) == p;
}

void disk_service_changed(void)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    if (attached != NULL)
        wait_queue_wake_all(&changes);
    spin_unlock_irqrestore(&lock, flags);
}

void disk_service_process_ended(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    bool was = attached == p;
    if (was) {
        __atomic_store_n(&attached, NULL, __ATOMIC_RELEASE);
        wait_queue_wake_all(&changes);
    }
    spin_unlock_irqrestore(&lock, flags);
    if (was)
        klog_warn("Disks: the disk service (pid %ld) ended: sticks plugged in wait "
                  "unmounted until it is back (mounting by hand still works)", p->pid);
}

static int64_t attach(struct process *me)
{
    if (!me->disk_service)
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&lock);
    int64_t result = 0;
    if (attached == me) {
        result = 0;
    } else if (attached != NULL) {
        result = -EBUSY;
    } else {
        __atomic_store_n(&attached, me, __ATOMIC_RELEASE);
        heard = 0;                      /* its first WAIT returns at once */
    }
    spin_unlock_irqrestore(&lock, flags);
    if (result == 0)
        klog_info("Disks: %s (pid %ld) is the disk service", me->name, me->pid);
    return result;
}

static int64_t wait_for_change(struct process *me, uint64_t timeout_ms)
{
    uint64_t deadline = timeout_ms == UINT64_MAX ? WAIT_FOREVER : timer_deadline_ms(timeout_ms);
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&lock);
        if (attached != me) {
            spin_unlock_irqrestore(&lock, flags);
            return -EPERM;
        }
        uint64_t now = block_generation();
        if (now != heard) {
            heard = now;
            spin_unlock_irqrestore(&lock, flags);
            return 1;
        }
        int waited;
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline)
            waited = -ETIMEDOUT;
        else
            waited = wait_queue_wait_interruptible(&changes, &lock, deadline);
        spin_unlock_irqrestore(&lock, flags);
        if (waited == -EINTR)
            return -EINTR;
        if (waited == -ETIMEDOUT)
            return 0;
    }
}

static int64_t mount(uint64_t user_in, uint64_t user_out)
{
    struct disk_svc_mount in;
    if (copy_from_user(&in, (const void *)user_in, sizeof in) < 0)
        return -EFAULT;
    if (user_out != 0 && !user_range_ok(user_out, FILE_PATH_MAX))
        return -EFAULT;
    if (memchr(in.device, '\0', sizeof in.device) == NULL ||
        memchr(in.place, '\0', sizeof in.place) == NULL ||
        (in.flags & ~DISK_SVC_READ_ONLY) != 0)
        return -EINVAL;
    char path[FILE_PATH_MAX] = { 0 };   /* copied out whole: no stack bytes */
    int err = storage_mount_service(in.device, in.plug, in.place,
                                    (in.flags & DISK_SVC_READ_ONLY) != 0, path);
    if (err == 0 && user_out != 0 && copy_to_user((void *)user_out, path, FILE_PATH_MAX) < 0)
        return -EFAULT;
    return err;
}

/* Root's rules file, read as root: diskk runs as its own account and
 * can't (and mustn't) read root's home. */
static int64_t rules(uint64_t user_out, uint64_t max)
{
    if (max > DISK_SVC_RULES_MAX)
        max = DISK_SVC_RULES_MAX;
    if (max > 0 && !user_range_ok(user_out, max))
        return -EFAULT;
    void *data = NULL;
    size_t size = 0;
    struct cred saved = cred_begin_system_work();
    int err = vfs_read_whole(RULES_PATH, DISK_SVC_RULES_MAX, &data, &size);
    cred_end_system_work(saved);
    if (err < 0)
        return err;
    int64_t result = (int64_t)size;
    if (size > max)
        result = -EFBIG;
    else if (size > 0 && copy_to_user((void *)user_out, data, size) < 0)
        result = -EFAULT;
    kfree(data);
    return result;
}

/* DISK_SVC_IDENTITY: the disk's identity (block_identity, fixed before
 * the disk was registered: read without a lock), for the volume diskk
 * saw - the same plug, or -ESTALE. */
static int64_t identity(uint64_t user_io)
{
    struct disk_svc_identity io;
    if (copy_from_user(&io, (const void *)user_io, sizeof io) < 0)
        return -EFAULT;
    if (memchr(io.device, '\0', sizeof io.device) == NULL)
        return -EINVAL;
    struct block_device *dev = block_get(io.device);
    if (dev == NULL || dev->plug != io.plug) {
        if (dev != NULL)
            block_put(dev);
        return -ESTALE;
    }
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    const struct block_identity *id = &disk->identity;
    _Static_assert(BLOCK_IDENTITY_SERIAL_MAX == DISK_SVC_IDENTITY_SERIAL_MAX, "the same size");
    uint32_t length = id->serial_length <= sizeof io.serial ? id->serial_length : 0;
    io.flags = id->usb ? DISK_SVC_IDENTITY_USB : 0;
    io.usb_vendor = id->usb ? id->usb_vendor : 0;
    io.usb_product = id->usb ? id->usb_product : 0;
    io.serial_length = length;
    memset(io.serial, 0, sizeof io.serial);     /* no bytes of an earlier ask */
    memcpy(io.serial, id->serial, length);
    block_put(dev);
    return copy_to_user((void *)user_io, &io, sizeof io) < 0 ? -EFAULT : 0;
}

int64_t disk_service_op(uint64_t op, uint64_t a, uint64_t b)
{
    struct process *me = process_current();
    if (me == NULL || !me->disk_service)
        return -EPERM;
    if (op == DISK_SVC_ATTACH)
        return a == 0 && b == 0 ? attach(me) : -EINVAL;
    if (!is_service(me))
        return -EPERM;
    switch (op) {
    case DISK_SVC_WAIT:
        return b == 0 ? wait_for_change(me, a) : -EINVAL;
    case DISK_SVC_MOUNT:
        return mount(a, b);
    case DISK_SVC_RULES:
        return rules(a, b);
    case DISK_SVC_IDENTITY:
        return b == 0 ? identity(a) : -EINVAL;
    default:
        return -EINVAL;
    }
}

/* ------------------------------------------------------------- tests -- */

static struct process *test_started;

int disk_service_test_begin(void)
{
    storage_service_mode();
    if (disk_service_attached())
        return 0;
    if (test_started != NULL)
        disk_service_test_kill();       /* one that died: collect it */
    const char *argv[] = { "diskk" };
    struct process *p;
    int err = process_spawn_flags("diskk", argv, 1, NULL, "/", SPAWN_DISK_SERVICE | SPAWN_NEW_GROUP,
                                  &p);
    if (err < 0) {
        storage_fallback_mode();
        return err;
    }
    test_started = p;
    uint64_t end = timer_uptime_ms() + 3000;
    while (!disk_service_attached() && !process_has_ended(p) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return disk_service_attached() ? 0 : -ETIMEDOUT;
}

void disk_service_test_kill(void)
{
    struct process *p = test_started;
    if (p != NULL) {
        test_started = NULL;
        process_kill(p);
        int code;
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
    }
}

void disk_service_test_end(void)
{
    disk_service_test_kill();
    storage_fallback_mode();
}
