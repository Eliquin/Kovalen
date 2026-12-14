/*
 * exfat_damage_test.c - exFAT volumes that are damaged, full or pulled
 * out, and what the driver and exfat_fsck do with them (G5 part 2: the
 * hardening of src/fs/exfat.c). The volumes are made by hand on RAM disks
 * (ktest_make_exfat, 4 KiB clusters), as in exfat_test.c.
 *
 *  - a cluster chain that loops: open refuses it, delete ends and frees
 *    what the file had, the check ends and says so, the repair cuts it;
 *  - the allocation bitmap saying a file's clusters are free: what the
 *    driver trusts (exfat.c "WHAT IS TRUSTED"), what the check says, and
 *    the repair marking them used again;
 *  - damaged entry sets - a wrong SetChecksum, a SecondaryCount that runs
 *    into the next set, a name entry missing: the listing skips them and
 *    goes on, the check names them and refuses to repair what it doesn't
 *    understand, writing nothing;
 *  - names holding unpaired UTF-16 surrogates: listed with U+FFFD, and
 *    found, renamed and deleted by that listed name (fixed in G5: the
 *    lookup compared the raw units, so such a file was listed but could
 *    never be opened or deleted);
 *  - the disk full in the middle of growing a file;
 *  - the disk pulled out while a thread writes and another reads.
 */
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/exfat.h"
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
#include "test/ktest_disk.h"

#define MOUNT "/tmp/ktexdmg"

static struct block_device *disk;
static const struct block_ops *ram_driver;  /* the RAM disk's own */
static struct ktest_exfat_layout geometry;

static int setup(uint64_t sectors)
{
    disk = ramdisk_create("ktexdmg", sectors);
    if (disk == NULL)
        return -ENOMEM;
    ram_driver = disk->ops;
    disk->ejected = true;                   /* mounted by hand only */
    int err = ktest_make_exfat(disk, 12, "KTEXDMG", &geometry);
    if (err == 0)
        err = block_register(disk);
    if (err == 0)
        err = storage_mount(disk, MOUNT, NULL);
    return err;
}

/* Whatever a test left (it may have stopped at a failed check). */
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

/* A test on a fresh volume of `sectors`, cleaned up however it ends. */
#define DAMAGE_TEST(name, sectors)                                           \
    static void name##_body(struct ktest_context *ktest_ctx);                \
    KTEST(name)                                                              \
    {                                                                        \
        int err = setup(sectors);                                            \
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

/* The names in a folder, joined with '|' (for the checks below). */
static int listing(const char *path, char *out, size_t size)
{
    struct vfs_file *dir;
    int err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0)
        return err;
    out[0] = '\0';
    struct file_entry e;
    int r;
    while ((r = vfs_readdir(dir, &e)) > 0) {
        size_t at = strlen(out);
        ksnprintf(out + at, size - at, "%s%s", at ? "|" : "", e.name);
    }
    vfs_close(dir);
    return r;
}

/* exfat_fsck of the unmounted volume (with `repair`: then repaired). */
static int fsck(bool repair, struct exfat_fsck_report *r)
{
    return exfat_fsck_device(disk, repair, r, NULL, NULL);
}

/* ------------------------------------------------ the raw volume -- */

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint16_t set_sum(const uint8_t *set, size_t entries)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < entries * 32; i++)
        if (i != 2 && i != 3)
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    return sum;
}

/* NameHash over the up-cased units (ASCII letters only: what the tests'
 * names need; anything else is its own upper case, as in the test's
 * upcase table for these units). */
static uint16_t hash_of(const uint16_t *name, size_t units)
{
    uint16_t hash = 0;
    for (size_t i = 0; i < units; i++) {
        uint16_t c = name[i] >= 'a' && name[i] <= 'z' ? (uint16_t)(name[i] - 32) : name[i];
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (c & 0xFF));
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (c >> 8));
    }
    return hash;
}

/* The root cluster, read and written whole. */
static uint8_t root[4096];

static int root_load(void)
{
    return block_read(disk, ktest_exfat_cluster_lba(&geometry, geometry.root_cluster), 8, root);
}

static int root_store(void)
{
    int err = block_write(disk, ktest_exfat_cluster_lba(&geometry, geometry.root_cluster), 8,
                          root);
    return err < 0 ? err : block_sync(disk);
}

/* The offset in `root` of the set of file `name` (ASCII), or -1. */
static int set_at(const char *name)
{
    size_t length = strlen(name);
    for (uint32_t at = 0; at + 96 <= sizeof root && root[at] != 0; at += 32) {
        if (root[at] != 0x85 || root[at + 32] != 0xC0 || root[at + 32 + 3] != length)
            continue;
        bool same = true;
        for (size_t i = 0; same && i < length; i++)
            same = rd16(root + at + 64 + 2 + (i % 15) * 2 + (i / 15) * 32) == (uint8_t)name[i];
        if (same)
            return (int)at;
    }
    return -1;
}

static void set_resum(int at)
{
    le16(root + at + 2, set_sum(root + at, 1u + root[at + 1]));
}

static uint32_t set_first_cluster(int at)
{
    return rd32(root + at + 32 + 20);
}

static int raw_fat_set(uint32_t cluster, uint32_t value)
{
    uint8_t sector[512];
    uint64_t lba = geometry.fat_sector + cluster / 128;
    int err = block_read(disk, lba, 1, sector);
    if (err == 0) {
        le32(sector + (cluster % 128) * 4, value);
        err = block_write(disk, lba, 1, sector);
    }
    return err < 0 ? err : block_sync(disk);
}

static int raw_bitmap_set(uint32_t cluster, bool used)
{
    uint8_t sector[512];
    uint64_t lba = ktest_exfat_cluster_lba(&geometry, geometry.bitmap_cluster) +
                   (cluster - 2) / 8 / 512;
    int err = block_read(disk, lba, 1, sector);
    if (err == 0) {
        uint8_t bit = (uint8_t)(1u << ((cluster - 2) % 8));
        uint8_t *byte = &sector[((cluster - 2) / 8) % 512];
        *byte = used ? (uint8_t)(*byte | bit) : (uint8_t)(*byte & ~bit);
        err = block_write(disk, lba, 1, sector);
    }
    return err < 0 ? err : block_sync(disk);
}

/* ------------------------------------------------------------ loops -- */

/*
 * Two files of three clusters each are made chains (NoFatChain cleared)
 * whose third cluster points back at the second. Open refuses them at
 * once (check_chain_length: bounded by the size); the listing ends;
 * deleting one ends and frees its three clusters (extent_release walks no
 * more than the file had); the check ends and reports the other; the
 * repair ends its chain after its third cluster - the data whole again.
 */
DAMAGE_TEST(exfat_damage_loops_end_every_walk, 8 * 2048)
{
    static uint8_t data[3 * 4096];
    memset(data, 0x6C, sizeof data);
    KCHECK_EQ(put(MOUNT "/LOOP1.BIN", data, sizeof data), 0);
    KCHECK_EQ(put(MOUNT "/LOOP2.BIN", data, sizeof data), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(root_load(), 0);
    const char *names[2] = { "LOOP1.BIN", "LOOP2.BIN" };
    for (int i = 0; i < 2; i++) {
        int at = set_at(names[i]);
        KCHECK(at >= 0);
        uint32_t c = set_first_cluster(at);
        KCHECK(root[at + 32 + 1] & 0x02);                 /* NoFatChain */
        root[at + 32 + 1] &= (uint8_t)~0x02;
        set_resum(at);
        KCHECK_EQ(raw_fat_set(c, c + 1), 0);
        KCHECK_EQ(raw_fat_set(c + 1, c + 2), 0);
        KCHECK_EQ(raw_fat_set(c + 2, c + 1), 0);
    }
    KCHECK_EQ(root_store(), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/LOOP1.BIN", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open(MOUNT "/LOOP2.BIN", FILE_WRITE, &f), -EIO);
    char names_seen[128];
    KCHECK_EQ(listing(MOUNT, names_seen, sizeof names_seen), 0);
    KCHECK_STR_EQ(names_seen, "LOOP1.BIN|LOOP2.BIN");
    struct fs_info before, after;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/LOOP1.BIN"), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK_EQ(after.free_bytes, before.free_bytes + 3 * 4096);
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    struct exfat_fsck_report r;
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(r.bad_chains + r.cross_links, 1);
    KCHECK_EQ(fsck(true, &r), 0);
    KCHECK_STR_EQ(r.refused, "");
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK(holds(MOUNT "/LOOP2.BIN", data, sizeof data));
}

/* -------------------------------------------- the bitmap disagrees -- */

/*
 * A file's two clusters are marked free in the allocation bitmap, on a
 * volume marked clean. The driver mounts it read-write and trusts the
 * bitmap (exfat.c "WHAT IS TRUSTED": the file still reads, from its
 * entry and chain; new space would be taken from what the bitmap calls
 * free). The check reports the two clusters as used but free; the repair
 * marks them used, and a file written after it gets other clusters: the
 * first stays whole.
 */
DAMAGE_TEST(exfat_damage_bitmap_says_a_file_is_free, 8 * 2048)
{
    static uint8_t a[2 * 4096], b[3 * 4096];
    memset(a, 0xAA, sizeof a);
    memset(b, 0xBB, sizeof b);
    KCHECK_EQ(put(MOUNT "/A.BIN", a, sizeof a), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(root_load(), 0);
    int at = set_at("A.BIN");
    KCHECK(at >= 0);
    uint32_t first = set_first_cluster(at);
    KCHECK_EQ(raw_bitmap_set(first, false), 0);
    KCHECK_EQ(raw_bitmap_set(first + 1, false), 0);

    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct exfat_fsck_report r;
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(r.used_but_free, 2);
    KCHECK_EQ(exfat_fsck_problems(&r), 2);
    KCHECK_EQ(fsck(true, &r), 0);
    KCHECK_STR_EQ(r.refused, "");
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK_EQ(put(MOUNT "/B.BIN", b, sizeof b), 0);
    KCHECK(holds(MOUNT "/A.BIN", a, sizeof a));
    KCHECK(holds(MOUNT "/B.BIN", b, sizeof b));
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
}

/* ------------------------------------------- damaged entry sets -- */

/*
 * Five files: A's SetChecksum is wrong; B's SecondaryCount says 3 (it has
 * 2) with a checksum that fits, so its set runs into C's file entry; D's
 * name entry is marked deleted (checksum made to fit); K is sane. The
 * listing skips A and D (a set that doesn't add up, as Windows does),
 * shows B - which swallowed C's file entry, so C is not listed - and K,
 * which reads whole. The check ends, counts A's checksum, B and D as sets
 * it doesn't understand and C's two orphaned entries as strays; the
 * repair refuses (it won't touch what it doesn't understand), says why,
 * and writes nothing: a second check finds the same.
 */
DAMAGE_TEST(exfat_damage_entry_sets_are_skipped_and_reported, 8 * 2048)
{
    const char *names[5] = { "A.TXT", "B.TXT", "C.TXT", "D.TXT", "K.TXT" };
    for (int i = 0; i < 5; i++) {
        char path[32];
        ksnprintf(path, sizeof path, MOUNT "/%s", names[i]);
        KCHECK_EQ(put(path, names[i], 5), 0);
    }
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(root_load(), 0);
    int a = set_at("A.TXT"), b = set_at("B.TXT"), c = set_at("C.TXT"), d = set_at("D.TXT");
    KCHECK(a >= 0 && b >= 0 && c >= 0 && d >= 0);
    KCHECK_EQ(c, b + 3 * 32);                   /* C's set right after B's */
    root[a + 2] ^= 0x5A;
    root[b + 1] = 3;
    set_resum(b);
    root[d + 64] = 0x41;                        /* the name entry, not in use */
    set_resum(d);
    KCHECK_EQ(root_store(), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    char seen[128];
    KCHECK_EQ(listing(MOUNT, seen, sizeof seen), 0);
    KCHECK_STR_EQ(seen, "B.TXT|K.TXT");
    KCHECK(holds(MOUNT "/K.TXT", "K.TXT", 5));
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/A.TXT", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(MOUNT "/D.TXT", &info), -ENOENT);
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    struct exfat_fsck_report r, again;
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(r.bad_checksums, 1);
    KCHECK_EQ(r.not_understood, 2);
    KCHECK_EQ(r.stray_entries, 2);
    KCHECK_EQ(fsck(true, &again), 0);
    KCHECK(again.refused[0] != '\0');
    KCHECK_EQ(again.repaired, 0);
    KCHECK_EQ(fsck(false, &again), 0);
    KCHECK_EQ(exfat_fsck_problems(&again), exfat_fsck_problems(&r));
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
}

/* ------------------------------------------------ unpaired surrogates -- */

/* Put `unit` at position `index` of root file `name`'s name, with the
 * name hash and checksum made to fit (as another system would write it). */
static int raw_name_unit(const char *name, unsigned index, uint16_t unit)
{
    int at = set_at(name);
    if (at < 0)
        return -ENOENT;
    size_t units = root[at + 32 + 3];
    uint16_t text[32];
    if (units > 30 || index >= units)
        return -EINVAL;
    le16(root + at + 64 + 2 + (index % 15) * 2 + (index / 15) * 32, unit);
    for (size_t i = 0; i < units; i++)
        text[i] = rd16(root + at + 64 + 2 + (i % 15) * 2 + (i / 15) * 32);
    le16(root + at + 32 + 4, hash_of(text, units));
    set_resum(at);
    return 0;
}

DAMAGE_TEST(exfat_damage_unpaired_surrogates_in_names, 8 * 2048)
{
    KCHECK_EQ(put(MOUNT "/high surrogate.txt", "high", 4), 0);
    KCHECK_EQ(put(MOUNT "/low surrogate.txt", "low", 3), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(root_load(), 0);
    KCHECK_EQ(raw_name_unit("high surrogate.txt", 4, 0xD800), 0);
    KCHECK_EQ(raw_name_unit("low surrogate.txt", 0, 0xDC00), 0);
    KCHECK_EQ(root_store(), 0);
    struct exfat_fsck_report r;
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    char seen[128];
    KCHECK_EQ(listing(MOUNT, seen, sizeof seen), 0);
    KCHECK_STR_EQ(seen, "high\xEF\xBF\xBDsurrogate.txt|\xEF\xBF\xBDow surrogate.txt");
    KCHECK(holds(MOUNT "/high\xEF\xBF\xBDsurrogate.txt", "high", 4));
    KCHECK(holds(MOUNT "/\xEF\xBF\xBDow surrogate.txt", "low", 3));
    KCHECK_EQ(vfs_rename(MOUNT "/high\xEF\xBF\xBDsurrogate.txt", MOUNT "/high.txt"), 0);
    KCHECK(holds(MOUNT "/high.txt", "high", 4));
    KCHECK_EQ(vfs_unlink(MOUNT "/\xEF\xBF\xBDow surrogate.txt"), 0);
    KCHECK_EQ(listing(MOUNT, seen, sizeof seen), 0);
    KCHECK_STR_EQ(seen, "high.txt");
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
}

/* -------------------------------------------------------- a full disk -- */

/*
 * A file grows (one write past its end) while only 3 clusters are free:
 * the write stops where the room ended and says so, the size is what was
 * written, the old bytes are untouched; the next write gets -ENOSPC. After
 * a remount the same, and the check finds nothing.
 */
DAMAGE_TEST(exfat_damage_full_disk_while_growing_a_file, 8 * 2048)
{
    static uint8_t old[5000], more[6 * 4096];
    memset(old, 0x0D, sizeof old);
    memset(more, 0x1E, sizeof more);
    KCHECK_EQ(put(MOUNT "/GROW.BIN", old, sizeof old), 0);         /* 2 clusters */
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    struct vfs_file *fill, *f;
    KCHECK_EQ(vfs_open(MOUNT "/FILL.BIN", FILE_WRITE | FILE_CREATE, &fill), 0);
    KCHECK_EQ(vfs_truncate(fill, info.free_bytes - 3 * 4096), 0);
    vfs_close(fill);
    KCHECK_EQ(vfs_open(MOUNT "/GROW.BIN", FILE_WRITE, &f), 0);
    long n = vfs_pwrite(f, sizeof old, more, sizeof more);
    KCHECK_EQ(n, 5 * 4096 - sizeof old);
    KCHECK_EQ(vfs_pwrite(f, 5 * 4096, more, 10), -ENOSPC);
    KCHECK_EQ(vfs_file_sync(f), 0);
    vfs_close(f);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct exfat_fsck_report r;
    KCHECK_EQ(fsck(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    void *got;
    size_t size;
    KCHECK_EQ(vfs_read_whole(MOUNT "/GROW.BIN", 1 << 20, &got, &size), 0);
    KCHECK_EQ(size, 5 * 4096);
    KCHECK_EQ(memcmp(got, old, sizeof old), 0);
    KCHECK_EQ(memcmp((uint8_t *)got + sizeof old, more, size - sizeof old), 0);
    kfree(got);
}

/* ---------------------------------------------- the disk pulled out -- */

struct io_job {
    const char *path;
    bool write;
    uint32_t calls;
    int error;
    uint32_t done;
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

/* As fat_damage_disk_pulled_out_during_io, on exFAT. */
DAMAGE_TEST(exfat_damage_disk_pulled_out_during_io, 32 * 2048)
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
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(block_unregister(disk), 0);
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    struct io_job *writer = kzalloc(sizeof *writer), *reader = kzalloc(sizeof *reader);
    KCHECK(writer != NULL && reader != NULL);
    writer->path = MOUNT "/WRITE.BIN";
    writer->write = true;
    writer->calls = 200000;
    reader->path = MOUNT "/READ.BIN";
    reader->calls = PULL_READ_MIB * 256;
    struct thread *tw = thread_create("kt exfat writer", io_main, writer);
    struct thread *tr = thread_create("kt exfat reader", io_main, reader);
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
