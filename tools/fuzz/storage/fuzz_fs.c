/*
 * fuzz_fs.c - fuzz the kernel's file systems with damaged disk images.
 *
 * PLAN threat 2: a malicious USB stick. Whatever its sectors hold, the
 * kernel must refuse it or read it - never crash, hang or corrupt memory.
 * So each input is a whole (small) disk image, and we do what the kernel
 * does with a stick: probe it, mount it, list every folder, look names up,
 * read files, ask for the free space, unmount. For FAT32 and exFAT, which
 * Kovalen also writes, a second pass mounts a writable copy and creates,
 * writes, truncates, renames and deletes, runs the checker (FAT: with
 * repair; then resizes and relabels) - on a volume that may be lying
 * about everything.
 *
 * Built four times (FS_KIND): FAT32 (fat.c), exFAT (exfat.c), NTFS
 * (ntfs.c), ext4 (ext4.c, which must never write: checked), each with
 * its own seeds. The input is a plain image or a
 * sparse one (shim.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shim.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/exfat.h"
#include "fs/ntfs.h"
#include "fs/ext4.h"
#include "lib/panic.h"

#define FS_FAT   0
#define FS_EXFAT 1
#define FS_NTFS  2
#define FS_EXT4  3
#ifndef FS_KIND
#define FS_KIND FS_FAT
#endif

#define MAX_DEPTH      5
#define NAMES_PER_DIR  12
#define VISIT_BUDGET   400              /* directory entries per input */

static uint8_t scratch[70000];

static int mount_it(struct block_device *dev, struct filesystem **fs)
{
#if FS_KIND == FS_FAT
    fat_probe(dev);
    return fat_mount(dev, fs);
#elif FS_KIND == FS_EXFAT
    exfat_probe(dev);
    return exfat_mount(dev, fs);
#elif FS_KIND == FS_NTFS
    ntfs_probe(dev);
    return ntfs_mount(dev, fs);
#else
    ext4_probe(dev);
    ext4_volume_serial(dev);
    return ext4_mount(dev, fs);
#endif
}

static void unmount_it(struct filesystem *fs)
{
    fs->ops->unmount(fs);
    free(fs);
}

/* FUZZ_VERBOSE=1: say what was found (to check a seed really mounts). */
static bool verbose(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("FUZZ_VERBOSE") != NULL;
    return v;
}

static void join(char *out, const char *dir, const char *name)
{
    if (dir[0] == '\0')
        snprintf(out, FILE_PATH_MAX, "%s", name);
    else
        snprintf(out, FILE_PATH_MAX, "%s/%s", dir, name);
}

/* Read a file the way programs do: the start, a piece in the middle of a
 * cluster boundary, the end, and past the end. */
static void read_file(struct filesystem *fs, struct vfs_file *f)
{
    struct file_info info;
    if (fs->ops->fstat(f, &info) < 0)
        return;
    static const uint64_t offsets[] = { 0, 511, 4095, 65536 + 3 };
    for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++)
        fs->ops->read(f, offsets[i], scratch, i == 0 ? sizeof scratch : 1000);
    if (info.size > 100)
        fs->ops->read(f, info.size - 100, scratch, 200);
    fs->ops->read(f, info.size, scratch, 16);
    fs->ops->read(f, UINT64_MAX - 10, scratch, 16);
}

static void visit(struct filesystem *fs, const char *path, int depth, int *budget)
{
    struct vfs_file f;
    memset(&f, 0, sizeof f);
    f.fs = fs;
    if (fs->ops->open(fs, path, FILE_READ, &f) < 0)
        return;
    if (verbose())
        fprintf(stderr, "  %s/%s\n", path, f.type == FILE_TYPE_DIR ? "  (folder)" : "");
    if (f.type != FILE_TYPE_DIR) {
        read_file(fs, &f);
        fs->ops->close(&f);
        return;
    }
    static char names[MAX_DEPTH + 1][NAMES_PER_DIR][FILE_NAME_MAX];
    int count = 0;
    uint64_t cookie = 0;
    struct file_entry e;
    while (*budget > 0) {
        (*budget)--;
        uint64_t before = cookie;
        int r = fs->ops->readdir(&f, &cookie, &e);
        if (r != 1)
            break;
        if (cookie <= before)
            panic("readdir did not move forward (%lu -> %lu)", (unsigned long)before,
                  (unsigned long)cookie);
        if (memchr(e.name, '\0', sizeof e.name) == NULL)
            panic("readdir returned a name without its terminator");
        if (strchr(e.name, '/') != NULL || strcmp(e.name, ".") == 0 ||
            strcmp(e.name, "..") == 0 || e.name[0] == '\0')
            panic("readdir returned an unsafe name \"%s\"", e.name);
        if (count < NAMES_PER_DIR)
            memcpy(names[depth][count++], e.name, FILE_NAME_MAX);
    }
    fs->ops->close(&f);

    for (int i = 0; i < count; i++) {
        char child[FILE_PATH_MAX];
        join(child, path, names[depth][i]);
        struct file_info info;
        /* A link: its text (the VFS would follow it; the driver never). */
        if (fs->ops->stat(fs, child, &info) == 0 && info.type == FILE_TYPE_LINK &&
            fs->ops->readlink != NULL) {
            char target[FILE_PATH_MAX];
            int n = fs->ops->readlink(fs, child, target, sizeof target);
            if (n >= 0 && (n >= (int)sizeof target || target[n] != '\0'))
                panic("readlink returned %d without its terminator", n);
            /* Walking through a link is the VFS's job: -ENOTDIR here. */
            char through[FILE_PATH_MAX];
            join(through, child, "x");
            if (fs->ops->stat(fs, through, &info) == 0)
                panic("a path walked through the link %s", child);
        }
        /* The same name in another case: the lookups compare names
         * without caring about case (FAT, exFAT and NTFS all do). */
        for (char *p = child + strlen(path); *p; p++)
            if (*p >= 'a' && *p <= 'z')
                *p = (char)(*p - 32);
        fs->ops->stat(fs, child, &info);
        join(child, path, names[depth][i]);
        if (depth < MAX_DEPTH)
            visit(fs, child, depth + 1, budget);
    }
    /* And names that are not there, or are odd. */
    struct file_info info;
    char odd[FILE_PATH_MAX];
    join(odd, path, "no such file.txt");
    fs->ops->stat(fs, odd, &info);
    join(odd, path, "\xC3\xA9t\xC3\xA9");
    fs->ops->stat(fs, odd, &info);
}

static void read_volume(struct block_device *dev)
{
    struct filesystem *fs;
    int r = mount_it(dev, &fs);
    if (verbose())
        fprintf(stderr, "mount %s: %d\n", dev->read_only ? "read-only" : "writable", r);
    if (r < 0)
        return;
    int budget = VISIT_BUDGET;
    struct fs_info info;
    fs->ops->statfs(fs, &info);
    visit(fs, "", 0, &budget);
    unmount_it(fs);
}

#if FS_KIND == FS_FAT || FS_KIND == FS_EXFAT
/* Kovalen writes FAT32 and exFAT: change the volume the way programs
 * would - a growing file that may have to become a chain, a gap of
 * zeros, a big truncate, renames, deletes. */
static void change_volume(struct block_device *dev)
{
    struct filesystem *fs;
    if (mount_it(dev, &fs) < 0)
        return;
    if (fs->read_only) {
        unmount_it(fs);
        return;
    }
    const struct fs_ops *ops = fs->ops;
    struct vfs_file f;

    ops->mkdir(fs, "fuzz");
    ops->mkdir(fs, "fuzz/A folder with a long name");
    memset(&f, 0, sizeof f);
    f.fs = fs;
    if (ops->open(fs, "fuzz/A new file.txt", FILE_READ | FILE_WRITE | FILE_CREATE, &f) == 0) {
        memset(scratch, 'x', 9000);
        ops->write(&f, 0, scratch, 9000);
        ops->truncate(&f, 100);
        ops->write(&f, 70000, scratch, 10);         /* a gap of zeros */
        ops->read(&f, 0, scratch, sizeof scratch);
#if FS_KIND == FS_EXFAT
        ops->truncate(&f, 5ull << 30);              /* past 4 GiB: -ENOSPC here */
        ops->truncate(&f, 300000);                  /* past ValidDataLength */
        ops->write(&f, 299990, scratch, 20);
#endif
        ops->close(&f);
    }
    /* Whatever is in the root: grow it, rename it, delete it. */
    memset(&f, 0, sizeof f);
    f.fs = fs;
    char first[FILE_NAME_MAX] = "", second[FILE_NAME_MAX] = "";
    if (ops->open(fs, "", FILE_READ, &f) == 0) {
        uint64_t cookie = 0;
        struct file_entry e;
        int n = 0;
        while (n < 8 && ops->readdir(&f, &cookie, &e) == 1) {
            if (strcmp(e.name, "fuzz") != 0) {
                if (first[0] == '\0')
                    memcpy(first, e.name, sizeof first);
                else if (second[0] == '\0')
                    memcpy(second, e.name, sizeof second);
            }
            n++;
        }
        ops->close(&f);
    }
    if (first[0] != '\0') {
        memset(&f, 0, sizeof f);
        f.fs = fs;
        if (ops->open(fs, first, FILE_READ | FILE_WRITE, &f) == 0) {
            if (f.type == FILE_TYPE_FILE) {
                ops->write(&f, 5, "changed", 7);
                ops->truncate(&f, 3);
            }
            ops->close(&f);
        }
        ops->rename(fs, first, "fuzz/moved here");
        ops->rename(fs, "fuzz/moved here", "renamed back.bin");
    }
    if (second[0] != '\0') {
        ops->unlink(fs, second);
        ops->rmdir(fs, second);
    }
    ops->rename(fs, "fuzz", "fuzz/inside itself");     /* must be refused */
    ops->unlink(fs, "fuzz/A new file.txt");
    ops->rmdir(fs, "fuzz/A folder with a long name");

#if FS_KIND == FS_FAT
    struct fat_check_report report;
    fat_check(fs, true, &report);
#else
    struct exfat_check_report report;
    exfat_check(fs, &report);
#endif
    ops->sync(fs);
    unmount_it(fs);

#if FS_KIND == FS_FAT
    struct fat_peek peek;
    if (fat_peek(dev, &peek) == 0) {
        char why[160];
        fat_resize(dev, dev->sectors, why, sizeof why);
        fat_set_label(dev, "FUZZED");
    }
#endif
    read_volume(dev);
}
#endif

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t *image;
    size_t image_size;
    if (!fuzz_expand_image(data, size, &image, &image_size)) {
        image = malloc(size ? size : 1);
        if (image == NULL)
            return 0;
        memcpy(image, data, size);
        image_size = size;
    }

    /* As a read-only stick (how USB disks start without usbdisk=rw). */
    struct fuzz_disk disk;
    fuzz_disk_init(&disk, "fuzz0", image, image_size, true);
    read_volume(&disk.dev);
#if FS_KIND == FS_EXT4
    /* On a writable disk too: the driver must never write a byte. */
    fuzz_disk_init(&disk, "fuzz0", image, image_size, false);
    read_volume(&disk.dev);
    if (disk.writes != 0)
        panic("the ext4 driver wrote %lu sectors", (unsigned long)disk.writes);
#endif
#if FS_KIND == FS_FAT || FS_KIND == FS_EXFAT
    /* And writable. */
    fuzz_disk_init(&disk, "fuzz0", image, image_size, false);
    change_volume(&disk.dev);
#endif
    if (fuzz_block_users != 0)
        panic("%d block device user(s) left after unmounting", fuzz_block_users);
    free(image);
    return 0;
}
