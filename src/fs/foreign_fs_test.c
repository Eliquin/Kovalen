/*
 * foreign_fs_test.c - tests for the read-only NTFS and exFAT readers.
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
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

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
    ksnprintf(path, sizeof path, "%s/From LearnOS", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/From LearnOS/usb.bin", base);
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
