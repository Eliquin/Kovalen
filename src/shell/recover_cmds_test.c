/*
 * recover_cmds_test.c - `recover` (and `du`) on disks of their own: a
 * folder tree in /tmp copied onto a FAT32 RAM disk, every file checked;
 * a second run finds them there and mends a damaged copy; a disk is
 * never written from itself; too little room copies nothing; only root
 * may; and no NAME.part is ever left behind.
 */
#include "test/ktest.h"
#include "shell/recover_cmds.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define SRC "/tmp/ktrec"
#define DST "/ktrecdst"

static struct block_device *make_fat_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    char where[FILE_PATH_MAX];
    if (fat_format(dev, "KTREC") < 0 || storage_mount_named_at(name, DST, where) < 0) {
        block_unregister(dev);
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_disk(struct block_device *disk)
{
    if (disk == NULL)
        return;
    storage_lock();
    char path[FILE_PATH_MAX];
    if (storage_mount_point(disk, path) == 0)
        storage_unmount_locked(path);
    storage_unlock();
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* A file of `size` bytes whose every byte depends on `seed` and place. */
static void put(const char *path, size_t size, uint8_t seed)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return;
    uint8_t *b = kmalloc(4096);
    for (size_t at = 0; b != NULL && at < size; at += 4096) {
        size_t n = size - at < 4096 ? size - at : 4096;
        for (size_t i = 0; i < n; i++)
            b[i] = (uint8_t)(seed + (at + i) * 7 + ((at + i) >> 9));
        vfs_write(f, b, n);
    }
    kfree(b);
    vfs_close(f);
}

static bool same(const char *a, const char *b)
{
    void *x, *y;
    size_t nx, ny;
    if (vfs_read_whole(a, 64 << 20, &x, &nx) < 0)
        return false;
    if (vfs_read_whole(b, 64 << 20, &y, &ny) < 0) {
        kfree(x);
        return false;
    }
    bool equal = nx == ny && memcmp(x, y, nx) == 0;
    kfree(x);
    kfree(y);
    return equal;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static void make_source(void)
{
    vfs_mkdir(SRC);
    vfs_mkdir(SRC "/Pictures");
    vfs_mkdir(SRC "/Pictures/2025");
    vfs_mkdir(SRC "/Empty");
    put(SRC "/notes.txt", 1234, 1);
    put(SRC "/empty.bin", 0, 2);
    put(SRC "/Pictures/beach.jpg", 300 * 1024 + 17, 3);    /* several chunks */
    put(SRC "/Pictures/2025/snow.png", 70000, 4);
}

static void remove_source(void)
{
    vfs_unlink(SRC "/Pictures/2025/snow.png");
    vfs_rmdir(SRC "/Pictures/2025");
    vfs_unlink(SRC "/Pictures/beach.jpg");
    vfs_rmdir(SRC "/Pictures");
    vfs_rmdir(SRC "/Empty");
    vfs_unlink(SRC "/notes.txt");
    vfs_unlink(SRC "/empty.bin");
    vfs_unlink(SRC "/big1");
    vfs_unlink(SRC "/big2");
    vfs_rmdir(SRC);
}

KTEST(shell_recover_copies_a_tree_checked_and_continues)
{
    struct block_device *disk = make_fat_disk("ktrc1", 80 * 2048);   /* 80 MiB */
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    make_source();
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/notes.txt", DST "/ktrec/notes.txt"));
    KCHECK(same(SRC "/empty.bin", DST "/ktrec/empty.bin"));
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(same(SRC "/Pictures/2025/snow.png", DST "/ktrec/Pictures/2025/snow.png"));
    KCHECK(exists(DST "/ktrec/Empty"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.part"));
    KCHECK(!exists(DST "/recover-report.txt"));                     /* nothing skipped */

    /* A copy damaged (same size) and one missing: the second run mends
     * the first, adds the second and leaves the rest. */
    put(DST "/ktrec/Pictures/beach.jpg", 300 * 1024 + 17, 99);
    vfs_unlink(DST "/ktrec/notes.txt");
    KCHECK(!same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(same(SRC "/notes.txt", DST "/ktrec/notes.txt"));

    /* One file on its own. */
    cmd_recover(SRC "/notes.txt " DST);
    KCHECK(same(SRC "/notes.txt", DST "/notes.txt"));

    /* `du` counts it all (and says so on the screen). */
    cmd_du(DST);
    cmd_du(DST "/nosuchfolder");
    remove_source();
    drop_disk(disk);
}

KTEST(shell_recover_refuses_the_same_disk_too_little_room_and_other_accounts)
{
    struct block_device *disk = make_fat_disk("ktrc2", 40 * 2048);   /* 40 MiB */
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    /* A disk is never written from itself. */
    vfs_mkdir(DST "/from");
    put(DST "/from/a.txt", 100, 5);
    cmd_recover(DST "/from " DST);
    KCHECK(!exists(DST "/from/from"));
    vfs_mkdir(DST "/elsewhere");
    cmd_recover(DST "/from " DST "/elsewhere");
    KCHECK(!exists(DST "/elsewhere/from"));

    /* More than there is room for: nothing at all is copied. */
    vfs_mkdir(SRC);
    put(SRC "/big1", 24 << 20, 6);
    put(SRC "/big2", 24 << 20, 7);
    cmd_recover(SRC " " DST);
    KCHECK(!exists(DST "/ktrec"));

    /* Another account: refused before anything is read. */
    vfs_unlink(SRC "/big2");
    struct cred before = cred_set_current(CRED_USER);
    cmd_recover(SRC " " DST);
    cred_set_current(before);
    KCHECK(!exists(DST "/ktrec"));
    /* Root, now that it fits. */
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/big1", DST "/ktrec/big1"));

    /* Nonsense: a missing source, a file as the destination. */
    cmd_recover("/nosuch " DST);
    cmd_recover(SRC " " DST "/from/a.txt");
    cmd_recover("");
    remove_source();
    drop_disk(disk);
}
