/*
 * dir_time_test.c - a folder's modification time follows its entries, on
 * every file system Kovalen writes (PLAN.md K315).
 *
 * There are no change notifications: the desktop and Files look at a
 * folder's time every 2 s (fileops' folder_time_unsure), so a name made,
 * removed or renamed in a folder must change that folder's time - as
 * ext4 and the RAM file system always did, and FAT and exFAT now do (as
 * Windows does). Every file system gets the same folders first; then,
 * once the clock is past their times (FAT keeps even seconds), each
 * change is made in a folder of its own, and each folder's time must
 * have moved on.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "block/block.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/time.h"

/* The folders, each for one kind of change ("from" and "to": a move). */
static const char *const folders[] = {
    "made", "mkdir", "renamed", "deleted", "rmdir", "replaced", "from", "to",
};
#define FOLDERS (sizeof folders / sizeof folders[0])

struct volume_under_test {
    const char          *name;          /* for the messages */
    const char          *base;          /* where its folders are */
    struct block_device *disk;          /* NULL: the RAM file system */
    int64_t              before[FOLDERS];
};

static int put(const char *base, const char *name)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", base, name);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, "x", 1);
    vfs_close(f);
    return n == 1 ? 0 : n < 0 ? (int)n : -EIO;
}

static int folder_time(const struct volume_under_test *t, size_t i, int64_t *out)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", t->base, folders[i]);
    struct file_info info;
    int err = vfs_stat(path, &info);
    *out = info.modified;
    return err;
}

/* A RAM disk formatted by `format`, mounted at `base`. exFAT's volumes
 * are made through the disk's driver before it is registered, FAT's and
 * ext4's on the registered disk. */
static int disk_volume(struct volume_under_test *t, const char *disk_name, uint64_t sectors,
                       int (*format)(struct block_device *dev), bool format_first)
{
    t->disk = ramdisk_create(disk_name, sectors);
    if (t->disk == NULL)
        return -ENOMEM;
    t->disk->ejected = true;            /* mounted by hand only, here */
    int err = format_first ? format(t->disk) : 0;
    if (err == 0)
        err = block_register(t->disk);
    if (err == 0 && !format_first)
        err = format(t->disk);
    if (err == 0)
        err = storage_mount(t->disk, t->base, NULL);
    return err;
}

static int format_fat(struct block_device *dev)
{
    return fat_format(dev, "KTDIRT");
}

static int format_exfat(struct block_device *dev)
{
    struct ktest_exfat_layout layout;
    return ktest_make_exfat(dev, 12, "KTDIRT", &layout);
}

static int format_ext4(struct block_device *dev)
{
    return ext4_format(dev, "KtDirTime");
}

static void drop_volume(struct volume_under_test *t)
{
    if (t->disk == NULL)
        return;
    storage_unmount(t->base);
    vfs_rmdir(t->base);
    block_unregister(t->disk);
    ramdisk_destroy(t->disk);
    t->disk = NULL;
}

/* The folders, with what the changes need in them; then their times. */
static void prepare(struct ktest_context *ktest_ctx, struct volume_under_test *t)
{
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < FOLDERS; i++) {
        ksnprintf(path, sizeof path, "%s/%s", t->base, folders[i]);
        KCHECK_EQ(vfs_mkdir(path), 0);
    }
    KCHECK_EQ(put(t->base, "renamed/old name"), 0);
    KCHECK_EQ(put(t->base, "deleted/gone"), 0);
    ksnprintf(path, sizeof path, "%s/rmdir/empty", t->base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    KCHECK_EQ(put(t->base, "replaced/saved.new"), 0);
    KCHECK_EQ(put(t->base, "replaced/saved"), 0);
    KCHECK_EQ(put(t->base, "from/moving"), 0);
    for (size_t i = 0; i < FOLDERS; i++)
        KCHECK_EQ(folder_time(t, i, &t->before[i]), 0);
}

/* One change in each folder; each folder's time must be later now. */
static void change(struct ktest_context *ktest_ctx, struct volume_under_test *t)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    KCHECK_EQ(put(t->base, "made/new"), 0);
    ksnprintf(a, sizeof a, "%s/mkdir/new", t->base);
    KCHECK_EQ(vfs_mkdir(a), 0);
    ksnprintf(a, sizeof a, "%s/renamed/old name", t->base);
    ksnprintf(b, sizeof b, "%s/renamed/new name", t->base);
    KCHECK_EQ(vfs_rename(a, b), 0);
    ksnprintf(a, sizeof a, "%s/deleted/gone", t->base);
    KCHECK_EQ(vfs_unlink(a), 0);
    ksnprintf(a, sizeof a, "%s/rmdir/empty", t->base);
    KCHECK_EQ(vfs_rmdir(a), 0);
    ksnprintf(a, sizeof a, "%s/replaced/saved.new", t->base);
    ksnprintf(b, sizeof b, "%s/replaced/saved", t->base);
    KCHECK_EQ(vfs_replace(a, b), 0);
    ksnprintf(a, sizeof a, "%s/from/moving", t->base);
    ksnprintf(b, sizeof b, "%s/to/moving", t->base);
    KCHECK_EQ(vfs_rename(a, b), 0);
    for (size_t i = 0; i < FOLDERS; i++) {
        int64_t now = 0;
        KCHECK_EQ(folder_time(t, i, &now), 0);
        if (now <= t->before[i])
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: the folder \"%s\" still has %ld",
                       t->name, folders[i], (long)now);
    }
}

KTEST(a_folders_time_changes_with_its_entries_on_every_file_system)
{
    int64_t start = 0;
    KCHECK(time_now(&start));           /* no clock: no times to compare */
    struct volume_under_test volumes[] = {
        { .name = "ramfs", .base = "/tmp/ktdirtime" },
        { .name = "fat32", .base = "/tmp/ktdirtime-fat" },
        { .name = "exfat", .base = "/tmp/ktdirtime-exfat" },
        { .name = "ext4",  .base = "/tmp/ktdirtime-ext4" },
    };
    size_t count = sizeof volumes / sizeof volumes[0];
    int err = vfs_mkdir(volumes[0].base);
    if (err == 0)
        err = disk_volume(&volumes[1], "ktdirfat", 40u * 2048, format_fat, false);
    if (err == 0)
        err = disk_volume(&volumes[2], "ktdirexfat", 16u * 2048, format_exfat, true);
    if (err == 0)
        err = disk_volume(&volumes[3], "ktdirext4", 24u * 2048, format_ext4, false);
    for (size_t i = 0; err == 0 && i < count && !ktest_ctx->failed; i++)
        prepare(ktest_ctx, &volumes[i]);

    /* Past every folder's time, in FAT's two-second steps too. */
    int64_t made = 0, now = 0;
    time_now(&made);
    for (int waited = 0; waited < 50 && time_now(&now) && now < made + 2; waited++)
        thread_sleep_ms(100);

    for (size_t i = 0; err == 0 && i < count && !ktest_ctx->failed; i++)
        change(ktest_ctx, &volumes[i]);

    for (size_t i = 1; i < count; i++)
        drop_volume(&volumes[i]);
    static const char *const ram_names[] = {
        "made/new", "mkdir/new", "renamed/new name", "replaced/saved", "to/moving",
    };
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < sizeof ram_names / sizeof ram_names[0]; i++) {
        ksnprintf(path, sizeof path, "%s/%s", volumes[0].base, ram_names[i]);
        if (vfs_unlink(path) < 0)
            vfs_rmdir(path);
    }
    for (size_t i = 0; i < FOLDERS; i++) {
        ksnprintf(path, sizeof path, "%s/%s", volumes[0].base, folders[i]);
        vfs_rmdir(path);
    }
    vfs_rmdir(volumes[0].base);
    KCHECK_EQ(err, 0);
}
