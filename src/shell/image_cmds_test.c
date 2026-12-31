/*
 * image_cmds_test.c - `image` on RAM disks: a source disk whose driver
 * fails some sectors (a RAM disk with its read swapped out) is copied
 * onto a FAT32 RAM disk: the image has zeros exactly there, the map lists
 * exactly those ranges, and --resume - once the sectors read again -
 * makes the image whole. And what is refused before anything is read:
 * the same disk (a partition of it), too little room, FAT32 for 4 GiB,
 * an existing image, another account. And how a dying disk is treated
 * (audit 13): what reads easily first in big reads, the failed parts
 * trimmed and scraped after; a ddrescue map's states kept; Ctrl+C ends a
 * run whose read hangs; the source's unwritten cache never written onto
 * it; a hostile model never reaches the terminal; a map of many ranges;
 * a link in the destination never sends a write onto the source (review
 * r1 of audit 13).
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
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
#include "lib/kprintf.h"
#include "input/input.h"
#include "input/tty.h"
#include "sched/thread.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"

#define DST     "/ktimgdst"
#define SOURCE_SECTORS 16384u                   /* 8 MiB */

/* The failing source: these sectors can't be read until `healed`. */
static const uint64_t bad_sectors[] = { 100, 101, 102, 1027, 5000, SOURCE_SECTORS - 1 };
static const struct block_ops *real_ops;
static struct block_ops faulty_ops;
static bool healed;

static uint64_t pull_at = ~0ull;            /* reading this pulls the disk out */
static uint64_t bad_lo = ~0ull, bad_hi;     /* also bad: bad_lo .. bad_hi-1 */

/* The reads made, in order (while `logging`), and how many in all. */
#define LOG_MAX 4096
static struct { uint64_t lba; size_t count; } read_log[LOG_MAX];
static size_t read_logged;
static uint64_t reads_total;
static bool logging;

/* Reading this sector presses Ctrl+C, then hangs until hang_release (or
 * 30 s): a dying disk's read that takes the driver's time-outs. */
static uint64_t hang_at = ~0ull;
static struct semaphore hang_release;
static volatile bool hang_done;

static void press_ctrl_c(void)
{
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_C, true);
    input_report_key(KEY_C, false);
    input_report_key(KEY_LEFT_CTRL, false);
}

static int faulty_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    if (logging) {
        if (read_logged < LOG_MAX)
            read_log[read_logged++] = (typeof(read_log[0])){ lba, count };
        reads_total++;
    }
    if (hang_at >= lba && hang_at < lba + count) {
        hang_at = ~0ull;
        press_ctrl_c();
        semaphore_down_timeout(&hang_release, 30000);
        hang_done = true;
    }
    if (pull_at >= lba && pull_at < lba + count)
        dev->detached = true;
    if (dev->detached)
        return -EIO;
    if (bad_lo < lba + count && lba < bad_hi)
        return -EIO;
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

static char said_text[16384];

static void capture(void)
{
    said_text[0] = '\0';
    kprintf_capture(said_text, sizeof said_text);
}

static bool said(const char *part)
{
    kprintf_capture(NULL, 0);
    if (strstr(said_text, part) != NULL)
        return true;
    kprintf("  [said] \"%s\"\n  [want] \"%s\"\n", said_text, part);
    return false;
}

/* A whole (small) file, as a string; NULL if it can't be read. */
static char *text_of(const char *path)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 256 * 1024, &data, &size) < 0)
        return NULL;
    char *text = krealloc(data, size + 1);
    if (text == NULL) {
        kfree(data);
        return NULL;
    }
    text[size] = '\0';
    return text;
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

    capture();
    cmd_image("ktimgsrc " DST "/src.img");
    /* Unreadable sectors: never called verified. */
    KCHECK(said("Complete with unreadable sectors"));
    KCHECK(strstr(said_text, "verified") == NULL);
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

    /* The sectors read again. A RAM disk has no disk id or volume serial:
     * plain --resume can't tell it is the same disk, and changes nothing. */
    healed = true;
    char *map_before = text_of(DST "/src.img.map");
    KCHECK(map_before != NULL);
    capture();
    cmd_image("--resume ktimgsrc " DST "/src.img");
    KCHECK(said("can't tell whether ktimgsrc is the disk"));
    KCHECK(strstr(said_text, "--force-source") != NULL);
    char *map_after = text_of(DST "/src.img.map");
    KCHECK(map_after != NULL && strcmp(map_before, map_after) == 0);
    kfree(map_before);
    kfree(map_after);
    KCHECK(image_right(DST "/src.img", false));
    /* --force-source fills them in. */
    capture();
    cmd_image("--resume --force-source ktimgsrc " DST "/src.img");
    KCHECK(said("Complete"));
    KCHECK(image_right(DST "/src.img", true));
    static const char *const whole[] = { "0x00000000  0x00800000  +\n", NULL };
    KCHECK_EQ(map_lines(DST "/src.img.map", '+', whole), 1);
    KCHECK_EQ(map_lines(DST "/src.img.map", '-', NULL), 0);

    vfs_unlink(DST "/src.img");
    vfs_unlink(DST "/src.img.map");
    vfs_unlink(DST "/src.img.sums");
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
    vfs_unlink("/ktimgq/small.img.sums");
    vfs_unlink("/ktimgq/small.img.sha256");

    drop(small);
    drop(huge);
    drop(big);
    storage_unmount("/ktimgq");
    vfs_rmdir("/ktimgq");
    drop(disk);
}

/* ------------------------------------------- resuming the right thing -- */

/* A source of SOURCE_SECTORS with an MBR disk signature (its id), read
 * through faulty_read (no bad sectors unless asked). */
static struct block_device *id_source(const char *name, uint32_t signature)
{
    struct block_device *src = ramdisk_create(name, SOURCE_SECTORS);
    if (src == NULL)
        return NULL;
    uint8_t sector[512];
    for (uint64_t s = 0; s < SOURCE_SECTORS; s++) {
        for (size_t i = 0; i < 512; i++)
            sector[i] = content(s, i);
        if (s == 0) {
            memcpy(sector + 440, &signature, 4);
            sector[450] = 0x0C;
            sector[510] = 0x55;
            sector[511] = 0xAA;
        }
        src->ops->write(src, s, 1, sector);
    }
    real_ops = src->ops;
    faulty_ops = *real_ops;
    faulty_ops.read = faulty_read;
    src->ops = &faulty_ops;
    src->ejected = true;
    if (block_register(src) < 0) {
        ramdisk_destroy(src);
        return NULL;
    }
    return src;
}

static void drop_source(struct block_device *src)
{
    if (src == NULL)
        return;
    src->ops = real_ops;
    block_unregister(src);
    ramdisk_destroy(src);
}

/* Is the image exactly what `src` holds? */
static bool image_is(const char *path, struct block_device *src)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, SOURCE_SECTORS * 512 + 1, &data, &size) < 0)
        return false;
    bool ok = size == SOURCE_SECTORS * 512;
    uint8_t *sector = kmalloc(512);
    for (uint64_t s = 0; ok && sector != NULL && s < SOURCE_SECTORS; s++)
        ok = real_ops->read(src, s, 1, sector) == 0 &&
             memcmp(sector, (uint8_t *)data + s * 512, 512) == 0;
    kfree(sector);
    kfree(data);
    return ok;
}

static bool same_text(const char *path, const char *before)
{
    char *now = text_of(path);
    bool same = now != NULL && before != NULL && strcmp(now, before) == 0;
    kfree(now);
    return same;
}

static void put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
}

/* Replace the first `from` in the file by `to` (as long). */
static bool edit_text(const char *path, const char *from, const char *to)
{
    char *text = text_of(path);
    char *at = text != NULL ? strstr(text, from) : NULL;
    if (at != NULL) {
        memcpy(at, to, strlen(to));
        put_text(path, text);
    }
    kfree(text);
    return at != NULL;
}

#define IMG DST "/id.img"

/* The map knows its disk: another disk of the same size and model is
 * refused (the map and the image untouched), so is a map counting other
 * sectors, and a damaged one; the right disk continues, and is verified. */
KTEST(shell_image_resume_refuses_another_source_and_a_damaged_map)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *one = id_source("ktimgone", 0x11111111);
    struct block_device *two = id_source("ktimgtwo", 0x22222222);
    KCHECK(dst != NULL && one != NULL && two != NULL);
    healed = true;

    capture();
    cmd_image("ktimgone " IMG);
    KCHECK(said("Complete and verified"));
    KCHECK(image_is(IMG, one));
    char *map = text_of(IMG ".map");
    KCHECK(map != NULL && strstr(map, "# source: sectors=16384 sector_size=512 start=0 "
                                      "disk_sectors=16384 disk_id=mbr:11111111") != NULL);
    char *sums = text_of(IMG ".sums");
    KCHECK(sums != NULL && strstr(sums, "0x00700000  0x00100000  ") != NULL);
    kfree(sums);

    /* Another disk, the same size and model: refused, nothing changed -
     * --force-source is offered, as the disk ids differ. */
    capture();
    cmd_image("--resume ktimgtwo " IMG);
    KCHECK(said("is a map of another disk"));
    KCHECK(strstr(said_text, "mbr:11111111") != NULL);
    KCHECK(strstr(said_text, "mbr:22222222") != NULL);
    KCHECK(same_text(IMG ".map", map));
    KCHECK(image_is(IMG, one));

    /* Sectors of another size: refused even with --force-source. */
    KCHECK(edit_text(IMG ".map", "sector_size=512 ", "sector_size=4096"));
    capture();
    cmd_image("--resume --force-source ktimgone " IMG);
    KCHECK(said("counts sectors of 4096 bytes"));
    KCHECK(image_is(IMG, one));
    put_text(IMG ".map", map);

    /* A damaged map: refused, kept. */
    KCHECK(edit_text(IMG ".map", "0x00000000  0x00800000  +", "0x00000000  0x0080zz00  +"));
    char *damaged = text_of(IMG ".map");
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("it is damaged"));
    KCHECK(same_text(IMG ".map", damaged));
    kfree(damaged);
    KCHECK(image_is(IMG, one));
    put_text(IMG ".map", map);

    /* The right disk: the image is checked against its sums, all fine. */
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("Complete and verified"));
    KCHECK(image_is(IMG, one));
    kfree(map);

    vfs_unlink(IMG);
    vfs_unlink(IMG ".map");
    vfs_unlink(IMG ".sums");
    vfs_unlink(IMG ".sha256");
    drop_source(two);
    drop_source(one);
    drop(dst);
    vfs_rmdir(DST);
}

/* What the map calls copied must be in the image: a truncated image, a
 * corrupted one (found by its sums), a map saved only as FILE.map.new (a
 * power cut between the two steps of saving it): each is put right by
 * copying again what is missing, never called complete before. */
KTEST(shell_image_resume_recopies_a_short_or_corrupted_image)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *one = id_source("ktimgone", 0x11111111);
    KCHECK(dst != NULL && one != NULL);
    healed = true;
    cmd_image("ktimgone " IMG);
    KCHECK(image_is(IMG, one));

    /* Cut to 3 MiB: the 5 MiB the map called copied are copied again. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(IMG, FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 3 << 20), 0);
    vfs_close(f);
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("is shorter than its map says: 5.0 MB"));
    KCHECK(strstr(said_text, "Complete and verified") != NULL);
    KCHECK(image_is(IMG, one));

    /* Bytes changed in the middle (the disk holding it went bad): the
     * chunk no longer matches FILE.sums and is copied again. */
    KCHECK_EQ(vfs_open(IMG, FILE_WRITE, &f), 0);
    static const char junk[] = "this was not on the source disk";
    KCHECK_EQ(vfs_seek(f, (5 << 20) + 1000, SEEK_SET), (5 << 20) + 1000);
    KCHECK_EQ(vfs_write(f, junk, sizeof junk), (long)sizeof junk);
    vfs_close(f);
    vfs_sync_path(IMG);
    KCHECK(!image_is(IMG, one));
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("1.0 MB of the image no longer matches"));
    KCHECK(strstr(said_text, "Complete and verified") != NULL);
    KCHECK(image_is(IMG, one));

    /* A power cut after FILE.map was removed, before FILE.map.new took its
     * name: the .new one is used. And a half-written .new next to a good
     * map is not. */
    KCHECK_EQ(vfs_rename(IMG ".map", IMG ".map.new"), 0);
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("Complete and verified"));
    KCHECK(image_is(IMG, one));
    put_text(IMG ".map.new", "# Mapfile. Created by Kovalen's image command\n0x000");
    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("Complete and verified"));

    vfs_unlink(IMG);
    vfs_unlink(IMG ".map");
    vfs_unlink(IMG ".map.new");
    vfs_unlink(IMG ".sums");
    vfs_unlink(IMG ".sha256");
    drop_source(one);
    drop(dst);
    vfs_rmdir(DST);
}

/* The source is pulled out halfway: "Source disappeared", what is left is
 * "not copied yet" - never bad sectors - and plugged in again, --resume
 * finishes it. */
KTEST(shell_image_says_when_the_source_disappears)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *one = id_source("ktimgone", 0x11111111);
    KCHECK(dst != NULL && one != NULL);
    healed = true;
    pull_at = 6000;
    capture();
    cmd_image("ktimgone " IMG);
    pull_at = ~0ull;
    one->detached = false;
    KCHECK(said("Source disappeared"));
    KCHECK(strstr(said_text, "0 unreadable sectors") != NULL);
    KCHECK(strstr(said_text, "'image --resume ktimgone " IMG "' continues") != NULL);
    KCHECK_EQ(map_lines(IMG ".map", '-', NULL), 0);
    KCHECK_EQ(map_lines(IMG ".map", '?', NULL), 1);

    capture();
    cmd_image("--resume ktimgone " IMG);
    KCHECK(said("Complete"));
    KCHECK(image_is(IMG, one));

    vfs_unlink(IMG);
    vfs_unlink(IMG ".map");
    vfs_unlink(IMG ".sums");
    drop_source(one);
    drop(dst);
    vfs_rmdir(DST);
}

/* Is the image what `src` holds, but zeros at lo .. hi-1? */
static bool image_is_but(const char *path, struct block_device *src, uint64_t lo, uint64_t hi)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, SOURCE_SECTORS * 512 + 1, &data, &size) < 0)
        return false;
    bool ok = size == SOURCE_SECTORS * 512;
    uint8_t *sector = kmalloc(512);
    static const uint8_t zeros[512];
    for (uint64_t s = 0; ok && sector != NULL && s < SOURCE_SECTORS; s++)
        ok = real_ops->read(src, s, 1, sector) == 0 &&
             memcmp(s >= lo && s < hi ? zeros : sector, (uint8_t *)data + s * 512, 512) == 0;
    kfree(sector);
    kfree(data);
    return ok;
}

/* The image is the disk, but for sector `skip` (not compared). */
static bool image_is_skipping(const char *path, struct block_device *src, uint64_t skip)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, SOURCE_SECTORS * 512 + 1, &data, &size) < 0)
        return false;
    bool ok = size == SOURCE_SECTORS * 512;
    uint8_t *sector = kmalloc(512);
    for (uint64_t s = 0; ok && sector != NULL && s < SOURCE_SECTORS; s++)
        ok = s == skip || (real_ops->read(src, s, 1, sector) == 0 &&
                           memcmp(sector, (uint8_t *)data + s * 512, 512) == 0);
    ok = ok && sector != NULL;
    kfree(sector);
    kfree(data);
    return ok;
}

/* Sector `s` of the image holds id_source's own content (s > 0). */
static bool image_sector_is_content(const char *path, uint64_t s)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, SOURCE_SECTORS * 512 + 1, &data, &size) < 0)
        return false;
    bool ok = size == SOURCE_SECTORS * 512;
    for (size_t i = 0; ok && i < 512; i++)
        ok = ((const uint8_t *)data)[s * 512 + i] == content(s, i);
    kfree(data);
    return ok;
}

static void drop_image(void)
{
    vfs_unlink(IMG);
    vfs_unlink(IMG ".map");
    vfs_unlink(IMG ".sums");
    vfs_unlink(IMG ".sha256");
}

/* GNU ddrescue's order: a bad stretch in the second MiB is read around
 * first - every good sector after it is copied in big reads before any
 * small read inside its MiB - then trimmed and scraped to exactly the
 * sectors that can't be read. (The old order drilled into it at once,
 * wearing a dying disk before the rest was safe.) */
KTEST(shell_image_reads_what_reads_easily_first_and_trims_after)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *src = id_source("ktimgord", 0x33333333);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        goto out;
    healed = true;
    bad_lo = 3000;
    bad_hi = 3040;
    read_logged = 0;
    reads_total = 0;
    logging = true;
    capture();
    cmd_image("ktimgord " IMG);
    logging = false;
    KCHECK(said("Complete with unreadable sectors"));
    KCHECK(read_logged < LOG_MAX);
    size_t first_small = read_logged, last = read_logged;
    for (size_t i = 0; i < read_logged; i++) {
        if (first_small == read_logged && read_log[i].count <= 8 && read_log[i].lba >= 2048)
            first_small = i;
        if (last == read_logged && read_log[i].lba + read_log[i].count == SOURCE_SECTORS)
            last = i;
    }
    KCHECK(last < read_logged && first_small < read_logged);
    KCHECK(last < first_small);
    /* No sector outside the bad stretch was read in a small read before
     * it was all read in big ones. */
    for (size_t i = 0; i < first_small; i++)
        KCHECK(read_log[i].count > 8 || read_log[i].lba < 2048);
    static const char *const bad[] = { "0x00177000  0x00005000  -\n", NULL };
    KCHECK_EQ(map_lines(IMG ".map", '-', bad), 1);
    KCHECK_EQ(map_lines(IMG ".map", '?', NULL), 0);
    KCHECK_EQ(map_lines(IMG ".map", '*', NULL), 0);
    KCHECK_EQ(map_lines(IMG ".map", '/', NULL), 0);
    KCHECK(image_is_but(IMG, src, 3000, 3040));
out:
    bad_lo = ~0ull;
    bad_hi = 0;
    drop_image();
    drop_source(src);
    drop(dst);
    vfs_rmdir(DST);
}

/* A ddrescue map's "not trimmed" ('*') and "not scraped" ('/') ranges are
 * kept as they are - by a run that stops before reaching them, in the map
 * it saves - and a later run trims and scrapes them. (They were read as
 * bad, '-', and the phases lost.) */
KTEST(shell_image_keeps_a_ddrescue_maps_untrimmed_and_unscraped_ranges)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *src = id_source("ktimgdd", 0x55555555);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        goto out;
    healed = true;
    capture();
    cmd_image("ktimgdd " IMG);
    KCHECK(said("Complete"));
    /* The map as ddrescue left it: copied, not trimmed, not scraped, the
     * rest not tried. */
    char *map = text_of(IMG ".map");
    char *cut = map != NULL ? strstr(map, "# current_pos") : NULL;
    KCHECK(cut != NULL);
    if (cut == NULL) {
        kfree(map);
        goto out;
    }
    *cut = '\0';
    char text[4096];
    ksnprintf(text, sizeof text, "%s# current_pos  current_status  current_pass\n"
              "0x00300000     ?               1\n#      pos        size  status\n"
              "0x00000000  0x00100000  +\n0x00100000  0x00100000  *\n"
              "0x00200000  0x00100000  /\n0x00300000  0x00500000  ?\n", map);
    kfree(map);
    put_text(IMG ".map", text);
    pull_at = 0x300000 / 512 + 100;             /* gone in the first phase */
    capture();
    cmd_image("--resume ktimgdd " IMG);
    pull_at = ~0ull;
    src->detached = false;
    KCHECK(said("Source disappeared"));
    KCHECK(strstr(said_text, "to be trimmed or scraped") != NULL);
    static const char *const kept[] = { "0x00100000  0x00100000  *\n",
                                        "0x00200000  0x00100000  /\n", NULL };
    KCHECK_EQ(map_lines(IMG ".map", '*', kept), 1);
    KCHECK_EQ(map_lines(IMG ".map", '/', NULL), 1);
    KCHECK_EQ(map_lines(IMG ".map", '-', NULL), 0);

    capture();
    cmd_image("--resume ktimgdd " IMG);
    KCHECK(said("Complete"));
    static const char *const whole[] = { "0x00000000  0x00800000  +\n", NULL };
    KCHECK_EQ(map_lines(IMG ".map", '+', whole), 1);
    KCHECK(image_is(IMG, src));
out:
    drop_image();
    drop_source(src);
    drop(dst);
    vfs_rmdir(DST);
}

/* A read that hangs (a dying disk's driver retrying for many seconds):
 * Ctrl+C ends the run within moments, the read left to finish on its
 * own; --resume completes it afterwards. */
KTEST(shell_image_ctrl_c_ends_a_run_whose_read_hangs)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *src = id_source("ktimghang", 0x66666666);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        goto out;
    healed = true;
    semaphore_init(&hang_release, 0, "image test hang");
    hang_done = false;
    hang_at = 5000;
    uint64_t presses = tty_interrupt_count();
    uint64_t started = timer_uptime_ms();
    capture();
    cmd_image("ktimghang " IMG);
    uint64_t took = timer_uptime_ms() - started;
    KCHECK(said("Interrupted"));
    KCHECK(tty_interrupt_count() > presses);
    KCHECK(took < 10000);                       /* the read hangs for 30 s */
    KCHECK(!hang_done);
    KCHECK_EQ(map_lines(IMG ".map", '?', NULL) >= 1, true);
    KCHECK_EQ(map_lines(IMG ".map", '-', NULL), 0);
    /* The hung read ends; the reader gives the disk back. */
    semaphore_up(&hang_release);
    for (int i = 0; i < 500 && !hang_done; i++)
        thread_sleep_ms(10);
    KCHECK(hang_done);
    capture();
    cmd_image("--resume ktimghang " IMG);
    KCHECK(said("Complete"));
    KCHECK(image_is(IMG, src));
out:
    hang_at = ~0ull;
    drop_image();
    drop_source(src);                           /* waits for the reader's reference */
    drop(dst);
    vfs_rmdir(DST);
}

/* Writes to the source made by the image command's own thread (the
 * flusher's are its own business). */
static struct thread *watched_writer;
static uint64_t writes_watched;

static int watching_write(struct block_device *dev, uint64_t lba, size_t count,
                          const void *buffer)
{
    if (watched_writer != NULL && thread_current() == watched_writer)
        writes_watched++;
    return real_ops->write(dev, lba, count, buffer);
}

/* The source's cache holds data the disk doesn't have: the image is made
 * without it, and said so - never by writing it onto the disk being
 * rescued (that was block_sync of the source). A model with control
 * characters (a hostile USB device names its own) is shown tamed. */
KTEST(shell_image_never_writes_the_source_and_tames_its_model)
{
    struct block_device *dst = fat_disk("ktimgd", 48 * 2048, DST);
    struct block_device *src = id_source("ktimgdirty", 0x77777777);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        goto out;
    healed = true;
    faulty_ops.write = watching_write;
    strlcpy(src->model, "Evil\x1b[2J\x07Disk", sizeof src->model);
    uint8_t sector[512];
    memset(sector, 0xEE, sizeof sector);
    KCHECK_EQ(block_write(src, 8000, 1, sector), 0);
    KCHECK(block_has_unwritten(src));
    writes_watched = 0;
    watched_writer = thread_current();
    capture();
    cmd_image("ktimgdirty " IMG);
    watched_writer = NULL;
    KCHECK(said("Complete"));
    KCHECK(strstr(said_text, "not on it yet") != NULL);
    KCHECK_EQ(writes_watched, 0);
    KCHECK(strchr(said_text, 0x1b) == NULL && strchr(said_text, 0x07) == NULL);
    /* The image is the disk as it was (sector 8000 its own content, not
     * the cache's 0xEE). Compared with the disk now except sector 8000:
     * the background flusher may write the cache's 0xEE there once the
     * image is made (its writes are its own business, above) - which
     * made this check flaky. */
    KCHECK(image_is_skipping(IMG, src, 8000));
    KCHECK(image_sector_is_content(IMG, 8000));
    char *map = text_of(IMG ".map");
    KCHECK(map != NULL && strchr(map, 0x1b) == NULL);
    kfree(map);
out:
    watched_writer = NULL;
    drop_image();
    drop_source(src);
    faulty_ops.write = real_ops != NULL ? real_ops->write : NULL;
    drop(dst);
    vfs_rmdir(DST);
}

/* A map of a badly damaged disk: every other sector its own range (16384
 * ranges), padded past the old 16 MiB limit with comment lines. It is
 * read, each range copied and joined with its neighbours, and the run is
 * quick (the map's ranges in blocks: no whole-list moves per sector). */
KTEST(shell_image_resumes_a_map_of_many_ranges_past_16_mib)
{
    struct block_device *dst = fat_disk("ktimgd", 64 * 2048, DST);
    struct block_device *src = id_source("ktimgmany", 0x88888888);
    KCHECK(dst != NULL && src != NULL);
    if (dst == NULL || src == NULL)
        goto out;
    healed = true;
    capture();
    cmd_image("ktimgmany " IMG);
    KCHECK(said("Complete"));
    char *map = text_of(IMG ".map");
    char *cut = map != NULL ? strstr(map, "# current_pos") : NULL;
    KCHECK(cut != NULL);
    struct vfs_file *f = NULL;
    char *piece = kmalloc(64 * 1024);
    KCHECK(piece != NULL);
    if (cut == NULL || piece == NULL ||
        vfs_open(IMG ".map", FILE_WRITE | FILE_TRUNCATE, &f) < 0) {
        kfree(map);
        kfree(piece);
        goto out;
    }
    *cut = '\0';
    vfs_write(f, map, strlen(map));
    kfree(map);
    /* 17 MiB of comment lines (ddrescue skips them, so do we). */
    memset(piece, ' ', 64 * 1024);
    for (size_t i = 0; i < 64 * 1024; i += 64) {
        piece[i] = '#';
        piece[i + 63] = '\n';
    }
    for (int i = 0; i < 17 * 16; i++)
        KCHECK_EQ(vfs_write(f, piece, 64 * 1024), 64 * 1024);
    const char *head = "# current_pos  current_status  current_pass\n"
                       "0x00000000     ?               1\n";
    vfs_write(f, head, strlen(head));
    size_t used = 0;
    for (uint64_t s = 0; s < SOURCE_SECTORS; s++) {
        used += ksnprintf(piece + used, 64 * 1024 - used, "0x%08lX  0x00000200  %c\n",
                          (unsigned long)(s * 512), s % 2 ? '?' : '+');
        if (64 * 1024 - used < 64 || s == SOURCE_SECTORS - 1) {
            KCHECK_EQ(vfs_write(f, piece, used), (long)used);
            used = 0;
        }
    }
    vfs_close(f);
    kfree(piece);
    reads_total = 0;
    read_logged = 0;
    logging = true;
    uint64_t started = timer_uptime_ms();
    capture();
    cmd_image("--resume ktimgmany " IMG);
    uint64_t took = timer_uptime_ms() - started;
    logging = false;
    KCHECK(said("Complete"));
    KCHECK(reads_total >= SOURCE_SECTORS / 2);  /* each '?' sector read */
    static const char *const whole[] = { "0x00000000  0x00800000  +\n", NULL };
    KCHECK_EQ(map_lines(IMG ".map", '+', whole), 1);
    KCHECK(image_is(IMG, src));
    kprintf("  [many ranges] the run took %lu ms\n", (unsigned long)took);
    KCHECK(took < 60000);
out:
    logging = false;
    drop_image();
    drop_source(src);
    drop(dst);
    vfs_rmdir(DST);
}

/* ---- links in the destination (review r1) ---------------------------------------- */

#define LINKDIR "/tmp/ktimglink"
#define VICTIM  "/ktimgsrcv/victim.bin"

static struct block_device *link_src;

static void drop_link_test(void *unused)
{
    (void)unused;
    vfs_unlink(LINKDIR "/out.img");
    vfs_unlink(LINKDIR "/out.img.map");
    vfs_unlink(LINKDIR "/out.img.map.new");
    vfs_unlink(LINKDIR "/out.img.sums");
    vfs_unlink(LINKDIR "/out.img.sums.new");
    vfs_unlink(LINKDIR "/out.img.sha256");
    vfs_unlink(LINKDIR "/x.img");
    vfs_rmdir(LINKDIR);
    if (link_src != NULL) {
        drop(link_src);
        link_src = NULL;
    }
    vfs_rmdir("/ktimgsrcv");
}

/* The source: an exFAT RAM disk, mounted, holding a file. In the folder
 * the copy goes to (/tmp: links can be made there), links point at that
 * file: as the map's ".new" name, and as the image's own name. The
 * source's file stays as it was; the copy refuses or fails instead. */
KTEST(shell_image_never_writes_through_a_link_onto_the_source)
{
    KCHECK(ktest_at_end(drop_link_test, NULL));
    link_src = ramdisk_create("ktimglsrc", 8 * 2048);
    KCHECK(link_src != NULL);
    struct ktest_exfat_layout layout;
    KCHECK_EQ(ktest_make_exfat(link_src, 12, "KTLINK", &layout), 0);
    link_src->ejected = true;
    KCHECK_EQ(block_register(link_src), 0);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktimglsrc", "/ktimgsrcv", where), 0);
    static const char victim[] = "the rescued disk's own file\n";
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(VICTIM, FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, victim, sizeof victim - 1), (long)sizeof victim - 1);
    vfs_close(f);
    KCHECK_EQ(vfs_sync_path(VICTIM), 0);
    KCHECK_EQ(vfs_mkdir(LINKDIR), 0);
    KCHECK_EQ(vfs_symlink(VICTIM, LINKDIR "/out.img.map.new"), 0);
    KCHECK_EQ(vfs_symlink(VICTIM, LINKDIR "/x.img"), 0);

    /* The map's ".new" a link: the map can't be saved, the run says so. */
    healed = true;
    capture();
    cmd_image("ktimglsrc " LINKDIR "/out.img");
    kprintf_capture(NULL, 0);
    char *after = text_of(VICTIM);
    KCHECK(after != NULL);
    bool same = after != NULL && strcmp(after, victim) == 0;
    kfree(after);
    KCHECK(same);
    KCHECK(strstr(said_text, "a link has the name of the image, its map or its sums there")
           != NULL);
    struct file_info info;
    KCHECK_EQ(vfs_lstat(LINKDIR "/out.img.map.new", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);               /* left as it was */

    /* The image's own name a link: refused before anything is read. */
    capture();
    cmd_image("--resume ktimglsrc " LINKDIR "/x.img");
    KCHECK(said("is not a file") || said("can't be used to continue"));
    capture();
    cmd_image("ktimglsrc " LINKDIR "/x.img");
    KCHECK(said("is not a file"));
    after = text_of(VICTIM);
    same = after != NULL && strcmp(after, victim) == 0;
    kfree(after);
    KCHECK(same);
}
