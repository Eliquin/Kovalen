/*
 * storage.c - mounting the disks' filesystems. See storage.h.
 */
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/config_folder.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "mm/kheap.h"

#define MAX_DEVICES 64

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

int storage_mount(struct block_device *dev, const char *path, char *path_out)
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
    err = fat_mount(dev, &fs);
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
    config_folder_attach();             /* settings go onto a disk if they can */
    return 0;
}

int storage_unmount(const char *path)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    if (strcmp(normal, CONFIG_PATH) == 0)
        return -EBUSY;                      /* the settings folder stays */
    /* /config may live on this disk: move it into RAM first (settings and
     * all), or the disk could never be released. */
    struct filesystem *fs = vfs_mounted_at(normal);
    if (fs != NULL) {
        err = config_folder_detach(fs);
        if (err < 0)
            return err;
    }
    err = vfs_unmount(normal);
    if (err == 0 && made_by_us(normal))
        vfs_rmdir(normal);                  /* just the empty mount point */
    if (err < 0 && fs != NULL)
        config_folder_attach();             /* still mounted: settings go back */
    return err;
}

void storage_automount(void)
{
    struct block_device *devices[MAX_DEVICES];
    size_t count = block_list(devices, MAX_DEVICES);
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        if (storage_mount_point(dev, path) == 0 || !fat_probe(dev))
            continue;
        int err = storage_mount(dev, NULL, path);
        if (err < 0) {
            klog_warn("%s: can't mount its FAT32 volume (%s)", dev->name,
                    error_name(err));
            continue;
        }
        struct fs_info info;
        if (vfs_statfs(path, &info) == 0)
            klog_ok("%s: FAT32 \"%s\" mounted at %s (%lu MiB free of %lu)",
                    dev->name, info.label, path, info.free_bytes >> 20,
                    info.total_bytes >> 20);
        else
            klog_ok("%s: FAT32 mounted at %s", dev->name, path);
    }
}

int storage_shutdown(void)
{
    vfs_sync_all();
    int failures = vfs_unmount_all();
    block_sync(NULL);
    return failures;
}
