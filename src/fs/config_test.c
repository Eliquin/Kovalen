/*
 * config_test.c - tests for bind mounts, nested boot folders and /config.
 *
 * The bind tests use folders in /tmp (RAM), so they run everywhere. The
 * /config tests depend on the machine: run-tests.sh attaches a FAT32 disk
 * (mounted at /disk), and then /config must be on it - and must survive
 * that disk being unmounted and mounted again with every setting intact.
 * Without that disk, /config must be in RAM.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "fs/config_folder.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

static int put(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    size_t size = strlen(text);
    long n = vfs_write(f, text, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

/* Does the file at `path` hold exactly `text`? */
static bool holds(const char *path, const char *text)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 4096, &data, &size) < 0)
        return false;
    bool same = size == strlen(text) && memcmp(data, text, size) == 0;
    kfree(data);
    return same;
}

static bool type_is(const char *path, const char *type)
{
    struct fs_info info;
    return vfs_statfs(path, &info) == 0 && strcmp(info.type, type) == 0;
}

/* Is `name` in directory `dir`, of type `type`? */
static bool listed(const char *dir, const char *name, uint32_t type)
{
    struct vfs_file *d;
    if (vfs_open(dir, FILE_READ | FILE_DIRECTORY, &d) < 0)
        return false;
    struct file_entry e;
    bool found = false;
    while (!found && vfs_readdir(d, &e) == 1)
        found = strcmp(e.name, name) == 0 && e.type == type;
    vfs_close(d);
    return found;
}

/* ------------------------------------------------------------- binds -- */

KTEST(vfs_bind_shows_a_folder_at_a_second_path)
{
    KCHECK_EQ(vfs_mkdir("/tmp/bt"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/bt/source"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/bt/source/inner"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/bt/view"), 0);
    KCHECK_EQ(put("/tmp/bt/file", "f"), 0);

    /* Refused: not a directory, missing, into itself, onto the root. */
    KCHECK_EQ(vfs_bind("/tmp/bt/view", "/tmp/bt/file"), -ENOTDIR);
    KCHECK_EQ(vfs_bind("/tmp/bt/view", "/tmp/bt/nothing"), -ENOENT);
    KCHECK_EQ(vfs_bind("/tmp/bt/source", "/tmp/bt/source/inner"), -EINVAL);
    KCHECK_EQ(vfs_bind("/", "/tmp/bt/source"), -EINVAL);

    KCHECK_EQ(vfs_bind("/tmp/bt/view", "/tmp/bt/source/inner"), 0);
    KCHECK_EQ(vfs_bind("/tmp/bt/view", "/tmp/bt/source"), -EBUSY);   /* taken */

    /* The same files, through either path. */
    KCHECK_EQ(put("/tmp/bt/view/a.conf", "through the view"), 0);
    KCHECK(holds("/tmp/bt/source/inner/a.conf", "through the view"));
    KCHECK_EQ(vfs_mkdir("/tmp/bt/view/sub"), 0);
    KCHECK(listed("/tmp/bt/source/inner", "sub", FILE_TYPE_DIR));
    KCHECK_EQ(vfs_rename("/tmp/bt/view/a.conf", "/tmp/bt/view/sub/b.conf"), 0);
    KCHECK(holds("/tmp/bt/source/inner/sub/b.conf", "through the view"));
    /* Across the bind and its filesystem: the same filesystem, so fine. */
    KCHECK_EQ(vfs_rename("/tmp/bt/view/sub/b.conf", "/tmp/bt/c.conf"), 0);
    KCHECK(holds("/tmp/bt/c.conf", "through the view"));

    /* What the bind shows (and what holds it) can't go away. */
    KCHECK_EQ(vfs_rmdir("/tmp/bt/source/inner/sub"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/bt/source/inner"), -EBUSY);
    KCHECK_EQ(vfs_rename("/tmp/bt/source", "/tmp/bt/moved"), -EBUSY);
    KCHECK_EQ(vfs_rename("/tmp/bt/source/inner", "/tmp/bt/moved"), -EBUSY);
    KCHECK_EQ(vfs_rename("/tmp/bt/view", "/tmp/bt/moved"), -EBUSY);  /* a mount point */
    KCHECK_EQ(vfs_rmdir("/tmp/bt/view"), -EBUSY);
    /* ...nor the filesystem under it. */
    KCHECK_EQ(vfs_unmount("/tmp"), -EBUSY);

    /* Listed as a bind, not as a filesystem. */
    char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
    bool seen = false;
    for (size_t i = 0; vfs_bind_at_index(i, path, target); i++)
        if (strcmp(path, "/tmp/bt/view") == 0)
            seen = strcmp(target, "/tmp/bt/source/inner") == 0;
    KCHECK(seen);
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++)
        KCHECK(strcmp(path, "/tmp/bt/view") != 0);

    /* A file open through the bind stays usable after the bind goes. */
    struct vfs_file *open_file;
    KCHECK_EQ(put("/tmp/bt/view/kept", "still here"), 0);
    KCHECK_EQ(vfs_open("/tmp/bt/view/kept", FILE_READ, &open_file), 0);
    KCHECK_EQ(vfs_unmount("/tmp/bt/view"), 0);
    char buffer[16] = { 0 };
    KCHECK_EQ(vfs_read(open_file, buffer, sizeof buffer - 1), 10);
    vfs_close(open_file);
    KCHECK_EQ(strcmp(buffer, "still here"), 0);
    KCHECK_EQ(vfs_unmount("/tmp/bt/view"), -EINVAL);    /* gone */

    /* Now everything can be cleaned up as usual. */
    KCHECK_EQ(vfs_unlink("/tmp/bt/source/inner/kept"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/bt/source/inner"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/bt/source"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/bt/view"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/bt/file"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/bt/c.conf"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/bt"), 0);
}

/* ------------------------------------------------------- boot folders -- */

KTEST(bootfs_shows_nested_boot_folders)
{
    /* The build puts the files of res/defaults into /boot/res/defaults. */
    struct file_info info;
    KCHECK_EQ(vfs_stat("/res/defaults", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    KCHECK(listed("/res", "defaults", FILE_TYPE_DIR));
    KCHECK(listed("/res", "wallpaper.bmp", FILE_TYPE_FILE));
    KCHECK(listed("/res/defaults", "desktop.conf", FILE_TYPE_FILE));
    KCHECK(!listed("/res/defaults", "wallpaper.bmp", FILE_TYPE_FILE));
    KCHECK(!listed("/res", "desktop.conf", FILE_TYPE_FILE));
    KCHECK_EQ(vfs_stat("/res/defaults/desktop.conf", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_FILE);
    KCHECK(info.size > 0);
    KCHECK_EQ(vfs_stat("/res/defaults/nothing.conf", &info), -ENOENT);
    KCHECK_EQ(vfs_stat("/res/nothing/desktop.conf", &info), -ENOENT);
    KCHECK_EQ(vfs_stat("/res/wallpaper.bmp/x", &info), -ENOENT);
    /* Still read-only, folders included. */
    KCHECK_EQ(vfs_mkdir("/res/defaults/new"), -EROFS);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/res/defaults/desktop.conf", FILE_WRITE, &f), -EROFS);
    KCHECK_EQ(vfs_open("/res/defaults", FILE_READ | FILE_DIRECTORY, &f), 0);
    char byte;
    KCHECK_EQ(vfs_read(f, &byte, 1), -EISDIR);
    vfs_close(f);
}

/* ------------------------------------------------------------ /config -- */

/* The disk run-tests.sh made on the host, if it is attached. */
static struct block_device *host_disk(void)
{
    struct fs_info info;
    if (vfs_statfs("/disk", &info) < 0 || strcmp(info.label, "HOSTFAT") != 0)
        return NULL;
    struct block_device *list[64];
    size_t count = block_list(list, 64);
    char where[FILE_PATH_MAX];
    for (size_t i = 0; i < count; i++)
        if (storage_mount_point(list[i], where) == 0 && strcmp(where, "/disk") == 0)
            return list[i];
    return NULL;
}

KTEST(config_folder_is_on_the_disk_or_in_ram)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat(CONFIG_PATH, &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    char where[FILE_PATH_MAX];
    bool kept = config_folder_where(where, sizeof where);
    if (host_disk() != NULL) {
        KCHECK(kept);
        KCHECK_EQ(strcmp(where, "/disk/" CONFIG_DISK_FOLDER), 0);
        KCHECK(type_is(CONFIG_PATH, "fat32"));
    } else if (!kept) {
        KCHECK(type_is(CONFIG_PATH, "ramfs"));
        KCHECK_EQ(where[0], '\0');
    }
    /* Usable either way, and protected. */
    KCHECK_EQ(put(CONFIG_PATH "/ktest.conf", "x = 1\n"), 0);
    KCHECK(holds(CONFIG_PATH "/ktest.conf", "x = 1\n"));
    KCHECK_EQ(vfs_unlink(CONFIG_PATH "/ktest.conf"), 0);
    KCHECK_EQ(storage_unmount(CONFIG_PATH), -EBUSY);
    KCHECK_EQ(vfs_rmdir(CONFIG_PATH), -EBUSY);
    if (kept)
        KCHECK_EQ(vfs_rmdir("/disk/" CONFIG_DISK_FOLDER), -EBUSY);
}

KTEST(config_folder_moves_with_the_disk_and_keeps_settings)
{
    struct block_device *disk = host_disk();
    if (disk == NULL)
        return;                         /* no disk to move between */
    char where[FILE_PATH_MAX];
    KCHECK_EQ(put(CONFIG_PATH "/ktest-a.conf", "made on the disk\n"), 0);
    KCHECK(holds("/disk/" CONFIG_DISK_FOLDER "/ktest-a.conf", "made on the disk\n"));

    /* The disk goes: /config moves into RAM, the settings along. */
    KCHECK_EQ(storage_unmount("/disk"), 0);
    KCHECK(!config_folder_where(where, sizeof where));
    KCHECK(type_is(CONFIG_PATH, "ramfs"));
    KCHECK(holds(CONFIG_PATH "/ktest-a.conf", "made on the disk\n"));
    KCHECK_EQ(put(CONFIG_PATH "/ktest-b.conf", "made in RAM\n"), 0);
    KCHECK_EQ(put(CONFIG_PATH "/ktest-a.conf", "changed in RAM\n"), 0);

    /* It comes back: /config moves onto it; the disk's own copy of a
     * file wins, files only made in RAM are added. */
    char path[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount(disk, NULL, path), 0);
    KCHECK_EQ(strcmp(path, "/disk"), 0);
    KCHECK(config_folder_where(where, sizeof where));
    KCHECK(type_is(CONFIG_PATH, "fat32"));
    KCHECK(holds(CONFIG_PATH "/ktest-a.conf", "made on the disk\n"));
    KCHECK(holds(CONFIG_PATH "/ktest-b.conf", "made in RAM\n"));
    KCHECK(holds("/disk/" CONFIG_DISK_FOLDER "/ktest-b.conf", "made in RAM\n"));

    /* An unmount that fails (a file is open) leaves /config on the disk. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/disk/hello.txt", FILE_READ, &f), 0);
    KCHECK_EQ(storage_unmount("/disk"), -EBUSY);
    vfs_close(f);
    KCHECK(config_folder_where(where, sizeof where));
    KCHECK(type_is(CONFIG_PATH, "fat32"));
    KCHECK(holds(CONFIG_PATH "/ktest-b.conf", "made in RAM\n"));

    KCHECK_EQ(vfs_unlink(CONFIG_PATH "/ktest-a.conf"), 0);
    KCHECK_EQ(vfs_unlink(CONFIG_PATH "/ktest-b.conf"), 0);
    KCHECK_EQ(vfs_sync_all(), 0);
}
