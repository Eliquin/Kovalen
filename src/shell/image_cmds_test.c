/*
 * image_cmds_test.c - `image` on RAM disks: a source disk whose driver
 * fails some sectors (a RAM disk with its read swapped out) is copied
 * onto a FAT32 RAM disk: the image has zeros exactly there, the map lists
 * exactly those ranges, and --resume - once the sectors read again -
 * makes the image whole. And what is refused before anything is read:
 * the same disk (a partition of it), too little room, FAT32 for 4 GiB,
 * an existing image, another account.
 */
#include "test/ktest.h"
#include "shell/image_cmds.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define DST     "/ktimgdst"
#define SOURCE_SECTORS 16384u                   /* 8 MiB */

/* The failing source: these sectors can't be read until `healed`. */
static const uint64_t bad_sectors[] = { 100, 101, 102, 1027, 5000, SOURCE_SECTORS - 1 };
static const struct block_ops *real_ops;
static struct block_ops faulty_ops;
static bool healed;

static int faulty_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    for (size_t i = 0; !healed && i < sizeof bad_sectors / sizeof bad_sectors[0]; i++)
        if (bad_sectors[i] >= lba && bad_sectors[i] < lba + count)
            return -EIO;
    return real_ops->read(dev, lba, count, buffer);
}

static bool is_bad(uint64_t sector)
{
    for (size_t i = 0; i < sizeof bad_sectors / sizeof bad_sectors[0]; i++)
        if (bad_sectors[i] == sector)
            return true;
    return false;
}

static uint8_t content(uint64_t sector, size_t i)
{
    return (uint8_t)(sector * 13 + i * 7 + (i >> 5));
}

/* A RAM disk, registered, not mounted by anything else. */
static struct block_device *ram(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    dev->ejected = true;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop(struct block_device *dev)
{
    if (dev == NULL)
        return;
    storage_lock();
    char path[FILE_PATH_MAX];
    if (storage_mount_point(dev, path) == 0)
        storage_unmount_locked(path);
    storage_unlock();
    block_unregister(dev);
    ramdisk_destroy(dev);
}

/* A FAT32 RAM disk mounted at `where`. */
static struct block_device *fat_disk(const char *name, uint64_t sectors, const char *where)
{
    struct block_device *dev = ram(name, sectors);
    char path[FILE_PATH_MAX];
    if (dev != NULL && (fat_format(dev, "KTIMG") < 0 ||
                        storage_mount_named_at(name, where, path) < 0)) {
        drop(dev);
        return NULL;
    }
    return dev;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* Is the image the source, with zeros at the bad sectors unless healed? */
static bool image_right(const char *path, bool whole)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, SOURCE_SECTORS * 512 + 1, &data, &size) < 0)
        return false;
    bool ok = size == SOURCE_SECTORS * 512;
    for (uint64_t s = 0; ok && s < SOURCE_SECTORS; s++) {
        const uint8_t *p = (const uint8_t *)data + s * 512;
        for (size_t i = 0; ok && i < 512; i++)
            ok = p[i] == (!whole && is_bad(s) ? 0 : content(s, i));
    }
    kfree(data);
    return ok;
}

/* The map's lines with `status`, counted; each "pos size status" line of
 * `expect` (NULL-terminated) must be there. */
static int map_lines(const char *path, char status, const char *const *expect)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 64 * 1024, &data, &size) < 0)
        return -1;
    char *text = krealloc(data, size + 1);
    if (text == NULL) {
        kfree(data);
        return -1;
    }
    text[size] = '\0';
    int found = 0;
    for (char *line = text; *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end == NULL)
            break;
        *end = '\0';
        size_t n = strlen(line);
        /* "0x...  0x...  S": a range line (the status line has one number). */
        if (line[0] == '0' && n >= 3 && line[n - 1] == status && line[n - 2] == ' ' &&
            strchr(line + 2, 'x') != NULL)
            found++;
        *end = '\n';
        line = end + 1;
    }
    for (size_t i = 0; expect != NULL && expect[i] != NULL; i++)
        if (strstr(text, expect[i]) == NULL)
            found = -100;
    kfree(text);
    return found;
}

KTEST(shell_image_copies_a_failing_disk_and_resume_completes_it)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *src = ramdisk_create("ktimgsrc", SOURCE_SECTORS);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        return;
    uint8_t sector[512];
    for (uint64_t s = 0; s < SOURCE_SECTORS; s++) {
        for (size_t i = 0; i < 512; i++)
            sector[i] = content(s, i);
        src->ops->write(src, s, 1, sector);
    }
    real_ops = src->ops;
    faulty_ops = *real_ops;
    faulty_ops.read = faulty_read;
    src->ops = &faulty_ops;
    healed = false;
    src->ejected = true;
    KCHECK_EQ(block_register(src), 0);

    cmd_image("ktimgsrc " DST "/src.img");
    KCHECK(image_right(DST "/src.img", false));
    /* Exactly the bad ranges: 100-102, 1027, 5000 and the last sector. */
    static const char *const bad_ranges[] = {
        "0x0000C800  0x00000600  -\n", "0x00080600  0x00000200  -\n",
        "0x00271000  0x00000200  -\n", "0x007FFE00  0x00000200  -\n", NULL,
    };
    KCHECK_EQ(map_lines(DST "/src.img.map", '-', bad_ranges), 4);
    KCHECK_EQ(map_lines(DST "/src.img.map", '?', NULL), 0);
    KCHECK(!exists(DST "/src.img.sha256"));      /* only for a whole copy */
    KCHECK(!exists(DST "/src.img.map.new"));

    /* Again without --resume: refused, the image left as it is. */
    cmd_image("ktimgsrc " DST "/src.img");
    KCHECK(image_right(DST "/src.img", false));

    /* The sectors read again: --resume fills them in. */
    healed = true;
    cmd_image("--resume ktimgsrc " DST "/src.img");
    KCHECK(image_right(DST "/src.img", true));
    static const char *const whole[] = { "0x00000000  0x00800000  +\n", NULL };
    KCHECK_EQ(map_lines(DST "/src.img.map", '+', whole), 1);
    KCHECK_EQ(map_lines(DST "/src.img.map", '-', NULL), 0);

    vfs_unlink(DST "/src.img");
    vfs_unlink(DST "/src.img.map");
    vfs_unlink(DST "/src.img.sha256");
    src->ops = real_ops;
    drop(src);
    drop(dst);
    vfs_rmdir(DST);
}

KTEST(shell_image_refuses_the_same_disk_too_little_room_fat32_and_other_accounts)
{
    /* A partitioned disk: its own partition can't take its image. */
    struct block_device *disk = ram("ktimgq", 48 * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(block_create_single_partition(disk), 0);
    struct block_device *part = block_get("ktimgqp1");
    KCHECK(part != NULL);
    char path[FILE_PATH_MAX];
    if (part != NULL) {
        part->ejected = true;
        KCHECK_EQ(fat_format(part, "KTIMGQ"), 0);
        block_put(part);
        KCHECK_EQ(storage_mount_named_at("ktimgqp1", "/ktimgq", path), 0);
    }
    cmd_image("ktimgq /ktimgq/self.img");
    KCHECK(!exists("/ktimgq/self.img"));
    cmd_image("ktimgqp1 /ktimgq/self.img");
    KCHECK(!exists("/ktimgq/self.img"));
    KCHECK(!exists("/ktimgq/self.img.map"));

    /* 64 MiB onto 48: no room. 4 GiB onto FAT32: refused, exFAT suggested. */
    struct block_device *big = ram("ktimgbig", 64 * 2048);
    struct block_device *huge = ram("ktimghuge", 4ull << 21);     /* 4 GiB, sparse */
    KCHECK(big != NULL && huge != NULL);
    cmd_image("ktimgbig /ktimgq/big.img");
    KCHECK(!exists("/ktimgq/big.img"));
    cmd_image("ktimghuge /ktimgq/huge.img");
    KCHECK(!exists("/ktimgq/huge.img"));

    /* Another account; nonsense. */
    struct block_device *small = ram("ktimgsm", 2048);
    KCHECK(small != NULL);
    struct cred before = cred_set_current(CRED_USER);
    cmd_image("ktimgsm /ktimgq/small.img");
    cred_set_current(before);
    KCHECK(!exists("/ktimgq/small.img"));
    cmd_image("nosuchdisk /ktimgq/x.img");
    cmd_image("ktimgsm /nosuchfolder/x.img");
    cmd_image("--resume ktimgsm /ktimgq/small.img");      /* nothing to continue */
    KCHECK(!exists("/ktimgq/small.img"));
    cmd_image("");
    /* Root, onto another disk with room: fine. */
    cmd_image("ktimgsm /ktimgq/small.img");
    KCHECK(exists("/ktimgq/small.img"));
    KCHECK(exists("/ktimgq/small.img.map"));
    KCHECK(exists("/ktimgq/small.img.sha256"));
    vfs_unlink("/ktimgq/small.img");
    vfs_unlink("/ktimgq/small.img.map");
    vfs_unlink("/ktimgq/small.img.sha256");

    drop(small);
    drop(huge);
    drop(big);
    storage_unmount("/ktimgq");
    vfs_rmdir("/ktimgq");
    drop(disk);
}
