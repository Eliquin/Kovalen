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
 * and that the thread's mark never outlives the read.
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
        vfs_close(f);
    }
    KCHECK_EQ(vfs_unlink("/tmp/ktmedia.txt"), 0);
}

/* While a thread reads from the media, its block writes are refused: a
 * driver that read around the cache must never write those bytes back
 * over a newer cached copy. */
KTEST(a_thread_reading_from_media_may_not_write_blocks)
{
    struct block_device *d = ramdisk_create("ktmediaw", 2048);
    KCHECK(d != NULL);
    if (d == NULL)
        return;
    d->ejected = true;
    KCHECK_EQ(block_register(d), 0);
    uint8_t buf[512];
    memset(buf, 0x5A, sizeof buf);
    KCHECK_EQ(block_write(d, 8, 1, buf), 0);
    struct thread *self = thread_current();
    self->reads_from_media++;
    int refused = block_write(d, 8, 1, buf);
    int read = block_read(d, 8, 1, buf);          /* reading still works */
    self->reads_from_media--;
    KCHECK_EQ(refused, -EIO);
    KCHECK_EQ(read, 0);
    /* (Which copy that read saw - the disk's - is the first test's; here
     * the flusher may have written the block meanwhile.) */
    KCHECK_EQ(block_write(d, 8, 1, buf), 0);       /* the mark is gone again */
    block_unregister(d);
    ramdisk_destroy(d);
}
