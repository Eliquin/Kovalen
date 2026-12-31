/*
 * ext4_write_test.c - tests for writing ext4: every operation, through
 * the VFS, on volumes made by ext4_format in a RAM disk; running out of
 * space and inodes; a file deleted while open; the journal replayed after
 * a "crash", refused when damaged; and power cut at many places.
 *
 * The volumes Linux made (tests/make-ext4-disk.sh) are written too, in
 * ext4_test.c; run-tests.sh then has e2fsck and debugfs check them on the
 * host. tools/fuzz/storage/ext4_check.c checks the same code on the host
 * against e2fsck, with hundreds of power cuts.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "fs/storage.h"
#include "shell/files.h"
#include "block/block.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/crc32.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define MOUNT   "/tmp/ktext4w"
#define MIB     (1024u * 1024u)

static struct block_device *disk;

/* A RAM disk of `bytes`, holding `image` if given (else formatted). */
static int make_disk(uint64_t bytes, const uint8_t *image)
{
    disk = ramdisk_create("ktext4w", bytes / SECTOR_SIZE);
    if (disk == NULL)
        return -ENOMEM;
    disk->ejected = true;               /* mounted by hand only, here */
    int err = image != NULL ? disk->ops->write(disk, 0, bytes / SECTOR_SIZE, image) : 0;
    if (err == 0)
        err = block_register(disk);
    if (err == 0 && image == NULL)
        err = ext4_format(disk, "KtWrite");
    return err;
}

static void drop_disk(void)
{
    if (disk == NULL)
        return;
    if (block_unregister(disk) < 0 || powercut_detach(disk) < 0)
        return;                         /* still in use: kept (a leak), never freed */
    ramdisk_destroy(disk);
    disk = NULL;
}

static int mount_it(void)
{
    return storage_mount(disk, MOUNT, NULL);
}

static void unmount_it(void)
{
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
}

static long write_path(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n;
}

static long read_at(const char *path, uint64_t offset, void *out, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_pread(f, offset, out, size);
    vfs_close(f);
    return n;
}

static long write_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err < 0)
        return err;
    long n = vfs_seek(f, (int64_t)offset, 0) < 0 ? -EIO : vfs_write(f, data, size);
    vfs_close(f);
    return n;
}

static int count_dir(const char *path)
{
    struct vfs_file *d;
    int err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &d);
    if (err < 0)
        return err;
    struct file_entry e;
    int n = 0, r;
    while ((r = vfs_readdir(d, &e)) == 1)
        n++;
    vfs_close(d);
    return r < 0 ? r : n;
}

static uint8_t pattern(uint32_t seed, uint64_t at)
{
    return (uint8_t)(((at + 1) * 2654435761u ^ seed * 40503u) >> 13);
}

static void fill(uint8_t *b, size_t size, uint32_t seed, uint64_t at)
{
    for (size_t i = 0; i < size; i++)
        b[i] = pattern(seed, at + i);
}

static bool matches(const uint8_t *b, size_t size, uint32_t seed, uint64_t at)
{
    for (size_t i = 0; i < size; i++)
        if (b[i] != pattern(seed, at + i))
            return false;
    return true;
}

/* The driver's own check (ext4_fsck.c), on the mounted volume. */
static int run_check(struct filesystem *fs, void *arg)
{
    return ext4_check(fs, arg);
}

static uint32_t problems(const char *mount)
{
    struct ext4_check_report r;
    int err = vfs_with_filesystem(mount, run_check, &r);
    if (err < 0)
        return 1000 + (uint32_t)-err;
    return r.problems;
}

static uint64_t free_bytes(void)
{
    struct fs_info info;
    return vfs_statfs(MOUNT, &info) == 0 ? info.free_bytes : 0;
}

/* ------------------------------------------------------ operations -- */

static void every_operation(struct ktest_context *ktest_ctx, uint8_t *buf)
{
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_STR_EQ(fsi.type, "ext4");
    KCHECK_STR_EQ(fsi.label, "KtWrite");
    KCHECK_EQ(fsi.read_only, 0);
    uint64_t free_at_start = fsi.free_bytes;

    /* Files: written, read back, their size and owner. */
    fill(buf, 70000, 1, 0);
    KCHECK_EQ(write_path(MOUNT "/a.bin", buf, 70000), 70000);
    KCHECK(free_bytes() <= free_at_start - 70000);       /* df sees it at once */
    memset(buf, 0, 70000);
    KCHECK_EQ(read_at(MOUNT "/a.bin", 0, buf, 80000), 70000);
    KCHECK(matches(buf, 70000, 1, 0));
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/a.bin", &info), 0);
    KCHECK_EQ(info.size, 70000);
    KCHECK_EQ(info.mode, 0644);
    KCHECK_EQ(info.uid, 0);
    KCHECK_EQ(info.links, 1);
    KCHECK_EQ(write_path(MOUNT "/empty", "", 0), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/empty", &info), 0);
    KCHECK_EQ(info.size, 0);

    /* Holes, and a file past 4 GiB. */
    KCHECK_EQ(write_at(MOUNT "/sparse", (5ull << 30) + 1, "end", 3), 3);
    KCHECK_EQ(write_at(MOUNT "/sparse", (4ull << 30) - 3, "across", 6), 6);
    KCHECK_EQ(write_at(MOUNT "/sparse", 5000, "x", 1), 1);
    KCHECK_EQ(read_at(MOUNT "/sparse", (4ull << 30) - 3, buf, 6), 6);
    KCHECK_EQ(memcmp(buf, "across", 6), 0);
    KCHECK_EQ(read_at(MOUNT "/sparse", 4000, buf, 1000), 1000);
    KCHECK(buf[0] == 0 && buf[999] == 0);
    KCHECK_EQ(vfs_stat(MOUNT "/sparse", &info), 0);
    KCHECK_EQ(info.size, (5ull << 30) + 4);

    /* A deep extent tree: every other block written (none merge). */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/frag", FILE_WRITE | FILE_CREATE, &f), 0);
    for (uint32_t i = 0; i < 1200; i++) {
        fill(buf, 64, 9, i * 2048ull);
        vfs_seek(f, (int64_t)i * 2048, 0);
        if (vfs_write(f, buf, 64) != 64)
            break;
    }
    /* Cut, grown again: the cut part reads as zeros. */
    KCHECK_EQ(vfs_truncate(f, 600 * 2048 + 10), 0);
    KCHECK_EQ(vfs_truncate(f, 900 * 2048), 0);
    vfs_close(f);
    KCHECK_EQ(read_at(MOUNT "/frag", 599 * 2048, buf, 64), 64);
    KCHECK(matches(buf, 64, 9, 599 * 2048));
    KCHECK_EQ(read_at(MOUNT "/frag", 600 * 2048, buf, 64), 64);
    KCHECK(matches(buf, 10, 9, 600 * 2048) && buf[10] == 0 && buf[63] == 0);
    KCHECK_EQ(read_at(MOUNT "/frag", 700 * 2048, buf, 64), 64);
    KCHECK(buf[0] == 0);

    /* Folders and link counts. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/d"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/d/e"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/d/e"), -EEXIST);
    KCHECK_EQ(vfs_stat(MOUNT "/d", &info), 0);
    KCHECK_EQ(info.links, 3);
    KCHECK_EQ(info.mode, 0755);
    KCHECK_EQ(vfs_stat(MOUNT, &info), 0);
    KCHECK_EQ(info.links, 4);                       /* ., .., lost+found, d */
    for (int i = 0; i < 150; i++) {                 /* a folder of several blocks */
        char p[80];
        ksnprintf(p, sizeof p, MOUNT "/d/e/a file with a long name, number %03d", i);
        KCHECK_EQ(write_path(p, p, 10), 10);
    }
    KCHECK_EQ(count_dir(MOUNT "/d/e"), 150);
    KCHECK_EQ(vfs_rmdir(MOUNT "/d/e"), -ENOTEMPTY);

    /* Rename: in place, across folders, over a file, a folder. */
    KCHECK_EQ(vfs_rename(MOUNT "/a.bin", MOUNT "/b.bin"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/b.bin", MOUNT "/d/b.bin"), 0);
    KCHECK_EQ(write_path(MOUNT "/c.txt", "cee", 3), 3);
    KCHECK_EQ(vfs_rename(MOUNT "/c.txt", MOUNT "/d/b.bin"), 0);
    KCHECK_EQ(read_at(MOUNT "/d/b.bin", 0, buf, 10), 3);
    KCHECK_EQ(vfs_mkdir(MOUNT "/f"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/d/e", MOUNT "/f/e"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/d", &info), 0);
    KCHECK_EQ(info.links, 2);
    KCHECK_EQ(vfs_stat(MOUNT "/f", &info), 0);
    KCHECK_EQ(info.links, 3);
    KCHECK_EQ(vfs_stat(MOUNT "/f/e/a file with a long name, number 042", &info), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/f", MOUNT "/f/e/inside"), -EINVAL);
    KCHECK_EQ(vfs_mkdir(MOUNT "/g"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/d", MOUNT "/g"), 0);     /* over an empty folder */
    KCHECK_EQ(vfs_stat(MOUNT "/g/b.bin", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT, &info), 0);
    KCHECK_EQ(info.links, 5);                       /* lost+found, f, g */

    /* Hard and symbolic links. */
    KCHECK_EQ(vfs_link(MOUNT "/g/b.bin", MOUNT "/hard"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/hard", &info), 0);
    KCHECK_EQ(info.links, 2);
    KCHECK_EQ(vfs_symlink("g/b.bin", MOUNT "/fast"), 0);
    char target[FILE_PATH_MAX];
    memset(target, 'y', 150);
    memcpy(target + 140, "/../g/b.bin", 12);
    KCHECK_EQ(vfs_symlink(target, MOUNT "/slow"), 0);
    char got[FILE_PATH_MAX];
    KCHECK_EQ(vfs_readlink(MOUNT "/slow", got), 151);
    KCHECK_STR_EQ(got, target);
    KCHECK_EQ(read_at(MOUNT "/fast", 0, buf, 10), 3);
    KCHECK_EQ(vfs_lstat(MOUNT "/fast", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    KCHECK_EQ(vfs_unlink(MOUNT "/g/b.bin"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/hard", &info), 0);
    KCHECK_EQ(info.links, 1);

    /* Permissions: chmod, chown, and what an ordinary user may do. */
    KCHECK_EQ(vfs_chmod(MOUNT "/hard", 0600), 0);
    KCHECK_EQ(vfs_chown(MOUNT "/hard", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/hard", &info), 0);
    KCHECK(info.mode == 0600 && info.uid == UID_USER && info.gid == GID_USERS);
    KCHECK_EQ(vfs_chmod(MOUNT "/f", 0777), 0);
    struct cred saved = cred_set_current((struct cred){ UID_USER, GID_USERS, 0 });
    long mine = write_path(MOUNT "/f/mine", "mine", 4);
    long theirs = write_path(MOUNT "/not-mine", "no", 2);
    int chmod_theirs = vfs_chmod(MOUNT "/empty", 0666);
    cred_set_current(saved);
    KCHECK_EQ(mine, 4);
    KCHECK_EQ(theirs, -EACCES);
    KCHECK_EQ(chmod_theirs, -EPERM);
    KCHECK_EQ(vfs_stat(MOUNT "/f/mine", &info), 0);
    KCHECK(info.uid == UID_USER && info.gid == GID_USERS);

    /* Deleted while open: still readable, freed when closed. */
    fill(buf, 200000, 4, 0);
    KCHECK_EQ(write_path(MOUNT "/doomed", buf, 200000), 200000);
    uint64_t before = free_bytes();
    KCHECK_EQ(vfs_open(MOUNT "/doomed", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/doomed"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/doomed", &info), -ENOENT);
    long n = vfs_pread(f, 150000, buf, 1000);
    bool same = matches(buf, 1000, 4, 150000);
    vfs_close(f);
    KCHECK_EQ(n, 1000);
    KCHECK(same);
    KCHECK(free_bytes() >= before + 200000);

    /* rmdir; then everything checks out. */
    KCHECK_EQ(write_path(MOUNT "/g/last", "x", 1), 1);
    KCHECK_EQ(vfs_rmdir(MOUNT "/g"), -ENOTEMPTY);
    KCHECK_EQ(vfs_unlink(MOUNT "/g/b.bin"), -ENOENT);
    KCHECK_EQ(vfs_unlink(MOUNT "/g/last"), 0);
    KCHECK_EQ(vfs_rmdir(MOUNT "/g"), 0);
    KCHECK_EQ(vfs_stat(MOUNT, &info), 0);
    KCHECK_EQ(info.links, 4);
    KCHECK_EQ(problems(MOUNT), 0);
    cmd_fsck(MOUNT);            /* the shell's fsck on ext4: prints "No problems found." */
}

KTEST(ext4_formats_and_writes_every_way)
{
    uint8_t *buf = kmalloc(200000);
    KCHECK(buf != NULL);
    int err = make_disk(24 * MIB, NULL);
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        every_operation(ktest_ctx, buf);
        unmount_it();
    }
    /* Mounted again: as it was left. */
    if (err == 0 && !ktest_ctx->failed) {
        err = mount_it();
        if (err == 0) {
            struct file_info info;
            KCHECK_EQ(vfs_stat(MOUNT "/sparse", &info), 0);
            KCHECK_EQ(info.size, (5ull << 30) + 4);
            KCHECK_EQ(count_dir(MOUNT "/f/e"), 150);
            KCHECK_EQ(read_at(MOUNT "/f/mine", 0, buf, 10), 4);
            KCHECK_EQ(problems(MOUNT), 0);
            unmount_it();
        }
    }
    drop_disk();
    kfree(buf);
    KCHECK_EQ(err, 0);
}

/* ----------------------------------------------------- running out -- */

static void run_out(struct ktest_context *ktest_ctx, uint8_t *buf)
{
    uint64_t at_start = free_bytes();
    /* Space: a write stops short (or -ENOSPC), and nothing breaks. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/filler", FILE_WRITE | FILE_CREATE, &f), 0);
    memset(buf, 0x5A, 65536);
    long n;
    uint64_t total = 0;
    while ((n = vfs_write(f, buf, 65536)) > 0)
        total += (uint64_t)n;
    vfs_close(f);
    KCHECK_EQ(n, -ENOSPC);
    KCHECK(total > 5 * MIB);
    KCHECK_EQ(write_path(MOUNT "/one-more", "x", 1), -ENOSPC);
    KCHECK_EQ(problems(MOUNT), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/filler"), 0);
    KCHECK_EQ(free_bytes(), at_start);
    /* Inodes. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/many"), 0);
    int made = 0, err = 0;
    while (made < 10000) {
        char p[64];
        ksnprintf(p, sizeof p, MOUNT "/many/%d", made);
        if ((err = (int)write_path(p, "", 0)) < 0)
            break;
        made++;
    }
    KCHECK_EQ(err, -ENOSPC);
    KCHECK(made > 1000);
    KCHECK_EQ(vfs_mkdir(MOUNT "/no-room"), -ENOSPC);
    KCHECK_EQ(problems(MOUNT), 0);
    for (int i = 0; i < made; i++) {
        char p[64];
        ksnprintf(p, sizeof p, MOUNT "/many/%d", i);
        KCHECK_EQ(vfs_unlink(p), 0);
    }
    KCHECK_EQ(vfs_rmdir(MOUNT "/many"), 0);
    KCHECK_EQ(free_bytes(), at_start);
    KCHECK_EQ(problems(MOUNT), 0);
}

KTEST(ext4_runs_out_of_space_and_inodes_cleanly)
{
    uint8_t *buf = kmalloc(65536);
    KCHECK(buf != NULL);
    int err = make_disk(8 * MIB, NULL);
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        run_out(ktest_ctx, buf);
        unmount_it();
    }
    drop_disk();
    kfree(buf);
    KCHECK_EQ(err, 0);
}

/* ------------------------------------------------- folder indexes -- */

/* How deep a folder's htree index is (-1: it has none). */
struct depth_query {
    const char *path;
    int depth;
};

static int index_depth_in(struct filesystem *fs, void *arg)
{
    struct depth_query *q = arg;
    struct volume *v = fs->data;
    struct node *n;
    q->depth = -2;
    int err = ext4_walk(v, q->path, &n);
    if (err < 0)
        return err;
    q->depth = -1;
    if (n->flags & FL_INDEX) {
        struct mapping m;
        uint8_t *b = kmalloc(v->block_size);
        if (b != NULL && ext4_map_block(v, n, 0, &m) == 0 && !m.zero &&
            ext4_meta_read(v, m.physical, b) == 0)
            q->depth = b[0x1E];
        kfree(b);
    }
    ext4_node_put(v, n);
    return 0;
}

static int index_depth(const char *path)
{
    struct depth_query q = { path, -2 };
    vfs_with_filesystem(MOUNT, index_depth_in, &q);
    return q.depth;
}

static void big_folder(struct ktest_context *ktest_ctx)
{
    char p[96], q[96];
    struct file_info info;
    KCHECK_EQ(vfs_mkdir(MOUNT "/big"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/other"), 0);
    for (int i = 0; i < 2500; i++) {
        ksnprintf(p, sizeof p, MOUNT "/big/name number %04d of the big folder", i);
        KCHECK_EQ(write_path(p, "x", 1), 1);
        if (i == 5)
            KCHECK_EQ(index_depth("big"), -1);      /* one block: no index yet */
        if (ktest_ctx->failed)
            return;
    }
    KCHECK_EQ(index_depth("big"), 1);               /* 1 KiB blocks: two levels */
    KCHECK_EQ(count_dir(MOUNT "/big"), 2500);
    for (int i = 0; i < 2500; i += 7) {
        ksnprintf(p, sizeof p, MOUNT "/big/name number %04d of the big folder", i);
        KCHECK_EQ(vfs_stat(p, &info), 0);
    }
    KCHECK_EQ(vfs_stat(MOUNT "/big/name number 2500 of the big folder", &info), -ENOENT);
    /* Out, across, in place. */
    for (int i = 0; i < 2500; i += 2) {
        ksnprintf(p, sizeof p, MOUNT "/big/name number %04d of the big folder", i);
        if (i % 4 == 0) {
            KCHECK_EQ(vfs_unlink(p), 0);
        } else {
            ksnprintf(q, sizeof q, MOUNT "/other/moved %04d", i);
            KCHECK_EQ(vfs_rename(p, q), 0);
        }
    }
    for (int i = 0; i < 600; i++) {
        ksnprintf(p, sizeof p, MOUNT "/big/sub %d", i);
        KCHECK_EQ(vfs_mkdir(p), 0);
    }
    KCHECK_EQ(count_dir(MOUNT "/big"), 1250 + 600);
    KCHECK_EQ(count_dir(MOUNT "/other"), 625);
    KCHECK_EQ(index_depth("other"), 0);
    /* An indexed folder moves: its ".." (in the index root) follows. */
    KCHECK_EQ(vfs_rename(MOUNT "/other", MOUNT "/big/sub 9/other"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/big/sub 9", &info), 0);
    KCHECK_EQ(info.links, 3);
    KCHECK_EQ(vfs_stat(MOUNT "/big/sub 9/other/moved 0002", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/big/name number 0001 of the big folder", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/big/name number 0002 of the big folder", &info), -ENOENT);
    KCHECK_EQ(problems(MOUNT), 0);      /* every index walked whole */
}

KTEST(ext4_keeps_folder_indexes)
{
    int err = make_disk(16 * MIB, NULL);
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        big_folder(ktest_ctx);
        unmount_it();
    }
    if (err == 0 && !ktest_ctx->failed) {
        err = mount_it();
        if (err == 0) {
            KCHECK_EQ(count_dir(MOUNT "/big"), 1850);
            KCHECK_EQ(count_dir(MOUNT "/big/sub 9/other"), 625);
            KCHECK_EQ(problems(MOUNT), 0);
            unmount_it();
        }
    }
    drop_disk();
    KCHECK_EQ(err, 0);
}

/* ---------------------------------------------------------- growing -- */

/* A 12 MiB volume at the start of a 72 MiB disk, grown to fill it: its
 * files kept, the new room usable, the driver's check clean. */
KTEST(ext4_grows_a_volume)
{
    int err = make_disk(72 * MIB, NULL);    /* formatted at 72 MiB: done again */
    uint64_t sectors = disk != NULL ? disk->sectors : 0;
    if (err == 0) {
        disk->sectors = 12 * MIB / SECTOR_SIZE;
        err = ext4_format(disk, "KtGrow");
        disk->sectors = sectors;
    }
    static uint8_t data[64 * 1024];
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        for (uint32_t i = 0; i < 8; i++) {
            char path[64];
            ksnprintf(path, sizeof path, MOUNT "/before-%u", i);
            fill(data, sizeof data, i, 0);
            KCHECK_EQ(write_path(path, data, sizeof data), (long)sizeof data);
        }
        unmount_it();
    }
    char why[200] = "";
    if (err == 0) {
        /* Never smaller. */
        KCHECK(ext4_grow(disk, 8 * MIB / SECTOR_SIZE, why, sizeof why) < 0);
        KCHECK(strstr(why, "smaller") != NULL);
        struct ext4_grow_info info;
        KCHECK_EQ(ext4_grow_peek(disk, &info), 0);
        KCHECK_EQ(info.sectors, 12 * MIB / SECTOR_SIZE);
        KCHECK(info.max_sectors >= sectors);
        err = ext4_grow(disk, sectors, why, sizeof why);
        if (err != 0)
            kprintf("grow: %s\n", why);
    }
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        struct fs_info fsi;
        KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
        KCHECK(fsi.total_bytes > 70ull * MIB && fsi.total_bytes <= 72ull * MIB);
        KCHECK_EQ(fsi.read_only, 0);
        for (uint32_t i = 0; i < 8; i++) {
            char path[64];
            ksnprintf(path, sizeof path, MOUNT "/before-%u", i);
            KCHECK_EQ(read_at(path, 0, data, sizeof data), (long)sizeof data);
            KCHECK(matches(data, sizeof data, i, 0));
        }
        /* 40 MiB: more than the old volume held. */
        for (uint32_t i = 0; i < 640; i++) {
            char path[64];
            ksnprintf(path, sizeof path, MOUNT "/after-%u", i);
            fill(data, sizeof data, i + 100, 0);
            if (write_path(path, data, sizeof data) != (long)sizeof data) {
                KCHECK(false);
                break;
            }
        }
        KCHECK_EQ(problems(MOUNT), 0);
        unmount_it();
    }
    drop_disk();
    KCHECK_EQ(err, 0);
}

/* ------------------------------------------ the journal after a crash -- */

/* The disk as it is below the cache: what a crash would leave. */
static uint8_t *snapshot(uint64_t bytes)
{
    uint8_t *image = kmalloc(bytes);
    if (image == NULL)
        return NULL;
    block_sync(disk);
    if (disk->ops->read(disk, 0, bytes / SECTOR_SIZE, image) < 0) {
        kfree(image);
        return NULL;
    }
    return image;
}

/* Where the journal starts (the superblock's copy of its map). */
static uint64_t journal_block(const uint8_t *image)
{
    uint32_t start;
    memcpy(&start, image + 1024 + 0x10C + 12 + 8, 4);
    return start;
}

/* The journal's superblock checksum (jbd2: CRC-32C seeded with ~0 over
 * its 1024 bytes, the checksum field zero; stored big-endian at 0xFC),
 * made right again after a change. */
static void reseal_journal(uint8_t *jsb)
{
    memset(jsb + 0xFC, 0, 4);
    uint32_t c = crc32c_raw(~0u, jsb, 1024);
    jsb[0xFC] = (uint8_t)(c >> 24);
    jsb[0xFD] = (uint8_t)(c >> 16);
    jsb[0xFE] = (uint8_t)(c >> 8);
    jsb[0xFF] = (uint8_t)c;
}

static void journal_cases(struct ktest_context *ktest_ctx, uint8_t *crashed, uint64_t bytes)
{
    struct fs_info fsi;
    char why[120];
    /* As it was: replayed, the file there. */
    KCHECK_EQ(make_disk(bytes, crashed), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_EQ(fsi.read_only, 0);
    uint8_t buf[32];
    KCHECK_EQ(read_at(MOUNT "/kept.txt", 0, buf, sizeof buf), 17);
    KCHECK_EQ(memcmp(buf, "committed, synced", 17), 0);
    KCHECK_EQ(problems(MOUNT), 0);
    unmount_it();
    drop_disk();

    /* A journal with a feature we don't know: read-only, and why. */
    uint64_t j = journal_block(crashed) * 1024;
    crashed[j + 0x28 + 1] |= 0x80;      /* an unknown incompat bit */
    reseal_journal(crashed + j);        /* with a right checksum: only the bit is wrong */
    KCHECK_EQ(make_disk(bytes, crashed), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_EQ(fsi.read_only, 1);
    strlcpy(why, ext4_why_read_only(vfs_mounted_at(MOUNT)), sizeof why);
    unmount_it();
    drop_disk();
    crashed[j + 0x28 + 1] &= (uint8_t)~0x80;
    reseal_journal(crashed + j);
    KCHECK(strstr(why, "features") != NULL);

    /* A damaged journal (its superblock's checksum wrong): the same. */
    crashed[j + 0xFC] ^= 1;
    KCHECK_EQ(make_disk(bytes, crashed), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_EQ(fsi.read_only, 1);
    strlcpy(why, ext4_why_read_only(vfs_mounted_at(MOUNT)), sizeof why);
    unmount_it();
    drop_disk();
    KCHECK(strstr(why, "damaged") != NULL);
}

KTEST(ext4_replays_its_journal_and_refuses_a_damaged_one)
{
    const uint64_t bytes = 8 * MIB;
    uint8_t *crashed = NULL;
    int err = make_disk(bytes, NULL);
    if (err == 0)
        err = mount_it();
    if (err == 0) {
        long n = write_path(MOUNT "/kept.txt", "committed, synced", 17);
        int synced = vfs_sync_path(MOUNT);
        crashed = snapshot(bytes);      /* the power goes now */
        unmount_it();
        KCHECK_EQ(n, 17);
        KCHECK_EQ(synced, 0);
    }
    drop_disk();
    KCHECK_EQ(err, 0);
    KCHECK(crashed != NULL);
    /* It stopped "mounted": needs_recovery is set. */
    uint32_t incompat;
    memcpy(&incompat, crashed + 1024 + 0x60, 4);
    KCHECK(incompat & 0x4);
    journal_cases(ktest_ctx, crashed, bytes);
    if (disk != NULL) {
        unmount_it();
        drop_disk();
    }
    kfree(crashed);
}

/* --------------------------------------------------------- power cuts -- */

/* The RAM disk's writes stop (silently: the driver can't tell) after a
 * budget of sectors - the power going at that moment (test/ktest_disk.h). */
static void wrap_disk(uint64_t limit)
{
    if (powercut_attach(disk) == 0)     /* (out of memory: no cut) */
        powercut_arm(limit);
}

/* Some of everything, synced now and then as the flusher would. */
static void workload(uint8_t *buf)
{
    vfs_mkdir(MOUNT "/w");
    for (int i = 0; i < 30; i++) {
        char p[64];
        ksnprintf(p, sizeof p, MOUNT "/w/file %02d", i);
        fill(buf, 500 + 700 * i, (uint32_t)i, 0);
        write_path(p, buf, 500 + 700 * i);
        if (i % 6 == 5)
            vfs_sync_path(MOUNT);
    }
    struct vfs_file *open_deleted = NULL;
    vfs_open(MOUNT "/w/file 03", FILE_READ, &open_deleted);
    vfs_unlink(MOUNT "/w/file 03");
    vfs_mkdir(MOUNT "/w/sub");
    for (int i = 0; i < 30; i += 3) {
        char a[64], b[64];
        ksnprintf(a, sizeof a, MOUNT "/w/file %02d", i);
        ksnprintf(b, sizeof b, MOUNT "/w/sub/moved %02d", i);
        vfs_rename(a, b);
    }
    vfs_sync_path(MOUNT);
    struct vfs_file *f;
    if (vfs_open(MOUNT "/frag", FILE_WRITE | FILE_CREATE, &f) == 0) {
        for (int i = 0; i < 200; i++) {
            vfs_seek(f, (int64_t)i * 2048, 0);
            vfs_write(f, "piece", 5);
        }
        vfs_truncate(f, 50 * 2048);
        vfs_close(f);
    }
    vfs_link(MOUNT "/frag", MOUNT "/w/frag-again");
    vfs_symlink("../frag", MOUNT "/w/link");
    vfs_sync_path(MOUNT);
    vfs_unlink(MOUNT "/frag");
    vfs_unlink(MOUNT "/w/frag-again");
    for (int i = 1; i < 30; i += 2) {
        char p[64];
        ksnprintf(p, sizeof p, MOUNT "/w/file %02d", i);
        vfs_unlink(p);
    }
    vfs_sync_path(MOUNT);
    if (open_deleted != NULL)
        vfs_close(open_deleted);
}

/* Mount what the cut left: replayed, readable, and clean. */
static void after_cut(struct ktest_context *ktest_ctx, uint8_t *image, uint64_t bytes,
                      uint8_t *buf)
{
    KCHECK_EQ(make_disk(bytes, image), 0);
    KCHECK_EQ(mount_it(), 0);
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_EQ(fsi.read_only, 0);
    KCHECK_EQ(problems(MOUNT), 0);
    /* What is there reads whole. */
    for (int i = 0; i < 30; i++) {
        char p[64];
        ksnprintf(p, sizeof p, MOUNT "/w/file %02d", i);
        long n = read_at(p, 0, buf, 30000);
        if (n == -ENOENT)
            continue;
        KCHECK(n >= 0);
    }
    KCHECK(count_dir(MOUNT "/w") >= 0 || count_dir(MOUNT "/w") == -ENOENT);
    unmount_it();
}

KTEST(ext4_survives_power_cuts)
{
    const uint64_t bytes = 8 * MIB;
    uint8_t *buf = kmalloc(30000);
    uint8_t *base = NULL;
    KCHECK(buf != NULL);
    /* A fresh volume, kept as it is. */
    int err = make_disk(bytes, NULL);
    if (err == 0)
        base = snapshot(bytes);
    /* Its writes counted, whole. */
    if (err == 0 && base != NULL) {
        wrap_disk(UINT64_MAX);
        err = mount_it();
        if (err == 0) {
            workload(buf);
            unmount_it();
        }
    }
    /* Counted before the disk is unwrapped: drop_disk's powercut_detach
     * forgets the wrapper (audit 13's per-disk state), and read after it
     * the count was always 0. */
    uint64_t total = powercut_written();
    drop_disk();
    KCHECK_EQ(err, 0);
    KCHECK(base != NULL && total > 0);
    const int cuts = 24;
    for (int c = 1; c <= cuts && !ktest_ctx->failed; c++) {
        uint64_t cut = total * (uint64_t)c / (cuts + 1);
        KCHECK_EQ(make_disk(bytes, base), 0);
        wrap_disk(cut);
        err = mount_it();
        if (err == 0) {
            workload(buf);
            unmount_it();
        }
        uint8_t *left = snapshot(bytes);
        drop_disk();
        KCHECK(left != NULL);
        after_cut(ktest_ctx, left, bytes, buf);
        if (disk != NULL) {
            unmount_it();
            drop_disk();
        }
        kfree(left);
    }
    kfree(base);
    kfree(buf);
}

/* Files' case-only renames on a volume that tells case apart: with a.txt
 * and A.txt both there, renaming a.txt to "A.txt" (and undoing X.txt back
 * to x.txt when a new x.txt has appeared) must be refused - ext4's rename
 * would replace the other file (user/programs/files/selftest.c,
 * files_selftest_case). */
KTEST(files_app_case_only_rename_on_ext4_replaces_nothing)
{
    int err = make_disk(16 * MIB, NULL);
    if (err == 0)
        err = mount_it();
    KCHECK_EQ(err, 0);
    if (err == 0) {
        struct process *p;
        const char *argv[] = { "files", "--selftest-case", MOUNT };
        int code = -1;
        err = process_spawn("files", argv, 3, NULL, &p);
        KCHECK_EQ(err, 0);
        if (err == 0) {
            process_wait(p, &code, false, WAIT_FOREVER);
            process_release(p);
        }
        KCHECK_EQ(code, 0);
        unmount_it();
    }
    drop_disk();
}

/* ----------------------------- K1001: the in-inode attributes checked -- */

/* An inode of 256 bytes with extra fields of 32: attributes from 160,
 * values counted from 164. "system.data" first, `then` after it. */
static void inline_inode(uint8_t *raw, uint32_t size)
{
    memset(raw, 0, size);
    put16(raw + I_EXTRA_ISIZE, 32);
    put32(raw + 160, XATTR_MAGIC);
    uint32_t p = 164;
    raw[p] = 4;                         /* name length */
    raw[p + 1] = XATTR_INDEX_SYSTEM;
    put16(raw + p + 2, 60);             /* value at 164 + 60 = 224 */
    put32(raw + p + 8, 10);             /* 10 bytes */
    memcpy(raw + p + 16, "data", 4);
    memset(raw + 224, 'D', 10);
}

/*
 * Moving inline data out of an inode took "system.data" out of the
 * attributes kept in it, walking the entries AFTER it unchecked: one near
 * the inode's end with a long name made the moves write ~270 bytes past
 * the inode's buffer (a heap overflow from a hostile disk, review 1 B).
 * Every entry is checked now, and a bad list changes nothing (-EIO).
 */
KTEST(ext4_inline_attribute_removal_checks_every_entry)
{
    struct volume v;
    memset(&v, 0, sizeof v);
    v.inode_size = 256;
    uint8_t *raw = kmalloc(256);
    KCHECK(raw != NULL);
    if (raw == NULL)
        return;
    /* Good: system.data, then "user.x" with a 4-byte value at 240 (after
     * system.data's at 224..236). */
    inline_inode(raw, 256);
    uint32_t q = 164 + 20;
    raw[q] = 1;
    raw[q + 1] = 1;                     /* user. */
    put16(raw + q + 2, 76);
    put32(raw + q + 8, 4);
    raw[q + 16] = 'x';
    memcpy(raw + 164 + 76, "VVVV", 4);
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, true), 0);
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, false), 0);
    /* user.x moved down to where system.data was; its value kept. */
    KCHECK_EQ(raw[164], 1);
    KCHECK_EQ(raw[164 + 16], 'x');
    KCHECK(memcmp(raw + 164 + get16(raw + 164 + 2), "VVVV", 4) == 0);

    /* Hostile: an entry at the inode's last 4 bytes with a 255-byte name. */
    inline_inode(raw, 256);
    q = 184;
    raw[q] = 255;                       /* runs past the end */
    raw[q + 1] = 1;
    put16(raw + q + 2, 0);
    put32(raw + q + 8, 0);
    uint8_t copy[256];
    memcpy(copy, raw, 256);
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, true), -EIO);
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, false), -EIO);
    KCHECK(memcmp(copy, raw, 256) == 0);

    /* Hostile: another entry's value (rounded up to 4) past the end. */
    inline_inode(raw, 256);
    q = 184;
    raw[q] = 1;
    raw[q + 1] = 1;
    put16(raw + q + 2, 90);             /* 164 + 90 = 254: 2 bytes left */
    put32(raw + q + 8, 1);              /* 1 byte, 4 rounded: past 256 */
    raw[q + 16] = 'y';
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, false), -EIO);

    /* Hostile: no end mark inside the inode (entries of 24 bytes fill
     * it to the last byte; their values empty). */
    inline_inode(raw, 256);
    put32(raw + 164 + 8, 0);            /* system.data empty too */
    memset(raw + 184, 0, 72);
    for (q = 184; q + 24 <= 256; q += 24) {
        raw[q] = 8;
        raw[q + 1] = 1;
        memcpy(raw + q + 16, "zzzzzzzz", 8);
    }
    KCHECK_EQ(ext4_inline_attribute_remove(&v, raw, false), -EIO);
    kfree(raw);
}

/* ------------------------------ K1002: the volume's own blocks offered -- */

/*
 * Review 1 D: a block bitmap marking group 0's inode table free (a hostile
 * or damaged stick; the bitmap's checksum isn't what decides) had the
 * allocator hand the inode table out as file data: the volume overwrote
 * its own inodes. The system zone refuses it now: the write fails and the
 * volume goes read-only; the inode table is untouched.
 */
KTEST(ext4_bitmap_offering_metadata_fails_the_volume)
{
    enum { BYTES = 8 * MIB };
    KCHECK_EQ(make_disk(BYTES, NULL), 0);
    /* Edited below the cache: a fresh disk made from the image. */
    uint8_t *image = snapshot(BYTES);
    drop_disk();
    KCHECK(image != NULL);
    if (image == NULL)
        return;
    const uint8_t *sb = image + 1024;
    uint32_t bs = 1024u << get32(sb + SB_LOG_BLOCK_SIZE);
    uint64_t first = get32(sb + SB_FIRST_DATA_BLOCK);
    const uint8_t *gd = image + (first + 1) * bs;
    uint64_t bitmap = get32(gd + GD_BLOCK_BITMAP_LO);
    uint64_t itable = get32(gd + GD_INODE_TABLE_LO);
    KCHECK_EQ(get16(gd + GD_FLAGS) & BG_BLOCK_UNINIT, 0);
    /* The volume is one group. Its bitmap made to say: every block in
     * use but the inode table's first 64 - the only "free" blocks left are
     * the table, wherever the allocator's goal starts. */
    KCHECK(get32(sb + SB_BLOCKS_PER_GROUP) + first >= get32(sb + SB_BLOCKS_LO));
    uint8_t *b = image + bitmap * bs;
    memset(b, 0xFF, bs);
    for (uint64_t x = itable; x < itable + 64; x++)
        b[(x - first) / 8] &= (uint8_t)~(1u << ((x - first) % 8));
    uint8_t *table = kmalloc(bs);
    KCHECK(table != NULL);
    if (table != NULL)
        memcpy(table, image + itable * bs, bs);
    KCHECK_EQ(make_disk(BYTES, image), 0);
    kfree(image);
    KCHECK_EQ(mount_it(), 0);
    static uint8_t data[8192];
    memset(data, 0xA5, sizeof data);
    KCHECK(write_path(MOUNT "/victim.bin", data, sizeof data) < 0);
    KCHECK(write_path(MOUNT "/after.bin", data, 16) < 0);     /* read-only now */
    unmount_it();
    uint8_t *now = snapshot(BYTES);
    KCHECK(now != NULL && table != NULL);
    if (now != NULL && table != NULL)
        KCHECK_EQ(memcmp(now + itable * bs, table, bs), 0);    /* inodes untouched */
    kfree(now);
    kfree(table);
    drop_disk();
}
