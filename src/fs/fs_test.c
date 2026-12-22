/*
 * fs_test.c - tests for the VFS, ramfs and the FAT32 driver.
 *
 * The FAT tests format a RAM disk, mount it under /tmp and use it through
 * the VFS exactly as programs do; then they look at the raw sectors to
 * check what Windows would see (clean flag, FAT entries), and damage the
 * volume on purpose to check fsck.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "mm/kheap.h"
#include "abi/volume.h"
#include "proc/syscall_volume.h"

/* ------------------------------------------------------------------ VFS -- */

static bool normalizes_to(const char *path, const char *expected)
{
    char out[FILE_PATH_MAX];
    return vfs_normalize(path, out) == 0 && strcmp(out, expected) == 0;
}

KTEST(vfs_normalizes_paths)
{
    KCHECK(normalizes_to("/", "/"));
    KCHECK(normalizes_to("//disk///a/", "/disk/a"));
    KCHECK(normalizes_to("/disk/./a/../b", "/disk/b"));
    KCHECK(normalizes_to("/../..", "/"));
    KCHECK(normalizes_to("/a/b/../../..", "/"));
    KCHECK(normalizes_to("/a/.../b", "/a/.../b"));      /* "..." is a name */
    char out[FILE_PATH_MAX];
    KCHECK_EQ(vfs_normalize("relative", out), -EINVAL);
    KCHECK_EQ(vfs_normalize(NULL, out), -EINVAL);

    /* Too long: one name over the limit, and a path over the limit. */
    char *long_path = kmalloc(2 * FILE_PATH_MAX);
    KCHECK(long_path != NULL);
    long_path[0] = '/';
    memset(long_path + 1, 'x', FILE_NAME_MAX);
    long_path[FILE_NAME_MAX + 1] = '\0';
    KCHECK_EQ(vfs_normalize(long_path, out), -ENAMETOOLONG);
    for (int i = 0; i < 2 * FILE_PATH_MAX - 1; i++)
        long_path[i] = i % 4 == 0 ? '/' : 'y';
    long_path[2 * FILE_PATH_MAX - 1] = '\0';
    KCHECK_EQ(vfs_normalize(long_path, out), -ENAMETOOLONG);
    kfree(long_path);

    KCHECK_EQ(vfs_join("/disk/docs", "../a.txt", out), 0);
    KCHECK_STR_EQ(out, "/disk/a.txt");
    KCHECK_EQ(vfs_join("/disk", "/tmp/x", out), 0);
    KCHECK_STR_EQ(out, "/tmp/x");
    KCHECK_EQ(vfs_join("/", "", out), -EINVAL);
}

/* Write a whole small file. */
static int put_file(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

KTEST(ramfs_files_and_directories)
{
    KCHECK_EQ(vfs_mkdir("/tmp/kt"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/kt"), -EEXIST);
    KCHECK_EQ(put_file("/tmp/kt/a", "abc", 3), 0);

    /* A hole: write at 10000; bytes 3..9999 read as zeros. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/kt/a", FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_seek(f, 10000, SEEK_SET), 10000);
    KCHECK_EQ(vfs_write(f, "Z", 1), 1);
    uint8_t buffer[64];
    KCHECK_EQ(vfs_pread(f, 5000, buffer, sizeof buffer), sizeof buffer);
    for (size_t i = 0; i < sizeof buffer; i++)
        KCHECK_EQ(buffer[i], 0);
    KCHECK_EQ(vfs_pread(f, 9999, buffer, 10), 2);
    KCHECK_EQ(buffer[1], 'Z');
    /* Shrinking then growing again shows zeros, not the old data. */
    KCHECK_EQ(vfs_truncate(f, 1), 0);
    KCHECK_EQ(vfs_truncate(f, 3), 0);
    KCHECK_EQ(vfs_pread(f, 0, buffer, 10), 3);
    KCHECK_EQ(buffer[0], 'a');
    KCHECK_EQ(buffer[1], 0);
    KCHECK_EQ(vfs_unlink("/tmp/kt/a"), -EBUSY);          /* still open */
    KCHECK_EQ(vfs_rename("/tmp/kt/a", "/tmp/kt/b"), -EBUSY);
    vfs_close(f);

    KCHECK_EQ(vfs_rename("/tmp/kt/a", "/tmp/kt/b"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/kt/b", &info), 0);
    KCHECK_EQ(info.size, 3);
    KCHECK_EQ(vfs_stat("/tmp/kt/a", &info), -ENOENT);
    KCHECK_EQ(vfs_rmdir("/tmp/kt"), -ENOTEMPTY);
    KCHECK_EQ(vfs_rename("/tmp/kt", "/tmp/kt/inside"), -EINVAL);
    KCHECK_EQ(vfs_unlink("/tmp/kt/b"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kt"), 0);
}

KTEST(vfs_mount_rules)
{
    KCHECK_EQ(vfs_mkdir("/tmp/mnt"), 0);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    KCHECK_EQ(vfs_mount("/tmp/mnt", fs), 0);
    KCHECK(vfs_mounted_at("/tmp/mnt/") == fs);
    KCHECK_EQ(put_file("/tmp/mnt/x", "x", 1), 0);
    /* Across filesystems: no rename. Mount points can't be removed. */
    KCHECK_EQ(vfs_rename("/tmp/mnt/x", "/tmp/x"), -EXDEV);
    KCHECK_EQ(vfs_rmdir("/tmp/mnt"), -EBUSY);
    KCHECK_EQ(vfs_rename("/tmp/mnt", "/tmp/elsewhere"), -EBUSY);
    struct filesystem *other = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK_EQ(vfs_mount("/tmp/mnt", other), -EBUSY);     /* already used */
    KCHECK_EQ(vfs_mount("/tmp/nothing", other), -ENOENT);
    KCHECK_EQ(vfs_mount("/tmp/mnt/x", other), -ENOTDIR);
    other->ops->unmount(other);
    kfree(other);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/mnt/x", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_unmount("/tmp/mnt"), -EBUSY);          /* a file is open */
    vfs_close(f);
    KCHECK_EQ(vfs_unmount("/tmp/mnt"), 0);
    KCHECK(vfs_mounted_at("/tmp/mnt") == NULL);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/mnt/x", &info), -ENOENT);
    KCHECK_EQ(vfs_unmount("/tmp/mnt"), -EINVAL);
    KCHECK_EQ(vfs_unmount("/"), -EBUSY);
    KCHECK_EQ(vfs_rmdir("/tmp/mnt"), 0);
}

KTEST(bootfs_is_read_only)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat("/bin/hello", &info), 0);
    KCHECK(info.size > 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/bin/hello", FILE_WRITE, &f), -EROFS);
    KCHECK_EQ(vfs_unlink("/bin/hello"), -EROFS);
    KCHECK_EQ(vfs_open("/bin/hello", FILE_READ, &f), 0);
    uint8_t magic[4];
    KCHECK_EQ(vfs_read(f, magic, 4), 4);
    KCHECK_EQ(memcmp(magic, "\x7f" "ELF", 4), 0);
    vfs_close(f);
}

/* ------------------------------------------------------------------ FAT -- */

#define FAT_DISK_SECTORS  (40u * 2048)                   /* 40 MiB */
#define MOUNT             "/tmp/ktfat"

static struct block_device *fat_disk;

/* Format a fresh RAM disk and mount it at MOUNT. */
static int fat_setup(void)
{
    fat_disk = ramdisk_create("ktfat", FAT_DISK_SECTORS);
    if (fat_disk == NULL)
        return -ENOMEM;
    int err = block_register(fat_disk);
    if (err == 0)
        err = fat_format(fat_disk, "KTEST");
    if (err == 0)
        err = storage_mount(fat_disk, MOUNT, NULL);
    return err;
}

static void fat_teardown(void)
{
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    block_unregister(fat_disk);
    ramdisk_destroy(fat_disk);
    fat_disk = NULL;
}

struct check_args {
    bool repair;
    struct fat_check_report report;
};

static int check_fn(struct filesystem *fs, void *arg)
{
    struct check_args *a = arg;
    return fat_check(fs, a->repair, &a->report);
}

static int fat_problems(bool repair, struct fat_check_report *out)
{
    struct check_args a = { .repair = repair };
    int err = vfs_with_filesystem(MOUNT, check_fn, &a);
    *out = a.report;
    if (err < 0)
        return err;
    return (int)(a.report.lost_clusters + a.report.bad_chains + a.report.cross_links +
                 a.report.size_mismatches);
}

static uint8_t file_byte(uint32_t i) { return (uint8_t)(i * 13 + (i >> 11)); }

KTEST(fat_format_checks_the_size)
{
    struct block_device *tiny = ramdisk_create("kttiny", 20 * 2048);
    KCHECK(tiny != NULL);
    KCHECK_EQ(block_register(tiny), 0);
    KCHECK_EQ(fat_format(tiny, NULL), -ENOSPC);          /* too small for FAT32 */
    KCHECK(!fat_probe(tiny));
    block_unregister(tiny);
    ramdisk_destroy(tiny);
}

KTEST(fat_files_names_and_directories)
{
    KCHECK_EQ(fat_setup(), 0);
    struct fs_info before;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_STR_EQ(before.type, "fat32");
    KCHECK_STR_EQ(before.label, "KTEST");
    KCHECK_EQ(before.block_size, 512);                   /* 40 MiB: 512 B clusters */

    /* Short name in lower case (stored as 8.3 with case flags), long names,
     * a name with non-ASCII characters (UTF-8 to UTF-16 and back). */
    KCHECK_EQ(put_file(MOUNT "/readme.txt", "short", 5), 0);
    KCHECK_EQ(put_file(MOUNT "/A long name with spaces.text", "long", 4), 0);
    KCHECK_EQ(put_file(MOUNT "/Long File Name 2.txt", "2", 1), 0);
    KCHECK_EQ(put_file(MOUNT "/Long File Name 3.txt", "3", 1), 0);
    KCHECK_EQ(put_file(MOUNT "/caf\xc3\xa9 \xe2\x82\xac.txt", "euro", 4), 0);

    /* Found by any case, and by the generated 8.3 aliases. */
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/README.TXT", &info), 0);
    KCHECK_EQ(info.size, 5);
    KCHECK_EQ(vfs_stat(MOUNT "/LONGFI~1.TXT", &info), 0);
    KCHECK_EQ(info.size, 1);
    KCHECK_EQ(vfs_stat(MOUNT "/longfi~2.txt", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/LONGFI~3.TXT", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(MOUNT "/CAF__~1.TXT", &info), 0);   /* non-ASCII -> '_' */
    KCHECK_EQ(info.size, 4);

    /* Names that FAT can't hold are refused, not mangled. */
    KCHECK_EQ(put_file(MOUNT "/a:b", "x", 1), -EINVAL);
    KCHECK_EQ(put_file(MOUNT "/trailing.", "x", 1), -EINVAL);
    KCHECK_EQ(put_file(MOUNT "/bad\xff", "x", 1), -EINVAL);

    /* The listing shows the real names. */
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT, FILE_READ | FILE_DIRECTORY, &dir), 0);
    struct file_entry *e = kmalloc(sizeof *e);
    KCHECK(e != NULL);
    int count = 0, euro = 0, readme = 0;
    while (vfs_readdir(dir, e) == 1) {
        count++;
        euro += strcmp(e->name, "caf\xc3\xa9 \xe2\x82\xac.txt") == 0;
        readme += strcmp(e->name, "readme.txt") == 0;
    }
    vfs_close(dir);
    kfree(e);
    KCHECK_EQ(count, 5);
    KCHECK_EQ(euro, 1);
    KCHECK_EQ(readme, 1);

    /* Directories, moving between them (".." must follow), renaming. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/one"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/one/two"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/ONE"), -EEXIST);
    KCHECK_EQ(vfs_rename(MOUNT "/readme.txt", MOUNT "/one/two/Read Me.txt"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/one/two", MOUNT "/two"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/two/read me.txt", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/two/../one", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    KCHECK_EQ(vfs_rename(MOUNT "/two/Read Me.txt", MOUNT "/two/READ ME.TXT"), 0);
    /* Into itself, disguised by case: the VFS can't see it, FAT must. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/two/sub"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/TWO/sub/two"), -EINVAL);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/TWO/x"), -EINVAL);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two/sub"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/LONGFI~1.TXT"), -EEXIST);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two"), -ENOTEMPTY);
    KCHECK_EQ(vfs_unlink(MOUNT "/two"), -EISDIR);

    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 0);
    KCHECK_EQ(report.directories, 3);
    KCHECK_EQ(report.files, 5);

    /* Delete everything: all the space must come back. */
    KCHECK_EQ(vfs_unlink(MOUNT "/two/READ ME.TXT"), 0);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two"), 0);
    KCHECK_EQ(vfs_rmdir(MOUNT "/one"), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/A long name with spaces.text"), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/LONGFI~1.TXT"), 0);     /* by its alias */
    KCHECK_EQ(vfs_unlink(MOUNT "/Long File Name 3.txt"), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/caf\xc3\xa9 \xe2\x82\xac.txt"), 0);
    struct fs_info after;
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK_EQ(after.free_bytes, before.free_bytes);
    KCHECK_EQ(fat_problems(false, &report), 0);
    fat_teardown();
}

KTEST(fat_big_file_survives_remount)
{
    KCHECK_EQ(fat_setup(), 0);
    enum { SIZE = 300000 };
    uint8_t *data = kmalloc(SIZE);
    KCHECK(data != NULL);
    for (uint32_t i = 0; i < SIZE; i++)
        data[i] = file_byte(i);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/big.bin", FILE_WRITE | FILE_CREATE, &f), 0);
    /* Unaligned pieces, to cross sector and cluster boundaries. */
    for (uint32_t done = 0; done < SIZE;) {
        uint32_t piece = SIZE - done < 7777 ? SIZE - done : 7777;
        KCHECK_EQ(vfs_write(f, data + done, piece), piece);
        done += piece;
    }
    vfs_close(f);

    /* While mounted, the volume is marked "in use" (FAT[1] bit 27 clear). */
    uint8_t sector[SECTOR_SIZE];
    KCHECK_EQ(block_read(fat_disk, 32, 1, sector), 0);  /* first FAT sector */
    uint32_t fat1;
    memcpy(&fat1, sector + 4, 4);
    KCHECK_EQ(fat1 & 0x08000000, 0);

    /* Unmount (marks it clean), mount again: the data must still be there. */
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(block_read(fat_disk, 32, 1, sector), 0);
    memcpy(&fat1, sector + 4, 4);
    KCHECK_EQ(fat1 & 0x08000000, 0x08000000);
    KCHECK(fat_probe(fat_disk));
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    memset(data, 0, SIZE);
    KCHECK_EQ(vfs_open(MOUNT "/BIG.BIN", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_read(f, data, SIZE), SIZE);
    KCHECK_EQ(vfs_read(f, data, 1), 0);
    vfs_close(f);
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < SIZE; i++)
        wrong += data[i] != file_byte(i);
    KCHECK_EQ(wrong, 0);
    kfree(data);

    /* Truncating frees the clusters. */
    struct fs_info a, b;
    KCHECK_EQ(vfs_statfs(MOUNT, &a), 0);
    KCHECK_EQ(vfs_open(MOUNT "/big.bin", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 1000), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_statfs(MOUNT, &b), 0);
    KCHECK_EQ(b.free_bytes - a.free_bytes, (SIZE / 512 + 1 - 2) * 512);
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 0);
    fat_teardown();
}

KTEST(fat_disk_full_is_handled)
{
    KCHECK_EQ(fat_setup(), 0);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    /* Grow a file far beyond the free space: it gets what there is. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/full", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, info.free_bytes + (1u << 20)), -ENOSPC);
    struct file_info fi;
    KCHECK_EQ(vfs_fstat(f, &fi), 0);
    KCHECK_EQ(fi.size, info.free_bytes);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_END), (int64_t)info.free_bytes);
    KCHECK_EQ(vfs_write(f, "x", 1), -ENOSPC);            /* no room at the end... */
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_write(f, "x", 1), 1);                  /* ...but overwriting works */
    KCHECK_EQ(vfs_mkdir(MOUNT "/no-room"), -ENOSPC);
    vfs_close(f);
    struct fs_info full;
    KCHECK_EQ(vfs_statfs(MOUNT, &full), 0);
    KCHECK_EQ(full.free_bytes, 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/full"), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &full), 0);
    KCHECK_EQ(full.free_bytes, info.free_bytes);
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 0);
    fat_teardown();
}

KTEST(fat_fsck_finds_and_repairs_damage)
{
    KCHECK_EQ(fat_setup(), 0);
    KCHECK_EQ(put_file(MOUNT "/keep.txt", "keep me", 7), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    /* Damage it like a crash would: mark cluster 5000 used in both FATs
     * (a "lost" cluster), and leave the volume marked dirty. */
    uint8_t sector[SECTOR_SIZE];
    uint32_t fat_size;
    KCHECK_EQ(block_read(fat_disk, 0, 1, sector), 0);
    memcpy(&fat_size, sector + 36, 4);
    for (uint32_t copy = 0; copy < 2; copy++) {
        uint64_t lba = 32 + copy * fat_size + 5000 * 4 / SECTOR_SIZE;
        KCHECK_EQ(block_read(fat_disk, lba, 1, sector), 0);
        uint32_t eoc = 0x0FFFFFFF;
        memcpy(sector + (5000 * 4) % SECTOR_SIZE, &eoc, 4);
        KCHECK_EQ(block_write(fat_disk, lba, 1, sector), 0);
        lba = 32 + copy * fat_size;
        KCHECK_EQ(block_read(fat_disk, lba, 1, sector), 0);
        sector[7] &= (uint8_t)~0x08;                    /* clear "clean" */
        KCHECK_EQ(block_write(fat_disk, lba, 1, sector), 0);
    }

    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 1);
    KCHECK_EQ(report.lost_clusters, 1);
    KCHECK(report.was_dirty);
    /* Repair refuses while a file is open. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/keep.txt", FILE_READ, &f), 0);
    KCHECK_EQ(fat_problems(true, &report), -EBUSY);
    vfs_close(f);
    KCHECK_EQ(fat_problems(true, &report), 1);
    KCHECK(report.repaired >= 1);
    KCHECK_EQ(fat_problems(false, &report), 0);
    char text[8] = { 0 };
    KCHECK_EQ(vfs_open(MOUNT "/keep.txt", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_read(f, text, 7), 7);
    vfs_close(f);
    KCHECK_STR_EQ(text, "keep me");

    /* A file whose size claims more than its chain holds: found, then cut. */
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(block_read(fat_disk, 0, 1, sector), 0);
    uint32_t reserved = (uint32_t)(sector[14] | (sector[15] << 8));
    uint64_t root = reserved + 2ull * fat_size;          /* cluster 2 */
    KCHECK_EQ(block_read(fat_disk, root, 1, sector), 0);
    /* The first entry is the label, then keep.txt (8.3, no long name). */
    KCHECK_EQ(memcmp(sector + 32, "KEEP    TXT", 11), 0);
    uint32_t wrong_size = 100000;
    memcpy(sector + 32 + 28, &wrong_size, 4);
    KCHECK_EQ(block_write(fat_disk, root, 1, sector), 0);
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    KCHECK_EQ(fat_problems(false, &report), 1);
    KCHECK_EQ(report.size_mismatches, 1);
    KCHECK_EQ(fat_problems(true, &report), 1);
    KCHECK_EQ(fat_problems(false, &report), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/keep.txt", &info), 0);
    KCHECK_EQ(info.size, 512);                           /* one cluster's worth */
    fat_teardown();
}

/* --------------------------------------- raw access to the test volume -- */

/* Where things are on the (unmounted) test volume: our own format, with
 * 512-byte clusters, so cluster n is sector data_start + n - 2. */
struct raw_fat {
    uint32_t reserved, fat_size, data_start;
};

static int raw_geometry(struct raw_fat *g)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(fat_disk, 0, 1, sector);
    if (err < 0)
        return err;
    if (sector[13] != 1)
        return -EINVAL;                                 /* not 512-byte clusters */
    g->reserved = (uint32_t)(sector[14] | (sector[15] << 8));
    memcpy(&g->fat_size, sector + 36, 4);
    g->data_start = g->reserved + 2 * g->fat_size;
    return 0;
}

/* The first cluster of the root entry with this 8.3 name (the root's
 * first cluster holds the first 16 entries: enough for these tests). */
static int raw_first_cluster(const struct raw_fat *g, const char name[11], uint32_t *first)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(fat_disk, g->data_start, 1, sector);
    if (err < 0)
        return err;
    for (uint32_t at = 0; at < SECTOR_SIZE; at += 32) {
        if (memcmp(sector + at, name, 11) == 0) {
            uint16_t high, low;
            memcpy(&high, sector + at + 20, 2);
            memcpy(&low, sector + at + 26, 2);
            *first = (uint32_t)high << 16 | low;
            return 0;
        }
    }
    return -ENOENT;
}

/* Set the size in the root entry with this 8.3 name. */
static int raw_set_size(const struct raw_fat *g, const char name[11], uint32_t size)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(fat_disk, g->data_start, 1, sector);
    for (uint32_t at = 0; err == 0 && at < SECTOR_SIZE; at += 32)
        if (memcmp(sector + at, name, 11) == 0) {
            memcpy(sector + at + 28, &size, 4);
            return block_write(fat_disk, g->data_start, 1, sector);
        }
    return err < 0 ? err : -ENOENT;
}

/* FAT entry `cluster` = value, in both FAT copies. */
static int raw_fat_set(const struct raw_fat *g, uint32_t cluster, uint32_t value)
{
    uint8_t sector[SECTOR_SIZE];
    for (uint32_t copy = 0; copy < 2; copy++) {
        uint64_t lba = g->reserved + copy * g->fat_size + cluster * 4 / SECTOR_SIZE;
        int err = block_read(fat_disk, lba, 1, sector);
        if (err == 0) {
            memcpy(sector + cluster * 4 % SECTOR_SIZE, &value, 4);
            err = block_write(fat_disk, lba, 1, sector);
        }
        if (err < 0)
            return err;
    }
    return 0;
}

/* A copy of the root entry `from` (8.3) under the name `to`, in the root's
 * first free slot - a second name for the same clusters, as a rename cut
 * between its two steps leaves (fat_rename). */
static int raw_twin(const struct raw_fat *g, const char from[11], const char to[11])
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(fat_disk, g->data_start, 1, sector);
    if (err < 0)
        return err;
    int source = -1, free_slot = -1;
    for (int at = 0; at < SECTOR_SIZE; at += 32) {
        if (memcmp(sector + at, from, 11) == 0)
            source = at;
        if (sector[at] == 0 && free_slot < 0)
            free_slot = at;
    }
    if (source < 0 || free_slot < 0 || free_slot + 32 >= SECTOR_SIZE)
        return -ENOENT;
    memcpy(sector + free_slot, sector + source, 32);
    memcpy(sector + free_slot, to, 11);
    return block_write(fat_disk, g->data_start, 1, sector);
}

/*
 * The check's repair of a cross link from an entry's first cluster (K430
 * review): a second FILE entry whose chain starts at the same cluster as
 * one found before is a cut rename's leftover name and goes; a file whose
 * first cluster a damaged directory chain ran into keeps its name, made
 * empty (the clusters are the directory's now) - a damaged folder never
 * takes a file's name away.
 */
KTEST(fat_fsck_takes_a_cut_renames_name_but_not_a_files_a_chain_ran_into)
{
    KCHECK_EQ(fat_setup(), 0);
    static uint8_t data[1536];
    memset(data, 0x5A, sizeof data);
    KCHECK_EQ(vfs_mkdir(MOUNT "/DIR"), 0);
    memset(data, 0, sizeof data);       /* read as a folder: an end at once */
    KCHECK_EQ(put_file(MOUNT "/FILE.BIN", data, 1500), 0);          /* 3 clusters */
    memset(data, 0x5A, sizeof data);
    KCHECK_EQ(put_file(MOUNT "/A.BIN", data, 1000), 0);             /* 2 clusters */
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    struct raw_fat g;
    uint32_t dir, file;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_first_cluster(&g, "DIR        ", &dir), 0);
    KCHECK_EQ(raw_first_cluster(&g, "FILE    BIN", &file), 0);
    /* The folder's one-cluster chain runs on into FILE.BIN's first. */
    KCHECK_EQ(raw_fat_set(&g, dir, file), 0);
    /* A.BIN under a second name, B.BIN, after it in the folder. */
    KCHECK_EQ(raw_twin(&g, "A       BIN", "B       BIN"), 0);

    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 2);
    KCHECK_EQ(report.cross_links, 2);
    KCHECK_EQ(fat_problems(true, &report), 2);
    KCHECK_EQ(fat_problems(false, &report), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/FILE.BIN", &info), 0);   /* kept, emptied */
    KCHECK_EQ(info.size, 0);
    KCHECK_EQ(vfs_stat(MOUNT "/B.BIN", &info), -ENOENT); /* the cut rename's */
    KCHECK_EQ(vfs_stat(MOUNT "/A.BIN", &info), 0);
    KCHECK_EQ(info.size, 1000);
    static uint8_t back[1000];
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/A.BIN", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_read(f, back, sizeof back), (long)sizeof back);
    vfs_close(f);
    KCHECK_EQ(memcmp(back, data, sizeof back), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/DIR", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    fat_teardown();
}

/*
 * K20: a cluster chain that loops, or is longer than its file, is refused
 * when the file is opened - once, with a walk bounded by the file's size
 * (a directory's by the largest a directory may be) - instead of being
 * walked again on every read, bounded only by the volume's size. The
 * entry is still listed, and a damaged file can be replaced (opened to
 * be emptied: its clusters are all freed, the loop ends the walk).
 */
KTEST(fat_refuses_looping_and_overlong_chains_at_open)
{
    KCHECK_EQ(fat_setup(), 0);
    static uint8_t data[1536];
    memset(data, 0x6C, sizeof data);
    KCHECK_EQ(put_file(MOUNT "/LOOP.BIN", data, sizeof data), 0);   /* 3 clusters */
    KCHECK_EQ(put_file(MOUNT "/LONG.TXT", data, 600), 0);           /* 2 clusters */
    KCHECK_EQ(put_file(MOUNT "/GOOD.TXT", data, 700), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/SUB"), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    struct raw_fat g;
    uint32_t loop, longer, sub;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_first_cluster(&g, "LOOP    BIN", &loop), 0);
    KCHECK_EQ(raw_first_cluster(&g, "LONG    TXT", &longer), 0);
    KCHECK_EQ(raw_first_cluster(&g, "SUB        ", &sub), 0);
    /* Our allocator gives a new file consecutive clusters. Third -> first. */
    KCHECK_EQ(raw_fat_set(&g, loop + 2, loop), 0);
    /* 2 clusters for a file that says 100 bytes: one too many. */
    KCHECK_EQ(raw_set_size(&g, "LONG    TXT", 100), 0);
    /* A directory whose only cluster points back at itself. */
    KCHECK_EQ(raw_fat_set(&g, sub, sub), 0);
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/LOOP.BIN", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open(MOUNT "/LONG.TXT", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open(MOUNT "/SUB", FILE_READ, &f), -EIO);
    /* Healthy files are not affected. */
    KCHECK_EQ(vfs_open(MOUNT "/GOOD.TXT", FILE_READ, &f), 0);
    uint8_t back[700];
    KCHECK_EQ(vfs_read(f, back, sizeof back), 700);
    vfs_close(f);
    KCHECK_EQ(memcmp(back, data, sizeof back), 0);
    /* Still listed. */
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/LOOP.BIN", &info), 0);
    KCHECK_EQ(info.size, sizeof data);

    /* Replacing the looping file frees all three clusters. */
    struct fs_info before, after;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_EQ(put_file(MOUNT "/LOOP.BIN", "fine", 4), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK_EQ(after.free_bytes, before.free_bytes + 2 * 512);   /* 3 freed, 1 taken */

    /* fsck finds the other two and cuts them back to what is valid. */
    struct fat_check_report report;
    KCHECK(fat_problems(false, &report) >= 2);
    KCHECK(fat_problems(true, &report) >= 2);
    KCHECK_EQ(fat_problems(false, &report), 0);
    KCHECK_EQ(vfs_open(MOUNT "/LONG.TXT", FILE_READ, &f), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_open(MOUNT "/SUB", FILE_READ, &f), 0);
    vfs_close(f);
    fat_teardown();
}

/*
 * K70: a write that fails must not leave a cluster allocated in no file.
 * The volume is filled to its last cluster; a write that runs out of room
 * keeps what it wrote (and its entry says so); one that finds no room
 * takes nothing; and one that gets a file's first cluster but can't
 * write it (the disk refuses writes, so the entry can't be written
 * either) gives the cluster back. After a remount the free space still
 * adds up, and fsck finds nothing lost.
 */
KTEST(fat_failed_write_leaves_no_cluster_behind)
{
    KCHECK_EQ(fat_setup(), 0);
    struct fs_info info, now;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    KCHECK_EQ(info.block_size, 512);
    struct vfs_file *fill, *f;
    KCHECK_EQ(vfs_open(MOUNT "/fill", FILE_WRITE | FILE_CREATE, &fill), 0);
    KCHECK_EQ(vfs_truncate(fill, info.free_bytes - 512), 0);    /* one cluster left */

    /* Out of room part-way: the last cluster is used, and kept. */
    static uint8_t data[2000];
    memset(data, 0x70, sizeof data);
    KCHECK_EQ(vfs_open(MOUNT "/part", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, data, sizeof data), 512);
    struct file_info fi;
    KCHECK_EQ(vfs_fstat(f, &fi), 0);
    KCHECK_EQ(fi.size, 512);
    vfs_close(f);
    KCHECK_EQ(vfs_statfs(MOUNT, &now), 0);
    KCHECK_EQ(now.free_bytes, 0);

    /* No room at all: nothing is taken. */
    KCHECK_EQ(vfs_open(MOUNT "/none", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, data, 10), -ENOSPC);
    vfs_close(f);

    /* One cluster free again (and everything on the disk, so the FAT
     * sector the allocator will use is clean in memory). Then the disk
     * refuses all writes: the new file's first cluster is taken in the
     * FAT in memory, but neither its data nor its entry can be written. */
    KCHECK_EQ(vfs_truncate(fill, info.free_bytes - 1024), 0);
    vfs_close(fill);
    KCHECK_EQ(vfs_open(MOUNT "/refused", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_sync_all(), 0);
    fat_disk->read_only = true;
    long result = vfs_write(f, data, 100);
    fat_disk->read_only = false;
    KCHECK(result < 0);
    KCHECK_EQ(vfs_fstat(f, &fi), 0);
    KCHECK_EQ(fi.size, 0);
    vfs_close(f);
    KCHECK_EQ(vfs_statfs(MOUNT, &now), 0);
    KCHECK_EQ(now.free_bytes, 512);                     /* given back */

    /* Unmounted and mounted again: the same, and nothing lost. */
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &now), 0);
    KCHECK_EQ(now.free_bytes, 512);
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 0);
    KCHECK_EQ(report.lost_clusters, 0);
    KCHECK(!report.free_count_wrong);
    KCHECK_EQ(report.free_clusters, 1);
    KCHECK_EQ(vfs_stat(MOUNT "/refused", &fi), 0);
    KCHECK_EQ(fi.size, 0);
    KCHECK_EQ(vfs_stat(MOUNT "/part", &fi), 0);
    KCHECK_EQ(fi.size, 512);
    fat_teardown();
}

/* The FSInfo sector of the test volume, as the disk holds it. */
static bool raw_fsinfo(uint8_t *sector, uint32_t *at)
{
    uint8_t boot[512];
    if (block_read_device(fat_disk, 0, 1, boot) < 0)
        return false;
    *at = (uint32_t)boot[48] | (uint32_t)boot[49] << 8;
    return *at != 0 && block_read_device(fat_disk, *at, 1, sector) == 0;
}

static uint32_t le32_at(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A wrong free count in FSInfo: a check (fsck without repair) reports it
 * and changes nothing - FSInfo's bytes are the same after a sync and an
 * unmount; a repair corrects it, and FSInfo on the disk says so. */
KTEST(fat_check_only_leaves_fsinfo_alone_and_repair_saves_it)
{
    KCHECK_EQ(fat_setup(), 0);
    KCHECK_EQ(put_file(MOUNT "/a.txt", "some data", 9), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    uint8_t sector[512], again[512];
    uint32_t at;
    KCHECK(raw_fsinfo(sector, &at));
    uint32_t right = le32_at(sector + 488);
    uint32_t wrong = right - 7;
    sector[488] = (uint8_t)wrong;
    sector[489] = (uint8_t)(wrong >> 8);
    sector[490] = (uint8_t)(wrong >> 16);
    sector[491] = (uint8_t)(wrong >> 24);
    KCHECK_EQ(block_write(fat_disk, at, 1, sector), 0);
    KCHECK_EQ(block_sync(fat_disk), 0);
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);    /* clean: FSInfo trusted */

    /* Check only: found, reported, nothing written. */
    struct fat_check_report report;
    KCHECK_EQ(fat_problems(false, &report), 0);
    KCHECK(report.free_count_wrong);
    KCHECK(!report.free_count_saved);
    KCHECK_EQ(report.free_clusters, right);
    KCHECK_EQ(vfs_sync_all(), 0);
    KCHECK(raw_fsinfo(again, &at));
    KCHECK_EQ(memcmp(sector, again, 512), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK(raw_fsinfo(again, &at));
    KCHECK_EQ(memcmp(sector, again, 512), 0);

    /* Repair: corrected, synced, on the disk. */
    KCHECK_EQ(storage_mount(fat_disk, MOUNT, NULL), 0);
    KCHECK_EQ(fat_problems(true, &report), 0);
    KCHECK(report.free_count_wrong);
    KCHECK(report.free_count_saved);
    KCHECK(raw_fsinfo(again, &at));
    KCHECK_EQ(le32_at(again + 488), right);
    KCHECK_EQ(fat_problems(false, &report), 0);
    KCHECK(!report.free_count_wrong);
    fat_teardown();
}

/* run-tests.sh attaches a SATA disk prepared on the host with mkfs.fat:
 * a FAT32 partition labelled HOSTFAT, holding HELLO.TXT. If it is there,
 * it must have been mounted at /disk during boot, and be readable. (Run
 * without that disk, there is nothing to check.) */
KTEST(host_made_fat_volume_is_readable)
{
    struct fs_info info;
    if (vfs_mounted_at("/disk") == NULL || vfs_statfs("/disk", &info) < 0 ||
        strcmp(info.label, "HOSTFAT") != 0)
        return;
    void *data;
    size_t size;
    /* It became the system disk at boot: its loose files moved into
     * root's home. */
    struct file_info moved;
    KCHECK_EQ(vfs_stat("/disk/hello.txt", &moved), -ENOENT);
    KCHECK_EQ(vfs_read_whole("/disk/Kovalen/Home/root/hello.txt", 4096, &data, &size), 0);
    KCHECK_EQ(size, 20);
    KCHECK_EQ(memcmp(data, "hello from the host\n", 20), 0);
    kfree(data);
    /* Write something the host checks after the run (fsck.fat, mtype). */
    /* -EEXIST only on a repeated pass (make test-one REPEAT=N): the disk
     * image is fresh at every boot, so only an earlier pass made it. */
    static unsigned passes;
    int made = vfs_mkdir("/disk/From Kovalen");
    KCHECK(made == 0 || (made == -EEXIST && passes > 0));
    passes++;
    static const char text[] = "written by the Kovalen kernel tests\n";
    KCHECK_EQ(put_file("/disk/From Kovalen/Test Result.txt", text, sizeof text - 1), 0);
    KCHECK_EQ(vfs_sync_all(), 0);
}

/* ---------------------------------------------------------------- eject -- */

/* A RAM disk named like a USB drive ("usb..."), so it counts as removable. */
KTEST(an_ejected_drive_stays_unmounted_until_mounted_again)
{
    struct block_device *disk = ramdisk_create("usbkt", FAT_DISK_SECTORS);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(fat_format(disk, "EJECTME"), 0);
    char path[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount(disk, NULL, path), 0);       /* at /diskN */

    /* Only a disk's own mount point can be ejected. */
    KCHECK_EQ(storage_eject("/tmp", false), -EINVAL);
    KCHECK_EQ(storage_eject("/", true), -EINVAL);

    /* A file open there: busy, and still mounted. */
    char file[FILE_PATH_MAX];
    ksnprintf(file, sizeof file, "%s/open.txt", path);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(file, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(storage_eject(path, true), -EBUSY);
    vfs_close(f);

    /* Ejected: gone from the tree, and plugging something in (automount)
     * doesn't bring it back. */
    KCHECK_EQ(storage_eject(path, true), 0);
    KCHECK(disk->ejected);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_point(disk, where), -ENOENT);
    storage_hotplug();
    KCHECK_EQ(storage_mount_point(disk, where), -ENOENT);

    /* The list shows it: FAT32, removable, ejected, not mounted. */
    static struct volume_device list[64];       /* the test sticks alone are a dozen */
    size_t n = storage_list(list, 64);
    bool seen = false;
    for (size_t i = 0; i < n && i < 64; i++) {
        if (strcmp(list[i].name, "usbkt") != 0)
            continue;
        seen = true;
        KCHECK_EQ(strcmp(list[i].kind, "FAT32"), 0);
        KCHECK_EQ(list[i].flags & (VOLUME_MOUNTED | VOLUME_REMOVABLE | VOLUME_EJECTED),
                  VOLUME_REMOVABLE | VOLUME_EJECTED);
        KCHECK_EQ(list[i].path[0], '\0');
        KCHECK(list[i].bytes == (uint64_t)FAT_DISK_SECTORS * 512u);
    }
    KCHECK(seen);
    KCHECK(storage_list(NULL, 0) == n);

    /* Mounted again by name: no longer ejected; the file is still there. */
    KCHECK_EQ(storage_mount_named("no-such-disk", false, where), -ENODEV);
    KCHECK_EQ(storage_mount_named("usbkt", true, where), 0);
    KCHECK(!disk->ejected);
    KCHECK_EQ(storage_mount_named("usbkt", true, where), -EBUSY);
    ksnprintf(file, sizeof file, "%s/open.txt", where);
    struct file_info info;
    KCHECK_EQ(vfs_stat(file, &info), 0);

    KCHECK_EQ(storage_unmount(where), 0);

    /* An ordinary user (who may not write to /) ejects and mounts their
     * USB drive: the kernel makes and removes the /diskN folder itself,
     * as root, and nothing is left behind. */
    struct cred old = cred_set_current(CRED_USER);
    KCHECK_EQ(storage_mount_named("usbkt", true, where), 0);
    struct file_info at;
    KCHECK_EQ(vfs_stat(where, &at), 0);
    KCHECK_EQ(at.uid, UID_ROOT);
    KCHECK_EQ(storage_eject(where, true), 0);
    KCHECK_EQ(vfs_stat(where, &at), -ENOENT);
    KCHECK_EQ(cred_current().uid, UID_USER);           /* rights given back */
    cred_set_current(old);

    KCHECK_EQ(block_unregister(disk), 0);
    ramdisk_destroy(disk);
}

/* The computer's own disks are root's to eject. */
KTEST(only_root_ejects_a_fixed_disk)
{
    KCHECK_EQ(fat_setup(), 0);
    KCHECK_EQ(storage_eject(MOUNT, true), -EPERM);          /* "ktfat": not USB */
    KCHECK(!fat_disk->ejected);
    KCHECK_EQ(storage_mount_named("ktfat", true, NULL), -EPERM);
    struct cred root = { 0, 0, 0 };
    KCHECK_EQ(volume_rights(&root), VOLUME_RIGHTS_ALL);
    /* Nobody is logged in during the tests: anyone, removable drives only. */
    struct cred someone = { 1234, 1234, 0 };
    KCHECK_EQ(volume_rights(&someone), VOLUME_RIGHTS_REMOVABLE);
    fat_teardown();
}
