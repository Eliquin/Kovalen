/*
 * fat1216_test.c - FAT12 and FAT16 (PLAN.md K17): the FAT driver's older
 * forms, as small sticks and camera cards have them.
 *
 *  - which FAT a volume is follows from its cluster count alone, at the
 *    exact limits (4084/4085, 65524/65525), whatever its boot sector's
 *    "FAT16" text says;
 *  - a FAT12 volume made here byte by byte: a file whose chain runs
 *    through cluster 341 - the entry that starts in the FAT's first sector
 *    and ends in its second - reads back, a file written by the kernel
 *    gets a chain through 682 (the next such entry) that an independent
 *    decoder of the raw FAT follows, and both FAT copies stay alike;
 *  - run-tests.sh plugs in a USB stick made by Linux's mkfs.fat with a
 *    FAT12 partition (KT12) and a FAT16 one (KT16), filled by mtools. On
 *    each: read the host's files, write, overwrite, truncate, rename,
 *    create and delete, fill the fixed root directory until it is full,
 *    check without repairing, unmount, check privately read-only, mount
 *    again and read back. The host's fsck.fat and mtype judge the result.
 *    (Without that stick - no mkfs.fat or mtools - there is nothing to
 *    check.)
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "sched/thread.h"

#define SECTOR 512u

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* A FAT12/16 boot sector: 1 reserved sector, 2 FATs of `fat_size`
 * sectors, `root_entries` root entries, `clusters` clusters of one sector.
 * `fs_type` is the informational text at byte 54 (8 characters). */
static uint32_t make_boot16(uint8_t *b, uint32_t clusters, uint16_t fat_size,
                            uint16_t root_entries, const char *fs_type, const char *label)
{
    memset(b, 0, SECTOR);
    b[0] = 0xEB; b[1] = 0x3C; b[2] = 0x90;
    memcpy(b + 3, "KTEST   ", 8);
    le16(b + 11, SECTOR);
    b[13] = 1;                                  /* sectors per cluster */
    le16(b + 14, 1);                            /* reserved */
    b[16] = 2;                                  /* FATs */
    le16(b + 17, root_entries);
    uint32_t total = 1 + 2u * fat_size + (root_entries * 32u + SECTOR - 1) / SECTOR + clusters;
    if (total < 65536)
        le16(b + 19, (uint16_t)total);
    else
        le32(b + 32, total);
    b[21] = 0xF8;                               /* media: a fixed disk */
    le16(b + 22, fat_size);
    b[38] = 0x29;
    le32(b + 39, 0x1216ABCDu);
    memcpy(b + 43, label, 11);
    memcpy(b + 54, fs_type, 8);
    b[510] = 0x55; b[511] = 0xAA;
    return total;
}

KTEST(fat1216_type_follows_the_cluster_count)
{
    struct block_device *dev = ramdisk_create("ktfatcount", 66200);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    KCHECK_EQ(block_register(dev), 0);
    KCHECK_EQ(block_claim(dev), 0);             /* nobody mounts it meanwhile */
    uint8_t *b = kzalloc(SECTOR);
    KCHECK(b != NULL);
    static const struct {
        uint32_t clusters;
        uint16_t fat_size;
        const char *text;                       /* what the boot sector claims */
        uint32_t bits;                          /* what it is: 0 = refused */
        const char *kind;
    } cases[] = {
        { 4084,  12,  "FAT16   ", 12, "FAT12" },    /* the text means nothing */
        { 4085,  16,  "FAT12   ", 16, "FAT16" },
        { 65524, 256, "FAT32   ", 16, "FAT16" },
        { 65525, 256, "FAT16   ", 0,  NULL },       /* FAT32's count, no FAT32 fields */
    };
    for (size_t i = 0; b != NULL && i < sizeof cases / sizeof cases[0]; i++) {
        make_boot16(b, cases[i].clusters, cases[i].fat_size, 512, cases[i].text, "COUNT      ");
        KCHECK_EQ(block_write(dev, 0, 1, b), 0);
        KCHECK_EQ(fat_probe_bits(dev), cases[i].bits);
        const char *kind = storage_kind(dev, NULL);
        if (cases[i].kind != NULL)
            KCHECK(kind != NULL && strcmp(kind, cases[i].kind) == 0);
        else
            KCHECK(kind == NULL);
    }
    if (b != NULL) {
        /* No jump instruction: not a FAT12/16 boot sector at all. */
        make_boot16(b, 4000, 12, 512, "FAT12   ", "COUNT      ");
        b[0] = 0;
        KCHECK_EQ(block_write(dev, 0, 1, b), 0);
        KCHECK_EQ(fat_probe_bits(dev), 0);
        /* FAT32's layout (no fixed root, a 32-bit FAT size) with only 1000
         * clusters: FAT32, as Linux's mkfs.fat makes it and reads it. */
        memset(b, 0, SECTOR);
        b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
        le16(b + 11, SECTOR);
        b[13] = 1;
        le16(b + 14, 32);
        b[16] = 2;
        b[21] = 0xF8;
        le32(b + 32, 32 + 2 * 8 + 1000);
        le32(b + 36, 8);                        /* FAT size */
        le32(b + 44, 2);                        /* root cluster */
        b[510] = 0x55; b[511] = 0xAA;
        KCHECK_EQ(block_write(dev, 0, 1, b), 0);
        KCHECK_EQ(fat_probe_bits(dev), 32);
        memset(b, 0, SECTOR);
        KCHECK_EQ(block_write(dev, 0, 1, b), 0);
    }
    kfree(b);
    block_unclaim(dev);
    block_unregister(dev);
    ramdisk_destroy(dev);
}

/* ------------------------------------------- FAT12 made byte by byte -- */

/* FAT12 entry `i` in a FAT held in memory: two entries in three bytes. */
static void fat12_put(uint8_t *fat, uint32_t i, uint32_t value)
{
    uint8_t *p = fat + i + i / 2;
    if (i & 1) {
        p[0] = (uint8_t)((p[0] & 0x0F) | (value << 4));
        p[1] = (uint8_t)(value >> 4);
    } else {
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)((p[1] & 0xF0) | ((value >> 8) & 0x0F));
    }
}

static uint32_t fat12_get(const uint8_t *fat, uint32_t i)
{
    uint32_t pair = fat[i + i / 2] | (uint32_t)fat[i + i / 2 + 1] << 8;
    return (i & 1) ? pair >> 4 : pair & 0xFFF;
}

static uint8_t span_byte(uint32_t i) { return (uint8_t)(i * 13 + 5); }
static uint8_t big_byte(uint32_t i) { return (uint8_t)(i * 7 + i / 509); }

#define RAW12_FAT_SIZE  12
#define RAW12_CLUSTERS  4069
#define RAW12_ROOT      (1 + 2 * RAW12_FAT_SIZE)        /* the root's sector */
#define RAW12_DATA      (RAW12_ROOT + 2)                /* cluster 2's sector */
#define RAW12_MOUNT     "/tmp/ktfat12"

KTEST(fat1216_fat12_entries_across_a_sector_boundary)
{
    struct block_device *dev = ramdisk_create("ktfat12", 4096);
    uint8_t *fat = kzalloc(RAW12_FAT_SIZE * SECTOR);
    uint8_t *b = kzalloc(SECTOR);
    KCHECK(dev != NULL && fat != NULL && b != NULL);
    if (dev == NULL || fat == NULL || b == NULL) {
        kfree(fat);
        kfree(b);
        return;
    }
    KCHECK_EQ(block_register(dev), 0);
    KCHECK_EQ(block_claim(dev), 0);
    KCHECK_EQ(make_boot16(b, RAW12_CLUSTERS, RAW12_FAT_SIZE, 32, "FAT12   ", "KTRAW12    "),
              4096);
    KCHECK_EQ(block_write(dev, 0, 1, b), 0);
    /* SPAN.BIN: clusters 340 -> 341 -> 342. Entry 341 is bytes 511 and
     * 512 of the FAT: the last byte of its first sector, the first of the
     * second. */
    fat12_put(fat, 0, 0xFF8);
    fat12_put(fat, 1, 0xFFF);
    fat12_put(fat, 340, 341);
    fat12_put(fat, 341, 342);
    fat12_put(fat, 342, 0xFFF);
    KCHECK_EQ(341 + 341 / 2, 511);
    for (uint32_t copy = 0; copy < 2; copy++)
        KCHECK_EQ(block_write(dev, 1 + copy * RAW12_FAT_SIZE, RAW12_FAT_SIZE, fat), 0);
    memset(b, 0, SECTOR);
    memcpy(b, "KTRAW12    ", 11);
    b[11] = 0x08;                               /* the volume label */
    memcpy(b + 32, "SPAN    BIN", 11);
    b[32 + 11] = 0x20;
    le16(b + 32 + 26, 340);
    le32(b + 32 + 28, 3 * SECTOR);
    KCHECK_EQ(block_write(dev, RAW12_ROOT, 1, b), 0);
    for (uint32_t c = 0; c < 3; c++) {
        for (uint32_t i = 0; i < SECTOR; i++)
            b[i] = span_byte(c * SECTOR + i);
        KCHECK_EQ(block_write(dev, RAW12_DATA + 340 - 2 + c, 1, b), 0);
    }
    block_unclaim(dev);

    KCHECK_EQ(storage_mount(dev, RAW12_MOUNT, NULL), 0);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(RAW12_MOUNT, &info), 0);
    KCHECK_STR_EQ(info.type, "fat12");
    KCHECK_STR_EQ(info.label, "KTRAW12");
    KCHECK_EQ(info.total_bytes, (uint64_t)RAW12_CLUSTERS * SECTOR);
    KCHECK_EQ(info.free_bytes, (uint64_t)(RAW12_CLUSTERS - 3) * SECTOR);

    /* Read across the straddling entry. */
    void *data;
    size_t size;
    KCHECK_EQ(vfs_read_whole(RAW12_MOUNT "/span.bin", 1 << 20, &data, &size), 0);
    KCHECK_EQ(size, 3 * SECTOR);
    bool same = size == 3 * SECTOR;
    for (uint32_t i = 0; same && i < size; i++)
        same = ((uint8_t *)data)[i] == span_byte(i);
    KCHECK(same);
    kfree(data);

    /* Write one that needs ~800 clusters: from cluster 2, around 340-342,
     * on through 682 (bytes 1023 and 1024: the second boundary). */
    enum { BIG = 400 * 1024 };
    uint8_t *big = kmalloc(BIG);
    KCHECK(big != NULL);
    if (big != NULL) {
        for (uint32_t i = 0; i < BIG; i++)
            big[i] = big_byte(i);
        struct vfs_file *f;
        KCHECK_EQ(vfs_open(RAW12_MOUNT "/BIG.BIN", FILE_WRITE | FILE_CREATE, &f), 0);
        KCHECK_EQ(vfs_write(f, big, BIG), BIG);
        vfs_close(f);
        KCHECK_EQ(vfs_read_whole(RAW12_MOUNT "/BIG.BIN", 1 << 20, &data, &size), 0);
        KCHECK(size == BIG && memcmp(data, big, BIG) == 0);
        kfree(data);
    }
    KCHECK_EQ(vfs_unlink(RAW12_MOUNT "/span.bin"), 0);     /* frees 340-342 */
    KCHECK_EQ(storage_unmount(RAW12_MOUNT), 0);
    vfs_rmdir(RAW12_MOUNT);

    /* The FAT as the disk has it, decoded here: both copies alike, BIG.BIN's
     * chain exactly as long as its size, through 682; 340-342 free. */
    uint8_t *second = kmalloc(RAW12_FAT_SIZE * SECTOR);
    KCHECK(second != NULL);
    if (second != NULL && big != NULL) {
        KCHECK_EQ(block_read(dev, 1, RAW12_FAT_SIZE, fat), 0);
        KCHECK_EQ(block_read(dev, 1 + RAW12_FAT_SIZE, RAW12_FAT_SIZE, second), 0);
        KCHECK_EQ(memcmp(fat, second, RAW12_FAT_SIZE * SECTOR), 0);
        KCHECK_EQ(block_read(dev, RAW12_ROOT, 1, b), 0);
        uint32_t first = 0, length = 0;
        for (uint32_t s = 0; s < SECTOR / 32; s++)
            if (memcmp(b + s * 32, "BIG     BIN", 11) == 0) {
                first = get16(b + s * 32 + 26);
                length = get32(b + s * 32 + 28);
            }
        KCHECK_EQ(length, BIG);
        uint32_t c = first, clusters = 0;
        bool through_682 = false;
        while (c >= 2 && c <= RAW12_CLUSTERS + 1 && clusters <= BIG / SECTOR) {
            through_682 |= c == 682;
            clusters++;
            c = fat12_get(fat, c);
        }
        KCHECK(c >= 0xFF8);
        KCHECK_EQ(clusters, BIG / SECTOR);
        KCHECK(through_682);
        KCHECK_EQ(fat12_get(fat, 340), 0);
        KCHECK_EQ(fat12_get(fat, 341), 0);
        KCHECK_EQ(fat12_get(fat, 342), 0);
    }
    kfree(second);
    kfree(big);
    kfree(fat);
    kfree(b);
    block_unregister(dev);
    ramdisk_destroy(dev);
}

/* ------------------------------------------- the host's FAT12/16 stick -- */

static bool find_volume(const char *type, const char *label, char *path)
{
    for (int i = 0; i < 20; i++) {
        if (i == 0)
            strlcpy(path, "/disk", FILE_PATH_MAX);
        else
            ksnprintf(path, FILE_PATH_MAX, "/disk%d", i);
        struct fs_info info;
        if (vfs_mounted_at(path) != NULL && vfs_statfs(path, &info) == 0 &&
            strcmp(info.type, type) == 0 && strcmp(info.label, label) == 0)
            return true;
    }
    return false;
}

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

static bool file_is(const char *path, const char *text)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 1 << 20, &data, &size) < 0)
        return false;
    bool same = size == strlen(text) && memcmp(data, text, size) == 0;
    kfree(data);
    return same;
}

/* The file is the 32-bit numbers 0, 1, 2... (BIG.BIN from the host). */
static bool is_counting(const char *path, size_t want)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 1 << 21, &data, &size) < 0)
        return false;
    bool ok = size == want;
    for (size_t i = 0; ok && i < size / 4; i++)
        ok = ((uint32_t *)data)[i] == i;
    kfree(data);
    return ok;
}

static bool is_big(const char *path)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 1 << 21, &data, &size) < 0)
        return false;
    bool ok = size == (1u << 20);
    for (uint32_t i = 0; ok && i < size; i++)
        ok = ((uint8_t *)data)[i] == big_byte(i);
    kfree(data);
    return ok;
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

static uint32_t problems(const struct fat_check_report *r)
{
    return r->lost_clusters + r->bad_chains + r->cross_links + r->size_mismatches +
           r->repaired + (r->free_count_wrong ? 1 : 0);
}

/* Are the volume's two FATs alike, sector for sector? */
static bool fats_alike(struct block_device *dev)
{
    uint8_t *boot = kmalloc(SECTOR), *a = kmalloc(SECTOR), *b = kmalloc(SECTOR);
    bool alike = boot && a && b && block_read(dev, 0, 1, boot) == 0 && boot[16] == 2;
    uint32_t reserved = alike ? get16(boot + 14) : 0, size = alike ? get16(boot + 22) : 0;
    for (uint32_t s = 0; alike && s < size; s++)
        alike = block_read(dev, reserved + s, 1, a) == 0 &&
                block_read(dev, reserved + size + s, 1, b) == 0 && memcmp(a, b, SECTOR) == 0;
    kfree(boot);
    kfree(a);
    kfree(b);
    return alike && size > 0;
}

static void check_stick_volume(struct ktest_context *ktest_ctx, unsigned bits, const char *label)
{
    char type[8], base[FILE_PATH_MAX], path[FILE_PATH_MAX], text[64];
    ksnprintf(type, sizeof type, "fat%u", bits);
    /* USB disks are set up by their own threads, while the tests run. */
    for (int tries = 0; !find_volume(type, label, base); tries++) {
        if (tries == 30)
            return;                             /* no stick: nothing to check */
        thread_sleep_ms(100);
    }
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(base, &info), 0);
    KCHECK_EQ(info.block_size, SECTOR);
    KCHECK_EQ(info.read_only, 0);               /* usbdisk=rw */
    KCHECK(info.total_bytes > (bits == 12 ? 1u : 8u) << 20);
    char device[sizeof info.device];
    strlcpy(device, info.device, sizeof device);

    /* What mtools wrote. */
    ksnprintf(path, sizeof path, "%s/HELLO.TXT", base);
    ksnprintf(text, sizeof text, "hello from FAT%u\n", bits);
    KCHECK(file_is(path, text));
    ksnprintf(path, sizeof path, "%s/big.bin", base);
    KCHECK(is_counting(path, 300 * 1024));
    ksnprintf(path, sizeof path, "%s/Sub Folder/A long file name.txt", base);
    ksnprintf(text, sizeof text, "a long name on FAT%u\n", bits);
    KCHECK(file_is(path, text));

    /* Writing: a 1 MiB file the host reads back, and a file changed in
     * every way, then deleted. */
    ksnprintf(path, sizeof path, "%s/From Kovalen", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    uint8_t *big = kmalloc(1u << 20);
    KCHECK(big != NULL);
    if (big == NULL)
        return;
    for (uint32_t i = 0; i < (1u << 20); i++)
        big[i] = big_byte(i);
    ksnprintf(path, sizeof path, "%s/From Kovalen/big.bin", base);
    KCHECK_EQ(put_file(path, big, 1u << 20), 0);
    KCHECK(is_big(path));
    kfree(big);

    char other[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/From Kovalen/changing.txt", base);
    KCHECK_EQ(put_file(path, "0123456789abcdefghij", 20), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_seek(f, 5, SEEK_SET), 5);
    KCHECK_EQ(vfs_write(f, "XYZ", 3), 3);
    KCHECK_EQ(vfs_truncate(f, 12), 0);
    vfs_close(f);
    KCHECK(file_is(path, "01234XYZ89ab"));
    ksnprintf(other, sizeof other, "%s/From Kovalen/A renamed file with a long name.txt", base);
    KCHECK_EQ(vfs_rename(path, other), 0);
    KCHECK(file_is(other, "01234XYZ89ab"));
    KCHECK_EQ(vfs_unlink(other), 0);
    struct file_info gone;
    KCHECK_EQ(vfs_stat(other, &gone), -ENOENT);
    ksnprintf(path, sizeof path, "%s/From Kovalen/Empty folder", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    KCHECK_EQ(vfs_rmdir(path), 0);

    /* The root directory is a fixed region on FAT12/16: fill it, and the
     * next entry is refused (-ENOSPC) - by a long name too - while the
     * volume itself has room. Then empty it again. */
    uint32_t made = 0;
    int err = 0;
    for (; made < 600; made++) {
        ksnprintf(path, sizeof path, "%s/R%03u.TXT", base, made);
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
        if (err < 0)
            break;
        vfs_close(f);
    }
    KCHECK_EQ(err, -ENOSPC);
    KCHECK(made > 10 && made < (bits == 12 ? 32u : 64u));
    ksnprintf(path, sizeof path, "%s/One more with a long name.txt", base);
    KCHECK_EQ(put_file(path, "x", 1), -ENOSPC);
    ksnprintf(path, sizeof path, "%s/A new folder", base);
    KCHECK_EQ(vfs_mkdir(path), -ENOSPC);
    ksnprintf(path, sizeof path, "%s/Sub Folder/Still room here.txt", base);
    KCHECK_EQ(put_file(path, "sub", 3), 0);     /* other folders grow */
    KCHECK_EQ(vfs_unlink(path), 0);
    for (uint32_t i = 0; i < made; i++) {
        ksnprintf(path, sizeof path, "%s/R%03u.TXT", base, i);
        KCHECK_EQ(vfs_unlink(path), 0);
    }
    ksnprintf(path, sizeof path, "%s/R000.TXT", base);
    KCHECK_EQ(put_file(path, "again", 5), 0);
    KCHECK_EQ(vfs_unlink(path), 0);

    /* A check that only reads: nothing wrong, the free space as statfs
     * says it, nothing changed. */
    KCHECK_EQ(vfs_sync_all(), 0);
    struct check_args a = { .repair = false };
    KCHECK_EQ(vfs_with_filesystem(base, check_fn, &a), 0);
    KCHECK_EQ(problems(&a.report), 0);
    KCHECK_EQ(vfs_statfs(base, &info), 0);
    KCHECK_EQ((uint64_t)a.report.free_clusters * SECTOR, info.free_bytes);
    KCHECK(a.report.files >= 3 && a.report.directories >= 3);

    /* Unmounted: clean (FAT16 has a bit for it) with both FATs alike;
     * a private read-only check agrees; mounted again, it reads back. */
    KCHECK_EQ(storage_unmount(base), 0);
    struct block_device *dev = block_get(device);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    KCHECK(fats_alike(dev));
    struct filesystem *fs;
    KCHECK_EQ(fat_mount_private(dev, true, &fs), 0);
    struct fat_check_report report;
    mutex_lock(&fs->lock);
    KCHECK_EQ(fat_check(fs, false, &report), 0);
    mutex_unlock(&fs->lock);
    KCHECK_EQ(problems(&report), 0);
    KCHECK(!report.was_dirty);
    fat_unmount_private(fs);
    char again[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount(dev, NULL, again), 0);
    ksnprintf(path, sizeof path, "%s/From Kovalen/big.bin", again);
    KCHECK(is_big(path));
    ksnprintf(path, sizeof path, "%s/BIG.BIN", again);
    KCHECK(is_counting(path, 300 * 1024));
    /* Unplugged again, as it were, for the host's fsck.fat. */
    KCHECK_EQ(storage_unmount(again), 0);
    block_put(dev);
}

KTEST(fat1216_usb_stick_fat12_reads_writes_and_checks)
{
    check_stick_volume(ktest_ctx, 12, "KT12");
}

KTEST(fat1216_usb_stick_fat16_reads_writes_and_checks)
{
    check_stick_volume(ktest_ctx, 16, "KT16");
}
