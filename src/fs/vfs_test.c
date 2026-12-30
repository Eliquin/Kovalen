/*
 * vfs_test.c - the VFS core's contracts that G5 (src/fs) fixed or wrote
 * down, and the page cache's keeping of changes a disk refuses (K372).
 *
 * vfs_truncating_open_never_lets_a_sync_write_old_pages_back
 *     FILE_TRUNCATE follows vfs_truncate's protocol (cache lock, then the
 *     file system's): a file with changed cache pages (as a shared
 *     mapping leaves them) is emptied by truncating opens while another
 *     thread syncs it, 300 times; it is empty after every one, after
 *     vfs_sync_all, and after an unmount and a mount again.
 * vfs_truncating_open_checks_before_emptying
 *     A running program's file (-ETXTBSY) and a read-only FAT file
 *     (-EACCES) are refused with nothing emptied; a FAT file whose chain
 *     loops can still be replaced (K20, also in fs_test.c).
 * vfs_seek_refuses_positions_beyond_int64_max
 *     A file system claiming a size of 2^63 + 4 KiB, and a read that
 *     moves the position past INT64_MAX: SEEK_END and SEEK_CUR say
 *     -EINVAL, never a negative position.
 * vfs_read_whole_reads_what_is_there_bounded
 *     The contract for a file that shrinks or grows while it is read
 *     (vfs.h): what was there, never more than its size at the start.
 * vfs_save_atomic_checks_its_arguments_and_saves_empty_files
 * vfs_save_atomic_failing_leaves_the_old_file_and_no_temporary
 *     A full disk (the write fails) and a disk that fails writes (the
 *     sync fails): the old file intact, no path.new on the volume.
 * vfs_mount_points_hold_against_concurrent_rmdir_rename_and_mounts
 *     A mount point can't be removed, renamed or mounted twice - not
 *     through a bind's other spelling of it either - also while mounts,
 *     unmounts, rmdirs and renames race on it from three threads.
 * page_cache_keeps_changes_a_failing_disk_refuses
 * page_cache_kept_changes_stay_within_their_budget
 *     K372: kept, retried, reported, holding the volume, written once the
 *     disk recovers - and past the budget or by force, lost loudly.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "mm/page_cache.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/kprintf.h"

/* ---------------------------------------------- a FAT disk that can fail -- */

/*
 * A FAT32 RAM disk whose writes fail on demand (as block_test.c's flaky
 * disk): the RAM disk's ops with `write` swapped. One at a time.
 */
#define VT_SECTORS (40u * 2048)                 /* 40 MiB */
#define VT_MOUNT   "/tmp/ktvfs"

static struct block_device *vt_disk;
static const struct block_ops *vt_ram_ops;
static struct block_ops vt_ops;
static bool vt_fail;                            /* __atomic */

static int vt_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    if (__atomic_load_n(&vt_fail, __ATOMIC_ACQUIRE))
        return -EIO;
    return vt_ram_ops->write(dev, lba, count, buffer);
}

static void vt_teardown(void);

static int vt_setup(uint32_t sectors)
{
    if (vt_disk != NULL)
        vt_teardown();              /* a failed test's leftovers */
    page_cache_drop_idle(NULL, NULL, NULL);
    __atomic_store_n(&vt_fail, false, __ATOMIC_RELEASE);
    vt_disk = ramdisk_create("ktvfs", sectors);
    if (vt_disk == NULL)
        return -ENOMEM;
    vt_ram_ops = vt_disk->ops;
    vt_ops = *vt_ram_ops;
    vt_ops.write = vt_write;
    vt_disk->ops = &vt_ops;
    vt_disk->ejected = true;        /* mounted only by hand, here */
    int err = block_register(vt_disk);
    if (err == 0)
        err = fat_format(vt_disk, "KTVFS");
    if (err == 0)
        err = storage_mount(vt_disk, VT_MOUNT, NULL);
    return err;
}

/* The disk works again, and is writable as it was. */
static void vt_heal(void)
{
    __atomic_store_n(&vt_fail, false, __ATOMIC_RELEASE);
    block_retry_failed(vt_disk);
}

static void vt_teardown(void)
{
    if (vt_disk == NULL)
        return;
    __atomic_store_n(&vt_fail, false, __ATOMIC_RELEASE);
    page_cache_set_kept_budget_for_tests(0);
    vfs_discard_kept_changes(VT_MOUNT, "the test ended");
    storage_unmount(VT_MOUNT);
    vfs_rmdir(VT_MOUNT);
    block_unregister(vt_disk);
    vt_disk->ops = vt_ram_ops;
    ramdisk_destroy(vt_disk);
    vt_disk = NULL;
}

/* Unmount and mount again: what is on the disk, not in any cache. */
static int vt_remount(void)
{
    int err = storage_unmount(VT_MOUNT);
    if (err == 0)
        err = storage_mount(vt_disk, VT_MOUNT, NULL);
    return err;
}

static uint8_t vt_byte(uint32_t seed, uint64_t i)
{
    return (uint8_t)(i * 29 + seed + (i >> 12));
}

static void vt_fill(uint8_t *buffer, size_t size, uint32_t seed)
{
    for (size_t i = 0; i < size; i++)
        buffer[i] = vt_byte(seed, i);
}

static bool vt_same(const uint8_t *buffer, size_t size, uint32_t seed)
{
    for (size_t i = 0; i < size; i++)
        if (buffer[i] != vt_byte(seed, i))
            return false;
    return true;
}

static int put(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = size > 0 ? vfs_write(f, data, size) : 0;
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

/* The file's size, or -1. */
static int64_t size_of(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0 ? (int64_t)info.size : -1;
}

/* Is `path` exactly `size` bytes of pattern `seed`? */
static bool holds(const char *path, size_t size, uint32_t seed)
{
    void *data;
    size_t n;
    if (vfs_read_whole(path, size + 1, &data, &n) < 0)
        return false;
    bool same = n == size && vt_same(data, n, seed);
    kfree(data);
    return same;
}

/* Did the log say `text` since `position`? */
static bool log_says(uint64_t position, const char *text)
{
    static char buffer[8192];
    size_t n = klog_stream_read(&position, buffer, sizeof buffer - 1, NULL);
    buffer[n] = '\0';
    return strstr(buffer, text) != NULL;
}

/* --------------------------------------------------------- FILE_TRUNCATE -- */

#define RACE_PAGES  4
#define RACE_ROUNDS 300

struct sync_race {
    const char *path;
    bool        stop;               /* __atomic */
    int         errors;             /* __atomic */
    uint64_t    syncs;              /* __atomic */
};

/* Sync the file (its cache, then the volume's driver) and every cache,
 * over and over, until told to stop. */
static int syncer(void *argument)
{
    struct sync_race *race = argument;
    struct vfs_file *f;
    if (vfs_open(race->path, FILE_READ, &f) < 0) {
        __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
        return 0;
    }
    for (uint64_t i = 0; !__atomic_load_n(&race->stop, __ATOMIC_ACQUIRE); i++) {
        if (i & 1)
            vfs_file_sync(f);
        else
            page_cache_sync_all();
        __atomic_add_fetch(&race->syncs, 1, __ATOMIC_RELAXED);
    }
    vfs_close(f);
    return 0;
}

KTEST(vfs_truncating_open_never_lets_a_sync_write_old_pages_back)
{
    KCHECK_EQ(vt_setup(VT_SECTORS), 0);
    const char *path = VT_MOUNT "/race.bin";
    static uint8_t data[RACE_PAGES * PAGE_SIZE];
    vt_fill(data, sizeof data, 3);
    KCHECK_EQ(put(path, data, sizeof data), 0);

    /* `f` writes; `pc`, held, stands for the mapping's reference: the
     * cache lives through every round with its changed pages. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), 0);
    struct page_cache *pc;
    KCHECK_EQ(page_cache_get(f, &pc), 0);

    struct sync_race race = { .path = path };
    struct thread *t = thread_create("vfs sync race", syncer, &race);
    KCHECK(t != NULL);
    int wrong = 0, failed = 0;
    for (int round = 0; round < RACE_ROUNDS; round++) {
        /* The file full again, then changed "through the mapping". */
        vt_fill(data, sizeof data, (uint32_t)round);
        if (vfs_pwrite(f, 0, data, sizeof data) != (long)sizeof data)
            failed++;
        vt_fill(data, sizeof data, (uint32_t)round + 1000);
        if (page_cache_write_mapped_for_tests(f, 0, data, sizeof data) < 0)
            failed++;
        struct vfs_file *t_open;
        if (vfs_open(path, FILE_WRITE | FILE_TRUNCATE, &t_open) < 0) {
            failed++;
            continue;
        }
        vfs_close(t_open);
        /* Empty now - and stays empty whatever the syncer does next. */
        struct file_info info;
        if (vfs_fstat(f, &info) < 0 || info.size != 0)
            wrong++;
        if (vfs_file_sync(f) < 0 || vfs_fstat(f, &info) < 0 || info.size != 0)
            wrong++;
    }
    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    if (t != NULL)
        thread_join(t);
    page_cache_put(pc);
    vfs_close(f);
    kprintf("vfs: %d truncating opens raced %lu syncs\n", RACE_ROUNDS,
            (unsigned long)__atomic_load_n(&race.syncs, __ATOMIC_RELAXED));
    KCHECK_EQ(race.errors, 0);
    KCHECK_EQ(failed, 0);
    KCHECK_EQ(wrong, 0);
    KCHECK_EQ(vfs_sync_all(), 0);
    KCHECK_EQ(size_of(path), 0);
    KCHECK_EQ(vt_remount(), 0);
    KCHECK_EQ(size_of(path), 0);
    vt_teardown();
}

KTEST(vfs_truncating_open_checks_before_emptying)
{
    KCHECK_EQ(vt_setup(VT_SECTORS), 0);
    const char *path = VT_MOUNT "/prog.bin";
    static uint8_t data[3 * PAGE_SIZE];
    vt_fill(data, sizeof data, 7);
    KCHECK_EQ(put(path, data, sizeof data), 0);

    /* A running program's file (K90): refused, nothing emptied. */
    struct vfs_file *image, *f;
    KCHECK_EQ(vfs_open(path, FILE_READ, &image), 0);
    KCHECK_EQ(vfs_deny_write(image), 0);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_TRUNCATE, &f), -ETXTBSY);
    vfs_allow_write(image);
    vfs_close(image);
    KCHECK(holds(path, sizeof data, 7));

    /* FAT's read-only attribute (even for root): refused, kept. */
    KCHECK_EQ(vfs_chmod(path, 0444), 0);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_TRUNCATE, &f), -EACCES);
    KCHECK(holds(path, sizeof data, 7));
    KCHECK_EQ(vfs_chmod(path, 0644), 0);

    /* A folder: -EISDIR, as before. And the emptying itself. */
    KCHECK_EQ(vfs_open(VT_MOUNT, FILE_WRITE | FILE_TRUNCATE, &f), -EISDIR);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_TRUNCATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(size_of(path), 0);
    /* A new file made by a truncating open, and an empty one emptied. */
    KCHECK_EQ(vfs_open(VT_MOUNT "/new.bin", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_open(VT_MOUNT "/new.bin", FILE_WRITE | FILE_TRUNCATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(size_of(VT_MOUNT "/new.bin"), 0);
    KCHECK_EQ(vt_remount(), 0);
    KCHECK_EQ(size_of(path), 0);
    KCHECK_EQ(size_of(VT_MOUNT "/new.bin"), 0);
    vt_teardown();
}

/* ------------------------------------------------------------------ seek -- */

/*
 * A file system that claims what a hostile volume could: one file,
 * "huge", of 2^63 + 4 KiB, reading as zeros anywhere. (ext4 refuses such
 * an inode itself - ext4.c - but the VFS must not rely on every driver.)
 */
#define HUGE_SIZE ((uint64_t)INT64_MAX + 1 + 4096)

static int huge_info(const char *path, struct file_info *out)
{
    memset(out, 0, sizeof *out);
    if (path[0] == '\0') {
        out->type = FILE_TYPE_DIR;
        out->mode = 0755;
        return 0;
    }
    if (strcmp(path, "huge") != 0)
        return -ENOENT;
    out->type = FILE_TYPE_FILE;
    out->mode = 0444;
    out->size = HUGE_SIZE;
    return 0;
}

static int huge_open(struct filesystem *fs, const char *path, unsigned flags,
                     struct vfs_file *file)
{
    (void)fs;
    struct file_info info;
    int err = huge_info(path, &info);
    if (err < 0)
        return err;
    if (flags & (FILE_WRITE | FILE_CREATE))
        return -EROFS;
    file->type = info.type;
    file->node = (void *)(uintptr_t)(info.type == FILE_TYPE_FILE ? 1 : 2);
    return 0;
}

static void huge_close(struct vfs_file *file) { (void)file; }

static long huge_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    (void)file;
    (void)offset;
    memset(buffer, 0, size);
    return (long)size;
}

static int huge_fstat(struct vfs_file *file, struct file_info *out)
{
    return huge_info(file->type == FILE_TYPE_FILE ? "huge" : "", out);
}

static int huge_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    (void)fs;
    return huge_info(path, out);
}

static void huge_unmount(struct filesystem *fs) { (void)fs; }

static const struct fs_ops huge_ops = {
    .open = huge_open, .close = huge_close, .read = huge_read, .fstat = huge_fstat,
    .stat = huge_stat, .unmount = huge_unmount,
};

KTEST(vfs_seek_refuses_positions_beyond_int64_max)
{
    vfs_mkdir("/tmp/kthuge");
    struct filesystem *fs = kzalloc(sizeof *fs);
    KCHECK(fs != NULL);
    vfs_filesystem_init(fs, &huge_ops, "huge", NULL);
    fs->read_only = true;
    KCHECK_EQ(vfs_mount("/tmp/kthuge", fs), 0);       /* (vfs_unmount frees it) */
    struct vfs_file *f;
    int err = vfs_open("/tmp/kthuge/huge", FILE_READ, &f);
    if (err == 0) {
        int64_t end = vfs_seek(f, 0, SEEK_END);
        int64_t back = vfs_seek(f, -4096, SEEK_END);
        int64_t set = vfs_seek(f, INT64_MAX - 2, SEEK_SET);
        uint8_t buffer[8];
        long n = vfs_read(f, buffer, sizeof buffer);   /* past INT64_MAX now */
        int64_t here = vfs_seek(f, 0, SEEK_CUR);
        int64_t again = vfs_seek(f, 0, SEEK_SET);
        int64_t past = vfs_seek(f, INT64_MAX, SEEK_CUR);
        int64_t negative = vfs_seek(f, -1, SEEK_SET);
        vfs_close(f);
        KCHECK_EQ(end, -EINVAL);
        KCHECK_EQ(back, -EINVAL);
        KCHECK_EQ(set, INT64_MAX - 2);
        KCHECK_EQ(n, 8);
        KCHECK_EQ(here, -EINVAL);
        KCHECK_EQ(again, 0);
        KCHECK_EQ(past, INT64_MAX);
        KCHECK_EQ(negative, -EINVAL);
    }
    KCHECK_EQ(err, 0);
    KCHECK_EQ(vfs_unmount("/tmp/kthuge"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kthuge"), 0);
}

/* ----------------------------------------------------------- read_whole -- */

#define WHOLE_PATH "/tmp/ktwhole"
#define WHOLE_SIZE 10000u

static int whole_mode;                      /* 1: shrink, 2: grow */

static void change_while_read(struct vfs_file *file)
{
    (void)file;
    struct vfs_file *w;
    if (vfs_open(WHOLE_PATH, FILE_WRITE, &w) < 0)
        return;
    if (whole_mode == 1) {
        vfs_truncate(w, WHOLE_SIZE / 2);
    } else {
        static uint8_t more[3 * WHOLE_SIZE];
        vt_fill(more, sizeof more, 5);
        vfs_pwrite(w, 0, more, sizeof more);
    }
    vfs_close(w);
}

KTEST(vfs_read_whole_reads_what_is_there_bounded)
{
    static uint8_t data[WHOLE_SIZE];
    vt_fill(data, sizeof data, 5);
    void *out = NULL;
    size_t size = 0;

    /* Shrinks between its size and the reads: what was still there. */
    KCHECK_EQ(put(WHOLE_PATH, data, sizeof data), 0);
    whole_mode = 1;
    vfs_set_read_whole_hook_for_tests(change_while_read);
    int err = vfs_read_whole(WHOLE_PATH, WHOLE_SIZE, &out, &size);
    vfs_set_read_whole_hook_for_tests(NULL);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(size, WHOLE_SIZE / 2);
    KCHECK(vt_same(out, size, 5));
    kfree(out);

    /* Grows to three times max_size meanwhile: still max_size at most. */
    KCHECK_EQ(put(WHOLE_PATH, data, sizeof data), 0);
    whole_mode = 2;
    vfs_set_read_whole_hook_for_tests(change_while_read);
    err = vfs_read_whole(WHOLE_PATH, WHOLE_SIZE, &out, &size);
    vfs_set_read_whole_hook_for_tests(NULL);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(size, WHOLE_SIZE);
    KCHECK(vt_same(out, size, 5));
    kfree(out);

    /* Too big at the start; empty; a folder; bad arguments. */
    KCHECK_EQ(vfs_read_whole(WHOLE_PATH, WHOLE_SIZE, &out, &size), -EFBIG);
    KCHECK_EQ(put(WHOLE_PATH, "", 0), 0);
    out = NULL;
    KCHECK_EQ(vfs_read_whole(WHOLE_PATH, WHOLE_SIZE, &out, &size), 0);
    KCHECK(out != NULL);
    KCHECK_EQ(size, 0);
    kfree(out);
    KCHECK_EQ(vfs_read_whole("/tmp", WHOLE_SIZE, &out, &size), -EISDIR);
    KCHECK_EQ(vfs_read_whole(NULL, WHOLE_SIZE, &out, &size), -EINVAL);
    KCHECK_EQ(vfs_read_whole(WHOLE_PATH, WHOLE_SIZE, NULL, &size), -EINVAL);
    KCHECK_EQ(vfs_unlink(WHOLE_PATH), 0);
}

/* ----------------------------------------------------------- save_atomic -- */

KTEST(vfs_save_atomic_checks_its_arguments_and_saves_empty_files)
{
    const char *path = "/tmp/ktsave";
    KCHECK_EQ(vfs_save_atomic(NULL, "x", 1, 0), -EINVAL);
    KCHECK_EQ(vfs_save_atomic(path, NULL, 1, 0), -EINVAL);
    KCHECK_EQ(vfs_save_atomic("", "x", 1, 0), -EINVAL);
    KCHECK_EQ(vfs_save_atomic("tmp/ktsave", "x", 1, 0), -EINVAL);
    KCHECK_EQ(vfs_save_atomic(path, "x", 1, 0100000), -EINVAL);
    /* path + ".new" must fit. */
    static char longest[FILE_PATH_MAX + 8];
    memset(longest, 'a', sizeof longest);
    longest[0] = '/';
    longest[FILE_PATH_MAX - 4] = '\0';              /* one byte too many */
    KCHECK_EQ(vfs_save_atomic(longest, "x", 1, 0), -ENAMETOOLONG);
    longest[FILE_PATH_MAX - 4] = 'a';
    longest[sizeof longest - 1] = '\0';             /* not even a path */
    KCHECK_EQ(vfs_save_atomic(longest, "x", 1, 0), -ENAMETOOLONG);
    /* A folder: refused, nothing made next to it. */
    KCHECK_EQ(vfs_mkdir("/tmp/ktsavedir"), 0);
    KCHECK_EQ(vfs_save_atomic("/tmp/ktsavedir", "x", 1, 0), -EISDIR);
    KCHECK_EQ(vfs_save_atomic("/tmp/ktsavedir/", "x", 1, 0), -EISDIR);
    KCHECK_EQ(size_of("/tmp/ktsavedir.new"), -1);
    KCHECK_EQ(size_of("/tmp/ktsavedir/.new"), -1);
    KCHECK_EQ(vfs_rmdir("/tmp/ktsavedir"), 0);

    /* Zero bytes: a new empty file, then an existing one emptied. */
    KCHECK_EQ(vfs_save_atomic(path, NULL, 0, 0), 0);
    KCHECK_EQ(size_of(path), 0);
    KCHECK_EQ(vfs_save_atomic(path, "hello", 5, 0600), 0);
    KCHECK_EQ(size_of(path), 5);
    struct file_info info;
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.mode, 0600);
    KCHECK_EQ(vfs_save_atomic(path, "", 0, 0), 0);
    KCHECK_EQ(size_of(path), 0);
    KCHECK_EQ(size_of("/tmp/ktsave.new"), -1);
    KCHECK_EQ(vfs_unlink(path), 0);
}

KTEST(vfs_save_atomic_failing_leaves_the_old_file_and_no_temporary)
{
    /* (40 MiB: about the smallest FAT32 volume; filled below.) */
    KCHECK_EQ(vt_setup(VT_SECTORS), 0);
    const char *path = VT_MOUNT "/SAVED.TXT";
    KCHECK_EQ(vfs_save_atomic(path, "old contents", 12, 0), 0);

    /* The write fails: the disk is full. */
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(VT_MOUNT, &fsi), 0);
    uint64_t room = fsi.free_bytes;
    size_t big = 1024 * 1024;
    uint8_t *data = kmalloc(big);
    KCHECK(data != NULL);
    memset(data, 0x5A, big);
    /* Leave less than `big` free. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(VT_MOUNT "/FILL.BIN", FILE_WRITE | FILE_CREATE, &f), 0);
    for (uint64_t written = 0; written + big / 2 < room;) {
        long n = vfs_write(f, data, big / 2);
        if (n <= 0)
            break;
        written += (uint64_t)n;
    }
    vfs_close(f);
    int err = vfs_save_atomic(path, data, big, 0);
    KCHECK_EQ(err, -ENOSPC);
    void *back;
    size_t n;
    KCHECK_EQ(vfs_read_whole(path, 100, &back, &n), 0);
    bool same = n == 12 && memcmp(back, "old contents", 12) == 0;
    kfree(back);
    KCHECK(same);
    KCHECK_EQ(size_of(VT_MOUNT "/SAVED.TXT.new"), -1);
    KCHECK_EQ(vfs_unlink(VT_MOUNT "/FILL.BIN"), 0);
    KCHECK_EQ(vfs_sync_all(), 0);

    /* The disk refuses writes: the sync fails (-EIO). What is on the disk
     * - seen after the failed blocks are dropped and the volume mounted
     * again - is the old file, and no temporary. */
    __atomic_store_n(&vt_fail, true, __ATOMIC_RELEASE);
    err = vfs_save_atomic(path, "new contents!", 13, 0);
    KCHECK_EQ(err, -EIO);
    KCHECK_EQ(vfs_read_whole(path, 100, &back, &n), 0);
    same = n == 12 && memcmp(back, "old contents", 12) == 0;
    kfree(back);
    KCHECK(same);
    KCHECK(block_discard_failed(vt_disk) > 0);
    storage_unmount(VT_MOUNT);
    __atomic_store_n(&vt_fail, false, __ATOMIC_RELEASE);
    /* (As if plugged in again: block_discard_failed keeps a disk read-only
     * until then.) */
    vt_disk->read_only = false;
    vt_disk->write_failed = false;
    vt_disk->write_failed_ro = false;
    vt_disk->lost_writes = 0;
    vt_disk->read_only_reason[0] = '\0';
    KCHECK_EQ(storage_mount(vt_disk, VT_MOUNT, NULL), 0);
    KCHECK_EQ(vfs_read_whole(path, 100, &back, &n), 0);
    same = n == 12 && memcmp(back, "old contents", 12) == 0;
    kfree(back);
    KCHECK(same);
    KCHECK_EQ(size_of(VT_MOUNT "/SAVED.TXT.new"), -1);
    kfree(data);
    vt_teardown();
}

/* ---------------------------------------------------------- mount points -- */

#define MP_BASE  "/tmp/ktmp"
#define MP_POINT MP_BASE "/p"
#define MP_BIND  "/tmp/ktmpb"           /* shows MP_BASE */
#define MP_ROUNDS 400

struct mount_race {
    bool     stop;                      /* __atomic */
    int      bad;                       /* __atomic: a mount on no folder */
    uint64_t mounts;                    /* __atomic: mounts that worked */
};

/* fs->lock held (vfs_with_filesystem): is "ktmp/p" a folder in /tmp's
 * own file system, under whatever is mounted there? */
static int folder_under(struct filesystem *fs, void *arg)
{
    (void)arg;
    struct file_info info;
    int err = fs->ops->stat(fs, "ktmp/p", &info);
    return err < 0 ? err : info.type == FILE_TYPE_DIR ? 0 : -ENOTDIR;
}

static int mounter(void *argument)
{
    struct mount_race *race = argument;
    while (!__atomic_load_n(&race->stop, __ATOMIC_ACQUIRE)) {
        struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
        if (fs == NULL)
            continue;
        /* Through either spelling of the same folder. */
        const char *at = (__atomic_load_n(&race->mounts, __ATOMIC_RELAXED) & 1) ? MP_POINT
                                                                                 : MP_BIND "/p";
        if (vfs_mount(at, fs) < 0) {
            fs->ops->unmount(fs);
            kfree(fs);
            thread_yield();
            continue;
        }
        __atomic_add_fetch(&race->mounts, 1, __ATOMIC_RELAXED);
        /* Mounted: its folder must be there, and stay there. */
        if (vfs_with_filesystem("/tmp", folder_under, NULL) != 0)
            __atomic_add_fetch(&race->bad, 1, __ATOMIC_RELAXED);
        thread_yield();
        if (vfs_with_filesystem("/tmp", folder_under, NULL) != 0)
            __atomic_add_fetch(&race->bad, 1, __ATOMIC_RELAXED);
        /* (Busy for a moment while another thread's lookup passes
         * through it: tried again.) */
        int err = -EBUSY;
        for (int tries = 0; err == -EBUSY && tries < 10000; tries++) {
            err = vfs_unmount(at);
            if (err == -EBUSY)
                thread_yield();
        }
        if (err < 0)
            __atomic_add_fetch(&race->bad, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

static int remover(void *argument)
{
    struct mount_race *race = argument;
    while (!__atomic_load_n(&race->stop, __ATOMIC_ACQUIRE)) {
        /* Away and back, by both spellings: refused while mounted. */
        if (vfs_rename(MP_POINT, MP_BASE "/q") == 0)
            vfs_rename(MP_BASE "/q", MP_POINT);
        if (vfs_rmdir(MP_BIND "/p") == 0)
            vfs_mkdir(MP_POINT);
        if (vfs_rmdir(MP_POINT) == 0)
            vfs_mkdir(MP_POINT);
        thread_yield();
    }
    return 0;
}

KTEST(vfs_mount_points_hold_against_concurrent_rmdir_rename_and_mounts)
{
    vfs_mkdir(MP_BASE);
    vfs_mkdir(MP_POINT);
    vfs_mkdir(MP_BIND);
    KCHECK_EQ(vfs_bind(MP_BIND, MP_BASE), 0);

    /* Once, in order: the bind's spelling can't remove, rename or mount
     * over a mount point (before G5 it could: the path differs). */
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    struct filesystem *other = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL && other != NULL);
    KCHECK_EQ(vfs_mount(MP_POINT, fs), 0);
    KCHECK_EQ(vfs_rmdir(MP_BIND "/p"), -EBUSY);
    KCHECK_EQ(vfs_rename(MP_BIND "/p", MP_BIND "/q"), -EBUSY);
    KCHECK_EQ(vfs_mount(MP_BIND "/p", other), -EBUSY);
    KCHECK_EQ(vfs_mount(MP_BASE "/none", other), -ENOENT);
    KCHECK_EQ(vfs_mount(MP_POINT "/..", fs), -EBUSY);  /* the same fs twice */
    KCHECK_EQ(vfs_unmount(MP_POINT), 0);
    KCHECK_EQ(vfs_with_filesystem("/tmp", folder_under, NULL), 0);

    /* Then all at once. */
    struct mount_race race = { 0 };
    struct thread *a = thread_create("mount race", mounter, &race);
    struct thread *b = thread_create("mount race", mounter, &race);
    struct thread *c = thread_create("rmdir race", remover, &race);
    KCHECK(a != NULL && b != NULL && c != NULL);
    for (int i = 0; i < MP_ROUNDS && __atomic_load_n(&race.mounts, __ATOMIC_RELAXED) <
                                     MP_ROUNDS; i++)
        thread_sleep_ms(5);
    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    thread_join(a);
    thread_join(b);
    thread_join(c);
    kprintf("vfs: %lu mounts raced rmdir and rename\n",
            (unsigned long)__atomic_load_n(&race.mounts, __ATOMIC_RELAXED));
    KCHECK_EQ(race.bad, 0);
    KCHECK(race.mounts > 0);
    KCHECK(vfs_mounted_at(MP_POINT) == NULL);
    /* Whatever the remover left: tidy up. */
    vfs_rename(MP_BASE "/q", MP_POINT);
    KCHECK_EQ(vfs_unmount(MP_BIND), 0);
    KCHECK_EQ(vfs_rmdir(MP_BIND), 0);
    KCHECK_EQ(vfs_rmdir(MP_POINT), 0);
    KCHECK_EQ(vfs_rmdir(MP_BASE), 0);
    other->ops->unmount(other);
    kfree(other);
}

/* ------------------------------------------------------- kept changes -- */

#define KEEP_PAGES 3

/* The disk refuses writes from now on, and the block layer has made it
 * read-only: every write-back through the file system fails. */
static int vt_break(void)
{
    __atomic_store_n(&vt_fail, true, __ATOMIC_RELEASE);
    int err = put(VT_MOUNT "/BREAK.TXT", "x", 1);
    if (err == 0 && vfs_sync_path(VT_MOUNT) != -EIO)
        err = -EINVAL;
    return err == 0 && vt_disk->read_only ? 0 : -EINVAL;
}

/* A file of KEEP_PAGES pages of `seed`, on the disk; then changed to
 * `seed` + 1 through a "mapping" that `f` (left open) writes with. */
static int changed_file(const char *path, uint32_t seed, struct vfs_file **f)
{
    static uint8_t data[KEEP_PAGES * PAGE_SIZE];
    vt_fill(data, sizeof data, seed);
    int err = put(path, data, sizeof data);
    if (err == 0)
        err = vfs_sync_path(VT_MOUNT);
    if (err == 0)
        err = vfs_open(path, FILE_READ | FILE_WRITE, f);
    return err;
}

static int change_through_mapping(struct vfs_file *f, uint32_t seed)
{
    static uint8_t data[KEEP_PAGES * PAGE_SIZE];
    vt_fill(data, sizeof data, seed);
    return page_cache_write_mapped_for_tests(f, 0, data, sizeof data);
}

KTEST(page_cache_keeps_changes_a_failing_disk_refuses)
{
    KCHECK_EQ(vt_setup(VT_SECTORS), 0);
    struct filesystem *fs = vfs_mounted_at(VT_MOUNT);       /* (compared only) */
    const char *path = VT_MOUNT "/MAPPED.BIN";
    struct vfs_file *f;
    KCHECK_EQ(changed_file(path, 10, &f), 0);
    KCHECK_EQ(vt_break(), 0);
    KCHECK_EQ(change_through_mapping(f, 11), 0);
    KCHECK_EQ(vfs_file_sync(f), -EIO);                     /* reported */

    /* Its last user goes: kept, and the close says so. */
    uint64_t position = klog_stream_position();
    vfs_close(f);
    KCHECK(log_says(position, "closing " VT_MOUNT "/MAPPED.BIN"));
    KCHECK_EQ(page_cache_kept_pages(fs), KEEP_PAGES);
    KCHECK_EQ(page_cache_kept_pages(NULL), KEEP_PAGES);

    /* Found again: a read shows the changes; a file sync still -EIO;
     * every sync tries again; closed, kept again. */
    KCHECK(holds(path, KEEP_PAGES * PAGE_SIZE, 11));
    KCHECK_EQ(vfs_open(path, FILE_READ, &f), 0);
    KCHECK_EQ(page_cache_dirty_pages_for_tests(f), KEEP_PAGES);
    KCHECK_EQ(vfs_file_sync(f), -EIO);
    vfs_close(f);
    KCHECK_EQ(page_cache_kept_pages(fs), KEEP_PAGES);
    KCHECK_EQ(vfs_sync_all(), -EIO);
    KCHECK_EQ(page_cache_kept_pages(fs), KEEP_PAGES);

    /* The volume can't go: refused, and the log says why. */
    position = klog_stream_position();
    KCHECK_EQ(vfs_unmount(VT_MOUNT), -EBUSY);
    KCHECK(log_says(position, VT_MOUNT " stays mounted: 12 KiB of changes"));

    /* The person retries the disk once it works: the next sync writes
     * them, the cache goes, the volume can go - and has the changes. */
    vt_heal();
    KCHECK(!vt_disk->read_only);
    position = klog_stream_position();
    KCHECK_EQ(vfs_sync_all(), 0);
    KCHECK_EQ(page_cache_kept_pages(NULL), 0);
    KCHECK(log_says(position, "written"));
    KCHECK_EQ(vt_remount(), 0);
    KCHECK(holds(path, KEEP_PAGES * PAGE_SIZE, 11));
    vt_teardown();
}

KTEST(page_cache_kept_changes_stay_within_their_budget)
{
    KCHECK_EQ(vt_setup(VT_SECTORS), 0);
    struct filesystem *fs = vfs_mounted_at(VT_MOUNT);
    struct vfs_file *a, *b;
    KCHECK_EQ(changed_file(VT_MOUNT "/A.BIN", 20, &a), 0);
    KCHECK_EQ(changed_file(VT_MOUNT "/B.BIN", 30, &b), 0);
    KCHECK_EQ(vt_break(), 0);
    page_cache_set_kept_budget_for_tests(KEEP_PAGES + 1);

    /* A fails first, then B: over the budget, A's changes go - loudly. */
    KCHECK_EQ(change_through_mapping(a, 21), 0);
    vfs_close(a);
    KCHECK_EQ(page_cache_kept_pages(fs), KEEP_PAGES);
    uint64_t position = klog_stream_position();
    KCHECK_EQ(change_through_mapping(b, 31), 0);
    vfs_close(b);
    KCHECK(log_says(position, VT_MOUNT "/A.BIN: 12 KiB of changes made through a mapping "
                              "could not be written - that data is lost (over the memory"));
    KCHECK_EQ(page_cache_kept_pages(fs), KEEP_PAGES);
    KCHECK(holds(VT_MOUNT "/A.BIN", KEEP_PAGES * PAGE_SIZE, 20));  /* as on the disk */

    /* Forced (a disk unplugged): B's go too, said; then it unmounts. */
    position = klog_stream_position();
    KCHECK_EQ(vfs_discard_kept_changes(VT_MOUNT, "its disk was unplugged"), 1);
    KCHECK(log_says(position, VT_MOUNT "/B.BIN: 12 KiB of changes made through a mapping "
                              "could not be written - that data is lost (its disk was "
                              "unplugged)"));
    KCHECK_EQ(page_cache_kept_pages(NULL), 0);
    page_cache_set_kept_budget_for_tests(0);
    vt_heal();
    vt_teardown();
}

/* ----------------------------------- K1005: rights that can't be read -- */

/*
 * A file system whose stat fails (-EIO: a disk error, or memory running
 * out in the driver's walk) for some entries while its open still works.
 * The permission checks used to read such a failure as "nothing to check"
 * and let the open through: a 0600 file, or a file inside a 0700 folder,
 * opened by another account (audit 9, K1005). They refuse now.
 */
static int sf_stat(struct filesystem *fs, const char *path, struct file_info *info)
{
    (void)fs;
    memset(info, 0, sizeof *info);
    info->uid = UID_ROOT;
    info->gid = GID_ROOT;
    if (strcmp(path, "") == 0 || strcmp(path, "open") == 0) {
        info->type = FILE_TYPE_DIR;
        info->mode = 0755;
        return 0;
    }
    if (strcmp(path, "secret") == 0 || strcmp(path, "locked") == 0)
        return -EIO;
    if (strcmp(path, "locked/inside") == 0 || strcmp(path, "open/file") == 0) {
        info->type = FILE_TYPE_FILE;
        info->mode = 0644;
        return 0;
    }
    return -ENOENT;
}

static int sf_open(struct filesystem *fs, const char *path, unsigned flags,
                   struct vfs_file *file)
{
    (void)fs;
    (void)flags;
    if (strcmp(path, "secret") != 0 && strcmp(path, "locked/inside") != 0 &&
        strcmp(path, "open/file") != 0)
        return -ENOENT;
    file->type = FILE_TYPE_FILE;
    file->node = (void *)path;
    return 0;
}

static void sf_close(struct vfs_file *file) { (void)file; }
static void sf_unmount(struct filesystem *fs) { (void)fs; }

static const struct fs_ops statfail_ops = {
    .open = sf_open, .close = sf_close, .stat = sf_stat, .unmount = sf_unmount,
};

KTEST(open_refuses_when_the_rights_cant_be_read)
{
    struct filesystem *fs = kzalloc(sizeof *fs);     /* the unmount frees it */
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_filesystem_init(fs, &statfail_ops, "statfail", NULL);
    fs->read_only = true;
    KCHECK_EQ(vfs_mkdir("/tmp/ktstatfail"), 0);
    KCHECK_EQ(vfs_mount("/tmp/ktstatfail", fs), 0);
    struct cred old = cred_set_current((struct cred){ 1234, 1234, 0 });
    struct vfs_file *f = NULL;
    /* The control: readable rights, a plain open. */
    KCHECK_EQ(vfs_open("/tmp/ktstatfail/open/file", FILE_READ, &f), 0);
    if (f != NULL)
        vfs_close(f);
    f = NULL;
    /* The file's own rights unreadable. */
    KCHECK_EQ(vfs_open("/tmp/ktstatfail/secret", FILE_READ, &f), -EIO);
    if (f != NULL)
        vfs_close(f);
    f = NULL;
    /* A folder on the way whose rights are unreadable. */
    KCHECK_EQ(vfs_open("/tmp/ktstatfail/locked/inside", FILE_READ, &f), -EIO);
    if (f != NULL)
        vfs_close(f);
    cred_set_current(old);
    KCHECK_EQ(vfs_unmount("/tmp/ktstatfail"), 0);
    vfs_rmdir("/tmp/ktstatfail");
}

/* ------------------------- K1013, K1014: private files, planted files -- */

/*
 * K1013: FILE_PRIVATE makes the file 0600 in the step that creates it (a
 * create then a chmod left a moment for another account to open it in
 * /tmp and keep the open). K1014: an open that may create, finding a file
 * another account planted in a sticky folder anyone may write, is
 * refused - root included (Linux's protected_regular).
 */
KTEST(private_creation_and_planted_files_in_tmp)
{
    struct cred old = cred_set_current((struct cred){ 1234, 1234, 0 });
    struct vfs_file *f = NULL;
    vfs_unlink("/tmp/ktpriv");
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_PRIVATE, &f), -EINVAL);
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE | FILE_PRIVATE, &f), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/ktpriv", &info), 0);
    KCHECK_EQ(info.mode & 0777, 0600);
    /* Another account can't open it, even while the first open lasts. */
    cred_set_current((struct cred){ 1235, 1235, 0 });
    struct vfs_file *g = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_READ, &g), -EACCES);
    if (g != NULL)
        vfs_close(g);
    /* An existing file keeps its mode: FILE_PRIVATE is about creating. */
    cred_set_current((struct cred){ 1234, 1234, 0 });
    if (f != NULL)
        vfs_close(f);
    KCHECK_EQ(vfs_chmod("/tmp/ktpriv", 0644), 0);
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE | FILE_PRIVATE, &f), 0);
    if (f != NULL)
        vfs_close(f);
    KCHECK_EQ(vfs_stat("/tmp/ktpriv", &info), 0);
    KCHECK_EQ(info.mode & 0777, 0644);

    /* Planted: 1234's file, world-writable, where 1235 and root meant to
     * create theirs. */
    KCHECK_EQ(vfs_chmod("/tmp/ktpriv", 0666), 0);
    cred_set_current((struct cred){ 1235, 1235, 0 });
    f = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE, &f), -EACCES);
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), -EEXIST);
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE, &f), 0);      /* asked for that file */
    if (f != NULL)
        vfs_close(f);
    cred_set_current(CRED_ROOT);
    f = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE, &f), -EACCES);
    cred_set_current((struct cred){ 1234, 1234, 0 });
    KCHECK_EQ(vfs_open("/tmp/ktpriv", FILE_WRITE | FILE_CREATE, &f), 0);     /* its own */
    if (f != NULL)
        vfs_close(f);
    KCHECK_EQ(vfs_unlink("/tmp/ktpriv"), 0);
    cred_set_current(old);
}

/* K1015: moving a folder to another parent rewrites its "..": write on
 * the folder itself is asked too (POSIX), not only on the two parents. */
KTEST(moving_someone_elses_folder_needs_write_on_it)
{
    KCHECK_EQ(vfs_mkdir("/tmp/ktmv"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktmv", 0777), 0);     /* writable by all, not sticky */
    struct cred old = cred_set_current((struct cred){ 1235, 1235, 0 });
    KCHECK_EQ(vfs_mkdir("/tmp/ktmv/theirs"), 0);
    cred_set_current((struct cred){ 1234, 1234, 0 });
    KCHECK_EQ(vfs_mkdir("/tmp/ktmv/mine"), 0);
    KCHECK_EQ(vfs_rename("/tmp/ktmv/theirs", "/tmp/ktmv/mine/theirs"), -EACCES);
    KCHECK_EQ(vfs_rename("/tmp/ktmv/theirs", "/tmp/ktmv/renamed"), 0);  /* in place */
    KCHECK_EQ(vfs_chmod("/tmp/ktmv/mine", 0777), 0);
    cred_set_current((struct cred){ 1235, 1235, 0 });
    KCHECK_EQ(vfs_rename("/tmp/ktmv/renamed", "/tmp/ktmv/mine/theirs"), 0);  /* its own */
    KCHECK_EQ(vfs_rmdir("/tmp/ktmv/mine/theirs"), 0);
    cred_set_current((struct cred){ 1234, 1234, 0 });
    KCHECK_EQ(vfs_rmdir("/tmp/ktmv/mine"), 0);
    cred_set_current(old);
    KCHECK_EQ(vfs_rmdir("/tmp/ktmv"), 0);
}
