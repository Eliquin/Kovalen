/*
 * storage.c - mounting the disks' filesystems. See storage.h.
 */
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ntfs.h"
#include "fs/exfat.h"
#include "session/homes.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "mm/kheap.h"
#include "sync/mutex.h"
#include "abi/volume.h"
#include "proc/cred.h"

#define MAX_DEVICES 64

/* Mounting and unmounting happen at boot, from the shell, and from the
 * USB driver when a disk is plugged in or out: one at a time. */
static struct mutex storage_mutex = MUTEX_INIT(storage_mutex, "storage");

int storage_mount_point(const struct block_device *dev, char *path_out)
{
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        if (fs->device == dev) {
            strlcpy(path_out, path, FILE_PATH_MAX);
            return 0;
        }
    }
    return -ENOENT;
}

/* "/disk", "/disk1", "/disk2", ...: the first that isn't used. */
static int next_free_path(char *out)
{
    for (int n = 0; n < 100; n++) {
        if (n == 0)
            strlcpy(out, "/disk", FILE_PATH_MAX);
        else
            ksnprintf(out, FILE_PATH_MAX, "/disk%d", n);
        struct file_info info;
        if (vfs_stat(out, &info) == -ENOENT)
            return 0;
    }
    return -ENOSPC;
}

/* Directories we made only to mount something on: removed at unmount. */
static bool made_by_us(const char *path)
{
    return strncmp(path, "/disk", 5) == 0 && strchr(path + 1, '/') == NULL;
}

/* The filesystems we know, in the order we try them. FAT32 is read and
 * written; NTFS (Windows' disks) and exFAT (USB drives, SD cards) are
 * read-only, so nothing here can damage another system's data. */
static const struct {
    const char *name;
    bool (*probe)(struct block_device *dev);
    int (*mount)(struct block_device *dev, struct filesystem **out);
} kinds[] = {
    { "FAT32", fat_probe, fat_mount },
    { "NTFS", ntfs_probe, ntfs_mount },
    { "exFAT", exfat_probe, exfat_mount },
};

/* Which kind the device holds, or NULL. */
static const char *kind_of(struct block_device *dev, size_t *index)
{
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (kinds[i].probe(dev)) {
            *index = i;
            return kinds[i].name;
        }
    return NULL;
}

static int mount_any(struct block_device *dev, struct filesystem **out)
{
    size_t i;
    if (kind_of(dev, &i) == NULL)
        return fat_mount(dev, out);         /* its error says what's wrong */
    return kinds[i].mount(dev, out);
}

static int mount_locked(struct block_device *dev, const char *path, char *path_out)
{
    char chosen[FILE_PATH_MAX];
    if (storage_mount_point(dev, chosen) == 0)
        return -EBUSY;                      /* already mounted */
    int err = 0;
    if (path == NULL)
        err = next_free_path(chosen);
    else
        err = vfs_normalize(path, chosen);
    if (err < 0)
        return err;

    /* The disk itself, or one of its partitions, already mounted (or being
     * formatted): mounting this too would give two filesystems the same
     * sectors. A disk the disk manager is changing (claimed) waits too. */
    if (block_in_use(dev) || block_claimed(dev))
        return -EBUSY;

    struct filesystem *fs;
    err = mount_any(dev, &fs);
    if (err < 0)
        return err;
    bool made = false;
    struct file_info info;
    if (vfs_stat(chosen, &info) == -ENOENT) {
        /* A mount point the kernel chose (/diskN) is the kernel's, made as
         * root: a person allowed to mount their USB drive (SYS_VOLUME)
         * needn't be able to write to /, and the folder shouldn't be
         * theirs. A path someone named is made with their own rights. */
        struct cred saved = path == NULL ? cred_begin_system_work() : cred_current();
        err = vfs_mkdir(chosen);
        if (path == NULL)
            cred_end_system_work(saved);
        made = err == 0;
    }
    if (err == 0)
        err = vfs_mount(chosen, fs);
    if (err < 0) {
        /* Undo: the filesystem was never visible, so nobody uses it. */
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
        if (made) {
            struct cred saved = path == NULL ? cred_begin_system_work() : cred_current();
            vfs_rmdir(chosen);
            if (path == NULL)
                cred_end_system_work(saved);
        }
        return err;
    }
    if (path_out != NULL)
        strlcpy(path_out, chosen, FILE_PATH_MAX);
    homes_attach();                     /* /home goes onto a disk if it can */
    return 0;
}

static int unmount_locked(const char *path)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    if (strcmp(normal, CONFIG_PATH) == 0 || strcmp(normal, HOME_PATH) == 0)
        return -EBUSY;                      /* these folders stay */
    /* /home may be on this disk: it moves into RAM first (only between
     * sessions: a logged-in user's files stay where they are). */
    struct filesystem *fs = vfs_mounted_at(normal);
    if (fs != NULL) {
        err = homes_detach(fs);
        if (err < 0)
            return err;
    }
    err = vfs_unmount(normal);
    if (err == 0 && made_by_us(normal)) {
        struct cred saved = cred_begin_system_work();
        vfs_rmdir(normal);                  /* just the empty mount point */
        cred_end_system_work(saved);
    }
    if (err < 0 && fs != NULL)
        homes_attach();                     /* still mounted: /home goes back */
    return err;
}

static void automount_locked(void)
{
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_get_all(devices, MAX_DEVICES);
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        size_t kind;
        const char *name;
        if (dev->ejected || block_claimed(dev) || storage_mount_point(dev, path) == 0 ||
            (name = kind_of(dev, &kind)) == NULL)
            continue;
        int err = mount_locked(dev, NULL, path);
        if (err < 0) {
            klog_warn("%s: can't mount its %s volume (%s)", dev->name, name,
                    error_name(err));
            continue;
        }
        struct fs_info info;
        const char *access = dev->read_only || kind != 0 ? ", read-only" : "";
        if (vfs_statfs(path, &info) == 0)
            klog_ok("%s: %s \"%s\" mounted at %s (%lu MiB free of %lu%s)",
                    dev->name, name, info.label, path, info.free_bytes >> 20,
                    info.total_bytes >> 20, access);
        else
            klog_ok("%s: %s mounted at %s%s", dev->name, name, path, access);
    }
    block_put_all(devices, count);
}

int storage_mount(struct block_device *dev, const char *path, char *path_out)
{
    mutex_lock(&storage_mutex);
    int err = mount_locked(dev, path, path_out);
    if (err == 0)
        dev->ejected = false;           /* mounted by hand: no longer ejected */
    mutex_unlock(&storage_mutex);
    return err;
}

int storage_unmount(const char *path)
{
    mutex_lock(&storage_mutex);
    /* Unmounted by hand: it stays so (automount skips it) until mounted
     * again or plugged in again. */
    char normal[FILE_PATH_MAX];
    struct filesystem *fs = vfs_normalize(path, normal) == 0 ? vfs_mounted_at(normal) : NULL;
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    int err = unmount_locked(path);
    if (err == 0 && dev != NULL)
        dev->ejected = true;
    mutex_unlock(&storage_mutex);
    return err;
}

/* ------------------------------------------- for the disk manager -- */

void storage_lock(void)   { mutex_lock(&storage_mutex); }
void storage_unlock(void) { mutex_unlock(&storage_mutex); }

int storage_mount_locked(struct block_device *dev, char *path_out)
{
    int err = mount_locked(dev, NULL, path_out);
    if (err == 0)
        dev->ejected = false;
    return err;
}

int storage_unmount_locked(const char *path)
{
    char normal[FILE_PATH_MAX];
    struct filesystem *fs = vfs_normalize(path, normal) == 0 ? vfs_mounted_at(normal) : NULL;
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    int err = unmount_locked(path);
    if (err == 0 && dev != NULL)
        dev->ejected = true;
    return err;
}

const char *storage_kind(struct block_device *dev, bool *writable)
{
    size_t index = 0;
    const char *name = kind_of(dev, &index);
    if (writable != NULL)
        *writable = name != NULL && index == 0;     /* FAT32 only */
    return name;
}

/* ------------------------------------------------------------- eject -- */

/* A USB drive (or a partition of one): what a person may eject. */
bool storage_removable(const struct block_device *dev)
{
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    return strncmp(disk->name, "usb", 3) == 0;
}

int storage_eject(const char *path, bool removable_only)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    mutex_lock(&storage_mutex);
    /* Only a disk's volume, mounted exactly here (not /, /bin, /tmp...). */
    struct filesystem *fs = vfs_mounted_at(normal);
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    if (dev == NULL) {
        err = -EINVAL;
    } else if (removable_only && !storage_removable(dev)) {
        err = -EPERM;
    } else {
        err = unmount_locked(normal);
        if (err == 0) {
            dev->ejected = true;
            klog_info("%s: ejected (was at %s); safe to remove", dev->name, normal);
        }
    }
    mutex_unlock(&storage_mutex);
    return err;
}

/* Look the device up (with a reference, so a USB stick pulled out
 * meanwhile can't be freed under us) and mount it, all with the storage
 * lock held: storage_forget unmounts under the same lock, so the stick
 * is either still there and mounted, or gone and "no device". */
static int mount_by_name(const char *device, bool removable_only, const char *path,
                         char *path_out)
{
    mutex_lock(&storage_mutex);
    struct block_device *dev = block_get(device);
    int err;
    if (dev == NULL) {
        err = -ENODEV;
    } else if (removable_only && !storage_removable(dev)) {
        err = -EPERM;
    } else {
        err = mount_locked(dev, path, path_out);
        if (err == 0)
            dev->ejected = false;
    }
    block_put(dev);
    mutex_unlock(&storage_mutex);
    return err;
}

int storage_mount_named(const char *device, bool removable_only, char *path_out)
{
    return mount_by_name(device, removable_only, NULL, path_out);
}

int storage_mount_named_at(const char *device, const char *path, char *path_out)
{
    return mount_by_name(device, false, path, path_out);
}

size_t storage_list(struct volume_device *out, size_t max)
{
    mutex_lock(&storage_mutex);
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_get_all(devices, MAX_DEVICES);
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        bool mounted = storage_mount_point(dev, path) == 0;
        size_t kind = 0;
        const char *name = kind_of(dev, &kind);
        struct filesystem *fs = mounted ? vfs_mounted_at(path) : NULL;
        if (!mounted && name == NULL)
            continue;                   /* nothing we can read on it */
        if (n < max) {
            struct volume_device *v = &out[n];
            memset(v, 0, sizeof *v);
            const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
            strlcpy(v->name, dev->name, sizeof v->name);
            strlcpy(v->model, disk->model, sizeof v->model);
            if (mounted)
                strlcpy(v->path, path, sizeof v->path);
            strlcpy(v->kind, name != NULL ? name : "", sizeof v->kind);
            v->flags = (mounted ? VOLUME_MOUNTED : 0) | (storage_removable(dev) ? VOLUME_REMOVABLE : 0) |
                       (dev->read_only || (fs != NULL && fs->read_only) || (name != NULL && kind != 0)
                            ? VOLUME_READ_ONLY : 0) |
                       (dev->ejected ? VOLUME_EJECTED : 0);
            v->bytes = dev->sectors * 512u;
        }
        n++;
    }
    block_put_all(devices, count);
    mutex_unlock(&storage_mutex);
    return n;
}

/* Set once boot has mounted the disks (the file system is up by then). */
static bool booted;

void storage_automount(void)
{
    mutex_lock(&storage_mutex);
    automount_locked();
    booted = true;
    mutex_unlock(&storage_mutex);
}

void storage_hotplug(void)
{
    mutex_lock(&storage_mutex);
    if (booted)                 /* else boot's own automount will find it */
        automount_locked();
    mutex_unlock(&storage_mutex);
}

int storage_forget(struct block_device *disk)
{
    mutex_lock(&storage_mutex);
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_get_all(devices, MAX_DEVICES);
    int err = 0;
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        if ((devices[i] == disk || devices[i]->parent == disk) &&
            storage_mount_point(devices[i], path) == 0) {
            int e = unmount_locked(path);
            if (e == 0)
                klog_info("%s: unmounted %s", devices[i]->name, path);
            else
                err = e;
        }
    }
    block_put_all(devices, count);
    mutex_unlock(&storage_mutex);
    /* Outside the lock: block_unregister waits until every reference to
     * the disk is given back, and whoever holds one may be waiting for
     * the storage lock. (If something mounted it again meanwhile, this
     * is -EBUSY and the caller tries again.) */
    if (err == 0)
        err = block_unregister(disk);
    return err;
}

int storage_shutdown(void)
{
    vfs_sync_all();
    int failures = vfs_unmount_all();
    block_sync(NULL);
    return failures;
}
