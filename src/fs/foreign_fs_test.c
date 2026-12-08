/*
 * foreign_fs_test.c - tests for the NTFS and exFAT drivers on disks the
 * host made (NTFS read-only; exFAT read, and written on a USB stick).
 *
 * The unit tests (LZNT1, the exFAT upcase table) always run. The others
 * need the disk tests/make-test-disk.sh makes, which run-tests.sh attaches
 * as an NVMe SSD when the host has the tools (mkntfs, ntfs-3g, mkfs.exfat,
 * exfat-fuse): its NTFS "Windows" and exFAT "Backup" partitions must have
 * been mounted during boot, and every file there must read back exactly
 * as the host wrote it. Without that disk they have nothing to check.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/ntfs.h"
#include "fs/exfat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "shell/files.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "sched/thread.h"

KTEST(lznt1_decompresses_literals_and_back_references)
{
    /* "abcabcabcabc!" : 3 literals, a reference (back 3, length 9), '!'. */
    static const uint8_t in[] = {
        0x06, 0xB0,                             /* compressed chunk, 7 bytes follow */
        0x08,                                   /* flags: item 3 is a reference */
        'a', 'b', 'c',
        0x06, 0x20,                             /* offset 3 (2 << 13 | ...), length 9 */
        '!',
    };
    uint8_t out[4096];
    memset(out, 0xEE, sizeof out);
    size_t n = ntfs_lznt1_decompress(in, sizeof in, out, sizeof out);
    KCHECK_EQ(n, 4096);                         /* a chunk always expands to 4 KiB */
    KCHECK_EQ(memcmp(out, "abcabcabcabc!", 13), 0);
    KCHECK_EQ(out[13], 0);                      /* the rest: zeros */
    KCHECK_EQ(out[4095], 0);

    /* An uncompressed chunk is copied as it is. */
    static const uint8_t plain[] = { 0x03, 0x30, 'w', 'x', 'y', 'z' };
    n = ntfs_lznt1_decompress(plain, sizeof plain, out, 8);
    KCHECK(n >= 4);
    KCHECK_EQ(memcmp(out, "wxyz", 4), 0);
}

KTEST(exfat_upcase_table_expands)
{
    /* 'a'..'c' map to 'A'..'C'; everything else identity via runs. */
    uint16_t in[] = { 0xFFFF, 'a', 'A', 'B', 'C', 0xFFFF, 100 };
    uint16_t *table = kmalloc(65536 * sizeof *table);
    KCHECK(table != NULL);
    if (table == NULL)
        return;
    KCHECK_EQ(exfat_expand_upcase(in, sizeof in / sizeof in[0], table), 0);
    KCHECK_EQ(table['a'], 'A');
    KCHECK_EQ(table['c'], 'C');
    KCHECK_EQ(table['d'], 'd');
    KCHECK_EQ(table['Z'], 'Z');
    KCHECK_EQ(table[0x1234], 0x1234);
    kfree(table);
}

/* ------------------------------------- a crafted exFAT volume (K20) -- */

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* A file's entry set: file, stream extension and one name entry (an
 * ASCII name of up to 15 characters), with its checksum. */
static void exfat_set(uint8_t *set, const char *name, bool dir, uint32_t first, uint64_t size)
{
    memset(set, 0, 3 * 32);
    set[0] = 0x85;                              /* file */
    set[1] = 2;                                 /* secondary entries */
    le16(set + 4, dir ? 0x10 : 0x20);
    uint8_t *stream = set + 32;
    stream[0] = 0xC0;
    stream[1] = 0x01;                           /* allocation possible, FAT chain */
    stream[3] = (uint8_t)strlen(name);
    le64(stream + 8, size);                     /* valid data length */
    le32(stream + 20, first);
    le64(stream + 24, size);
    uint8_t *entry = set + 64;
    entry[0] = 0xC1;
    for (size_t i = 0; name[i] != '\0'; i++)
        le16(entry + 2 + i * 2, (uint8_t)name[i]);
    uint16_t sum = 0;
    for (size_t i = 0; i < 3 * 32; i++)
        if (i != 2 && i != 3)
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    le16(set + 2, sum);
}

/*
 * K20: a 1 MiB exFAT volume, 512-byte clusters 2..65, written by hand:
 *   GOOD     2 clusters for 1000 bytes            3 -> 4 -> end
 *   LOOP     says 10 clusters, its chain loops     5 -> 6 -> 5
 *   LONG     2 clusters for 512 bytes              7 -> 8 -> end
 *   LOOPDIR  a folder whose chain loops            9 -> 10 -> 9
 *   HUGE     claims 1 TiB, more than the volume    11 -> end
 * The bad ones are refused when opened (or, for the folder, entered),
 * with one walk bounded by their size - not walked on every read.
 */
KTEST(exfat_refuses_looping_and_overlong_chains_at_open)
{
    struct block_device *dev = ramdisk_create("ktexfat", 2048);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    uint8_t *s = kzalloc(SECTOR_SIZE);
    KCHECK(s != NULL);
    if (s == NULL) {
        ramdisk_destroy(dev);
        return;
    }
    /* Boot sector: FAT at sector 24, cluster heap at 32, 64 clusters. */
    memcpy(s + 3, "EXFAT   ", 8);
    le64(s + 0x48, 2048);
    le32(s + 0x50, 24);
    le32(s + 0x54, 1);
    le32(s + 0x58, 32);
    le32(s + 0x5C, 64);
    le32(s + 0x60, 2);                          /* the root */
    s[0x6C] = 9;                                /* 512-byte sectors */
    s[0x6D] = 0;                                /* one sector per cluster */
    s[510] = 0x55;
    s[511] = 0xAA;
    int err = dev->ops->write(dev, 0, 1, s);
    /* The FAT. */
    static const uint32_t fat[12] = {
        0xFFFFFFF8, 0xFFFFFFFF, 0xFFFFFFFF,     /* media, reserved, root (one cluster) */
        4, 0xFFFFFFFF,                          /* GOOD */
        6, 5,                                   /* LOOP */
        8, 0xFFFFFFFF,                          /* LONG */
        10, 9,                                  /* LOOPDIR */
        0xFFFFFFFF,                             /* HUGE */
    };
    memset(s, 0, SECTOR_SIZE);
    memcpy(s, fat, sizeof fat);
    if (err == 0)
        err = dev->ops->write(dev, 24, 1, s);
    /* The root directory (cluster 2): 5 entry sets of 3, then the end. */
    memset(s, 0, SECTOR_SIZE);
    exfat_set(s + 0 * 96, "GOOD", false, 3, 1000);
    exfat_set(s + 1 * 96, "LOOP", false, 5, 10 * 512);
    exfat_set(s + 2 * 96, "LONG", false, 7, 512);
    exfat_set(s + 3 * 96, "LOOPDIR", true, 9, 1024);
    exfat_set(s + 4 * 96, "HUGE", false, 11, 1ull << 40);
    if (err == 0)
        err = dev->ops->write(dev, 32, 1, s);
    /* GOOD's data. */
    memset(s, 'g', SECTOR_SIZE);
    if (err == 0)
        err = dev->ops->write(dev, 33, 1, s);
    if (err == 0)
        err = dev->ops->write(dev, 34, 1, s);
    KCHECK_EQ(err, 0);
    /* "Ejected": not mounted by the kernel when a USB disk turns up
     * meanwhile and every volume is mounted - only by hand, below. */
    dev->ejected = true;
    KCHECK_EQ(block_register(dev), 0);
    KCHECK(exfat_probe(dev));
    KCHECK_EQ(storage_mount(dev, "/tmp/ktexfat", NULL), 0);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/ktexfat/GOOD", FILE_READ, &f), 0);
    memset(s, 0, SECTOR_SIZE);
    KCHECK_EQ(vfs_seek(f, 500, SEEK_SET), 500);
    KCHECK_EQ(vfs_read(f, s, SECTOR_SIZE), 500);
    vfs_close(f);
    KCHECK(s[0] == 'g' && s[499] == 'g');
    KCHECK_EQ(vfs_open("/tmp/ktexfat/LOOP", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open("/tmp/ktexfat/LONG", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open("/tmp/ktexfat/HUGE", FILE_READ, &f), -EIO);
    KCHECK_EQ(vfs_open("/tmp/ktexfat/LOOPDIR", FILE_READ, &f), -EIO);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/ktexfat/LOOPDIR/x", &info), -EIO);
    /* The files are still listed, sizes and all. */
    KCHECK_EQ(vfs_stat("/tmp/ktexfat/LOOP", &info), 0);
    KCHECK_EQ(info.size, 10 * 512);

    kfree(s);
    KCHECK_EQ(storage_unmount("/tmp/ktexfat"), 0);
    vfs_rmdir("/tmp/ktexfat");
    KCHECK_EQ(block_unregister(dev), 0);
    ramdisk_destroy(dev);
}

/* Where the n-th volume (from 0) with this file system type and label is
 * mounted. (The test disk is attached twice: as an NVMe SSD and as a USB
 * disk; every copy must read back the same.) */
static bool find_volume(const char *type, const char *label, int n, char *path)
{
    for (int i = 0; i < 20; i++) {
        if (i == 0)
            strlcpy(path, "/disk", FILE_PATH_MAX);
        else
            ksnprintf(path, FILE_PATH_MAX, "/disk%d", i);
        struct fs_info info;
        if (vfs_mounted_at(path) != NULL && vfs_statfs(path, &info) == 0 &&
            strcmp(info.type, type) == 0 && strcmp(info.label, label) == 0 && n-- == 0)
            return true;
    }
    return false;
}

static int read_file(const char *base, const char *name, void **data, size_t *size)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", base, name);
    return vfs_read_whole(path, 8u << 20, data, size);
}

/* The file is the 32-bit numbers 0, 1, 2... */
static bool is_counting(const void *data, size_t size)
{
    const uint32_t *words = data;
    for (size_t i = 0; i < size / 4; i++)
        if (words[i] != i)
            return false;
    return true;
}

static bool is_all(const void *data, size_t size, char c)
{
    const char *p = data;
    for (size_t i = 0; i < size; i++)
        if (p[i] != c)
            return false;
    return true;
}

static size_t count_entries(const char *path, const char *must_have, bool *found)
{
    struct vfs_file *dir;
    *found = false;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    struct file_entry e;
    size_t count = 0;
    while (vfs_readdir(dir, &e) == 1) {
        count++;
        if (strcmp(e.name, must_have) == 0)
            *found = true;
    }
    vfs_close(dir);
    return count;
}

static void check_ntfs(struct ktest_context *ktest_ctx, const char *base)
{
    kprintf("[%s] ", base);
    void *data;
    size_t size;

    KCHECK_EQ(read_file(base, "Users/Test/Documents/hello.txt", &data, &size), 0);
    KCHECK_EQ(size, 17);
    KCHECK_EQ(memcmp(data, "Hello from NTFS!\n", 17), 0);
    kfree(data);

    /* Names: any case, and Unicode. */
    KCHECK_EQ(read_file(base, "USERS/test/documents/HELLO.TXT", &data, &size), 0);
    kfree(data);
    KCHECK_EQ(read_file(base, "Users/Test/Documents/unicode-\xC3\xA9.txt", &data, &size), 0);
    static const char unicode[] = "Caf\xC3\xA9, na\xC3\xAFve, \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\n";
    KCHECK_EQ(size, sizeof unicode - 1);
    KCHECK_EQ(memcmp(data, unicode, sizeof unicode - 1), 0);
    kfree(data);

    /* A big file (many clusters, several runs). */
    KCHECK_EQ(read_file(base, "Users/Test/big.bin", &data, &size), 0);
    KCHECK_EQ(size, 3u << 20);
    KCHECK(is_counting(data, size));
    kfree(data);

    /* Two files written in turns: fragmented. */
    KCHECK_EQ(read_file(base, "frag-a.txt", &data, &size), 0);
    KCHECK_EQ(size, 40 * 8192);
    KCHECK(is_all(data, size, 'A'));
    kfree(data);
    KCHECK_EQ(read_file(base, "frag-b.txt", &data, &size), 0);
    KCHECK(size == 40 * 8192 && is_all(data, size, 'B'));
    kfree(data);

    /* Sparse: a hole of zeros in the middle. */
    KCHECK_EQ(read_file(base, "sparse.bin", &data, &size), 0);
    KCHECK_EQ(size, (2u << 20) + 3);
    if (size == (2u << 20) + 3) {
        KCHECK_EQ(memcmp(data, "start", 5), 0);
        KCHECK(is_all((char *)data + 5, size - 8, 0));
        KCHECK_EQ(memcmp((char *)data + size - 3, "end", 3), 0);
    }
    kfree(data);

    /* Compressed by Windows (LZNT1). */
    KCHECK_EQ(read_file(base, "Compressed/text.txt", &data, &size), 0);
    KCHECK_EQ(size, 19 * 20000);
    bool same = size == 19 * 20000;
    for (size_t i = 0; same && i < size; i += 19)
        same = memcmp((char *)data + i, "compress me please ", 19) == 0;
    KCHECK(same);
    kfree(data);

    /* A directory too big for its record: index blocks (B-tree). */
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/Windows/System32", base);
    bool found;
    KCHECK_EQ(count_entries(path, "file150.dll", &found), 151);    /* + compact.dll */
    KCHECK(found);
    KCHECK_EQ(read_file(base, "Windows/System32/file77.dll", &data, &size), 0);
    KCHECK(size == 8 && memcmp(data, "file 77\n", 8) == 0);
    kfree(data);
    /* Every one of them found by name (down the B-tree), in any case. */
    bool all = true;
    for (int i = 1; i <= 150 && all; i++) {
        char name[64], want[16];
        ksnprintf(name, sizeof name, "Windows/system32/FILE%d.DLL", i);
        int length = ksnprintf(want, sizeof want, "file %d\n", i);
        all = read_file(base, name, &data, &size) == 0 && size == (size_t)length &&
              memcmp(data, want, size) == 0;
        if (all)
            kfree(data);
    }
    KCHECK(all);

    /* 2000 files: a deeper tree. Each is found, and listed once. */
    ksnprintf(path, sizeof path, "%s/Windows/WinSxS", base);
    KCHECK_EQ(count_entries(path, "f1999.manifest", &found), 2008);
    KCHECK(found);
    for (int i = 1; i <= 2000 && all; i += 7) {
        char name[64], want[16];
        ksnprintf(name, sizeof name, "Windows/WinSxS/f%04d.manifest", i);
        ksnprintf(want, sizeof want, "%04d\n", i);
        all = read_file(base, name, &data, &size) == 0 && size == 5 &&
              memcmp(data, want, 5) == 0;
        if (all)
            kfree(data);
    }
    KCHECK(all);
    static const char *const odd[] = {
        "apple.txt", "ZEBRA.TXT", "_under.txt", "\xC3\xA4rger.txt", "\xC3\x84RGER.TXT",
        "\xC3\x89" "clair.txt", "\xC3\xA9" "CLAIR.txt", "mixed.TXT", "0digit.txt", "~tilde.txt",
    };
    for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++) {
        char name[64];
        ksnprintf(name, sizeof name, "%s/Windows/WinSxS/%s", base, odd[i]);
        struct file_info fi;
        if (vfs_stat(name, &fi) != 0) {
            kprintf("    not found: %s\n", name);
            all = false;
        }
    }
    KCHECK(all);
    ksnprintf(path, sizeof path, "%s/Windows/WinSxS/f2001.manifest", base);
    struct file_info none;
    KCHECK_EQ(vfs_stat(path, &none), -ENOENT);

    /* CompactOS (WOF) files: an error, not zeros. */
    struct vfs_file *wof;
    ksnprintf(path, sizeof path, "%s/Windows/System32/compact.dll", base);
    KCHECK_EQ(vfs_open(path, FILE_READ, &wof), 0);
    char byte;
    KCHECK_EQ(vfs_read(wof, &byte, 1), -ENOSYS);
    vfs_close(wof);

    /* The root lists the folders, not NTFS's own $MFT & co. */
    count_entries(base, "Users", &found);
    KCHECK(found);
    count_entries(base, "$MFT", &found);
    KCHECK(!found);

    /* Nothing can be changed. */
    struct vfs_file *f;
    ksnprintf(path, sizeof path, "%s/new.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE, &f), -EROFS);
    ksnprintf(path, sizeof path, "%s/Users/Test/Documents/hello.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), -EROFS);
    KCHECK_EQ(vfs_unlink(path), -EROFS);
    struct file_info info;
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.size, 17);
    KCHECK(info.modified > 1600000000);         /* a real date (after 2020) */
    ksnprintf(path, sizeof path, "%s/no-such-file", base);
    KCHECK_EQ(vfs_stat(path, &info), -ENOENT);
}

static void check_exfat(struct ktest_context *ktest_ctx, const char *base)
{
    kprintf("[%s] ", base);
    void *data;
    size_t size;

    KCHECK_EQ(read_file(base, "readme.txt", &data, &size), 0);
    KCHECK_EQ(size, 18);
    KCHECK_EQ(memcmp(data, "Hello from exFAT!\n", 18), 0);
    kfree(data);
    KCHECK_EQ(read_file(base, "README.TXT", &data, &size), 0);
    kfree(data);

    KCHECK_EQ(read_file(base, "Photos/2024/big.bin", &data, &size), 0);
    KCHECK_EQ(size, 1u << 20);
    KCHECK(is_counting(data, size));
    kfree(data);

    KCHECK_EQ(read_file(base, "frag-c.txt", &data, &size), 0);
    KCHECK(size == 40 * 8192 && is_all(data, size, 'C'));
    kfree(data);
    KCHECK_EQ(read_file(base, "frag-d.txt", &data, &size), 0);
    KCHECK(size == 40 * 8192 && is_all(data, size, 'D'));
    kfree(data);

    /* 60 files: the directory spans several clusters. */
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/Photos/2024", base);
    bool found;
    KCHECK_EQ(count_entries(path, "IMG_60.jpg", &found), 61);
    KCHECK(found);
    KCHECK_EQ(read_file(base, "Photos/2024/IMG_42.jpg", &data, &size), 0);
    KCHECK(size == 9 && memcmp(data, "photo 42\n", 9) == 0);
    kfree(data);

    struct vfs_file *f;
    ksnprintf(path, sizeof path, "%s/readme.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), -EROFS);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(base, &info), 0);
    KCHECK(info.read_only);
    KCHECK(info.free_bytes > 0 && info.free_bytes < info.total_bytes);
}

KTEST(ntfs_volume_reads_back)
{
    char base[FILE_PATH_MAX];
    for (int n = 0; find_volume("ntfs", "Windows", n, base); n++)
        check_ntfs(ktest_ctx, base);                       /* none: no test disk */
}

KTEST(exfat_volume_reads_back)
{
    char base[FILE_PATH_MAX];
    for (int n = 0; find_volume("exfat", "Backup", n, base); n++)
        check_exfat(ktest_ctx, base);
}

/* run-tests.sh boots with "usbdisk=rw" and plugs in a USB stick it
 * formatted (FAT32, label USBRW). Write a file there; after the run, the
 * host's fsck.fat and mtype check the stick and the file. */
KTEST(usb_stick_can_be_written_when_allowed)
{
    char base[FILE_PATH_MAX];
    if (!find_volume("fat32", "USBRW", 0, base))
        return;
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/From Kovalen", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/From Kovalen/usb.bin", base);
    enum { SIZE = 300000 };
    uint8_t *data = kmalloc(SIZE);
    KCHECK(data != NULL);
    if (data == NULL)
        return;
    for (size_t i = 0; i < SIZE; i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    KCHECK_EQ(vfs_write(f, data, SIZE), SIZE);
    vfs_close(f);
    KCHECK_EQ(vfs_sync_all(), 0);
    void *back;
    size_t size;
    KCHECK_EQ(vfs_read_whole(path, SIZE * 2, &back, &size), 0);
    KCHECK(size == SIZE && memcmp(back, data, SIZE) == 0);
    kfree(back);
    kfree(data);
    /* Unplugged, as it were: the tests after this one expect one
     * writable disk (where /config goes). */
    KCHECK_EQ(storage_unmount(base), 0);
}

static int exfat_check_fn(struct filesystem *fs, void *arg)
{
    return exfat_check(fs, arg);
}

static int exfat_fsck_fn(struct filesystem *fs, void *arg)
{
    return exfat_fsck(fs, arg, NULL, NULL);
}

/*
 * run-tests.sh also plugs in an exFAT stick it made with mkfs.exfat (5 GiB,
 * sparse; label USBEXFAT). Write to it what a rescue would - a folder, a
 * file in pieces, a film of more than 4 GiB (by truncate: its DataLength
 * is past 32 bits, and it becomes a FAT chain when a file takes the
 * cluster after it), a rename, a deletion - check it, and unmount it. The
 * host then runs fsck.exfat and reads the files back with its own reader
 * (tests/exfat-read.py).
 */
KTEST(exfat_usb_stick_can_be_written_when_allowed)
{
    char base[FILE_PATH_MAX];
    /* USB disks are set up by their own threads, while the tests run:
     * give the stick a moment (none if run-tests.sh didn't plug one in -
     * then the host check has nothing to look at either). */
    for (int tries = 0; !find_volume("exfat", "USBEXFAT", 0, base); tries++) {
        if (tries == 30)
            return;
        thread_sleep_ms(100);
    }
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(base, &info), 0);
    char path[FILE_PATH_MAX], other[FILE_PATH_MAX];
    /* run-tests.sh leaves it as a power cut would (exfat-read.py --damage):
     * marked dirty, so mounted read-only, with 7 lost clusters. fsck must
     * see that, repair it, and mount it again where it was, writable. */
    struct exfat_fsck_report *found = kzalloc(sizeof *found);
    KCHECK(found != NULL);
    if (found != NULL && info.read_only) {
        KCHECK_EQ(vfs_with_filesystem(base, exfat_fsck_fn, found), 0);
        KCHECK(found->marked_dirty);
        KCHECK_EQ(found->lost_clusters, 7);
        KCHECK_EQ(exfat_fsck_problems(found) - found->lost_clusters, 0);
        ksnprintf(path, sizeof path, "%s repair", base);
        cmd_fsck(path);
        KCHECK_EQ(vfs_statfs(base, &info), 0);
        KCHECK_EQ(vfs_with_filesystem(base, exfat_fsck_fn, found), 0);
        KCHECK_EQ(exfat_fsck_problems(found), 0);
        KCHECK(!found->marked_dirty);
    }
    kfree(found);
    KCHECK(!info.read_only);
    ksnprintf(path, sizeof path, "%s/From Kovalen", base);
    KCHECK_EQ(vfs_mkdir(path), 0);

    enum { SIZE = 300000 };
    uint8_t *data = kmalloc(SIZE);
    KCHECK(data != NULL);
    if (data == NULL)
        return;
    for (size_t i = 0; i < SIZE; i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    struct vfs_file *f;
    ksnprintf(path, sizeof path, "%s/From Kovalen/usb.bin", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    for (size_t done = 0; done < SIZE;) {
        size_t piece = SIZE - done < 12345 ? SIZE - done : 12345;
        KCHECK_EQ(vfs_write(f, data + done, piece), piece);
        done += piece;
    }
    vfs_close(f);

    /* The film: 4 GiB + 100000 bytes, then 200000 more after another
     * file took the cluster that followed it. */
    const uint64_t film = (4ull << 30) + 100000;
    ksnprintf(path, sizeof path, "%s/From Kovalen/film.mkv", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "HEAD of a film", 14), 14);
    KCHECK_EQ(vfs_truncate(f, film), 0);
    vfs_close(f);
    ksnprintf(other, sizeof other, "%s/From Kovalen/after.txt", base);
    KCHECK_EQ(vfs_open(other, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "written after the film\n", 23), 23);
    vfs_close(f);
    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, film + 200000), 0);
    vfs_close(f);
    struct file_info fi;
    KCHECK_EQ(vfs_stat(path, &fi), 0);
    KCHECK_EQ(fi.size, film + 200000);

    /* Rename (to a non-ASCII name), a folder made and removed, a file
     * deleted. */
    ksnprintf(path, sizeof path, "%s/From Kovalen/temp.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "renamed\n", 8), 8);
    vfs_close(f);
    ksnprintf(other, sizeof other, "%s/From Kovalen/Renamed \xc3\xa9t\xc3\xa9.txt", base);
    KCHECK_EQ(vfs_rename(path, other), 0);
    ksnprintf(path, sizeof path, "%s/From Kovalen/Empty", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    KCHECK_EQ(vfs_rmdir(path), 0);
    ksnprintf(path, sizeof path, "%s/doomed.bin", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, data, SIZE), SIZE);
    vfs_close(f);
    KCHECK_EQ(vfs_unlink(path), 0);

    struct exfat_check_report report;
    KCHECK_EQ(vfs_with_filesystem(base, exfat_check_fn, &report), 0);
    KCHECK_EQ(report.bad_sets + report.bad_chains + report.cross_links +
              report.lost_clusters + report.used_but_free, 0);
    KCHECK(!report.free_count_wrong);
    KCHECK_EQ(vfs_sync_all(), 0);
    void *back;
    size_t size;
    ksnprintf(path, sizeof path, "%s/From Kovalen/usb.bin", base);
    KCHECK_EQ(vfs_read_whole(path, SIZE * 2, &back, &size), 0);
    KCHECK(size == SIZE && memcmp(back, data, SIZE) == 0);
    kfree(back);
    kfree(data);
    /* Unplugged, as it were: clean (VolumeDirty cleared) for the host. */
    KCHECK_EQ(storage_unmount(base), 0);
}

/* A mounted NTFS or exFAT volume must count as a user of its device, as
 * FAT does: otherwise a rescan of the disk (Disks app, format) could free
 * the partition device under the mounted volume. */
KTEST(foreign_volumes_hold_their_device)
{
    static const char *const kinds[][2] = { { "ntfs", "Windows" }, { "exfat", "Backup" } };
    char base[FILE_PATH_MAX];
    for (size_t k = 0; k < 2; k++) {
        for (int n = 0; find_volume(kinds[k][0], kinds[k][1], n, base); n++) {
            struct filesystem *fs = vfs_mounted_at(base);
            KCHECK(fs != NULL && fs->device != NULL);
            if (fs != NULL && fs->device != NULL)
                KCHECK(block_in_use(fs->device));
        }
    }
}

/* Every read-only disk the drivers made (the NVMe SSD without "nvme=rw",
 * a write-protected USB stick) must refuse a write in the DRIVER too, not
 * only in the block layer. The write goes straight to the driver's ops,
 * past the block layer's check - and writes back the sectors' own bytes,
 * so even a driver that wrongly accepted it would change nothing. */
KTEST(read_only_disks_refuse_writes_in_the_driver)
{
    struct block_device *list[32];
    uint8_t *sector = kmalloc(4096);
    KCHECK(sector != NULL);
    if (sector == NULL)
        return;
    storage_lock();
    size_t count = block_get_all(list, 32);
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = list[i];
        if (d->parent != NULL || !d->read_only ||
            (d->bus != BLOCK_BUS_NVME && d->bus != BLOCK_BUS_USB))
            continue;
        /* A whole 4 KiB: a disk with 4096-byte blocks takes nothing less. */
        if (d->sectors < 8 || block_read_device(d, 0, 8, sector) != 0)
            continue;
        KCHECK_EQ(d->ops->write(d, 0, 8, sector), (uint64_t)(int64_t)-EROFS);
    }
    block_put_all(list, count);
    storage_unlock();
    kfree(sector);
}
