/*
 * fat_damage_test.c - FAT32 volumes that are damaged, full, failing or
 * pulled out, and what the driver and its check do with them (G5 part 2:
 * the hardening of src/fs/fat.c).
 *
 *  - a cluster chain that loops (in a file, not at its start, and in a
 *    folder): open refuses it, delete and the check end and say so, the
 *    repair cuts it;
 *  - two files whose chains join (cross-linked): found, the second cut,
 *    the first untouched;
 *  - long names holding unpaired UTF-16 surrogates: listed with U+FFFD,
 *    and found, renamed and deleted by that name;
 *  - the disk full in the middle of growing a file: the write stops where
 *    the room ended, the size says so, nothing is lost or left over, and
 *    the FAT's copies stay alike;
 *  - the second FAT copy refusing a write: the block layer keeps it
 *    (WHEN WRITES FAIL); retried, both copies are alike again; discarded,
 *    the check finds the copies differ and the repair makes them alike;
 *  - the disk pulled out while a thread writes and another reads: errors,
 *    no crash, and the volume can be forgotten once the files are closed;
 *  - a repair asked to stop (the shutdown: review r1 of audit 13) stops
 *    only between folders and in the allocation-table passes, keeps what
 *    it fixed, frees nothing a file owns, and the next repair goes on.
 *
 * The volume is fat_format's own on a 40 MiB RAM disk: 512-byte clusters,
 * so cluster n is sector data_start + n - 2, and two FATs.
 */
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "abi/file.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "test/ktest.h"

#define SECTORS  (40u * 2048)
#define MOUNT    "/tmp/ktfatdmg"

static struct block_device *disk;
static const struct block_ops *ram_driver;  /* the RAM disk's own */

static int setup(void)
{
    disk = ramdisk_create("ktfatdmg", SECTORS);
    if (disk == NULL)
        return -ENOMEM;
    ram_driver = disk->ops;
    disk->ejected = true;                   /* mounted by hand only */
    int err = block_register(disk);
    if (err == 0)
        err = fat_format(disk, "KTDAMAGE");
    if (err == 0)
        err = storage_mount(disk, MOUNT, NULL);
    return err;
}

/* Whatever a test left (it may have stopped at a failed check): its
 * driver back, unmounted, unregistered, freed. */
static void teardown(void)
{
    if (disk == NULL)
        return;
    disk->ops = ram_driver;
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    if (block_unregister(disk) == 0)
        ramdisk_destroy(disk);
    disk = NULL;
}

/* A test on a fresh volume, cleaned up however it ends. */
#define DAMAGE_TEST(name)                                                    \
    static void name##_body(struct ktest_context *ktest_ctx);                \
    KTEST(name)                                                              \
    {                                                                        \
        int err = setup();                                                   \
        if (err == 0)                                                        \
            name##_body(ktest_ctx);                                          \
        teardown();                                                          \
        KCHECK_EQ(err, 0);                                                   \
    }                                                                        \
    static void name##_body(struct ktest_context *ktest_ctx)

static int put(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n != size ? -EIO : 0;
}

static bool holds(const char *path, const void *data, size_t size)
{
    void *got;
    size_t got_size;
    if (vfs_read_whole(path, 1 << 20, &got, &got_size) < 0)
        return false;
    bool same = got_size == size && memcmp(got, data, size) == 0;
    kfree(got);
    return same;
}

/* ----------------------------------------------------- the check -- */

struct check_args {
    bool repair;
    struct fat_check_report report;
};

static int check_fn(struct filesystem *fs, void *arg)
{
    struct check_args *a = arg;
    return fat_check(fs, a->repair, &a->report);
}

/* fat_check on MOUNT: the number of problems, or an error. */
static int problems(bool repair, struct fat_check_report *out)
{
    struct check_args a = { .repair = repair };
    int err = vfs_with_filesystem(MOUNT, check_fn, &a);
    *out = a.report;
    if (err < 0)
        return err;
    kprintf("\n    fat_check%s: %u lost, %u bad chains, %u cross-links, %u wrong sizes, "
            "%u FAT sectors unlike their copy%s", repair ? " (repair)" : "",
            a.report.lost_clusters, a.report.bad_chains, a.report.cross_links,
            a.report.size_mismatches, a.report.fat_copies_differ,
            a.report.free_count_wrong ? ", a wrong free count" : "");
    return (int)(a.report.lost_clusters + a.report.bad_chains + a.report.cross_links +
                 a.report.size_mismatches + a.report.fat_copies_differ +
                 (a.report.free_count_wrong ? 1 : 0));
}

/* --------------------------------------- the unmounted volume, raw -- */

struct raw {
    uint32_t reserved, fat_size, data_start;
};

static int raw_geometry(struct raw *g)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(disk, 0, 1, sector);
    if (err < 0)
        return err;
    if (sector[13] != 1 || sector[16] != 2)
        return -EINVAL;                     /* not 512-byte clusters, 2 FATs */
    g->reserved = (uint32_t)(sector[14] | (sector[15] << 8));
    memcpy(&g->fat_size, sector + 36, 4);
    g->data_start = g->reserved + 2 * g->fat_size;
    return 0;
}

/* The root entry (in the root's first cluster) with this 8.3 name. */
static int raw_find(const struct raw *g, const char name[11], uint32_t *first)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(disk, g->data_start, 1, sector);
    for (uint32_t at = 0; err == 0 && at < SECTOR_SIZE; at += 32) {
        if (memcmp(sector + at, name, 11) != 0)
            continue;
        uint16_t high, low;
        memcpy(&high, sector + at + 20, 2);
        memcpy(&low, sector + at + 26, 2);
        *first = (uint32_t)high << 16 | low;
        return 0;
    }
    return err < 0 ? err : -ENOENT;
}

/* FAT entry `cluster`, in copy `copy` (0 or 1), or in both (copy 2). */
static int raw_fat_set(const struct raw *g, uint32_t cluster, uint32_t value, unsigned copy)
{
    uint8_t sector[SECTOR_SIZE];
    for (uint32_t c = 0; c < 2; c++) {
        if (copy != 2 && c != copy)
            continue;
        uint64_t lba = g->reserved + c * g->fat_size + cluster * 4 / SECTOR_SIZE;
        int err = block_read(disk, lba, 1, sector);
        if (err == 0) {
            memcpy(sector + cluster * 4 % SECTOR_SIZE, &value, 4);
            err = block_write(disk, lba, 1, sector);
        }
        if (err < 0)
            return err;
    }
    return 0;
}

/* The two FATs alike, sector for sector, on the disk? */
static bool fats_alike(const struct raw *g)
{
    uint8_t *a = kmalloc(SECTOR_SIZE), *b = kmalloc(SECTOR_SIZE);
    bool alike = a != NULL && b != NULL;
    for (uint32_t s = 0; alike && s < g->fat_size; s++)
        alike = block_read(disk, g->reserved + s, 1, a) == 0 &&
                block_read(disk, g->reserved + g->fat_size + s, 1, b) == 0 &&
                memcmp(a, b, SECTOR_SIZE) == 0;
    kfree(a);
    kfree(b);
    return alike;
}

/* ------------------------------------------------------------ loops -- */

/*
 * A file's third cluster points back at its second: the loop starts
 * inside the chain, not at its head (fs_test.c's K20 test loops at the
 * head). A folder of two clusters whose second points at its first. Open
 * refuses both (-EIO, at once: the chain is walked once, bounded by the
 * size); listing the folder that holds them ends; deleting the file ends
 * and frees all three clusters (a freed cluster ends the walk); the check
 * ends, reports the folder, and the repair cuts its loop - the folder's
 * first 16 entries readable again.
 */
DAMAGE_TEST(fat_damage_loops_end_every_walk)
{
    static uint8_t data[1536];
    memset(data, 0x4C, sizeof data);
    KCHECK_EQ(put(MOUNT "/LOOP.BIN", data, sizeof data), 0);        /* 3 clusters */
    KCHECK_EQ(vfs_mkdir(MOUNT "/SUB"), 0);
    char path[64];
    for (int i = 0; i < 20; i++) {          /* 22 entries with . and ..: 2 clusters */
        ksnprintf(path, sizeof path, MOUNT "/SUB/F%02d.TXT", i);
        KCHECK_EQ(put(path, "x", 1), 0);
    }
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    struct raw g;
    uint32_t loop, sub;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_find(&g, "LOOP    BIN", &loop), 0);
    KCHECK_EQ(raw_find(&g, "SUB        ", &sub), 0);
    /* Our allocator gives consecutive clusters: loop+2 -> loop+1. The
     * folder's second cluster is the first free one after its files'. */
    KCHECK_EQ(raw_fat_set(&g, loop + 2, loop + 1, 2), 0);
    uint8_t sector[SECTOR_SIZE];
    uint32_t sub_next;
    KCHECK_EQ(block_read(disk, g.reserved + sub * 4 / SECTOR_SIZE, 1, sector), 0);
    memcpy(&sub_next, sector + sub * 4 % SECTOR_SIZE, 4);
    KCHECK(sub_next >= 2 && sub_next < 0x0FFFFFF8);   /* it has a second cluster */
    KCHECK_EQ(raw_fat_set(&g, sub_next, sub, 2), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/LOOP.BIN", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open(MOUNT "/LOOP.BIN", FILE_WRITE, &f), -EIO);
    KCHECK_EQ(vfs_open(MOUNT "/SUB", FILE_READ | FILE_DIRECTORY, &f), -EIO);
    /* A name in the looping folder: the walk ends (-EIO or not found). */
    struct file_info info;
    int err = vfs_stat(MOUNT "/SUB/NOTHERE.TXT", &info);
    KCHECK(err == -EIO || err == -ENOENT);
    /* The root lists, and ends. */
    KCHECK_EQ(vfs_open(MOUNT, FILE_READ | FILE_DIRECTORY, &f), 0);
    struct file_entry e;
    int r, seen = 0;
    while ((r = vfs_readdir(f, &e)) > 0)
        seen++;
    vfs_close(f);
    KCHECK_EQ(r, 0);
    KCHECK_EQ(seen, 2);

    /* The check ends and finds both: the folder's loop as a cross-link
     * (its walk comes back to a cluster it saw), the file's as a chain
     * longer than its size (the walk stops at the size first). */
    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 2);
    KCHECK_EQ(report.cross_links, 1);
    KCHECK_EQ(report.size_mismatches, 1);

    /* Deleting the looping file ends; its three clusters are free. */
    struct fs_info before, after;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/LOOP.BIN"), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK_EQ(after.free_bytes, before.free_bytes + 3 * 512);

    /* The repair ends the folder's chain after its second cluster, where
     * the loop went back: every file in it is there again. */
    KCHECK_EQ(problems(true, &report), 1);
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK(holds(MOUNT "/SUB/F00.TXT", "x", 1));
    KCHECK(holds(MOUNT "/SUB/F19.TXT", "x", 1));
}

/* ------------------------------------------------------ cross-links -- */

/*
 * B's second cluster is made to point at A's second: B's chain joins A's
 * (B's own second and third are now owned by nobody). Both still read (B
 * shows A's bytes from its second cluster on: that is what the disk
 * says). The check finds one cross-link and B's two old clusters lost;
 * the repair cuts B after its first cluster (its size too), frees them, and
 * leaves A whole. Deleting B after the repair doesn't touch A.
 */
DAMAGE_TEST(fat_damage_cross_links_are_found_and_cut)
{
    static uint8_t a[1536], b[1536];
    memset(a, 0xAA, sizeof a);
    memset(b, 0xBB, sizeof b);
    KCHECK_EQ(put(MOUNT "/A.BIN", a, sizeof a), 0);
    KCHECK_EQ(put(MOUNT "/B.BIN", b, sizeof b), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw g;
    uint32_t first_a, first_b;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_find(&g, "A       BIN", &first_a), 0);
    KCHECK_EQ(raw_find(&g, "B       BIN", &first_b), 0);
    KCHECK_EQ(raw_fat_set(&g, first_b, first_a + 1, 2), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    void *got;
    size_t size;
    KCHECK_EQ(vfs_read_whole(MOUNT "/B.BIN", 4096, &got, &size), 0);
    KCHECK_EQ(size, sizeof b);
    KCHECK_EQ(memcmp(got, b, 512), 0);
    KCHECK_EQ(memcmp((uint8_t *)got + 512, a + 512, 1024), 0);
    kfree(got);

    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 3);
    KCHECK_EQ(report.cross_links, 1);
    KCHECK_EQ(report.lost_clusters, 2);
    KCHECK(problems(true, &report) >= 3);      /* and the free count it changed */
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    KCHECK(holds(MOUNT "/B.BIN", b, 512));
    KCHECK_EQ(vfs_unlink(MOUNT "/B.BIN"), 0);
    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    KCHECK_EQ(problems(false, &report), 0);
}

/* ------------------------------------------------ unpaired surrogates -- */

/* Put `unit` at UTF-16 position `index` of the long name whose short
 * alias is `alias`, in the root's first cluster (its LFN entries are just
 * before the short entry, the last piece first). */
static int raw_set_lfn_unit(const struct raw *g, const char alias[11], unsigned index,
                            uint16_t unit)
{
    static const uint8_t offsets[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(disk, g->data_start, 1, sector);
    for (uint32_t at = 0; err == 0 && at < SECTOR_SIZE; at += 32) {
        if (memcmp(sector + at, alias, 11) != 0)
            continue;
        uint32_t piece = index / 13 + 1;    /* LFN order: 1 is just before */
        if (at < piece * 32)
            return -EINVAL;
        uint8_t *lfn = sector + at - piece * 32;
        if (lfn[11] != 0x0F || (lfn[0] & 0x1F) != piece)
            return -EINVAL;
        memcpy(lfn + offsets[index % 13], &unit, 2);
        return block_write(disk, g->data_start, 1, sector);
    }
    return err < 0 ? err : -ENOENT;
}

/*
 * A long name with an unpaired high surrogate (0xD800 with no low one
 * after it) and one with an unpaired low surrogate: such names are not
 * valid UTF-16, and only another system's bug or a hostile disk writes
 * them. Listed with U+FFFD in their place (lib/unicode.c); opened, renamed
 * and deleted by that listed name; the check sees nothing wrong (the
 * name is the file's business, not the volume's).
 */
DAMAGE_TEST(fat_damage_unpaired_surrogates_in_long_names)
{
    KCHECK_EQ(put(MOUNT "/high surrogate.txt", "high", 4), 0);
    KCHECK_EQ(put(MOUNT "/low surrogate.txt", "low", 3), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw g;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_set_lfn_unit(&g, "HIGHSU~1TXT", 4, 0xD800), 0);    /* "high?surrogate" */
    KCHECK_EQ(raw_set_lfn_unit(&g, "LOWSUR~1TXT", 0, 0xDC00), 0);    /* "?ow surrogate" */
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT, FILE_READ | FILE_DIRECTORY, &dir), 0);
    struct file_entry e;
    bool high = false, low = false;
    while (vfs_readdir(dir, &e) > 0) {
        high |= strcmp(e.name, "high\xEF\xBF\xBDsurrogate.txt") == 0;
        low |= strcmp(e.name, "\xEF\xBF\xBDow surrogate.txt") == 0;
    }
    vfs_close(dir);
    KCHECK(high);
    KCHECK(low);
    KCHECK(holds(MOUNT "/high\xEF\xBF\xBDsurrogate.txt", "high", 4));
    KCHECK(holds(MOUNT "/\xEF\xBF\xBDow surrogate.txt", "low", 3));
    KCHECK_EQ(vfs_rename(MOUNT "/high\xEF\xBF\xBDsurrogate.txt", MOUNT "/high.txt"), 0);
    KCHECK(holds(MOUNT "/high.txt", "high", 4));
    KCHECK_EQ(vfs_unlink(MOUNT "/\xEF\xBF\xBDow surrogate.txt"), 0);
    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK_EQ(report.files, 1);
}

/* -------------------------------------------------------- a full disk -- */

/*
 * A file grows (one write, past the end) while only 3 clusters are free:
 * the write stops where the room ended (3 clusters' worth, the return
 * says so), the size is what was written, the old bytes are untouched,
 * nothing is free and nothing lost. After a remount the same, the check
 * finds nothing, and the FAT's two copies are alike.
 */
DAMAGE_TEST(fat_damage_full_disk_while_growing_a_file)
{
    static uint8_t old[700], more[4096];
    memset(old, 0x0D, sizeof old);
    memset(more, 0x1E, sizeof more);
    KCHECK_EQ(put(MOUNT "/GROW.BIN", old, sizeof old), 0);         /* 2 clusters */
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    struct vfs_file *fill, *f;
    KCHECK_EQ(vfs_open(MOUNT "/FILL.BIN", FILE_WRITE | FILE_CREATE, &fill), 0);
    KCHECK_EQ(vfs_truncate(fill, info.free_bytes - 3 * 512), 0);
    vfs_close(fill);

    KCHECK_EQ(vfs_open(MOUNT "/GROW.BIN", FILE_WRITE, &f), 0);
    /* 324 bytes fill the second cluster, then three more clusters. */
    KCHECK_EQ(vfs_pwrite(f, sizeof old, more, sizeof more), 324 + 3 * 512);
    KCHECK_EQ(vfs_pwrite(f, 1024 + 3 * 512, more, 10), -ENOSPC);
    KCHECK_EQ(vfs_file_sync(f), 0);
    vfs_close(f);
    struct file_info fi;
    KCHECK_EQ(vfs_stat(MOUNT "/GROW.BIN", &fi), 0);
    KCHECK_EQ(fi.size, 5 * 512);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    void *got;
    size_t size;
    KCHECK_EQ(vfs_read_whole(MOUNT "/GROW.BIN", 1 << 20, &got, &size), 0);
    KCHECK_EQ(size, 5 * 512);
    KCHECK_EQ(memcmp(got, old, sizeof old), 0);
    KCHECK_EQ(memcmp((uint8_t *)got + sizeof old, more, size - sizeof old), 0);
    kfree(got);
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    KCHECK_EQ(info.free_bytes, 0);
    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw g;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK(fats_alike(&g));
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
}

/* -------------------------------------------- a FAT copy that fails -- */

/* The RAM disk's driver, its writes to [fail_from, fail_to) refused: a
 * request that touches the range writes its sectors outside it and fails
 * (-EIO), as a disk with a few bad sectors does - the cache's clustered
 * writes may join a refused block with good ones. */
static uint64_t fail_from, fail_to;
static uint64_t refused;                    /* writes refused (atomic) */

static int failing_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    uint64_t from = __atomic_load_n(&fail_from, __ATOMIC_RELAXED);
    uint64_t to = __atomic_load_n(&fail_to, __ATOMIC_RELAXED);
    if (lba >= to || lba + count <= from)
        return ram_driver->write(dev, lba, count, buffer);
    const uint8_t *p = buffer;
    int err = 0;
    if (lba < from)
        err = ram_driver->write(dev, lba, (size_t)(from - lba), p);
    if (err == 0 && lba + count > to)
        err = ram_driver->write(dev, to, (size_t)(lba + count - to),
                                p + (to - lba) * SECTOR_SIZE);
    __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
    return -EIO;
}

static struct block_ops failing_ops;

static void fail_writes(uint64_t from, uint64_t to)
{
    if (disk->ops != &failing_ops) {
        failing_ops = *ram_driver;
        failing_ops.write = failing_write;
        disk->ops = &failing_ops;
    }
    __atomic_store_n(&fail_from, from, __ATOMIC_RELAXED);
    __atomic_store_n(&fail_to, to, __ATOMIC_RELAXED);
}

/*
 * The second FAT refuses every write while a file is written. The block
 * layer keeps the refused FAT sectors (dirty, quarantined) and turns the
 * disk read-only; the sync says -EIO. Retried with the disk writing
 * again, every copy is alike and the volume checks clean. A second time
 * the kept writes are discarded instead (`disk discard`): FAT #2 stays
 * old on the disk, the check finds its sectors differ from FAT #1, and the
 * repair writes FAT #1 over it - one table again, the one the files were
 * checked with.
 */
DAMAGE_TEST(fat_damage_failed_fat_copy_writes_are_kept_or_repaired)
{
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw g;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    static uint8_t data[3000];
    memset(data, 0x2F, sizeof data);
    /* 160 KiB first: the files below get clusters whose FAT entries are
     * past the FAT's first sector - which every mount writes to both
     * copies (the "in use" bit) and so would make alike again. */
    uint8_t *big = kzalloc(160 * 1024);
    KCHECK(big != NULL);
    int made = put(MOUNT "/BIG.BIN", big, 160 * 1024);
    kfree(big);
    KCHECK_EQ(made, 0);
    KCHECK_EQ(vfs_sync_path(MOUNT), 0);

    /* Retried. */
    fail_writes(g.reserved + g.fat_size, g.reserved + 2 * g.fat_size);
    KCHECK_EQ(put(MOUNT "/ONE.BIN", data, sizeof data), 0);   /* in the cache */
    KCHECK_EQ(vfs_sync_path(MOUNT), -EIO);
    KCHECK(__atomic_load_n(&refused, __ATOMIC_RELAXED) > 0);
    KCHECK(disk->read_only);
    fail_writes(0, 0);
    KCHECK_EQ(block_retry_failed(disk), 0);
    KCHECK(!disk->read_only);
    KCHECK_EQ(vfs_sync_path(MOUNT), 0);
    KCHECK(fats_alike(&g));
    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 0);

    /* Discarded. */
    fail_writes(g.reserved + g.fat_size, g.reserved + 2 * g.fat_size);
    KCHECK_EQ(put(MOUNT "/TWO.BIN", data, sizeof data), 0);
    KCHECK_EQ(vfs_sync_path(MOUNT), -EIO);
    fail_writes(0, 0);
    KCHECK(block_discard_failed(disk) > 0);
    KCHECK(!fats_alike(&g));
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    /* The disk stays read-only after lost writes until it is plugged in
     * again: a RAM disk can't be, so its state is cleared by hand. */
    KCHECK_EQ(block_unregister(disk), 0);
    disk->write_failed = disk->write_failed_ro = false;
    disk->lost_writes = disk->failed_blocks = 0;
    disk->read_only = false;
    disk->read_only_reason[0] = '\0';
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    /* Once the disk turned read-only every later block stayed in the
     * cache too - TWO.BIN's entry among them - and was discarded with the
     * FAT #2 sectors: its clusters are lost (FAT #1 has them) besides. */
    KCHECK(problems(false, &report) > 0);
    KCHECK(report.fat_copies_differ > 0);
    KCHECK_EQ(report.bad_chains + report.cross_links, 0);
    KCHECK(problems(true, &report) > 0);
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK(holds(MOUNT "/ONE.BIN", data, sizeof data));
    /* TWO.BIN: gone, empty (its entry made, its size never written: the
     * data under it was lost) or whole - never bytes that weren't written. */
    struct file_info info;
    int two = vfs_stat(MOUNT "/TWO.BIN", &info);
    KCHECK(two == -ENOENT || (two == 0 && info.size == 0) ||
           holds(MOUNT "/TWO.BIN", data, sizeof data));
    KCHECK_EQ(vfs_sync_path(MOUNT), 0);
    KCHECK(fats_alike(&g));
}

/* ---------------------------------------------- the disk pulled out -- */

struct io_job {
    const char *path;
    bool write;
    uint32_t calls;                         /* at most this many           */
    int error;                              /* how it ended                 */
    uint32_t done;                          /* calls that worked            */
    uint8_t buffer[4096];
};

static int io_main(void *arg)
{
    struct io_job *j = arg;
    memset(j->buffer, 0x5A, sizeof j->buffer);
    struct vfs_file *f;
    j->error = vfs_open(j->path, j->write ? FILE_WRITE | FILE_CREATE : FILE_READ, &f);
    if (j->error < 0)
        return 0;
    for (uint32_t i = 0; i < j->calls; i++) {
        uint64_t at = j->write ? (uint64_t)(i % 256) * 4096 : (uint64_t)i * 4096;
        long n = j->write ? vfs_pwrite(f, at, j->buffer, 4096)
                          : vfs_pread(f, at, j->buffer, 4096);
        if (n != 4096) {
            j->error = n < 0 ? (int)n : -EIO;
            break;
        }
        if (j->write && i % 16 == 15) {
            int err = vfs_file_sync(f);
            if (err < 0) {
                j->error = err;
                break;
            }
        }
        j->done++;
    }
    vfs_close(f);
    return 0;
}

static int gone_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    (void)dev; (void)lba; (void)count; (void)buffer;
    return -ENODEV;
}

static int gone_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    (void)dev; (void)lba; (void)count; (void)buffer;
    return -ENODEV;
}

#define PULL_READ_MIB 8u

/*
 * A thread writes a file (synced every 16 calls) and another reads an
 * 8 MiB one from a cold cache, 4 KiB at a time, when the disk goes: every
 * command fails from then on and the disk is marked detached, as a USB
 * stick pulled out (usb/msc.c). The writer ends with an error (its next
 * sync can't reach the disk); the reader ends with an error or - if it
 * got to the end on what was cached - having read it all; neither hangs,
 * nothing crashes. With the files closed, storage_forget unmounts and
 * unregisters the disk, as for a stick: its kept writes lost, loudly.
 */
DAMAGE_TEST(fat_damage_disk_pulled_out_during_io)
{
    uint8_t *data = kmalloc(1u << 20);
    KCHECK(data != NULL);
    memset(data, 0x33, 1u << 20);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/READ.BIN", FILE_WRITE | FILE_CREATE, &f), 0);
    for (unsigned i = 0; i < PULL_READ_MIB; i++)
        KCHECK_EQ(vfs_write(f, data, 1u << 20), 1 << 20);
    vfs_close(f);
    kfree(data);
    /* Cold: nothing of the disk in the caches. */
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(block_unregister(disk), 0);
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct io_job *writer = kzalloc(sizeof *writer), *reader = kzalloc(sizeof *reader);
    KCHECK(writer != NULL && reader != NULL);
    writer->path = MOUNT "/WRITE.BIN";
    writer->write = true;
    writer->calls = 200000;                 /* far more than it gets to */
    reader->path = MOUNT "/READ.BIN";
    reader->calls = PULL_READ_MIB * 256;
    struct thread *tw = thread_create("kt fat writer", io_main, writer);
    struct thread *tr = thread_create("kt fat reader", io_main, reader);
    KCHECK(tw != NULL && tr != NULL);
    thread_sleep_ms(30);
    static struct block_ops gone_ops;
    const struct block_ops *own = disk->ops;
    gone_ops = *own;
    gone_ops.read = gone_read;
    gone_ops.write = gone_write;
    disk->detached = true;
    disk->ops = &gone_ops;
    thread_join(tw);
    thread_join(tr);
    kprintf("\n    pulled out: the writer made %u calls (%s), the reader %u of %u (%s)",
            writer->done, error_name(writer->error), reader->done, reader->calls,
            reader->error < 0 ? error_name(reader->error) : "all read");
    KCHECK(writer->error < 0);
    KCHECK(reader->error < 0 || reader->done == reader->calls);
    kfree(writer);
    kfree(reader);
    KCHECK_EQ(storage_forget(disk), 0);
    disk->ops = own;
    vfs_rmdir(MOUNT);
    ramdisk_destroy(disk);
    disk = NULL;
}

/* ---------------------------------------- K1011: the system's reserve -- */

#include "proc/cred.h"
#include "test/ktest_disk.h"

/* Write `name` in 64 KiB pieces as `as` (the file made by root: the
 * volume's owner rules are not what this is about) until the volume says
 * full; bytes written. */
static uint64_t fill_until_full(const char *name, struct cred as)
{
    static uint8_t piece[65536];
    memset(piece, 0x5A, sizeof piece);
    struct vfs_file *f;
    if (vfs_open(name, FILE_WRITE | FILE_CREATE, &f) < 0)
        return 0;
    uint64_t total = 0;
    struct cred old = cred_set_current(as);
    for (;;) {
        long n = vfs_write(f, piece, sizeof piece);
        if (n <= 0)
            break;
        total += (uint64_t)n;
    }
    cred_set_current(old);
    vfs_file_sync(f);
    vfs_close(f);
    return total;
}

/*
 * Audit 9 (K1011): a FAT32 system disk had no space kept back, so one
 * account could fill it and stop the security store, the logs and root's
 * saves. The system disk keeps its last clusters for root and the
 * services: a person's writes stop short of them, root's go on.
 */
KTEST(fat_system_disk_keeps_its_last_clusters_for_root)
{
    struct ktest_volume v;
    KCHECK_EQ(ktest_volume_make(&v, KTEST_FS_FAT32, "ktreserve", 40u * 2048, "/tmp/ktreserve"), 0);
    KCHECK_EQ(ktest_volume_mount(&v), 0);
    struct filesystem *fs = vfs_mounted_at("/tmp/ktreserve");
    KCHECK(fs != NULL && fat_is_fat(fs));
    if (fs == NULL) {
        ktest_volume_drop(&v);
        return;
    }
    fat_reserve_for_system(fs);
    uint32_t reserve = fat_reserved_clusters(fs);
    KCHECK(reserve > 0);
    uint64_t by_person = fill_until_full("/tmp/ktreserve/person.bin",
                                         (struct cred){ 1234, 1234, 0 });
    struct fs_info info;
    KCHECK_EQ(vfs_statfs("/tmp/ktreserve", &info), 0);
    KCHECK(by_person > 0);
    KCHECK(info.free_bytes >= (uint64_t)reserve * info.block_size);
    /* Root (and the services) still save. */
    uint64_t by_root = fill_until_full("/tmp/ktreserve/root.bin", CRED_ROOT);
    KCHECK(by_root >= (uint64_t)(reserve - 1) * info.block_size);
    KCHECK_EQ(vfs_statfs("/tmp/ktreserve", &info), 0);
    KCHECK(info.free_bytes < info.block_size * 2u);
    ktest_volume_unmount(&v);
    ktest_volume_drop(&v);
    vfs_rmdir("/tmp/ktreserve");
}

/* --------------------------- K1007: stale entries past the end marker -- */

/* Names in `dir`, counted; *stale set if one starts with "STALE". */
static int count_names(const char *dir, bool *stale)
{
    struct vfs_file *d;
    *stale = false;
    if (vfs_open(dir, FILE_READ | FILE_DIRECTORY, &d) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(d, &e) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        if (strncmp(e.name, "STALE", 5) == 0 || strncmp(e.name, "stale", 5) == 0)
            *stale = true;
        n++;
    }
    vfs_close(d);
    return n;
}

/*
 * Review 1 E: a folder left by another system with bytes after its end
 * marker (readers stop at the marker, so tools leave them): a new name
 * placed over the marker moved the end, and the stale entry after it came
 * back as a file - perhaps naming another file's clusters. The slot after
 * the new name ends the list now.
 */
KTEST(fat_new_name_over_the_end_marker_keeps_stale_entries_hidden)
{
    struct ktest_volume v;
    KCHECK_EQ(ktest_volume_make(&v, KTEST_FS_FAT32, "ktstale", 40u * 2048, "/tmp/ktstale"), 0);
    KCHECK_EQ(ktest_volume_mount(&v), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktstale/D"), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/ktstale/D/AAAAAAAA.TXT", FILE_WRITE | FILE_CREATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(ktest_volume_unmount(&v), 0);
    /* Find the entry on the disk; put a stale one two slots after it
     * (after the end marker that follows it). */
    uint8_t *sector = kmalloc(512);
    uint64_t at = UINT64_MAX;
    uint32_t offset = 0;
    for (uint64_t lba = 0; sector != NULL && lba < 40u * 2048 && at == UINT64_MAX; lba++) {
        if (v.disk->ops->read(v.disk, lba, 1, sector) < 0)
            break;
        for (uint32_t o = 0; o + 32 <= 512; o += 32)
            if (memcmp(sector + o, "AAAAAAAATXT", 11) == 0) {
                at = lba;
                offset = o;
                break;
            }
    }
    /* Four stale entries from two slots after it on (one slot past the
     * end marker): whether the new name takes one slot or two (a long
     * name), some of them follow it. */
    KCHECK(at != UINT64_MAX && offset + 192 <= 512);
    if (at != UINT64_MAX && offset + 192 <= 512) {
        KCHECK_EQ(sector[offset + 32], 0);              /* the end marker */
        for (unsigned k = 0; k < 4; k++) {
            uint8_t *stale = sector + offset + 64 + 32 * k;
            memcpy(stale, "STALE0  TXT", 11);
            stale[5] = (uint8_t)('0' + k);
            stale[11] = 0x20;
            stale[26] = 3;                              /* cluster 3 */
            stale[28] = 100;
        }
        KCHECK_EQ(v.disk->ops->write(v.disk, at, 1, sector), 0);
    }
    kfree(sector);
    KCHECK_EQ(ktest_volume_reboot(&v), 0);
    KCHECK_EQ(ktest_volume_mount(&v), 0);
    bool stale = false;
    KCHECK_EQ(count_names("/tmp/ktstale/D", &stale), 1);    /* hidden behind the marker */
    KCHECK(!stale);
    KCHECK_EQ(vfs_open("/tmp/ktstale/D/BBBBBBBB.TXT", FILE_WRITE | FILE_CREATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(count_names("/tmp/ktstale/D", &stale), 2);
    KCHECK(!stale);
    ktest_volume_unmount(&v);
    ktest_volume_drop(&v);
    vfs_rmdir("/tmp/ktstale");
}

/* ------------------------------------------- a repair that is stopped -- */

/* The entry `name` in the first cluster of folder `dir_cluster`. */
static int raw_find_in(const struct raw *g, uint32_t dir_cluster, const char name[11],
                       uint32_t *first)
{
    uint8_t sector[SECTOR_SIZE];
    int err = block_read(disk, g->data_start + dir_cluster - 2, 1, sector);
    for (uint32_t at = 0; err == 0 && at < SECTOR_SIZE; at += 32) {
        if (memcmp(sector + at, name, 11) != 0)
            continue;
        uint16_t high, low;
        memcpy(&high, sector + at + 20, 2);
        memcpy(&low, sector + at + 26, 2);
        *first = (uint32_t)high << 16 | low;
        return 0;
    }
    return err < 0 ? err : -ENOENT;
}

static uint32_t stop_at, stop_asks;

static bool stop_on_count(void *unused)
{
    (void)unused;
    return ++stop_asks == stop_at;
}

struct stopped_args {
    struct fat_check_report report;
};

static int stopped_check_fn(struct filesystem *fs, void *arg)
{
    struct stopped_args *a = arg;
    const struct fat_progress progress = { .stop_repair = stop_on_count };
    return fat_check_ex(fs, true, &a->report, &progress);
}

/*
 * Two cross-links: B.BIN runs into A.BIN in the root, D.BIN into C.BIN in
 * SUB. A repair stopped at its first chance changes nothing; at its
 * second (before SUB) the root's cross-link is cut and SUB's is not; and
 * so on, each run from where the last stopped, until one runs to its
 * end. After every stop the files read as they should (A and C whole, B
 * and D their own first cluster), nothing new is wrong, and the lost
 * clusters are freed only by a run that walked the whole tree.
 */
DAMAGE_TEST(fat_damage_repair_stops_between_folders_and_goes_on)
{
    static uint8_t a[1536], b[1536], c[1536], d[1536];
    memset(a, 0xAA, sizeof a);
    memset(b, 0xBB, sizeof b);
    memset(c, 0xCC, sizeof c);
    memset(d, 0xDD, sizeof d);
    KCHECK_EQ(put(MOUNT "/A.BIN", a, sizeof a), 0);
    KCHECK_EQ(put(MOUNT "/B.BIN", b, sizeof b), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/SUB"), 0);
    KCHECK_EQ(put(MOUNT "/SUB/C.BIN", c, sizeof c), 0);
    KCHECK_EQ(put(MOUNT "/SUB/D.BIN", d, sizeof d), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw g;
    uint32_t first_a, first_b, sub, first_c, first_d;
    KCHECK_EQ(raw_geometry(&g), 0);
    KCHECK_EQ(raw_find(&g, "A       BIN", &first_a), 0);
    KCHECK_EQ(raw_find(&g, "B       BIN", &first_b), 0);
    KCHECK_EQ(raw_find(&g, "SUB        ", &sub), 0);
    KCHECK_EQ(raw_find_in(&g, sub, "C       BIN", &first_c), 0);
    KCHECK_EQ(raw_find_in(&g, sub, "D       BIN", &first_d), 0);
    KCHECK_EQ(raw_fat_set(&g, first_b, first_a + 1, 2), 0);
    KCHECK_EQ(raw_fat_set(&g, first_d, first_c + 1, 2), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct fat_check_report report;
    KCHECK_EQ(problems(false, &report), 6);
    KCHECK_EQ(report.cross_links, 2);
    KCHECK_EQ(report.lost_clusters, 4);

    struct stopped_args args;
    int err = -ECANCELED;
    uint32_t stops = 0, last = 6;
    uint32_t cross_after_root = 99, lost_after_root = 99;
    for (stop_at = 1; stop_at < 64 && err == -ECANCELED; stop_at++) {
        stop_asks = 0;
        memset(&args, 0, sizeof args);
        err = vfs_with_filesystem(MOUNT, stopped_check_fn, &args);
        if (err != -ECANCELED)
            break;
        stops++;
        int now = problems(false, &report);
        KCHECK(now >= 0 && (uint32_t)now <= last);      /* nothing new */
        last = (uint32_t)now;
        if (stop_at == 1)
            KCHECK_EQ(now, 6);                          /* nothing changed */
        if (stop_at == 2) {
            cross_after_root = report.cross_links;
            lost_after_root = report.lost_clusters;
        }
        KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
        KCHECK(holds(MOUNT "/SUB/C.BIN", c, sizeof c));
    }
    KCHECK_EQ(err, 0);
    KCHECK(stops >= 3);
    KCHECK_EQ(cross_after_root, 1);                     /* the root's cut, SUB's not */
    KCHECK_EQ(lost_after_root, 4);                      /* nothing freed before the end */
    KCHECK_EQ(problems(false, &report), 0);
    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    KCHECK(holds(MOUNT "/B.BIN", b, 512));
    KCHECK(holds(MOUNT "/SUB/C.BIN", c, sizeof c));
    KCHECK(holds(MOUNT "/SUB/D.BIN", d, 512));
}
