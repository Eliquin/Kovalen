/*
 * ext4_test.c - tests for the ext4 driver: reading, and writing the
 * volumes Linux made (writing on volumes we make: ext4_write_test.c).
 *
 * Two kinds:
 *  - A small ext4 volume built here, byte by byte, in a RAM disk (with
 *    and without metadata_csum), then damaged in one place at a time:
 *    the driver must refuse what it should, fail only the damaged object
 *    (-EIO) and read the rest. It has no journal, so it is mounted
 *    read-only, and not one byte may be written.
 *  - The volumes Linux's own tools made (tests/make-ext4-disk.sh), on a
 *    SATA disk run-tests.sh attaches (a fresh copy each run): every file
 *    in their MANIFEST.txt must read back exactly. Then the ext4 ones are
 *    changed in every way the driver knows - an htree folder, inline
 *    data, uninitialised extents, a file past 4 GiB - and the ext2 one
 *    must stay read-only. After the run, e2fsck and debugfs on the host
 *    check what was written. Without that disk (no e2fsprogs on the host)
 *    those tests have nothing to check.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/ext4.h"
#include "fs/lock.h"
#include "fs/storage.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/sha256.h"
#include "lib/kprintf.h"

/* ------------------------------------------- a volume built by hand -- */

/*
 * 64 blocks of 1 KiB, one group, 32 inodes of 256 bytes:
 *   block 1 superblock, 2 group descriptors, 3-4 bitmaps (not read),
 *   5-12 inode table, 13 root folder, 14 hello.txt, 15 folder "sub",
 *   16 big.bin's extent leaf, 17-20 big.bin's data, 21 sub/deep.txt
 * Inodes: 2 root, 12 hello.txt, 13 sub, 14 link -> hello.txt,
 *   15 loop1 -> loop2, 16 loop2 -> loop1, 17 big.bin (12 KiB: blocks 0-1
 *   and 10-11 written, 2-9 a hole; an extent tree of depth 1),
 *   18 sub/deep.txt, 19 fifo
 */
#define BS          1024u
#define BLOCKS      64u
#define IPG         32u
#define ISIZE       256u
#define ITABLE      5u
#define MOUNT       "/tmp/ktext4"
#define UUID_FIRST  0x61766f4bu         /* the UUID's first four bytes */

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint8_t *block_at(uint8_t *img, uint32_t b) { return img + (size_t)b * BS; }
static uint8_t *inode_at(uint8_t *img, uint32_t ino)
{
    return block_at(img, ITABLE) + (size_t)(ino - 1) * ISIZE;
}

static void inode(uint8_t *img, uint32_t ino, uint16_t mode, uint32_t size, uint16_t links,
                  uint32_t uid)
{
    uint8_t *i = inode_at(img, ino);
    le16(i + 0x00, mode);
    le16(i + 0x02, (uint16_t)uid);
    le32(i + 0x04, size);
    le32(i + 0x10, 1700000000);                 /* mtime */
    le16(i + 0x18, 100);                        /* gid */
    le16(i + 0x1A, links);
    le16(i + 0x78, (uint16_t)(uid >> 16));
    le16(i + 0x80, 32);                         /* extra_isize */
}

/* Extents in the inode: a leaf with `count` (first, length, start). */
static void inode_extents(uint8_t *img, uint32_t ino, uint32_t count, const uint32_t *e)
{
    uint8_t *i = inode_at(img, ino);
    le32(i + 0x20, 0x80000);                    /* EXTENTS_FL */
    uint8_t *h = i + 0x28;
    le16(h, 0xF30A);
    le16(h + 2, (uint16_t)count);
    le16(h + 4, 4);
    for (uint32_t k = 0; k < count; k++) {
        le32(h + 12 + 12 * k, e[3 * k]);
        le16(h + 16 + 12 * k, (uint16_t)e[3 * k + 1]);
        le32(h + 20 + 12 * k, e[3 * k + 2]);
    }
}

static void fast_link(uint8_t *img, uint32_t ino, const char *target)
{
    inode(img, ino, 0120777, (uint32_t)strlen(target), 1, 0);
    memcpy(inode_at(img, ino) + 0x28, target, strlen(target));
}

/* Directory entries: writes one at *at; `last` stretches it to `end`. */
static void entry(uint8_t *b, uint32_t *at, uint32_t ino, const char *name, uint8_t type,
                  uint32_t end, bool last)
{
    uint32_t length = (8 + (uint32_t)strlen(name) + 3) & ~3u;
    if (last)
        length = end - *at;
    le32(b + *at, ino);
    le16(b + *at + 4, (uint16_t)length);
    b[*at + 6] = (uint8_t)strlen(name);
    b[*at + 7] = type;
    memcpy(b + *at + 8, name, strlen(name));
    *at += length;
}

/* Recompute every checksum of a metadata_csum image. */
static void seal(uint8_t *img)
{
    uint8_t *sb = img + 1024;
    if (!(rd32(sb + 0x64) & 0x400))
        return;
    uint32_t seed = crc32c_raw(~0u, sb + 0x68, 16);
    /* Inodes (the whole table: unused ones too, harmless). */
    for (uint32_t ino = 1; ino <= IPG; ino++) {
        uint8_t *i = inode_at(img, ino);
        if (rd16(i) == 0)
            continue;
        le16(i + 0x7C, 0);
        le16(i + 0x82, 0);
        uint32_t c = crc32c_raw(seed, &ino, 4);
        c = crc32c_raw(c, i + 0x64, 4);
        c = crc32c_raw(c, i, ISIZE);
        le16(i + 0x7C, (uint16_t)c);
        le16(i + 0x82, (uint16_t)(c >> 16));
    }
    /* Folder blocks (the tail is the last 12 bytes) and the extent leaf. */
    static const uint32_t dirs[][2] = { { 13, 2 }, { 15, 13 } };
    for (size_t k = 0; k < 2; k++) {
        uint32_t ino = dirs[k][1];
        uint8_t *gen = inode_at(img, ino) + 0x64;
        uint32_t c = crc32c_raw(crc32c_raw(seed, &ino, 4), gen, 4);
        uint8_t *b = block_at(img, dirs[k][0]);
        le32(b + BS - 4, crc32c_raw(c, b, BS - 12));
    }
    uint32_t big = 17;
    uint32_t c = crc32c_raw(crc32c_raw(seed, &big, 4), inode_at(img, big) + 0x64, 4);
    uint8_t *leaf = block_at(img, 16);
    uint32_t tail = 12 + 12 * rd16(leaf + 4);
    le32(leaf + tail, crc32c_raw(c, leaf, tail));
    /* The group descriptor, then the superblock. */
    uint8_t *gd = block_at(img, 2);
    uint32_t group = 0;
    le16(gd + 0x1E, 0);
    c = crc32c_raw(crc32c_raw(seed, &group, 4), gd, 32);
    le16(gd + 0x1E, (uint16_t)c);
    le32(sb + 0x3FC, crc32c_raw(~0u, sb, 0x3FC));
}

/* Build the volume into `img` (BLOCKS * BS bytes). */
static void build(uint8_t *img, bool csum)
{
    memset(img, 0, BLOCKS * BS);
    uint8_t *sb = img + 1024;
    le32(sb + 0x00, IPG);                       /* inodes */
    le32(sb + 0x04, BLOCKS);
    le32(sb + 0x0C, 40);                        /* free blocks */
    le32(sb + 0x10, IPG - 19);
    le32(sb + 0x14, 1);                         /* first data block */
    le32(sb + 0x18, 0);                         /* 1 KiB blocks */
    le32(sb + 0x1C, 0);
    le32(sb + 0x20, 8192);
    le32(sb + 0x24, 8192);
    le32(sb + 0x28, IPG);
    le16(sb + 0x38, 0xEF53);
    le16(sb + 0x3A, 1);                         /* clean */
    le32(sb + 0x4C, 1);                         /* dynamic revision */
    le32(sb + 0x54, 11);
    le16(sb + 0x58, ISIZE);
    le32(sb + 0x60, 0x0002 | 0x0040);           /* filetype, extents */
    le32(sb + 0x64, csum ? 0x0400 | 0x0040 : 0x0040);  /* (metadata_csum), extra_isize */
    static const uint8_t uuid[16] = { 0x4b, 0x6f, 0x76, 0x61, 1, 2, 3, 4,
                                      5, 6, 7, 8, 9, 10, 11, 12 };
    memcpy(sb + 0x68, uuid, 16);
    memcpy(sb + 0x78, "KtExt4", 6);
    sb[0x175] = 1;                              /* crc32c */

    uint8_t *gd = block_at(img, 2);
    le32(gd + 0x00, 3);
    le32(gd + 0x04, 4);
    le32(gd + 0x08, ITABLE);
    le16(gd + 0x0C, 40);
    le16(gd + 0x0E, IPG - 19);

    static const uint32_t root_ext[] = { 0, 1, 13 }, hello_ext[] = { 0, 1, 14 },
                          sub_ext[] = { 0, 1, 15 }, deep_ext[] = { 0, 1, 21 };
    inode(img, 2, 040755, BS, 3, 0);
    inode_extents(img, 2, 1, root_ext);
    inode(img, 12, 0100644, 13, 1, 1000);
    inode_extents(img, 12, 1, hello_ext);
    memcpy(block_at(img, 14), "Hello, ext4!\n", 13);
    inode(img, 13, 040750, BS, 2, 70000);
    inode_extents(img, 13, 1, sub_ext);
    fast_link(img, 14, "hello.txt");
    fast_link(img, 15, "loop2");
    fast_link(img, 16, "loop1");
    /* big.bin: a depth-1 tree. The root's one index entry points at the
     * leaf in block 16; the leaf has two extents. */
    inode(img, 17, 0100644, 12 * BS, 1, 0);
    uint8_t *i = inode_at(img, 17);
    le32(i + 0x20, 0x80000);
    le16(i + 0x28, 0xF30A);
    le16(i + 0x2A, 1);
    le16(i + 0x2C, 4);
    le16(i + 0x2E, 1);                          /* depth 1 */
    le32(i + 0x34, 0);                          /* index: from block 0 */
    le32(i + 0x38, 16);                         /* the leaf */
    uint8_t *leaf = block_at(img, 16);
    le16(leaf, 0xF30A);
    le16(leaf + 2, 2);
    le16(leaf + 4, (BS - 12) / 12);
    le32(leaf + 12, 0);  le16(leaf + 16, 2); le32(leaf + 20, 17);
    le32(leaf + 24, 10); le16(leaf + 28, 2); le32(leaf + 32, 19);
    memset(block_at(img, 17), 'a', BS);
    memset(block_at(img, 18), 'b', BS);
    memset(block_at(img, 19), 'c', BS);
    memset(block_at(img, 20), 'd', BS);
    inode(img, 18, 0100600, 5, 1, 1000);
    inode_extents(img, 18, 1, deep_ext);
    memcpy(block_at(img, 21), "deep\n", 5);
    inode(img, 19, 010644, 0, 1, 0);

    uint32_t end = csum ? BS - 12 : BS;
    uint8_t *root = block_at(img, 13);
    uint32_t at = 0;
    entry(root, &at, 2, ".", 2, end, false);
    entry(root, &at, 2, "..", 2, end, false);
    entry(root, &at, 12, "hello.txt", 1, end, false);
    entry(root, &at, 13, "sub", 2, end, false);
    entry(root, &at, 14, "link", 7, end, false);
    entry(root, &at, 15, "loop1", 7, end, false);
    entry(root, &at, 16, "loop2", 7, end, false);
    entry(root, &at, 17, "big.bin", 1, end, false);
    entry(root, &at, 19, "fifo", 5, end, true);
    uint8_t *sub = block_at(img, 15);
    at = 0;
    entry(sub, &at, 13, ".", 2, end, false);
    entry(sub, &at, 2, "..", 2, end, false);
    entry(sub, &at, 18, "deep.txt", 1, end, true);
    if (csum) {
        for (uint8_t *b = root; b != NULL; b = b == root ? sub : NULL) {
            le16(b + BS - 8, 12);
            b[BS - 5] = 0xDE;
        }
    }
    seal(img);
}

static struct block_device *disk;

/* Put `img` on a fresh RAM disk, registered but not mounted. */
static int make_disk(const uint8_t *img)
{
    disk = ramdisk_create("ktext4", BLOCKS * BS / SECTOR_SIZE);
    if (disk == NULL)
        return -ENOMEM;
    int err = disk->ops->write(disk, 0, BLOCKS * BS / SECTOR_SIZE, img);
    /* "Ejected": a USB stick plugged in meanwhile makes the kernel mount
     * every volume it finds; this one only by hand, here. */
    disk->ejected = true;
    if (err == 0)
        err = block_register(disk);
    return err;
}

static void drop_disk(void)
{
    if (disk == NULL)
        return;
    block_unregister(disk);
    ramdisk_destroy(disk);
    disk = NULL;
}

/* ext4_mount on the image, unmounted again at once: its result. */
static int try_mount(const uint8_t *img)
{
    int err = make_disk(img);
    struct filesystem *fs;
    if (err == 0) {
        err = ext4_mount(disk, &fs);
        if (err == 0) {
            fs->ops->unmount(fs);
            kfree(fs);
        }
    }
    drop_disk();
    return err;
}

static int mount_image(const uint8_t *img)
{
    int err = make_disk(img);
    if (err == 0)
        err = storage_mount(disk, MOUNT, NULL);
    return err;
}

static void unmount_image(void)
{
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    drop_disk();
}

static long read_path(const char *path, void *buffer, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_read(f, buffer, size);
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

static uint8_t *new_image(bool csum)
{
    uint8_t *img = kmalloc(BLOCKS * BS);
    if (img != NULL)
        build(img, csum);
    return img;
}

/* Everything a healthy volume must do, read through the VFS. */
static void check_small_volume(struct ktest_context *ktest_ctx, bool csum)
{
    uint8_t *img = new_image(csum);
    uint8_t *buf = kmalloc(16 * BS);
    KCHECK(img != NULL && buf != NULL);
    uint8_t before[SHA256_SIZE], after[SHA256_SIZE];
    sha256(img, BLOCKS * BS, before);
    KCHECK_EQ(mount_image(img), 0);

    KCHECK_EQ(read_path(MOUNT "/hello.txt", buf, 100), 13);
    KCHECK_EQ(memcmp(buf, "Hello, ext4!\n", 13), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(MOUNT "/hello.txt", &info), 0);
    KCHECK_EQ(info.uid, 1000);
    KCHECK_EQ(info.gid, 100);
    KCHECK_EQ(info.mode, 0644);
    KCHECK_EQ(info.links, 1);
    KCHECK_EQ(info.modified, 1700000000);
    KCHECK_EQ(vfs_stat(MOUNT "/sub", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_DIR);
    KCHECK_EQ(info.uid, 70000);                 /* the high half of the owner */
    KCHECK_EQ(info.mode, 0750);
    KCHECK_EQ(read_path(MOUNT "/sub/deep.txt", buf, 100), 5);

    /* The depth-1 tree: data, a hole of zeros, data. */
    KCHECK_EQ(read_path(MOUNT "/big.bin", buf, 16 * BS), 12 * BS);
    KCHECK(buf[0] == 'a' && buf[BS] == 'b' && buf[2 * BS] == 0 && buf[10 * BS - 1] == 0 &&
           buf[10 * BS] == 'c' && buf[12 * BS - 1] == 'd');

    /* Links: the VFS follows them, the driver only describes them. */
    KCHECK_EQ(vfs_stat(MOUNT "/link", &info), 0);
    KCHECK_EQ(info.size, 13);
    KCHECK_EQ(vfs_lstat(MOUNT "/link", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    char target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_readlink(MOUNT "/link", target), 9);
    KCHECK_STR_EQ(target, "hello.txt");
    KCHECK_EQ(read_path(MOUNT "/link", buf, 100), 13);
    KCHECK_EQ(vfs_stat(MOUNT "/loop1", &info), -ELOOP);
    KCHECK_EQ(vfs_stat(MOUNT "/link/x", &info), -ENOTDIR);

    /* A FIFO is listed, but there is nothing behind it to open. */
    KCHECK_EQ(vfs_stat(MOUNT "/fifo", &info), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/fifo", FILE_READ, &f), -EACCES);
    KCHECK_EQ(count_dir(MOUNT), 7);
    KCHECK_EQ(vfs_stat(MOUNT "/nothing", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(MOUNT "/hello.txt/x", &info), -ENOTDIR);

    /* Nothing changes. */
    KCHECK_EQ(vfs_open(MOUNT "/new.txt", FILE_WRITE | FILE_CREATE, &f), -EROFS);
    KCHECK_EQ(vfs_open(MOUNT "/hello.txt", FILE_WRITE, &f), -EROFS);
    KCHECK_EQ(vfs_unlink(MOUNT "/hello.txt"), -EROFS);
    KCHECK_EQ(vfs_mkdir(MOUNT "/dir"), -EROFS);
    KCHECK_EQ(vfs_rename(MOUNT "/hello.txt", MOUNT "/x"), -EROFS);
    KCHECK_EQ(vfs_symlink("x", MOUNT "/l"), -EROFS);
    KCHECK_EQ(vfs_chmod(MOUNT "/hello.txt", 0600), -EROFS);
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_STR_EQ(fsi.type, "ext4");
    KCHECK_STR_EQ(fsi.label, "KtExt4");
    KCHECK_EQ(fsi.read_only, 1);
    KCHECK_EQ(fsi.total_bytes, BLOCKS * BS);
    uint32_t serial;
    KCHECK_EQ(vfs_volume_serial(MOUNT, &serial), 0);
    KCHECK_EQ(serial, UUID_FIRST);
    KCHECK_EQ(storage_volume_serial(disk), UUID_FIRST);
    bool writable = false;
    KCHECK_STR_EQ(storage_kind(disk, &writable), "ext4");
    KCHECK(writable);   /* the kind is; this volume (no journal) stays read-only */

    /* Not one byte written: the disk as the driver below the cache sees
     * it is still the image. */
    struct block_device *d = disk;
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    KCHECK_EQ(block_sync(d), 0);
    KCHECK_EQ(d->sectors_written, 0);
    KCHECK_EQ(block_read_device(d, 0, BLOCKS * BS / SECTOR_SIZE, img), 0);
    sha256(img, BLOCKS * BS, after);
    KCHECK_EQ(memcmp(before, after, SHA256_SIZE), 0);
    drop_disk();
    kfree(img);
    kfree(buf);
}

KTEST(ext4_reads_a_small_volume)
{
    check_small_volume(ktest_ctx, false);
}

KTEST(ext4_reads_a_small_volume_with_checksums)
{
    check_small_volume(ktest_ctx, true);
}

KTEST(ext4_refuses_volumes_it_must_not_mount)
{
    uint8_t *img = kmalloc(BLOCKS * BS);
    KCHECK(img != NULL);
    uint8_t *sb = img + 1024;

    build(img, true);
    KCHECK_EQ(try_mount(img), 0);               /* the healthy one mounts */

    build(img, true);
    le16(sb + 0x38, 0xEF54);                    /* bad magic */
    seal(img);
    KCHECK_EQ(make_disk(img), 0);
    KCHECK(!ext4_probe(disk));
    drop_disk();
    KCHECK_EQ(try_mount(img), -EINVAL);

    build(img, true);
    le32(sb + 0x60, rd32(sb + 0x60) | 0x00100000);  /* an unknown incompat feature */
    seal(img);
    KCHECK_EQ(try_mount(img), -ENOSYS);

    build(img, true);
    le32(sb + 0x60, rd32(sb + 0x60) | 0x0004);  /* "needs recovery", no journal */
    seal(img);
    KCHECK_EQ(try_mount(img), 0);               /* read-only: what was before */

    build(img, true);
    le32(sb + 0x60, rd32(sb + 0x60) | 0x10000); /* encrypted */
    seal(img);
    KCHECK_EQ(try_mount(img), -ENOSYS);

    build(img, true);
    le32(sb + 0x18, 7);                         /* 128 KiB blocks */
    seal(img);
    KCHECK_EQ(try_mount(img), -EINVAL);

    build(img, true);
    sb[0x78] ^= 1;                              /* changed after sealing */
    KCHECK_EQ(try_mount(img), -EIO);            /* the superblock's checksum */

    build(img, true);
    le32(sb + 0x04, 1u << 20);                  /* bigger than the disk */
    le32(sb + 0x00, 128 * IPG);
    seal(img);
    KCHECK_EQ(try_mount(img), -EIO);

    build(img, true);
    block_at(img, 2)[0x08] ^= 1;                /* the group descriptor's checksum */
    KCHECK_EQ(try_mount(img), -EIO);            /* so the root can't be read */

    build(img, false);
    le32(block_at(img, 2) + 0x08, BLOCKS - 2);  /* an inode table past the end */
    KCHECK_EQ(try_mount(img), -EIO);

    build(img, true);
    inode_at(img, 2)[0x10] ^= 1;                /* the root inode's checksum */
    KCHECK_EQ(try_mount(img), -EIO);
    kfree(img);
}

/* Damage that must stay local: one object fails with -EIO, the rest of
 * the volume reads on. */
KTEST(ext4_damage_fails_only_the_damaged_object)
{
    uint8_t *img = kmalloc(BLOCKS * BS);
    uint8_t *buf = kmalloc(16 * BS);
    KCHECK(img != NULL && buf != NULL);
    struct file_info info;

    for (int csum = 0; csum <= 1; csum++) {
        /* A corrupt extent header (the leaf's magic), checksums right. */
        build(img, csum);
        block_at(img, 16)[0] ^= 0xFF;
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(read_path(MOUNT "/big.bin", buf, 16 * BS), -EIO);
        KCHECK_EQ(read_path(MOUNT "/hello.txt", buf, 100), 13);
        unmount_image();

        /* An extent tree claiming to be 6 levels deep. */
        build(img, csum);
        le16(inode_at(img, 17) + 0x2E, 6);
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(vfs_stat(MOUNT "/big.bin", &info), -EIO);
        KCHECK_EQ(count_dir(MOUNT), 7);         /* still listed */
        unmount_image();

        /* An extent pointing outside the volume. */
        build(img, csum);
        le32(block_at(img, 16) + 32, BLOCKS + 5);
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(read_path(MOUNT "/big.bin", buf, 16 * BS), -EIO);
        unmount_image();

        /* A folder entry whose length runs past its block. */
        build(img, csum);
        le16(block_at(img, 15) + 24 + 4, 2000);
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(count_dir(MOUNT "/sub"), -EIO);
        KCHECK_EQ(vfs_stat(MOUNT "/sub/deep.txt", &info), -EIO);
        KCHECK_EQ(count_dir(MOUNT), 7);
        unmount_image();

        /* An entry naming an inode number past the volume's. */
        build(img, csum);
        le32(block_at(img, 15) + 24, 99999);
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(vfs_stat(MOUNT "/sub/deep.txt", &info), -EIO);
        KCHECK_EQ(read_path(MOUNT "/hello.txt", buf, 100), 13);
        unmount_image();

        /* An entry naming a free inode. */
        build(img, csum);
        le32(block_at(img, 15) + 24, 25);
        seal(img);
        KCHECK_EQ(mount_image(img), 0);
        KCHECK_EQ(vfs_stat(MOUNT "/sub/deep.txt", &info), -EIO);
        unmount_image();
    }

    /* Checksums: the object is refused, not the volume. */
    build(img, true);
    inode_at(img, 12)[0x04] ^= 1;               /* hello.txt's size */
    KCHECK_EQ(mount_image(img), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/hello.txt", &info), -EIO);
    KCHECK_EQ(read_path(MOUNT "/sub/deep.txt", buf, 100), 5);
    unmount_image();

    build(img, true);
    block_at(img, 15)[40] ^= 1;                 /* in sub's folder block */
    KCHECK_EQ(mount_image(img), 0);
    KCHECK_EQ(count_dir(MOUNT "/sub"), -EIO);
    KCHECK_EQ(read_path(MOUNT "/hello.txt", buf, 100), 13);
    unmount_image();

    build(img, true);
    block_at(img, 16)[20] ^= 1;                 /* big.bin's extent leaf */
    KCHECK_EQ(mount_image(img), 0);
    KCHECK_EQ(read_path(MOUNT "/big.bin", buf, 16 * BS), -EIO);
    KCHECK_EQ(read_path(MOUNT "/hello.txt", buf, 100), 13);
    unmount_image();
    kfree(img);
    kfree(buf);
}

/* ------------------------------------ the volumes Linux's tools made -- */

/* Where the n-th volume with this label is mounted. */
static bool find_ext4(const char *label, char *path)
{
    for (int i = 0; i < 40; i++) {
        if (i == 0)
            strlcpy(path, "/disk", FILE_PATH_MAX);
        else
            ksnprintf(path, FILE_PATH_MAX, "/disk%d", i);
        struct fs_info info;
        if (vfs_mounted_at(path) != NULL && vfs_statfs(path, &info) == 0 &&
            strcmp(info.type, "ext4") == 0 && strcmp(info.label, label) == 0)
            return true;
    }
    return false;
}

/* SHA-256 of a whole file, as 64 hex digits; its size in *size. */
static int hash_file(const char *path, char *hex, uint64_t *size, uint8_t *chunk)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    struct sha256 s;
    sha256_init(&s);
    *size = 0;
    long n;
    while ((n = vfs_read(f, chunk, 65536)) > 0) {
        sha256_update(&s, chunk, (size_t)n);
        *size += (uint64_t)n;
    }
    vfs_close(f);
    if (n < 0)
        return (int)n;
    uint8_t digest[SHA256_SIZE];
    sha256_final(&s, digest);
    for (int i = 0; i < SHA256_SIZE; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", digest[i]);
    return 0;
}

/* The words of a manifest line (at most 4; the last takes the rest). */
static int split(char *line, char **words, int max)
{
    int n = 0;
    char *p = line;
    while (*p != '\0' && n < max) {
        words[n++] = p;
        if (n == max)
            break;
        while (*p != '\0' && *p != ' ')
            p++;
        if (*p == ' ')
            *p++ = '\0';
    }
    return n;
}

static uint64_t number(const char *s)
{
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (uint64_t)(*s++ - '0');
    return v;
}

/* Check every line of the volume's MANIFEST.txt; returns the mismatches. */
static int check_manifest(const char *base, uint8_t *chunk)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/MANIFEST.txt", base);
    void *data;
    size_t size;
    if (vfs_read_whole(path, 1u << 20, &data, &size) < 0) {
        kprintf("\n    %s: no MANIFEST.txt\n", base);
        return 1;
    }
    char *text = kmalloc(size + 1);
    if (text == NULL) {
        kfree(data);
        return 1;
    }
    memcpy(text, data, size);
    text[size] = '\0';
    kfree(data);
    int bad = 0, checked = 0;
    bool ended = false;
    for (char *line = text; *line != '\0' && !ended;) {
        char *end = line;
        while (*end != '\0' && *end != '\n')
            end++;
        char *next = *end == '\n' ? end + 1 : end;
        *end = '\0';
        char *w[4];
        int n;
        bool ok = true;
        struct file_info info;
        if (strncmp(line, "file ", 5) == 0 && (n = split(line, w, 4)) == 4) {
            char hex[2 * SHA256_SIZE + 1];
            uint64_t got;
            ksnprintf(path, sizeof path, "%s/%s", base, w[3]);
            ok = hash_file(path, hex, &got, chunk) == 0 && strcmp(hex, w[1]) == 0 &&
                 got == number(w[2]);
        } else if (strncmp(line, "dir ", 4) == 0 && (n = split(line, w, 3)) == 3) {
            if (strcmp(w[2], ".") == 0)
                strlcpy(path, base, sizeof path);
            else
                ksnprintf(path, sizeof path, "%s/%s", base, w[2]);
            ok = count_dir(path) == (int)number(w[1]);
        } else if (strncmp(line, "link ", 5) == 0 && (n = split(line, w, 3)) == 3) {
            char target[FILE_PATH_MAX];
            ksnprintf(path, sizeof path, "%s/%s", base, w[1]);
            ok = vfs_lstat(path, &info) == 0 && info.type == FILE_TYPE_LINK &&
                 vfs_readlink(path, target) == (int)strlen(w[2]) && strcmp(target, w[2]) == 0;
        } else if (strncmp(line, "special ", 8) == 0 && (n = split(line, w, 2)) == 2) {
            struct vfs_file *f;
            ksnprintf(path, sizeof path, "%s/%s", base, w[1]);
            ok = vfs_lstat(path, &info) == 0 && vfs_open(path, FILE_READ, &f) == -EACCES;
        } else if (strncmp(line, "size ", 5) == 0 && (n = split(line, w, 3)) == 3) {
            ksnprintf(path, sizeof path, "%s/%s", base, w[2]);
            ok = vfs_stat(path, &info) == 0 && info.size == number(w[1]);
        } else if (strncmp(line, "spot ", 5) == 0 && (n = split(line, w, 4)) == 4) {
            struct vfs_file *f;
            ksnprintf(path, sizeof path, "%s/%s", base, w[3]);
            bool zero = strcmp(w[2], "zero") == 0;
            size_t length = zero ? 4096 : strlen(w[2]);
            ok = vfs_open(path, FILE_READ, &f) == 0;
            if (ok) {
                memset(chunk, 0x55, length);
                ok = vfs_pread(f, number(w[1]), chunk, length) == (long)length;
                vfs_close(f);
                for (size_t i = 0; ok && i < length; i++)
                    ok = chunk[i] == (zero ? 0 : (uint8_t)w[2][i]);
            }
        } else if (strcmp(line, "end") == 0) {
            ended = true;
            checked--;
        } else if (*line != '\0') {
            ok = false;
        }
        checked++;
        if (!ok) {
            kprintf("\n    %s: wrong: %s", base, line);
            bad++;
        }
        line = next;
    }
    kfree(text);
    if (!ended) {
        kprintf("\n    %s: MANIFEST.txt is cut short\n", base);
        bad++;
    }
    kprintf("[%s: %d checked] ", base, checked);
    return bad;
}

/* What every one of those volumes must show beyond its manifest. */
static void check_linux_volume(struct ktest_context *ktest_ctx, const char *base, bool ext2)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    ksnprintf(path, sizeof path, "%s/secret.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK(info.uid == 1234 && info.gid == 5678 && info.mode == 0640);
    ksnprintf(path, sizeof path, "%s/odd-mode.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.mode, 0704);
    ksnprintf(path, sizeof path, "%s/wide-owner.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK(info.uid == 70000 && info.gid == 80000);
    ksnprintf(path, sizeof path, "%s/sticky", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK(info.type == FILE_TYPE_DIR && info.mode == 01777);
    ksnprintf(path, sizeof path, "%s/hello.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.links, 2);                   /* and hello-again.txt */
    KCHECK(info.modified > 1700000000);
    ksnprintf(path, sizeof path, "%s/huge-sparse.bin", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.size, (5ull << 30) + 7);

    /* Links followed by the VFS: to a file, through a folder, in a loop. */
    ksnprintf(path, sizeof path, "%s/link-fast", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.size, 18);
    ksnprintf(path, sizeof path, "%s/link-slow", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.size, 10);
    ksnprintf(path, sizeof path, "%s/link-dir/b/c/deep.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    ksnprintf(path, sizeof path, "%s/link-loop-a", base);
    KCHECK_EQ(vfs_stat(path, &info), -ELOOP);

    /* Two names of one file are one file: the same identity, so the same
     * locks and page cache. */
    struct vfs_file *a, *b;
    ksnprintf(path, sizeof path, "%s/hello.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_READ, &a), 0);
    ksnprintf(path, sizeof path, "%s/hello-again.txt", base);
    KCHECK_EQ(vfs_open(path, FILE_READ, &b), 0);
    bool same = vfs_file_identity(a) == vfs_file_identity(b);
    struct file_lock lock = { .type = FILE_LOCK_SHARED };
    int locked = vfs_lock(a, FILE_LOCK_TRY, &lock, 0);
    vfs_close(a);
    vfs_close(b);
    KCHECK(same);
    KCHECK_EQ(locked, 0);

    /* Writable, except ext2 (Kovalen writes only ext4 with a journal). */
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(base, &fsi), 0);
    KCHECK_EQ(fsi.read_only, ext2 ? 1 : 0);
    if (ext2) {
        ksnprintf(path, sizeof path, "%s/new.txt", base);
        KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE, &a), -EROFS);
        KCHECK(strstr(ext4_why_read_only(vfs_mounted_at(base)), "ext2") != NULL);
    }
    KCHECK(fsi.free_bytes > 0 && fsi.free_bytes < fsi.total_bytes);
    uint32_t serial;
    KCHECK_EQ(vfs_volume_serial(base, &serial), 0);
    KCHECK_EQ(serial, UUID_FIRST);
}

/* ------------------------------------ writing what Linux's tools made -- */

#define NOTE        "written by Kovalen's ext4 driver\n"
#define HELLO_MORE  "and from Kovalen\n"

static int run_check(struct filesystem *fs, void *arg)
{
    return ext4_check(fs, arg);
}

static uint32_t problems(const char *mount)
{
    struct ext4_check_report r;
    int err = vfs_with_filesystem(mount, run_check, &r);
    return err < 0 ? 1000 + (uint32_t)-err : r.problems;
}

static long put_file(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n;
}

static long put_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE, &f);
    if (err < 0)
        return err;
    long n = vfs_seek(f, (int64_t)offset, 0) < 0 ? -EIO : vfs_write(f, data, size);
    vfs_close(f);
    return n;
}

/* Change the volume at `base` the ways the host then checks (run-tests.sh:
 * e2fsck -fn, and debugfs for the contents). */
static void write_linux_volume(struct ktest_context *ktest_ctx, const char *base, uint8_t *buf)
{
    char path[FILE_PATH_MAX], other[FILE_PATH_MAX];
    struct file_info info;
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this", base);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this/note.txt", base);
    KCHECK_EQ(put_file(path, NOTE, sizeof NOTE - 1), (long)sizeof NOTE - 1);
    for (uint32_t i = 0; i < 65536; i++)
        buf[i] = (uint8_t)((i * 7 + i / 251) & 255);
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this/pattern.bin", base);
    KCHECK_EQ(put_file(path, buf, 65536), 65536);

    /* hello.txt grows (inline data on Ext4Tiny: moved to a block). */
    ksnprintf(path, sizeof path, "%s/hello.txt", base);
    KCHECK_EQ(put_at(path, 18, HELLO_MORE, sizeof HELLO_MORE - 1), (long)sizeof HELLO_MORE - 1);
    ksnprintf(other, sizeof other, "%s/hello-again.txt", base);
    KCHECK_EQ(vfs_stat(other, &info), 0);
    KCHECK_EQ(info.size, 18 + sizeof HELLO_MORE - 1);   /* one file, two names */
    KCHECK_EQ(vfs_unlink(other), 0);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.links, 1);

    /* The htree folder: names in, out and across, through its index
     * (kept: the host's debugfs checks it is still there). */
    ksnprintf(path, sizeof path, "%s/big-folder/entry-new.txt", base);
    KCHECK_EQ(put_file(path, "new\n", 4), 4);
    ksnprintf(path, sizeof path, "%s/big-folder/entry-0000.txt", base);
    KCHECK_EQ(vfs_unlink(path), 0);
    for (int i = 0; i < 1200; i++) {
        ksnprintf(path, sizeof path, "%s/big-folder/kovalen-%04d.txt", base, i);
        KCHECK_EQ(put_file(path, "k", 1), 1);
    }
    for (int i = 0; i < 1200; i += 3) {
        ksnprintf(path, sizeof path, "%s/big-folder/kovalen-%04d.txt", base, i);
        ksnprintf(other, sizeof other, "%s/docs/moved-%04d.txt", base, i);
        KCHECK_EQ(vfs_rename(path, other), 0);
    }
    ksnprintf(path, sizeof path, "%s/big-folder", base);
    KCHECK_EQ(count_dir(path), 600 + 800);
    ksnprintf(path, sizeof path, "%s/big-folder/entry-0599.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    ksnprintf(path, sizeof path, "%s/big-folder/kovalen-1199.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    ksnprintf(path, sizeof path, "%s/big-folder/kovalen-1197.txt", base);
    KCHECK_EQ(vfs_stat(path, &info), -ENOENT);

    /* An extent tree cut, a file past 4 GiB written, space set aside
     * (uninitialised) written into. */
    struct vfs_file *f;
    ksnprintf(path, sizeof path, "%s/many-extents.bin", base);
    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), 0);
    int cut = vfs_truncate(f, 150 * 8192);
    vfs_close(f);
    KCHECK_EQ(cut, 0);
    ksnprintf(path, sizeof path, "%s/huge-sparse.bin", base);
    KCHECK_EQ(put_at(path, (9ull << 29), "kovalen", 7), 7);
    ksnprintf(path, sizeof path, "%s/prealloc.bin", base);
    KCHECK_EQ(put_at(path, 20 * 4096, "MIDDLE", 6), 6);
    KCHECK_EQ(read_path(path, buf, 53 * 4096), 53 * 4096);
    KCHECK(buf[4096] == 0 && memcmp(buf + 20 * 4096, "MIDDLE", 6) == 0 &&
           buf[20 * 4096 + 6] == 0 && buf[52 * 4096] == 'Q');

    /* Moved, linked, removed, chmod. */
    ksnprintf(path, sizeof path, "%s/docs/a", base);
    ksnprintf(other, sizeof other, "%s/Kovalen wrote this/a", base);
    KCHECK_EQ(vfs_rename(path, other), 0);
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this/a/b/c/deep.txt", base);
    KCHECK_EQ(read_path(path, buf, 100), 10);
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this/link", base);
    KCHECK_EQ(vfs_symlink("../hello.txt", path), 0);
    KCHECK_EQ(read_path(path, buf, 100), (long)(18 + sizeof HELLO_MORE - 1));
    ksnprintf(path, sizeof path, "%s/sticky/inside.txt", base);
    KCHECK_EQ(vfs_unlink(path), 0);
    ksnprintf(path, sizeof path, "%s/sticky", base);
    KCHECK_EQ(vfs_rmdir(path), 0);
    ksnprintf(path, sizeof path, "%s/secret.txt", base);
    KCHECK_EQ(vfs_chmod(path, 0600), 0);
    KCHECK_EQ(problems(base), 0);
}

/* Unmounted and mounted again: what was written is there. Left unmounted
 * (cleanly) for the host's checks. */
static void remount_linux_volume(struct ktest_context *ktest_ctx, const char *base,
                                 uint8_t *buf)
{
    struct filesystem *fs = vfs_mounted_at(base);
    KCHECK(fs != NULL);
    struct block_device *dev = fs->device;
    KCHECK_EQ(storage_unmount(base), 0);
    KCHECK_EQ(storage_mount(dev, base, NULL), 0);
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/Kovalen wrote this/note.txt", base);
    KCHECK_EQ(read_path(path, buf, 100), (long)sizeof NOTE - 1);
    KCHECK_EQ(memcmp(buf, NOTE, sizeof NOTE - 1), 0);
    ksnprintf(path, sizeof path, "%s/hello.txt", base);
    KCHECK_EQ(read_path(path, buf, 100), (long)(18 + sizeof HELLO_MORE - 1));
    KCHECK_EQ(memcmp(buf + 18, HELLO_MORE, sizeof HELLO_MORE - 1), 0);
    KCHECK_EQ(problems(base), 0);
    KCHECK_EQ(storage_unmount(base), 0);
}

KTEST(ext4_reads_and_writes_volumes_linux_made)
{
    static const char *const labels[] = { "Ext4Home", "Ext4Old", "Ext2Disk", "Ext4Tiny" };
    /* The volumes are left unmounted for the host's checks (see
     * remount_linux_volume), so a repeat in the same boot (make test-one
     * REPEAT=2) finds only the ext2 one: there is nothing left to check. */
    static bool done;
    if (done) {
        kprintf("(checked earlier in this boot; left unmounted for the host) ");
        return;
    }
    done = true;
    uint8_t *chunk = kmalloc(53 * 4096);
    KCHECK(chunk != NULL);
    int found = 0;
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; i++) {
        char base[FILE_PATH_MAX];
        if (!find_ext4(labels[i], base))
            continue;
        found++;
        bool ext2 = strcmp(labels[i], "Ext2Disk") == 0;
        KCHECK_EQ(check_manifest(base, chunk), 0);
        check_linux_volume(ktest_ctx, base, ext2);
        if (!ktest_ctx->failed && !ext2) {
            write_linux_volume(ktest_ctx, base, chunk);
            if (!ktest_ctx->failed)
                remount_linux_volume(ktest_ctx, base, chunk);
        }
        if (ktest_ctx->failed)
            break;
    }
    kfree(chunk);
    if (found == 0)
        kprintf("(no ext4 test disk: nothing to check) ");
    else
        KCHECK_EQ(found, 4);
}
