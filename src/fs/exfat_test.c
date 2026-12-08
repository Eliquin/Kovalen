/*
 * exfat_test.c - tests for writing exFAT volumes.
 *
 * Kovalen doesn't format exFAT, so the tests make their volumes here, by
 * hand, on RAM disks: a boot region with its checksum, a FAT, the
 * allocation bitmap, an upcase table and a root directory - what
 * mkfs.exfat writes, small. Then they use the volume through the VFS, as
 * programs do, and after every step exfat_check (exfat.h) must find it
 * consistent: every entry set's checksum and name hash, every chain, and
 * the bitmap agreeing with what the files own. A few tests look at the
 * raw sectors too (the VolumeDirty flag, the NoFatChain flag), and some
 * damage the boot region on purpose: such volumes must stay read-only.
 *
 * What Windows and Linux think of Kovalen's writing is checked by the
 * host instead: run-tests.sh plugs in an exFAT stick made by mkfs.exfat,
 * foreign_fs_test.c writes to it, and fsck.exfat must find it clean.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/exfat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "shell/files.h"
#include "shell/fsck_cmds.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define MOUNT "/tmp/ktexfatw"

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* ------------------------------------------------------ making a volume -- */

struct layout {
    uint32_t cluster_shift;             /* bytes */
    uint32_t fat_sector, fat_length, heap_sector, cluster_count;
    uint32_t bitmap_cluster, upcase_cluster, root_cluster;
};

/* An upcase table: ASCII and Latin-1 letters (enough for the tests),
 * compressed (0xFFFF N: the next N characters are their own upper case),
 * padded with identity entries to the 256 bytes the driver wants. */
static size_t make_upcase(uint16_t *t)
{
    size_t n = 0;
    t[n++] = 0xFFFF;
    t[n++] = 0x61;                          /* 0x00-0x60 */
    for (uint16_t c = 'a'; c <= 'z'; c++)
        t[n++] = (uint16_t)(c - 32);
    t[n++] = 0xFFFF;
    t[n++] = 0xE0 - 0x7B;                   /* 0x7B-0xDF */
    for (uint16_t c = 0xE0; c <= 0xFE; c++)
        t[n++] = c == 0xF7 ? c : (uint16_t)(c - 32);
    t[n++] = 0x178;                         /* y with diaeresis */
    for (uint16_t c = 0x100; n < 128; c++)
        t[n++] = c;
    return n;
}

static uint32_t table_checksum(const uint8_t *data, size_t size)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < size; i++)
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + data[i];
    return sum;
}

static void boot_checksum(uint8_t *region)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < 11 * 512; i++) {
        if (i == 0x6A || i == 0x6B || i == 0x70)
            continue;
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + region[i];
    }
    for (size_t i = 0; i < 512; i += 4)
        le32(region + 11 * 512 + i, sum);
}

static uint64_t cluster_lba(const struct layout *l, uint32_t cluster)
{
    return l->heap_sector + ((uint64_t)(cluster - 2) << (l->cluster_shift - 9));
}

/* Format `dev` (not registered yet: written through its driver) as exFAT
 * with clusters of 1 << cluster_shift bytes. */
static int make_exfat(struct block_device *dev, uint32_t cluster_shift, const char *label,
                      struct layout *l)
{
    uint32_t cluster_size = 1u << cluster_shift, spc = cluster_size / 512;
    l->cluster_shift = cluster_shift;
    l->fat_sector = 128;
    uint64_t guess = (dev->sectors - 128) / spc;
    l->fat_length = (uint32_t)(((guess + 2) * 4 + 511) / 512);
    l->heap_sector = (l->fat_sector + l->fat_length + spc - 1) / spc * spc;
    l->cluster_count = (uint32_t)((dev->sectors - l->heap_sector) / spc);
    uint64_t bitmap_bytes = (l->cluster_count + 7) / 8;
    uint32_t bitmap_clusters = (uint32_t)((bitmap_bytes + cluster_size - 1) / cluster_size);
    uint16_t upcase[128];
    size_t upcase_bytes = make_upcase(upcase) * 2;
    l->bitmap_cluster = 2;
    l->upcase_cluster = 2 + bitmap_clusters;
    l->root_cluster = l->upcase_cluster + 1;
    uint32_t used_end = l->root_cluster + 1;            /* first free cluster */

    uint8_t *buf = kzalloc(24 * 512);
    if (buf == NULL)
        return -ENOMEM;
    /* The boot region, and its backup. */
    buf[0] = 0xEB; buf[1] = 0x76; buf[2] = 0x90;
    memcpy(buf + 3, "EXFAT   ", 8);
    le64(buf + 0x48, dev->sectors);
    le32(buf + 0x50, l->fat_sector);
    le32(buf + 0x54, l->fat_length);
    le32(buf + 0x58, l->heap_sector);
    le32(buf + 0x5C, l->cluster_count);
    le32(buf + 0x60, l->root_cluster);
    le32(buf + 0x64, 0x4B4F5645);                       /* serial */
    le16(buf + 0x68, 0x0100);                           /* version 1.0 */
    buf[0x6C] = 9;
    buf[0x6D] = (uint8_t)(cluster_shift - 9);
    buf[0x6E] = 1;                                      /* one FAT */
    buf[0x6F] = 0x80;
    buf[510] = 0x55;
    buf[511] = 0xAA;
    for (int s = 1; s <= 8; s++)                        /* extended boot sectors */
        le32(buf + s * 512 + 508, 0xAA550000u);
    boot_checksum(buf);
    memcpy(buf + 12 * 512, buf, 12 * 512);
    int err = dev->ops->write(dev, 0, 24, buf);

    /* The FAT: media, reserved, then the chains of the bitmap, the upcase
     * table and the root. */
    uint32_t fat_sectors = (used_end * 4 + 511) / 512;
    uint8_t *fat = kzalloc((size_t)fat_sectors * 512);
    if (fat == NULL) {
        kfree(buf);
        return -ENOMEM;
    }
    le32(fat, 0xFFFFFFF8);
    le32(fat + 4, 0xFFFFFFFF);
    for (uint32_t c = 2; c < used_end; c++) {
        bool last = c == l->upcase_cluster - 1 || c == l->upcase_cluster || c == l->root_cluster;
        le32(fat + c * 4, last ? 0xFFFFFFFF : c + 1);
    }
    if (err == 0)
        err = dev->ops->write(dev, l->fat_sector, fat_sectors, fat);
    kfree(fat);

    /* The bitmap: those clusters used. */
    memset(buf, 0, 512);
    for (uint32_t c = 2; c < used_end; c++)
        buf[(c - 2) / 8] |= (uint8_t)(1u << ((c - 2) % 8));
    if (err == 0)
        err = dev->ops->write(dev, cluster_lba(l, l->bitmap_cluster), 1, buf);
    /* The upcase table. */
    memset(buf, 0, 512);
    memcpy(buf, upcase, upcase_bytes);
    if (err == 0)
        err = dev->ops->write(dev, cluster_lba(l, l->upcase_cluster), 1, buf);
    uint32_t upcase_sum = table_checksum(buf, upcase_bytes);
    /* The root: label, bitmap, upcase table; the rest of it zeros. */
    memset(buf, 0, 512);
    buf[0] = 0x83;
    buf[1] = (uint8_t)strlen(label);
    for (size_t i = 0; label[i] != '\0' && i < 11; i++)
        le16(buf + 2 + i * 2, (uint8_t)label[i]);
    buf[32] = 0x81;
    le32(buf + 32 + 20, l->bitmap_cluster);
    le64(buf + 32 + 24, bitmap_bytes);
    buf[64] = 0x82;
    le32(buf + 64 + 4, upcase_sum);
    le32(buf + 64 + 20, l->upcase_cluster);
    le64(buf + 64 + 24, upcase_bytes);
    if (err == 0)
        err = dev->ops->write(dev, cluster_lba(l, l->root_cluster), 1, buf);
    kfree(buf);
    return err;
}

static struct block_device *disk;
static struct layout geometry;

/* A fresh RAM disk of `sectors` with an exFAT volume, mounted at MOUNT. */
static int setup(uint64_t sectors, uint32_t cluster_shift)
{
    disk = ramdisk_create("ktexfatw", sectors);
    if (disk == NULL)
        return -ENOMEM;
    int err = make_exfat(disk, cluster_shift, "KTEXFAT", &geometry);
    /* "Ejected": a USB stick plugged in meanwhile makes the kernel mount
     * every volume it finds; this one only by hand, here. */
    disk->ejected = true;
    if (err == 0)
        err = block_register(disk);
    if (err == 0)
        err = storage_mount(disk, MOUNT, NULL);
    return err;
}

static void teardown(void)
{
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    block_unregister(disk);
    ramdisk_destroy(disk);
    disk = NULL;
}

static int check_fn(struct filesystem *fs, void *arg)
{
    return exfat_check(fs, arg);
}

/* exfat_check on MOUNT: the number of problems (printed), or an error. */
static int problems(struct exfat_check_report *r)
{
    int err = vfs_with_filesystem(MOUNT, check_fn, r);
    if (err < 0)
        return err;
    int n = (int)(r->bad_sets + r->bad_chains + r->cross_links + r->lost_clusters +
                  r->used_but_free + r->free_count_wrong);
    if (n != 0)
        kprintf("\n    exfat_check: %u bad sets, %u bad chains, %u cross-links, %u lost, "
                "%u used but free, free count %s\n", r->bad_sets, r->bad_chains,
                r->cross_links, r->lost_clusters, r->used_but_free,
                r->free_count_wrong ? "wrong" : "right");
    return n;
}

#define KCHECK_CLEAN()                                                       \
    do {                                                                     \
        struct exfat_check_report report_;                                   \
        KCHECK_EQ(problems(&report_), 0);                                    \
    } while (0)

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 31 + (i >> 9)); }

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

/* Does the file read back as pattern(from + i), `size` bytes? */
static bool reads_pattern(const char *path, uint64_t size, uint64_t from)
{
    void *data;
    size_t got;
    if (vfs_read_whole(path, 4u << 20, &data, &got) < 0)
        return false;
    bool ok = got == size;
    for (size_t i = 0; ok && i < got; i++)
        ok = ((uint8_t *)data)[i] == pattern(from + i);
    kfree(data);
    return ok;
}

/* The stream entry's flags of root file `name` (ASCII, up to 15
 * characters), read from the raw root cluster; -1 if not found. */
static int raw_stream_flags(const char *name)
{
    uint32_t size = 1u << geometry.cluster_shift;
    uint8_t *root = kmalloc(size);
    if (root == NULL)
        return -1;
    int flags = -1;
    if (block_read(disk, cluster_lba(&geometry, geometry.root_cluster), size / 512, root) == 0) {
        for (uint32_t at = 0; at + 96 <= size && root[at] != 0; at += 32) {
            if (root[at] != 0x85 || root[at + 64] != 0xC1 || root[at + 32 + 3] != strlen(name))
                continue;
            bool same = true;
            for (size_t i = 0; same && name[i] != '\0'; i++)
                same = root[at + 64 + 2 + i * 2] == (uint8_t)name[i];
            if (same) {
                flags = root[at + 33];
                break;
            }
        }
    }
    kfree(root);
    return flags;
}

static uint16_t boot_flags(void)
{
    uint8_t sector[512];
    if (block_read(disk, 0, 1, sector) < 0)
        return 0xFFFF;
    return (uint16_t)(sector[0x6A] | sector[0x6B] << 8);
}

/* --------------------------------------------------------------- tests -- */

KTEST(exfat_write_create_overwrite_truncate_delete)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);                 /* 16 MiB, 4 KiB clusters */
    struct fs_info before;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_STR_EQ(before.type, "exfat");
    KCHECK_STR_EQ(before.label, "KTEXFAT");
    KCHECK(!before.read_only);
    KCHECK_EQ(boot_flags() & 2, 0);                     /* mounting wrote nothing */
    KCHECK_CLEAN();

    /* 10000 bytes in unaligned pieces: three clusters, sector and cluster
     * boundaries crossed in the middle of a write. */
    enum { SIZE = 10000 };
    uint8_t *data = kmalloc(SIZE);
    KCHECK(data != NULL);
    for (uint32_t i = 0; i < SIZE; i++)
        data[i] = pattern(i);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/notes.txt", FILE_WRITE | FILE_CREATE, &f), 0);
    for (uint32_t done = 0; done < SIZE;) {
        uint32_t piece = SIZE - done < 777 ? SIZE - done : 777;
        KCHECK_EQ(vfs_write(f, data + done, piece), piece);
        done += piece;
    }
    vfs_close(f);
    KCHECK_EQ(boot_flags() & 2, 2);                     /* VolumeDirty while changed */
    KCHECK(reads_pattern(MOUNT "/NOTES.TXT", SIZE, 0));
    KCHECK_EQ(raw_stream_flags("notes.txt"), 0x03);     /* one run: NoFatChain */
    KCHECK_CLEAN();

    /* Overwrite across the cluster boundary at 4096. */
    KCHECK_EQ(vfs_open(MOUNT "/notes.txt", FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_seek(f, 4000, SEEK_SET), 4000);
    char dots[120];
    memset(dots, '.', sizeof dots);
    KCHECK_EQ(vfs_write(f, dots, sizeof dots), sizeof dots);
    KCHECK_EQ(vfs_seek(f, 3999, SEEK_SET), 3999);
    uint8_t back[122];
    KCHECK_EQ(vfs_read(f, back, sizeof back), sizeof back);
    KCHECK_EQ(back[0], pattern(3999));
    KCHECK(back[1] == '.' && back[97] == '.' && back[120] == '.');
    KCHECK_EQ(back[121], pattern(4120));
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, SIZE);

    /* Truncate: shorter frees clusters; longer reads zeros. */
    KCHECK_EQ(vfs_truncate(f, 5000), 0);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 5000);
    KCHECK_EQ(vfs_truncate(f, 20000), 0);
    KCHECK_EQ(vfs_seek(f, 4999, SEEK_SET), 4999);
    uint8_t tail[200];
    memset(tail, 0xEE, sizeof tail);
    KCHECK_EQ(vfs_read(f, tail, sizeof tail), sizeof tail);
    KCHECK_EQ(tail[0], pattern(4999));
    bool zeros = true;
    for (size_t i = 1; i < sizeof tail; i++)
        zeros = zeros && tail[i] == 0;
    KCHECK(zeros);
    /* A write past the end: the gap reads as zeros too. */
    KCHECK_EQ(vfs_seek(f, 30000, SEEK_SET), 30000);
    KCHECK_EQ(vfs_write(f, "Z", 1), 1);
    KCHECK_EQ(vfs_seek(f, 25000, SEEK_SET), 25000);
    KCHECK_EQ(vfs_read(f, tail, 2), 2);
    KCHECK(tail[0] == 0 && tail[1] == 0);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 30001);
    vfs_close(f);
    KCHECK_CLEAN();

    /* Emptying on open (FILE_TRUNCATE), then deleting: all space back. */
    KCHECK_EQ(put_file(MOUNT "/notes.txt", "x", 1), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/notes.txt", &info), 0);
    KCHECK_EQ(info.size, 1);
    KCHECK_EQ(vfs_unlink(MOUNT "/notes.txt"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/notes.txt", &info), -ENOENT);
    struct fs_info after;
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK_EQ(after.free_bytes, before.free_bytes);
    KCHECK_CLEAN();

    /* sync: everything written, then VolumeDirty cleared and PercentInUse set. */
    KCHECK_EQ(vfs_sync_path(MOUNT), 0);
    KCHECK_EQ(boot_flags() & 2, 0);
    uint8_t boot[512];
    KCHECK_EQ(block_read(disk, 0, 1, boot), 0);
    KCHECK(boot[0x70] <= 100);
    kfree(data);
    teardown();
}

KTEST(exfat_names_directories_and_rename)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    struct file_info info;
    /* Long and non-ASCII names; any case finds them (the upcase table). */
    KCHECK_EQ(put_file(MOUNT "/A rather long file name, longer than fifteen.text", "1", 1), 0);
    KCHECK_EQ(put_file(MOUNT "/caf\xc3\xa9 \xe2\x82\xac.txt", "euro", 4), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/CAF\xc3\x89 \xe2\x82\xac.TXT", &info), 0);
    KCHECK_EQ(info.size, 4);
    KCHECK_EQ(vfs_stat(MOUNT "/a rather LONG file name, longer than fifteen.TEXT", &info), 0);
    /* Names Windows can't have are refused. */
    KCHECK_EQ(put_file(MOUNT "/a:b", "x", 1), -EINVAL);
    KCHECK_EQ(put_file(MOUNT "/trailing.", "x", 1), -EINVAL);
    KCHECK_EQ(put_file(MOUNT "/bad\xff", "x", 1), -EINVAL);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/CAF\xc3\x89 \xe2\x82\xac.txt",
                       FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), -EEXIST);
    KCHECK_CLEAN();

    /* Directories: create, nest, move, rename, refuse. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/one"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/one/two"), 0);
    KCHECK_EQ(vfs_mkdir(MOUNT "/ONE"), -EEXIST);
    KCHECK_EQ(put_file(MOUNT "/one/two/inside.txt", "inside", 6), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/caf\xc3\xa9 \xe2\x82\xac.txt", MOUNT "/one/two/Moved.txt"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/caf\xc3\xa9 \xe2\x82\xac.txt", &info), -ENOENT);
    KCHECK_EQ(vfs_rename(MOUNT "/one/two", MOUNT "/two"), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/two/moved.txt", &info), 0);
    KCHECK_EQ(info.size, 4);
    KCHECK_EQ(vfs_rename(MOUNT "/two/Moved.txt", MOUNT "/two/MOVED.TXT"), 0);   /* case */
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open(MOUNT "/two", FILE_READ | FILE_DIRECTORY, &dir), 0);
    struct file_entry *e = kmalloc(sizeof *e);
    KCHECK(e != NULL);
    int count = 0, moved = 0;
    while (vfs_readdir(dir, e) == 1) {
        count++;
        moved += strcmp(e->name, "MOVED.TXT") == 0;
    }
    vfs_close(dir);
    kfree(e);
    KCHECK_EQ(count, 2);
    KCHECK_EQ(moved, 1);
    /* Into itself, disguised by case: the VFS can't see it, the driver must. */
    KCHECK_EQ(vfs_mkdir(MOUNT "/two/sub"), 0);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/TWO/sub/two"), -EINVAL);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/TWO/x"), -EINVAL);
    KCHECK_EQ(vfs_rename(MOUNT "/two", MOUNT "/one"), -EEXIST);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two"), -ENOTEMPTY);
    KCHECK_EQ(vfs_unlink(MOUNT "/two"), -EISDIR);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two/inside.txt"), -ENOTDIR);
    KCHECK_CLEAN();

    /* An open file can't be deleted or renamed; every open shares it. */
    struct vfs_file *g;
    KCHECK_EQ(vfs_open(MOUNT "/two/inside.txt", FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_open(MOUNT "/TWO/INSIDE.TXT", FILE_READ, &g), 0);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_END), 6);
    KCHECK_EQ(vfs_write(f, " more", 5), 5);
    KCHECK_EQ(vfs_fstat(g, &info), 0);
    KCHECK_EQ(info.size, 11);
    KCHECK_EQ(vfs_unlink(MOUNT "/two/inside.txt"), -EBUSY);
    KCHECK_EQ(vfs_rename(MOUNT "/two/inside.txt", MOUNT "/x.txt"), -EBUSY);
    vfs_close(g);
    vfs_close(f);

    /* Read-only attribute (chmod without w): refused even to root. */
    KCHECK_EQ(vfs_chmod(MOUNT "/two/inside.txt", 0444), 0);
    KCHECK_EQ(vfs_open(MOUNT "/two/inside.txt", FILE_WRITE, &f), -EACCES);
    KCHECK_EQ(vfs_unlink(MOUNT "/two/inside.txt"), -EACCES);
    KCHECK_EQ(vfs_chmod(MOUNT "/two/inside.txt", 0644), 0);

    /* Many files: the root (a FAT chain) and a folder (one run, until the
     * cluster after it is taken) grow by several clusters. */
    char path[FILE_PATH_MAX];
    for (int i = 0; i < 150; i++) {
        ksnprintf(path, sizeof path, MOUNT "/file number %03d with a name.dat", i);
        KCHECK_EQ(put_file(path, path, 8), 0);
        ksnprintf(path, sizeof path, MOUNT "/one/entry %03d of a growing folder", i);
        KCHECK_EQ(put_file(path, path, 9), 0);
    }
    KCHECK_EQ(vfs_stat(MOUNT "/FILE NUMBER 149 WITH A NAME.DAT", &info), 0);
    KCHECK_EQ(info.size, 8);
    KCHECK_EQ(vfs_stat(MOUNT "/one/entry 000 of a growing folder", &info), 0);
    KCHECK_EQ(info.size, 9);
    KCHECK_CLEAN();
    for (int i = 0; i < 150; i += 2) {
        ksnprintf(path, sizeof path, MOUNT "/file number %03d with a name.dat", i);
        KCHECK_EQ(vfs_unlink(path), 0);
    }
    /* New sets go into the holes deleted ones left. */
    for (int i = 0; i < 20; i++) {
        ksnprintf(path, sizeof path, MOUNT "/again %d", i);
        KCHECK_EQ(put_file(path, "again", 5), 0);
    }
    KCHECK_CLEAN();

    /* Remount: everything is still there. */
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(boot_flags() & 2, 0);                     /* clean */
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/two/inside.txt", &info), 0);
    KCHECK_EQ(info.size, 11);
    KCHECK_EQ(vfs_stat(MOUNT "/again 19", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/file number 001 with a name.dat", &info), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/file number 000 with a name.dat", &info), -ENOENT);
    KCHECK_CLEAN();
    KCHECK_EQ(vfs_unlink(MOUNT "/two/inside.txt"), 0);
    KCHECK_EQ(vfs_unlink(MOUNT "/two/MOVED.TXT"), 0);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two/sub"), 0);
    KCHECK_EQ(vfs_rmdir(MOUNT "/two"), 0);
    KCHECK_CLEAN();
    teardown();
}

/* A file in one run (NoFatChain) whose next cluster is taken must become
 * a FAT chain when it grows - and read back the same. */
KTEST(exfat_contiguous_file_becomes_a_chain)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    enum { CLUSTER = 4096, FIRST = 3 * CLUSTER + 100, MORE = 5 * CLUSTER };
    uint8_t *data = kmalloc(FIRST + MORE);
    KCHECK(data != NULL);
    for (uint32_t i = 0; i < FIRST + MORE; i++)
        data[i] = pattern(i);
    KCHECK_EQ(put_file(MOUNT "/movie.bin", data, FIRST), 0);
    KCHECK_EQ(raw_stream_flags("movie.bin"), 0x03);
    KCHECK_EQ(put_file(MOUNT "/blocker", "in the way", 10), 0);  /* the next cluster */
    KCHECK_EQ(raw_stream_flags("blocker"), 0x03);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/movie.bin", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_END), FIRST);
    KCHECK_EQ(vfs_write(f, data + FIRST, MORE), MORE);
    vfs_close(f);
    KCHECK_EQ(raw_stream_flags("movie.bin"), 0x01);     /* a chain now */
    KCHECK(reads_pattern(MOUNT "/movie.bin", FIRST + MORE, 0));
    KCHECK_CLEAN();
    /* The blocker is followed by the movie's new clusters now: it becomes
     * a chain as it grows; a file with free clusters after it grows in
     * place and stays one run. */
    KCHECK_EQ(vfs_open(MOUNT "/blocker", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 3 * CLUSTER), 0);
    vfs_close(f);
    KCHECK_EQ(raw_stream_flags("blocker"), 0x01);
    KCHECK_EQ(put_file(MOUNT "/last", "last", 4), 0);
    KCHECK_EQ(vfs_open(MOUNT "/last", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 3 * CLUSTER), 0);
    vfs_close(f);
    KCHECK_EQ(raw_stream_flags("last"), 0x03);
    KCHECK_CLEAN();
    /* Shrinking the chain and remounting. */
    KCHECK_EQ(vfs_open(MOUNT "/movie.bin", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 2 * CLUSTER + 5), 0);
    vfs_close(f);
    KCHECK_CLEAN();
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK(reads_pattern(MOUNT "/movie.bin", 2 * CLUSTER + 5, 0));
    KCHECK_CLEAN();
    kfree(data);
    teardown();
}

/* Out of space: -ENOSPC, the file as before, nothing lost or leaked. */
KTEST(exfat_disk_full_is_refused_cleanly)
{
    KCHECK_EQ(setup(8 * 2048, 12), 0);                  /* 8 MiB */
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/full", FILE_READ | FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "start", 5), 5);
    /* Growing beyond the free space: all or nothing. */
    KCHECK_EQ(vfs_truncate(f, info.free_bytes + 8192), -ENOSPC);  /* < the volume */
    struct file_info fi;
    KCHECK_EQ(vfs_fstat(f, &fi), 0);
    KCHECK_EQ(fi.size, 5);
    KCHECK_CLEAN();
    /* Writing: as much as fits, then -ENOSPC. */
    uint8_t *chunk = kzalloc(65536);
    KCHECK(chunk != NULL);
    uint64_t written = 5;
    long n;
    while ((n = vfs_write(f, chunk, 65536)) == 65536)
        written += 65536;
    KCHECK(n >= 0 || n == -ENOSPC);
    if (n > 0)
        written += (uint64_t)n;
    KCHECK_EQ(vfs_write(f, "x", 1), -ENOSPC);           /* no room at the end... */
    KCHECK_EQ(vfs_fstat(f, &fi), 0);
    KCHECK_EQ(fi.size, written);
    KCHECK_EQ(written, info.free_bytes);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_write(f, "S", 1), 1);                 /* ...but overwriting works */
    vfs_close(f);
    KCHECK_EQ(vfs_mkdir(MOUNT "/no-room"), -ENOSPC);
    struct fs_info full;
    KCHECK_EQ(vfs_statfs(MOUNT, &full), 0);
    KCHECK_EQ(full.free_bytes, 0);
    KCHECK_CLEAN();
    KCHECK_EQ(vfs_unlink(MOUNT "/full"), 0);
    KCHECK_EQ(vfs_statfs(MOUNT, &full), 0);
    KCHECK_EQ(full.free_bytes, info.free_bytes);
    KCHECK_CLEAN();
    kfree(chunk);
    teardown();
}

/*
 * Bigger than 4 GiB: a 4.5 GiB RAM disk (sparse: only what is written
 * takes memory) and a file of 4 GiB + 40 KiB, made by truncate - its
 * DataLength is past 32 bits, its ValidDataLength small, so nothing but
 * bitmap sectors is written. Read near the end (zeros), turn it into a
 * chain of 131 thousand clusters, shrink it, remount.
 */
KTEST(exfat_file_bigger_than_4_gib)
{
    const uint64_t big = (4ull << 30) + 40 * 1024;
    KCHECK_EQ(setup(9ull << 20, 15), 0);                /* 4.5 GiB, 32 KiB clusters */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(MOUNT "/film.mkv", FILE_READ | FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "HEAD", 4), 4);
    KCHECK_EQ(vfs_truncate(f, big), 0);
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, big);
    KCHECK_EQ(raw_stream_flags("film.mkv"), 0x03);
    KCHECK_EQ(vfs_seek(f, (int64_t)big - 10, SEEK_SET), (int64_t)big - 10);
    uint8_t buf[16];
    memset(buf, 0xEE, sizeof buf);
    KCHECK_EQ(vfs_read(f, buf, sizeof buf), 10);
    KCHECK(buf[0] == 0 && buf[9] == 0);
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_read(f, buf, 4), 4);
    KCHECK_EQ(memcmp(buf, "HEAD", 4), 0);
    vfs_close(f);
    KCHECK_CLEAN();

    /* Take the cluster after it, then grow it: 131073 FAT entries. */
    KCHECK_EQ(put_file(MOUNT "/next", "next", 4), 0);
    KCHECK_EQ(vfs_open(MOUNT "/film.mkv", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, big + (64u << 10)), 0);
    vfs_close(f);
    KCHECK_EQ(raw_stream_flags("film.mkv"), 0x01);
    KCHECK_CLEAN();
    struct fs_info a, b;
    KCHECK_EQ(vfs_statfs(MOUNT, &a), 0);
    KCHECK_EQ(vfs_open(MOUNT "/film.mkv", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, (4ull << 30) - 1), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_statfs(MOUNT, &b), 0);
    KCHECK_EQ(b.free_bytes - a.free_bytes, 4ull << 15);
    KCHECK_CLEAN();
    KCHECK_EQ(vfs_open(MOUNT "/film.mkv", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, big), 0);
    vfs_close(f);

    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK_EQ(vfs_stat(MOUNT "/FILM.MKV", &info), 0);
    KCHECK_EQ(info.size, big);
    KCHECK_CLEAN();
    KCHECK_EQ(vfs_unlink(MOUNT "/film.mkv"), 0);
    KCHECK_CLEAN();
    teardown();
}

/* What this driver doesn't fully understand, it doesn't write. Each
 * volume is damaged in one way; it must mount read-only and stay as it is. */
KTEST(exfat_refuses_to_write_volumes_it_does_not_understand)
{
    static const struct {
        uint32_t offset;                /* in the boot region; 0: device read-only */
        uint8_t  value;
    } cases[] = {
        { 0x6A, 0x02 },                 /* VolumeDirty: not unmounted cleanly */
        { 0x6A, 0x10 },                 /* a flag we don't know */
        { 0x6A, 0x01 },                 /* the second FAT is active (TexFAT) */
        { 0x6E, 2 },                    /* two FATs (TexFAT) */
        { 0x69, 2 },                    /* version 2 */
        { 0x71, 0x55 },                 /* a byte under the checksum */
        { 11 * 512, 0x01 },             /* the checksum itself */
        { 0, 0 },                       /* a write-protected device */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        disk = ramdisk_create("ktexfatw", 8 * 2048);
        KCHECK(disk != NULL);
        KCHECK_EQ(make_exfat(disk, 12, "KTEXFAT", &geometry), 0);
        uint8_t *region = kmalloc(12 * 512);
        KCHECK(region != NULL);
        KCHECK_EQ(disk->ops->read(disk, 0, 12, region), 0);
        if (cases[i].offset != 0)
            region[cases[i].offset] = cases[i].value;
        KCHECK_EQ(disk->ops->write(disk, 0, 12, region), 0);
        if (cases[i].offset == 0)
            disk->read_only = true;
        disk->ejected = true;                           /* see setup() */
        KCHECK_EQ(block_register(disk), 0);
        KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
        struct fs_info info;
        KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
        KCHECK(info.read_only);
        struct vfs_file *f;
        KCHECK_EQ(vfs_open(MOUNT "/new", FILE_WRITE | FILE_CREATE, &f), -EROFS);
        KCHECK_EQ(vfs_mkdir(MOUNT "/dir"), -EROFS);
        KCHECK_EQ(vfs_sync_path(MOUNT), 0);
        KCHECK_EQ(storage_unmount(MOUNT), 0);
        uint8_t *now = kmalloc(12 * 512);
        KCHECK(now != NULL);
        KCHECK_EQ(disk->ops->read(disk, 0, 12, now), 0);
        KCHECK_EQ(memcmp(now, region, 12 * 512), 0);    /* not a byte changed */
        kfree(now);
        kfree(region);
        disk->read_only = false;
        vfs_rmdir(MOUNT);
        block_unregister(disk);
        ramdisk_destroy(disk);
    }
    /* And a damaged upcase table (its checksum in the root is wrong). */
    disk = ramdisk_create("ktexfatw", 8 * 2048);
    KCHECK(disk != NULL);
    KCHECK_EQ(make_exfat(disk, 12, "KTEXFAT", &geometry), 0);
    uint8_t sector[512];
    uint64_t root = cluster_lba(&geometry, geometry.root_cluster);
    KCHECK_EQ(disk->ops->read(disk, root, 1, sector), 0);
    KCHECK_EQ(sector[64], 0x82);
    le32(sector + 64 + 4, rd32(sector + 64 + 4) ^ 1);
    KCHECK_EQ(disk->ops->write(disk, root, 1, sector), 0);
    disk->ejected = true;
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(MOUNT, &info), 0);
    KCHECK(info.read_only);
    teardown();
}

/* ------------------------------------------------- fsck and repair -- */

/* exFAT's fsck on the test disk, unmounted (or a second look at a
 * mounted one), quietly. */
static int fsck_device(bool repair, struct exfat_fsck_report *r)
{
    return exfat_fsck_device(disk, repair, r, NULL, NULL);
}

static uint16_t set_sum(const uint8_t *set, size_t entries)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < entries * 32; i++)
        if (i != 2 && i != 3)
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    return sum;
}

/* The entry set of root file `name` (ASCII), in the raw root cluster. */
struct raw_set {
    uint32_t offset;                    /* in the root cluster */
    uint8_t  entries;
    uint8_t  set[19 * 32];
};

static bool raw_find(const char *name, struct raw_set *out)
{
    uint32_t size = 1u << geometry.cluster_shift;
    uint8_t *root = kmalloc(size);
    bool found = false;
    if (root != NULL &&
        block_read(disk, cluster_lba(&geometry, geometry.root_cluster), size / 512, root) == 0) {
        for (uint32_t at = 0; at + 96 <= size && root[at] != 0 && !found; at += 32) {
            if (root[at] != 0x85 || root[at + 32 + 3] != strlen(name))
                continue;
            bool same = true;
            for (size_t i = 0; same && name[i] != '\0'; i++)
                same = root[at + 64 + 2 + i * 2] == (uint8_t)name[i];
            if (same) {
                out->offset = at;
                out->entries = (uint8_t)(1 + root[at + 1]);
                memcpy(out->set, root + at, out->entries * 32u);
                found = true;
            }
        }
    }
    kfree(root);
    return found;
}

/* Write a (changed) set back where it was; `checksum`: with a right one. */
static void raw_store(struct raw_set *s, bool checksum)
{
    if (checksum)
        le16(s->set + 2, set_sum(s->set, s->entries));
    uint32_t size = 1u << geometry.cluster_shift;
    uint64_t lba = cluster_lba(&geometry, geometry.root_cluster);
    uint8_t *root = kmalloc(size);
    if (root != NULL && block_read(disk, lba, size / 512, root) == 0) {
        memcpy(root + s->offset, s->set, s->entries * 32u);
        block_write(disk, lba, size / 512, root);
        block_sync(disk);
    }
    kfree(root);
}

static void raw_fat_set(uint32_t cluster, uint32_t value)
{
    uint8_t sector[512];
    uint64_t lba = geometry.fat_sector + cluster / 128;
    if (block_read(disk, lba, 1, sector) == 0) {
        le32(sector + (cluster % 128) * 4, value);
        block_write(disk, lba, 1, sector);
        block_sync(disk);
    }
}

/* Mark clusters used in the raw bitmap (no file gets them: lost). */
static void raw_leak(uint32_t first, uint32_t count)
{
    uint8_t sector[512];
    for (uint32_t c = first; c < first + count; c++) {
        uint64_t lba = cluster_lba(&geometry, geometry.bitmap_cluster) + (c - 2) / 8 / 512;
        if (block_read(disk, lba, 1, sector) == 0) {
            sector[((c - 2) / 8) % 512] |= (uint8_t)(1u << ((c - 2) % 8));
            block_write(disk, lba, 1, sector);
        }
    }
    block_sync(disk);
}

/* A byte of the boot sector: `bits` added (value < 0), or set to value. */
static void raw_boot_byte(uint32_t offset, uint8_t bits, int value)
{
    uint8_t sector[512];
    if (block_read(disk, 0, 1, sector) == 0) {
        sector[offset] = value >= 0 ? (uint8_t)value : (uint8_t)(sector[offset] | bits);
        block_write(disk, 0, 1, sector);
        block_sync(disk);
    }
}

static bool mounted_read_only(void)
{
    struct fs_info info;
    return vfs_statfs(MOUNT, &info) == 0 && info.read_only;
}

/* A volume left dirty, but otherwise fine: `fsck` sees the mark; a repair
 * through the shell clears it - refused first for another account, on a
 * read-only device and on an NVMe SSD - unmounting and mounting the
 * volume again, read-write, its files intact. */
KTEST(exfat_fsck_repair_clears_the_dirty_flag)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    uint8_t data[6000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = pattern(i);
    KCHECK_EQ(put_file(MOUNT "/kept.bin", data, sizeof data), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    raw_boot_byte(0x6A, 2, -1);                         /* as after a crash */
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK(mounted_read_only());

    struct exfat_fsck_report r;
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK(r.marked_dirty);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    cmd_fsck(MOUNT);                                    /* check only: says so */
    KCHECK(mounted_read_only());

    /* Refused: not root; the NVMe SSD; a read-only device. */
    struct cred before = cred_set_current(CRED_USER);
    cmd_fsck(MOUNT " repair");
    cred_set_current(before);
    KCHECK(mounted_read_only());
    KCHECK(boot_flags() & 2);
    disk->bus = BLOCK_BUS_NVME;
    cmd_fsck("ktexfatw repair");
    disk->bus = BLOCK_BUS_MEMORY;
    KCHECK(mounted_read_only());
    KCHECK(boot_flags() & 2);
    /* The reason shown is a copy, taken while the device was held: a
     * stick pulled out right after takes its own text with it. */
    disk->read_only = true;
    strlcpy(disk->read_only_reason, "started without the boot option usbdisk=rw",
            sizeof disk->read_only_reason);
    static char said[512];
    kprintf_capture(said, sizeof said);
    cmd_fsck("ktexfatw --repair");
    kprintf_capture(NULL, 0);
    disk->read_only = false;
    disk->read_only_reason[0] = '\0';
    KCHECK(strstr(said, "fsck: can't repair ktexfatw: started without the boot option "
                        "usbdisk=rw\n") != NULL);
    KCHECK(strstr(said, "Repairing") == NULL);
    KCHECK(mounted_read_only());
    KCHECK(boot_flags() & 2);

    /* Repaired: unmounted, clean, mounted again read-write. */
    cmd_fsck(MOUNT " repair");
    KCHECK_EQ(boot_flags() & 2, 0);
    KCHECK(vfs_mounted_at(MOUNT) != NULL);
    KCHECK(!mounted_read_only());
    KCHECK(reads_pattern(MOUNT "/kept.bin", sizeof data, 0));
    KCHECK_EQ(put_file(MOUNT "/new.bin", data, 100), 0);   /* writable again */
    KCHECK_CLEAN();
    teardown();
}

/* Between unmounting and repairing, the device is looked up again by its
 * name: another stick of that name put in meanwhile is never repaired
 * (nor mounted in its place); the same one gone read-only is refused. */
static void swap_stick(const char *name)
{
    (void)name;
    uint64_t sectors = disk->sectors;
    block_unregister(disk);
    ramdisk_destroy(disk);
    disk = ramdisk_create("ktexfatw", sectors);
    if (disk == NULL || make_exfat(disk, 12, "OTHER", &geometry) < 0)
        return;
    disk->ejected = true;
    if (block_register(disk) == 0)
        raw_boot_byte(0x6A, 2, -1);                     /* dirty: to be "repaired" */
}

static void goes_read_only(const char *name)
{
    (void)name;
    disk->read_only = true;
    strlcpy(disk->read_only_reason, "started without the boot option usbdisk=rw",
            sizeof disk->read_only_reason);
}

KTEST(exfat_fsck_repair_looks_again_at_the_device_after_unmounting)
{
    static char said[2048];
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    raw_boot_byte(0x6A, 2, -1);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);

    /* The same device, now read-only: refused, mounted again as it was. */
    fsck_test_after_unmount(goes_read_only);
    kprintf_capture(said, sizeof said);
    cmd_fsck(MOUNT " repair");
    kprintf_capture(NULL, 0);
    fsck_test_after_unmount(NULL);
    KCHECK(strstr(said, "fsck: can't repair ktexfatw: started without the boot option "
                        "usbdisk=rw\n") != NULL);
    KCHECK(strstr(said, "Repairing") == NULL);
    KCHECK(boot_flags() & 2);
    KCHECK(vfs_mounted_at(MOUNT) != NULL);
    disk->read_only = false;
    disk->read_only_reason[0] = '\0';

    /* Another stick under the same name: not repaired, not mounted. */
    fsck_test_after_unmount(swap_stick);
    kprintf_capture(said, sizeof said);
    cmd_fsck(MOUNT " repair");
    kprintf_capture(NULL, 0);
    fsck_test_after_unmount(NULL);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK(strstr(said, "fsck: ktexfatw is not the device that was unmounted") != NULL);
    KCHECK(strstr(said, "Repairing") == NULL);
    KCHECK(boot_flags() & 2);                           /* the other stick: untouched */
    KCHECK(vfs_mounted_at(MOUNT) == NULL);
    teardown();
}

/* Lost clusters and a wrong PercentInUse: found, freed, written. */
KTEST(exfat_fsck_repair_frees_lost_clusters)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    uint8_t data[9000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = pattern(i + 7);
    KCHECK_EQ(put_file(MOUNT "/a.bin", data, sizeof data), 0);
    struct fs_info before;
    KCHECK_EQ(vfs_statfs(MOUNT, &before), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    raw_leak(geometry.cluster_count - 40, 25);
    raw_boot_byte(0x70, 0, 90);                         /* "90% used" */
    raw_boot_byte(0x6A, 2, -1);

    struct exfat_fsck_report r;
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(r.lost_clusters, 25);
    KCHECK(r.percent_wrong);
    KCHECK_EQ(r.not_understood, 0);
    KCHECK_EQ(fsck_device(true, &r), 0);
    KCHECK_STR_EQ(r.refused, "");
    KCHECK(r.dirty_cleared);
    KCHECK(r.repaired > 0);
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);
    KCHECK(!r.marked_dirty);

    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    struct fs_info after;
    KCHECK_EQ(vfs_statfs(MOUNT, &after), 0);
    KCHECK(!after.read_only);
    KCHECK_EQ(after.free_bytes, before.free_bytes);
    KCHECK(reads_pattern(MOUNT "/a.bin", sizeof data, 7));
    KCHECK_CLEAN();
    teardown();
}

/* Two files sharing clusters: the one met later is cut to the part
 * before them; the other keeps all its data; no file is deleted. And a
 * chain that runs past its file's size is ended there. */
KTEST(exfat_fsck_repair_cuts_a_cross_linked_file)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    enum { SIZE = 3 * 4096 };
    uint8_t *data = kmalloc(SIZE);
    KCHECK(data != NULL);
    if (data == NULL)
        return;
    for (size_t i = 0; i < SIZE; i++)
        data[i] = pattern(i);
    KCHECK_EQ(put_file(MOUNT "/first.bin", data, SIZE), 0);
    for (size_t i = 0; i < SIZE; i++)
        data[i] = pattern(i + 1000);
    KCHECK_EQ(put_file(MOUNT "/second.bin", data, SIZE), 0);
    KCHECK_EQ(put_file(MOUNT "/third.bin", data, 100), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    /* second: B0 -> B1 -> A1 (first's second cluster), as a FAT chain. */
    struct raw_set a, b, c;
    KCHECK(raw_find("first.bin", &a));
    KCHECK(raw_find("second.bin", &b));
    KCHECK(raw_find("third.bin", &c));
    uint32_t a0 = rd32(a.set + 32 + 20), b0 = rd32(b.set + 32 + 20);
    uint32_t c0 = rd32(c.set + 32 + 20);
    raw_fat_set(b0, b0 + 1);
    raw_fat_set(b0 + 1, a0 + 1);
    raw_fat_set(a0 + 1, 0xFFFFFFFF);
    b.set[32 + 1] &= (uint8_t)~0x02;                    /* NoFatChain off */
    raw_store(&b, true);
    /* third: one cluster, but a chain that goes on into a free one. */
    raw_fat_set(c0, c0 + 1);
    raw_fat_set(c0 + 1, 0xFFFFFFFF);
    c.set[32 + 1] &= (uint8_t)~0x02;
    raw_store(&c, true);

    struct exfat_fsck_report r;
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(r.cross_links, 1);
    KCHECK_EQ(r.bad_chains, 1);
    KCHECK_EQ(r.lost_clusters, 1);                      /* second's old third cluster */
    KCHECK_EQ(fsck_device(true, &r), 0);
    KCHECK(r.dirty_cleared);
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(exfat_fsck_problems(&r), 0);

    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    KCHECK(!mounted_read_only());
    KCHECK(reads_pattern(MOUNT "/first.bin", SIZE, 0));            /* whole */
    KCHECK(reads_pattern(MOUNT "/second.bin", 2 * 4096, 1000));    /* its good part */
    KCHECK(reads_pattern(MOUNT "/third.bin", 100, 1000));
    KCHECK_CLEAN();
    kfree(data);
    teardown();
}

/* A wrong checksum on a sane set is written again (the file shows up
 * again); a set that makes no sense, or a volume the driver doesn't
 * understand, stops the repair before anything is written. */
KTEST(exfat_fsck_repair_fixes_checksums_and_refuses_what_it_does_not_understand)
{
    KCHECK_EQ(setup(16 * 2048, 12), 0);
    KCHECK_EQ(put_file(MOUNT "/sum.txt", "checksum", 8), 0);
    KCHECK_EQ(put_file(MOUNT "/odd.txt", "odd", 3), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    struct raw_set s;
    KCHECK(raw_find("sum.txt", &s));
    s.set[2] ^= 0x5A;                                   /* the checksum only */
    raw_store(&s, false);
    struct exfat_fsck_report r;
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(r.bad_checksums, 1);
    KCHECK_EQ(fsck_device(true, &r), 0);
    KCHECK(r.dirty_cleared);
    KCHECK_EQ(storage_mount(disk, MOUNT, NULL), 0);
    void *back;
    size_t size;
    KCHECK_EQ(vfs_read_whole(MOUNT "/sum.txt", 64, &back, &size), 0);
    KCHECK(size == 8 && memcmp(back, "checksum", 8) == 0);
    kfree(back);
    KCHECK_CLEAN();
    KCHECK_EQ(storage_unmount(MOUNT), 0);

    /* A name entry that isn't one: the set makes no sense. Nothing is
     * written - not even the dirty mark cleared. */
    KCHECK(raw_find("odd.txt", &s));
    s.set[64] = 0xC5;
    raw_store(&s, true);
    raw_boot_byte(0x6A, 2, -1);
    raw_leak(geometry.cluster_count - 10, 3);
    KCHECK_EQ(fsck_device(true, &r), 0);
    KCHECK(r.not_understood > 0);
    KCHECK(r.refused[0] != '\0');
    KCHECK(!r.dirty_cleared);
    KCHECK(boot_flags() & 2);
    KCHECK_EQ(fsck_device(false, &r), 0);
    KCHECK_EQ(r.lost_clusters, 3 + 1);                  /* odd.txt's cluster too */

    /* TexFAT (two FATs): refused at once; and a read-only device. */
    raw_boot_byte(0x6E, 0, 2);
    KCHECK_EQ(fsck_device(true, &r), 0);
    KCHECK(r.refused[0] != '\0');
    KCHECK(boot_flags() & 2);
    disk->read_only = true;
    KCHECK_EQ(fsck_device(true, &r), -EROFS);
    disk->read_only = false;
    teardown();
}
