/*
 * media_read_test.c - FILE_FROM_MEDIA (K4, docs/TRANSFERS.md "Verify"):
 * an open whose reads come from the disk itself, around the page cache
 * and the block cache, so the transfer engine's verify compares the copy
 * as it landed on the disk - not the copy still sitting in RAM.
 *
 * How it is shown: an exFAT volume on a RAM disk; a file written, synced
 * and read (so both caches hold it); then the file's bytes are changed on
 * the "disk" itself, through the RAM disk's driver, behind the caches'
 * back. A normal open still reads the cached old bytes; a FILE_FROM_MEDIA
 * open reads the new ones - and the block layer counted its reads as
 * having gone around the cache. Also: what may be combined with the flag,
 * and that the thread's mark never outlives the read; that under the mark
 * only data reads go around the cache; and (the fresh review's finding)
 * that the volume's bookkeeping is never read around it - with the FAT
 * blanked on the disk while the cache holds it, a media read is right
 * and later writes keep the volume clean, on exFAT and FAT32.
 */

#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "block/block.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/page_cache.h"
#include "lib/format.h"

#define MOUNT  "/tmp/ktmedia"
#define FILE   MOUNT "/copy.bin"
#define SIZE   (64 * 1024)

static struct block_device *disk;

static int setup(void)
{
    disk = ramdisk_create("ktmedia", 8 * 2048);
    if (disk == NULL)
        return -ENOMEM;
    struct ktest_exfat_layout geometry;
    int err = ktest_make_exfat(disk, 12, "KTMEDIA", &geometry);
    disk->ejected = true;           /* mounted only by hand (exfat_test.c) */
    if (err == 0)
        err = block_register(disk);
    if (err == 0)
        err = storage_mount(disk, MOUNT, NULL);
    return err;
}

static int teardown(void)
{
    vfs_unlink(FILE);
    int err = storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    block_unregister(disk);
    ramdisk_destroy(disk);
    disk = NULL;
    return err;
}

/* The file's first `n` bytes through an open with `flags`. */
static long read_with(unsigned flags, uint8_t *out, size_t n)
{
    struct vfs_file *f = NULL;
    int err = vfs_open(FILE, flags, &f);
    if (err < 0)
        return err;
    long got = vfs_pread(f, 0, out, n);
    vfs_close(f);
    return got;
}

KTEST(file_from_media_reads_the_disk_not_the_caches)
{
    uint8_t *data = kmalloc(SIZE), *got = kmalloc(SIZE), *sector = kmalloc(512);
    KCHECK(data != NULL && got != NULL && sector != NULL);
    KCHECK_EQ(setup(), 0);
    if (data == NULL || got == NULL || sector == NULL || disk == NULL)
        goto out;
    for (size_t i = 0; i < SIZE; i++)
        data[i] = (uint8_t)(i * 7 + 3);
    memcpy(data, "KTMEDIA-MARK-OLD", 16);        /* found on the disk below */

    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open(FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    if (f == NULL)
        goto out;
    KCHECK_EQ(vfs_write(f, data, SIZE), SIZE);
    KCHECK_EQ(vfs_file_sync(f), 0);
    vfs_close(f);
    KCHECK_EQ(read_with(FILE_READ, got, SIZE), SIZE);          /* caches filled */
    KCHECK(memcmp(got, data, SIZE) == 0);

    /* Synced: the disk holds what the caches hold. */
    uint64_t before = block_media_reads();
    KCHECK_EQ(read_with(FILE_READ | FILE_FROM_MEDIA, got, SIZE), SIZE);
    KCHECK(memcmp(got, data, SIZE) == 0);
    KCHECK_EQ(thread_current()->reads_from_media, 0u);

    /* Change the file's first sector on the disk itself, behind the
     * caches: find it by its mark, write it through the driver. */
    uint64_t at = UINT64_MAX;
    for (uint64_t lba = 0; lba < disk->sectors && at == UINT64_MAX; lba++) {
        if (block_read_device(disk, lba, 1, sector) < 0)
            break;
        if (memcmp(sector, "KTMEDIA-MARK-OLD", 16) == 0)
            at = lba;
    }
    KCHECK(at != UINT64_MAX);
    if (at == UINT64_MAX)
        goto out;
    /* That sector in the block cache now (a clean copy), as a recent
     * read leaves it: the old bytes are in both caches. */
    uint8_t cached[16];
    KCHECK_EQ(block_read(disk, at, 1, sector), 0);
    memcpy(cached, sector, 16);
    KCHECK(memcmp(cached, "KTMEDIA-MARK-OLD", 16) == 0);
    memcpy(sector, "KTMEDIA-MARK-NEW", 16);
    KCHECK_EQ(disk->ops->write(disk, at, 1, sector), 0);
    KCHECK_EQ(block_read(disk, at, 1, sector), 0);              /* still cached */
    KCHECK(memcmp(sector, "KTMEDIA-MARK-OLD", 16) == 0);

    /* The caches still say OLD; the disk says NEW. */
    KCHECK_EQ(read_with(FILE_READ, got, 16), 16);
    KCHECK(memcmp(got, "KTMEDIA-MARK-OLD", 16) == 0);
    KCHECK_EQ(read_with(FILE_READ | FILE_FROM_MEDIA, got, SIZE), SIZE);
    KCHECK(memcmp(got, "KTMEDIA-MARK-NEW", 16) == 0);
    KCHECK(memcmp(got + 512, data + 512, SIZE - 512) == 0);     /* the rest as written */
    KCHECK(block_media_reads() > before);           /* (and counted as such) */
    KCHECK_EQ(thread_current()->reads_from_media, 0u);

    /* Reading only: anything else with it is refused. */
    KCHECK_EQ(vfs_open(FILE, FILE_FROM_MEDIA, &f), -EINVAL);
    KCHECK_EQ(vfs_open(FILE, FILE_READ | FILE_WRITE | FILE_FROM_MEDIA, &f), -EINVAL);
    KCHECK_EQ(vfs_open(FILE, FILE_READ | FILE_CREATE | FILE_FROM_MEDIA, &f), -EINVAL);
    KCHECK_EQ(vfs_open(FILE, FILE_READ | FILE_APPEND | FILE_FROM_MEDIA, &f), -EINVAL);
    KCHECK_EQ(vfs_open(MOUNT, FILE_READ | FILE_DIRECTORY | FILE_FROM_MEDIA, &f), -EINVAL);
    KCHECK_EQ(vfs_open(FILE, FILE_READ | FILE_NOFOLLOW | FILE_FROM_MEDIA, &f), 0);
    if (f != NULL)
        vfs_close(f);
out:
    KCHECK_EQ(teardown(), 0);
    kfree(sector);
    kfree(got);
    kfree(data);
}

/* On a file system in RAM there is no disk: the flag reads the RAM. */
KTEST(file_from_media_on_ramfs_reads_the_file)
{
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktmedia.txt", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    if (f == NULL)
        return;
    KCHECK_EQ(vfs_write(f, "in ram", 6), 6);
    vfs_close(f);
    char buf[8] = { 0 };
    KCHECK_EQ(vfs_open("/tmp/ktmedia.txt", FILE_READ | FILE_FROM_MEDIA, &f), 0);
    if (f != NULL) {
        KCHECK_EQ(vfs_read(f, buf, sizeof buf), 6);
        KCHECK(memcmp(buf, "in ram", 6) == 0);
        /* Never mapped: a mapping is the page cache's copy. */
        struct page_cache *pc = NULL;
        KCHECK_EQ(page_cache_get(f, &pc), -EINVAL);
        KCHECK(pc == NULL);
        vfs_close(f);
    }
    KCHECK_EQ(vfs_unlink("/tmp/ktmedia.txt"), 0);
}

/* Under the mark, only file data comes from the disk: the drivers'
 * bookkeeping (block_read) still sees the cache, and writes work (a FAT
 * window may be written back in the middle of a read). */
KTEST(under_the_media_mark_only_file_data_goes_around_the_cache)
{
    struct block_device *d = ramdisk_create("ktmediaw", 2048);
    KCHECK(d != NULL);
    if (d == NULL)
        return;
    d->ejected = true;
    KCHECK_EQ(block_register(d), 0);
    uint8_t buf[512];
    memset(buf, 0x11, sizeof buf);
    KCHECK_EQ(block_write(d, 8, 1, buf), 0);
    KCHECK_EQ(block_sync(d), 0);                    /* clean, cached        */
    memset(buf, 0x22, sizeof buf);
    KCHECK_EQ(d->ops->write(d, 8, 1, buf), 0);      /* the disk changes     */
    struct thread *self = thread_current();
    self->reads_from_media++;
    uint8_t meta[512], data[512];
    int a = block_read(d, 8, 1, meta);
    int b = block_read_file_data(d, 8, 1, data);
    int c = block_write(d, 9, 1, buf);
    bool marked = block_reading_from_media();
    self->reads_from_media--;
    KCHECK_EQ(a, 0);
    KCHECK_EQ(meta[0], 0x11);                       /* the cache's copy     */
    KCHECK_EQ(b, 0);
    KCHECK_EQ(data[0], 0x22);                       /* the disk's           */
    KCHECK_EQ(c, 0);
    KCHECK(marked && !block_reading_from_media());
    KCHECK_EQ(block_read_file_data(d, 8, 1, data), 0);
    KCHECK_EQ(data[0], 0x11);                       /* unmarked: the cache  */
    block_unregister(d);
    ramdisk_destroy(d);
}

/*
 * The review's case (K4): FILE_FROM_MEDIA reads while the volume has
 * changes not yet on the disk, then more writes. The bypass is for file
 * DATA only; had the driver's own bookkeeping (exFAT's FAT sector buffer,
 * FAT's window, ext4's extent blocks) been read around the cache, it
 * would hold the disk's older copy and later FAT updates would be made
 * on it and written back - lost or cross-linked chains. Fragmented files
 * (so reading walks the FAT), dirty FAT sectors, media reads, appends;
 * then exfat_check must find nothing and every file must read right.
 */
#include "fs/exfat.h"
#include "fs/fat.h"

#define PIECE   4096

static int check_fn(struct filesystem *fs, void *arg)
{
    return exfat_check(fs, arg);
}

static uint8_t byte_of(int file, uint64_t at) { return (uint8_t)(file * 37 + at * 13 + (at >> 8)); }

static int append(const char *path, int file, uint64_t at, size_t n, uint8_t *buf)
{
    for (size_t i = 0; i < n; i++)
        buf[i] = byte_of(file, at + i);
    struct vfs_file *f = NULL;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err < 0)
        return err;
    long w = vfs_pwrite(f, at, buf, n);
    vfs_close(f);
    return w == (long)n ? 0 : (w < 0 ? (int)w : -EIO);
}

static int remount(void)
{
    int err = storage_unmount(MOUNT);
    return err < 0 ? err : storage_mount(disk, MOUNT, NULL);
}

static int fat_check_fn(struct filesystem *fs, void *arg)
{
    return fat_check(fs, false, arg);
}

static void bookkeeping_case(struct ktest_context *ktest_ctx, bool fat32)
{
    uint8_t *buf = kmalloc(64 * 1024);
    KCHECK(buf != NULL);
    disk = ramdisk_create("ktmedia", 40 * 2048);            /* 40 MiB */
    KCHECK(disk != NULL);
    if (buf == NULL || disk == NULL) {
        kfree(buf);
        return;
    }
    disk->ejected = true;
    struct ktest_exfat_layout geometry;
    if (fat32) {                    /* fat_format: 512-byte clusters here */
        KCHECK_EQ(block_register(disk), 0);
        KCHECK_EQ(fat_format(disk, "KTMEDIA"), 0);
    } else {                        /* 4 KiB clusters */
        KCHECK_EQ(ktest_make_exfat(disk, 12, "KTMEDIA", &geometry), 0);
        KCHECK_EQ(block_register(disk), 0);
    }
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    /* A, fragmented (B written between its pieces): reading it walks
     * its chain through the FAT. */
    uint64_t a = 0, b = 0;
    for (int round = 0; round < 8; round++) {
        KCHECK_EQ(append(MOUNT "/a", 1, a, PIECE, buf), 0);
        a += PIECE;
        KCHECK_EQ(append(MOUNT "/b", 2, b, PIECE, buf), 0);
        b += PIECE;
    }
    /* A filler, then C and D fragmented too: C's chain lies in a later
     * FAT sector than A's. */
    for (uint64_t e = 0; e < 640 * 1024; e += 64 * 1024)
        KCHECK_EQ(append(MOUNT "/e", 5, e, 64 * 1024, buf), 0);
    uint64_t c = 0;
    for (int round = 0; round < 4; round++) {
        KCHECK_EQ(append(MOUNT "/c", 3, c, PIECE, buf), 0);
        KCHECK_EQ(append(MOUNT "/d", 4, c, PIECE, buf), 0);
        c += PIECE;
    }
    KCHECK_EQ(remount(), 0);                    /* synced; the driver remembers nothing */
    /* Where file data starts: everything before it (reserved sectors,
     * FATs) is the volume's bookkeeping. */
    KCHECK_EQ(block_read(disk, 0, 1, buf), 0);
    uint64_t heap = fat32 ? (uint64_t)(buf[14] | buf[15] << 8) +
                                (uint64_t)buf[16] * (buf[36] | buf[37] << 8 | buf[38] << 16 |
                                                     (uint64_t)buf[39] << 24)
                          : (uint64_t)(buf[88] | buf[89] << 8 | buf[90] << 16 |
                                       (uint64_t)buf[91] << 24);
    KCHECK(heap > 1 && heap <= 4096);
    if (heap <= 1 || heap > 4096)
        goto out;
    /* The cache holds the bookkeeping (block_read), the disk itself a
     * blanked copy from sector 1 on: whatever reads it around the cache
     * sees a FAT of zeros. */
    uint8_t *saved = kmalloc((size_t)heap * 512);
    KCHECK(saved != NULL);
    if (saved == NULL)
        goto out;
    KCHECK_EQ(block_read(disk, 0, (size_t)heap, saved), 0);
    memset(buf, 0, 512);
    for (uint64_t s = 1; s < heap; s++)
        KCHECK_EQ(disk->ops->write(disk, s, 1, buf), 0);
    /* A from the disk: its data comes from the disk, its chain from the
     * cache - all of it, right. (Through the old whole-thread bypass the
     * chain ended at the first zero.) */
    struct vfs_file *f = NULL;
    bool same = false;
    KCHECK_EQ(vfs_open(MOUNT "/a", FILE_READ | FILE_FROM_MEDIA, &f), 0);
    /* Opening A walked its chain, so the driver's FAT copy (one sector
     * on exFAT, a window on FAT) is A's; a normal read of C moves it on,
     * so A's read must fetch A's FAT sector again. */
    struct vfs_file *fc = NULL;
    KCHECK_EQ(vfs_open(MOUNT "/c", FILE_READ, &fc), 0);
    if (fc != NULL) {
        KCHECK_EQ(vfs_pread(fc, 0, buf, c), (long)c);
        vfs_close(fc);
    }
    if (f != NULL) {
        same = vfs_pread(f, 0, buf, a) == (long)a;
        for (uint64_t k = 0; k < a && same; k++)
            same = buf[k] == byte_of(1, k);
        vfs_close(f);
    }
    KCHECK(same);
    /* B grows: the driver's FAT copy must be the cache's, not the zeros. */
    KCHECK_EQ(append(MOUNT "/b", 2, b, PIECE, buf), 0);
    b += PIECE;
    KCHECK_EQ(vfs_sync_all(), 0);
    /* The disk back as the cache has it (sectors written since are in the
     * cache's copy, so it is read again), then a fresh mount checks. */
    for (uint64_t s = 1; s < heap; s++) {
        KCHECK_EQ(block_read(disk, s, 1, buf), 0);
        KCHECK_EQ(disk->ops->write(disk, s, 1, buf), 0);
    }
    kfree(saved);
    KCHECK_EQ(remount(), 0);
    if (fat32) {
        struct fat_check_report r;
        KCHECK_EQ(vfs_with_filesystem(MOUNT, fat_check_fn, &r), 0);
        KCHECK_EQ(r.lost_clusters + r.bad_chains + r.cross_links + r.size_mismatches +
                  r.fat_copies_differ, 0u);
        KCHECK(!r.free_count_wrong);
    } else {
        struct exfat_check_report r;
        KCHECK_EQ(vfs_with_filesystem(MOUNT, check_fn, &r), 0);
        KCHECK_EQ(r.bad_sets + r.bad_chains + r.cross_links + r.lost_clusters + r.used_but_free,
                  0u);
        KCHECK(!r.free_count_wrong);
    }
    /* B whole and right, from the disk. */
    KCHECK_EQ(vfs_open(MOUNT "/b", FILE_READ | FILE_FROM_MEDIA, &f), 0);
    if (f != NULL) {
        same = vfs_pread(f, 0, buf, b) == (long)b;
        for (uint64_t k = 0; k < b && same; k++)
            same = buf[k] == byte_of(2, k);
        vfs_close(f);
        KCHECK(same);
    }
    vfs_unlink(MOUNT "/a");
    vfs_unlink(MOUNT "/b");
    vfs_unlink(MOUNT "/c");
    vfs_unlink(MOUNT "/d");
    vfs_unlink(MOUNT "/e");
out:
    KCHECK_EQ(teardown(), 0);
    kfree(buf);
}

KTEST(file_from_media_never_disturbs_exfat_bookkeeping)
{
    bookkeeping_case(ktest_ctx, false);
}

KTEST(file_from_media_never_disturbs_fat32_bookkeeping)
{
    bookkeeping_case(ktest_ctx, true);
}
