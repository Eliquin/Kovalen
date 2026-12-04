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

#define MAX_DEVICES 64

/* Mounting and unmounting happen at boot, from the shell, and from the
 * USB driver when a disk is plugged in or out: one at a time. */
static struct mutex storage_lock = MUTEX_INIT(storage_lock, "storage");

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
     * sectors. */
    if (block_in_use(dev))
        return -EBUSY;

    struct filesystem *fs;
    err = mount_any(dev, &fs);
    if (err < 0)
        return err;
    bool made = false;
    struct file_info info;
    if (vfs_stat(chosen, &info) == -ENOENT) {
        err = vfs_mkdir(chosen);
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
        if (made)
            vfs_rmdir(chosen);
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
    if (err == 0 && made_by_us(normal))
        vfs_rmdir(normal);                  /* just the empty mount point */
    if (err < 0 && fs != NULL)
        homes_attach();                     /* still mounted: /home goes back */
    return err;
}

static void automount_locked(void)
{
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_list(devices, MAX_DEVICES);
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        size_t kind;
        const char *name;
        if (storage_mount_point(dev, path) == 0 || (name = kind_of(dev, &kind)) == NULL)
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
}

int storage_mount(struct block_device *dev, const char *path, char *path_out)
{
    mutex_lock(&storage_lock);
    int err = mount_locked(dev, path, path_out);
    mutex_unlock(&storage_lock);
    return err;
}

int storage_unmount(const char *path)
{
    mutex_lock(&storage_lock);
    int err = unmount_locked(path);
    mutex_unlock(&storage_lock);
    return err;
}

/* Set once boot has mounted the disks (the file system is up by then). */
static bool booted;

void storage_automount(void)
{
    mutex_lock(&storage_lock);
    automount_locked();
    booted = true;
    mutex_unlock(&storage_lock);
}

void storage_hotplug(void)
{
    mutex_lock(&storage_lock);
    if (booted)                 /* else boot's own automount will find it */
        automount_locked();
    mutex_unlock(&storage_lock);
}

int storage_forget(struct block_device *disk)
{
    mutex_lock(&storage_lock);
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_list(devices, MAX_DEVICES);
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
    if (err == 0)
        err = block_unregister(disk);
    mutex_unlock(&storage_lock);
    return err;
}

int storage_shutdown(void)
{
    vfs_sync_all();
    int failures = vfs_unmount_all();
    block_sync(NULL);
    return failures;
}
