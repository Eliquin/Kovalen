/*
 * bind_test.c - tests for bind mounts and nested boot folders.
 *
 * They use folders in /tmp (RAM), so they run everywhere. /home and
 * /config (which are binds too) have their own: session/homes_test.c.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/storage.h"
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
