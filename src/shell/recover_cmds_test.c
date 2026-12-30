/*
 * recover_cmds_test.c - `recover` (and `du`) on disks of their own: a
 * folder tree in /tmp copied onto a FAT32 RAM disk, every file checked;
 * a second run finds them there and mends a damaged copy; a disk is
 * never written from itself; too little room copies nothing; only root
 * may; and nothing temporary is ever left behind. Audit 13: names like
 * NAME.old and NAME.part are files like any other; links in DEST are never
 * followed; FAT's case-blind names and the characters it refuses are
 * renamed by the documented rule, listed, never merged; DEST inside
 * SOURCE is passed by; an encrypted volume counts as the disk under it.
 */
#include "test/ktest.h"
#include "shell/recover_cmds.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "block/ptable.h"
#include "block/crypt.h"
#include "session/vault.h"
#include "shell/image_cmds.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define SRC "/tmp/ktrec"
#define DST "/ktrecdst"

static struct block_device *make_fat_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    char where[FILE_PATH_MAX];
    if (fat_format(dev, "KTREC") < 0 || storage_mount_named_at(name, DST, where) < 0) {
        block_unregister(dev);
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_disk(struct block_device *disk)
{
    if (disk == NULL)
        return;
    storage_lock();
    char path[FILE_PATH_MAX];
    if (storage_mount_point(disk, path) == 0)
        storage_unmount_locked(path);
    storage_unlock();
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* A file of `size` bytes whose every byte depends on `seed` and place. */
static void put(const char *path, size_t size, uint8_t seed)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return;
    uint8_t *b = kmalloc(4096);
    for (size_t at = 0; b != NULL && at < size; at += 4096) {
        size_t n = size - at < 4096 ? size - at : 4096;
        for (size_t i = 0; i < n; i++)
            b[i] = (uint8_t)(seed + (at + i) * 7 + ((at + i) >> 9));
        vfs_write(f, b, n);
    }
    kfree(b);
    vfs_close(f);
}

static bool same(const char *a, const char *b)
{
    void *x, *y;
    size_t nx, ny;
    if (vfs_read_whole(a, 64 << 20, &x, &nx) < 0)
        return false;
    if (vfs_read_whole(b, 64 << 20, &y, &ny) < 0) {
        kfree(x);
        return false;
    }
    bool equal = nx == ny && memcmp(x, y, nx) == 0;
    kfree(x);
    kfree(y);
    return equal;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static void make_source(void)
{
    vfs_mkdir(SRC);
    vfs_mkdir(SRC "/Pictures");
    vfs_mkdir(SRC "/Pictures/2025");
    vfs_mkdir(SRC "/Empty");
    put(SRC "/notes.txt", 1234, 1);
    put(SRC "/empty.bin", 0, 2);
    put(SRC "/Pictures/beach.jpg", 300 * 1024 + 17, 3);    /* several chunks */
    put(SRC "/Pictures/2025/snow.png", 70000, 4);
}

static void remove_source(void)
{
    vfs_unlink(SRC "/Pictures/2025/snow.png");
    vfs_rmdir(SRC "/Pictures/2025");
    vfs_unlink(SRC "/Pictures/beach.jpg");
    vfs_rmdir(SRC "/Pictures");
    vfs_rmdir(SRC "/Empty");
    vfs_unlink(SRC "/notes.txt");
    vfs_unlink(SRC "/empty.bin");
    vfs_unlink(SRC "/big1");
    vfs_unlink(SRC "/big2");
    vfs_rmdir(SRC);
}

KTEST(shell_recover_copies_a_tree_checked_and_continues)
{
    struct block_device *disk = make_fat_disk("ktrc1", 80 * 2048);   /* 80 MiB */
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    make_source();
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/notes.txt", DST "/ktrec/notes.txt"));
    KCHECK(same(SRC "/empty.bin", DST "/ktrec/empty.bin"));
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(same(SRC "/Pictures/2025/snow.png", DST "/ktrec/Pictures/2025/snow.png"));
    KCHECK(exists(DST "/ktrec/Empty"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.part"));
    KCHECK(!exists(DST "/.recover-staging"));                       /* gone when done */
    KCHECK(!exists(DST "/recover-report.txt"));                     /* nothing skipped */

    /* A copy damaged (same size) and one missing: the second run mends
     * the first, adds the second and leaves the rest. */
    put(DST "/ktrec/Pictures/beach.jpg", 300 * 1024 + 17, 99);
    vfs_unlink(DST "/ktrec/notes.txt");
    KCHECK(!same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(same(SRC "/notes.txt", DST "/ktrec/notes.txt"));

    /* One file on its own. */
    cmd_recover(SRC "/notes.txt " DST);
    KCHECK(same(SRC "/notes.txt", DST "/notes.txt"));

    /* `du` counts it all (and says so on the screen). */
    cmd_du(DST);
    cmd_du(DST "/nosuchfolder");
    remove_source();
    drop_disk(disk);
}

KTEST(shell_recover_refuses_the_same_disk_too_little_room_and_other_accounts)
{
    struct block_device *disk = make_fat_disk("ktrc2", 40 * 2048);   /* 40 MiB */
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    /* A disk is never written from itself. */
    vfs_mkdir(DST "/from");
    put(DST "/from/a.txt", 100, 5);
    cmd_recover(DST "/from " DST);
    KCHECK(!exists(DST "/from/from"));
    vfs_mkdir(DST "/elsewhere");
    cmd_recover(DST "/from " DST "/elsewhere");
    KCHECK(!exists(DST "/elsewhere/from"));

    /* More than there is room for: nothing at all is copied. */
    vfs_mkdir(SRC);
    put(SRC "/big1", 24 << 20, 6);
    put(SRC "/big2", 24 << 20, 7);
    cmd_recover(SRC " " DST);
    KCHECK(!exists(DST "/ktrec"));

    /* Another account: refused before anything is read. */
    vfs_unlink(SRC "/big2");
    struct cred before = cred_set_current(CRED_USER);
    cmd_recover(SRC " " DST);
    cred_set_current(before);
    KCHECK(!exists(DST "/ktrec"));
    /* Root, now that it fits. */
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/big1", DST "/ktrec/big1"));

    /* Nonsense: a missing source, a file as the destination. */
    cmd_recover("/nosuch " DST);
    cmd_recover(SRC " " DST "/from/a.txt");
    cmd_recover("");
    remove_source();
    drop_disk(disk);
}

/* ------------------------------------------------ when things go wrong -- */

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

static bool in_file(const char *path, const char *part)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 64 * 1024, &data, &size) < 0)
        return false;
    char *text = krealloc(data, size + 1);
    if (text == NULL) {
        kfree(data);
        return false;
    }
    text[size] = '\0';
    bool found = strstr(text, part) != NULL;
    kfree(text);
    return found;
}

/* A source volume of its own (FAT32 on a RAM disk) whose driver can be
 * made to fail one sector. */
#define SRCVOL "/ktrecsrc"
static const struct block_ops *src_real_ops;
static struct block_ops src_faulty_ops;
static uint64_t src_bad_sector = ~0ull;
static bool src_all_bad;

static int src_faulty_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    if (src_all_bad || (src_bad_sector >= lba && src_bad_sector < lba + count))
        return -EIO;
    return src_real_ops->read(dev, lba, count, buffer);
}

/* The first sector of `dev` with a directory entry starting `bytes`. */
static uint64_t find_sector(struct block_device *dev, const char *bytes, size_t length)
{
    uint8_t *sector = kmalloc(512);
    uint64_t found = ~0ull;
    for (uint64_t s = 0; sector != NULL && s < dev->sectors && found == ~0ull; s++) {
        if (block_read_device(dev, s, 1, sector) < 0)
            break;
        for (size_t i = 0; i + length <= 512; i += 32)
            if (memcmp(sector + i, bytes, length) == 0)
                found = s;
    }
    kfree(sector);
    return found;
}

/* A folder whose listing fails halfway (a bad sector in its directory):
 * the plan says so and copies nothing; --partial copies what can be seen,
 * says the result is partial, and the report names the folder. */
KTEST(shell_recover_stops_on_a_folder_that_cant_be_read_to_its_end)
{
    struct block_device *disk = make_fat_disk("ktrc3", 40 * 2048);
    struct block_device *src = ramdisk_create("ktrcs", 40 * 2048);
    KCHECK(disk != NULL && src != NULL);
    src->ejected = true;
    KCHECK_EQ(block_register(src), 0);
    KCHECK_EQ(fat_format(src, "KTRSRC"), 0);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktrcs", SRCVOL, where), 0);
    put(SRCVOL "/keep.txt", 9000, 11);
    put(SRCVOL "/spacer.bin", 9000, 12);    /* keep.txt is not in Bad's 4 KiB block */
    vfs_mkdir(SRCVOL "/Bad");
    char name[64];
    for (int i = 0; i < 40; i++) {
        ksnprintf(name, sizeof name, SRCVOL "/Bad/f%02d.txt", i);
        put(name, 0, 0);
    }
    KCHECK_EQ(storage_unmount(SRCVOL), 0);
    src_bad_sector = find_sector(src, "F25     TXT", 11);
    KCHECK(src_bad_sector != ~0ull);
    block_cache_drop_clean();
    src_real_ops = src->ops;
    src_faulty_ops = *src_real_ops;
    src_faulty_ops.read = src_faulty_read;
    src->ops = &src_faulty_ops;
    KCHECK_EQ(storage_mount_named_at("ktrcs", SRCVOL, where), 0);

    capture();
    cmd_recover(SRCVOL " " DST);
    KCHECK(said("Not all of " SRCVOL " could be listed"));
    KCHECK(strstr(said_text, "could not be read to their end") != NULL);
    KCHECK(strstr(said_text, "'recover --partial") != NULL);
    KCHECK(!exists(DST "/ktrecsrc"));                       /* nothing copied */

    capture();
    cmd_recover("--partial " SRCVOL " " DST);
    KCHECK(said("Partial: not all of the source could be listed"));
    KCHECK(strstr(said_text, "Done") == NULL);
    KCHECK(strstr(said_text, "All of") == NULL);
    KCHECK(same(SRCVOL "/keep.txt", DST "/ktrecsrc/keep.txt"));
    KCHECK(in_file(DST "/recover-report.txt", SRCVOL "/Bad"));

    storage_unmount(SRCVOL);
    vfs_rmdir(SRCVOL);
    src->ops = src_real_ops;
    src_bad_sector = ~0ull;
    block_unregister(src);
    ramdisk_destroy(src);
    vfs_unlink(DST "/recover-report.txt");
    drop_disk(disk);
}

/* Out of memory while walking, and a path too long for DEST: the plan is
 * not the whole source, so nothing is copied without --partial; with it,
 * the rest is copied and the summary says what was not seen. A report that
 * can't be saved is never claimed. */
KTEST(shell_recover_out_of_memory_and_long_paths_are_never_silent)
{
    struct block_device *disk = make_fat_disk("ktrc4", 40 * 2048);
    KCHECK(disk != NULL);
    make_source();

    struct recover_faults f = { .fail_allocation = 2 };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("not looked into: out of memory"));
    KCHECK(!exists(DST "/ktrec"));

    /* A name that fits in SOURCE but not in DEST (DEST's path is longer). */
    static char longname[FILE_PATH_MAX];
    size_t prefix = strlen(SRC "/");
    strlcpy(longname, SRC "/", sizeof longname);
    for (size_t i = prefix; i < FILE_PATH_MAX - 3; i++)
        longname[i] = 'n';
    longname[FILE_PATH_MAX - 3] = '\0';
    put(longname, 10, 3);
    KCHECK(exists(longname));
    capture();
    cmd_recover(SRC " " DST);
    KCHECK(said("name(s) make a path too long"));
    KCHECK(!exists(DST "/ktrec"));

    /* --partial, and the report can't be saved: said so. */
    f = (struct recover_faults){ .report_error = -EIO };
    recover_test_faults(&f);
    capture();
    cmd_recover("--partial " SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("Partial: not all of the source could be listed"));
    KCHECK(strstr(said_text, "Report could not be saved") != NULL);
    KCHECK(strstr(said_text, "recover-report.txt was not written") != NULL);
    KCHECK(!exists(DST "/recover-report.txt"));
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));

    /* Saved this time: and then said so. */
    capture();
    cmd_recover("--partial " SRC " " DST);
    KCHECK(said("The list of what was skipped: " DST "/recover-report.txt"));
    KCHECK(in_file(DST "/recover-report.txt", "too long"));

    vfs_unlink(longname);
    vfs_unlink(DST "/recover-report.txt");
    remove_source();
    drop_disk(disk);
}

/* The source's stick is pulled out in the middle of the copy: it stays
 * mounted (files are open there), every read fails. */
static struct block_device *pulled;

static void source_goes(const char *from)
{
    if (strstr(from, "b.txt") == NULL)
        return;
    pulled->detached = true;
    src_bad_sector = 0;
    src_all_bad = true;
}

KTEST(shell_recover_says_when_the_source_disappears)
{
    struct block_device *disk = make_fat_disk("ktrc6", 40 * 2048);
    struct block_device *src = ramdisk_create("ktrcp", 40 * 2048);
    KCHECK(disk != NULL && src != NULL);
    src->ejected = true;
    KCHECK_EQ(block_register(src), 0);
    KCHECK_EQ(fat_format(src, "KTRSRC"), 0);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktrcp", SRCVOL, where), 0);
    put(SRCVOL "/a.txt", 5000, 1);
    put(SRCVOL "/b.txt", 5000, 2);
    put(SRCVOL "/c.txt", 5000, 3);
    src_real_ops = src->ops;
    src_faulty_ops = *src_real_ops;
    src_faulty_ops.read = src_faulty_read;
    src->ops = &src_faulty_ops;
    pulled = src;

    struct recover_faults f = { .before_file = source_goes };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRCVOL " " DST);
    recover_test_faults(NULL);
    src_all_bad = false;
    src_bad_sector = ~0ull;
    src->detached = false;
    KCHECK(said("Source disappeared"));
    KCHECK(strstr(said_text, "Complete") == NULL);
    KCHECK(strstr(said_text, "unreadable") == NULL);    /* not "bad files" */
    KCHECK(strstr(said_text, "'recover " SRCVOL " " DST "' continues") != NULL);
    KCHECK(!exists(DST "/ktrecsrc/b.txt.part"));

    /* Plugged in again: the same command finishes it. */
    capture();
    cmd_recover(SRCVOL " " DST);
    KCHECK(said("Complete: "));
    KCHECK(same(SRCVOL "/b.txt", DST "/ktrecsrc/b.txt"));
    KCHECK(same(SRCVOL "/c.txt", DST "/ktrecsrc/c.txt"));

    storage_unmount(SRCVOL);
    vfs_rmdir(SRCVOL);
    src->ops = src_real_ops;
    block_unregister(src);
    ramdisk_destroy(src);
    drop_disk(disk);
}

/* The destination goes: unmounted, leaving its empty mount point. */
static void dest_goes(const char *from)
{
    if (strstr(from, "beach") != NULL)
        storage_unmount(DST);
}

/* The destination fills up. */
static void dest_fills(const char *from)
{
    struct fs_info info;
    struct vfs_file *f;
    if (strstr(from, "beach") == NULL || vfs_statfs(DST, &info) < 0 ||
        vfs_open(DST "/filler", FILE_WRITE | FILE_CREATE, &f) < 0)
        return;
    vfs_truncate(f, info.free_bytes);
    vfs_close(f);
}

KTEST(shell_recover_says_when_the_source_or_the_destination_goes)
{
    struct block_device *disk = make_fat_disk("ktrc5", 40 * 2048);
    KCHECK(disk != NULL);
    make_source();

    /* The destination fills up: "Destination failure", no NAME.part. */
    struct recover_faults f = { .before_file = dest_fills };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("Destination failure"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.part"));
    vfs_unlink(DST "/filler");

    /* A copy there already, different: the replacement fails - the older
     * copy is kept, as it was. */
    cmd_recover(SRC " " DST);
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    put(DST "/ktrec/Pictures/beach.jpg", 300 * 1024 + 17, 99);
    put(DST "/ktrec/older.bin", 300 * 1024 + 17, 99);
    f = (struct recover_faults){ .replace_error = -EIO };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("Destination failure"));
    KCHECK(same(DST "/ktrec/older.bin", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.part"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.old"));

    KCHECK(!exists(DST "/.recover-staging"));       /* emptied, then removed */

    /* The replacement works: the file system's atomic replace, never a
     * NAME.old next to it. */
    capture();
    cmd_recover(SRC " " DST);
    KCHECK(said("Complete: "));
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    KCHECK(!exists(DST "/ktrec/Pictures/beach.jpg.old"));
    KCHECK(!exists(DST "/.recover-staging"));
    vfs_unlink(DST "/ktrec/older.bin");

    /* The destination goes: nothing written into the folder it leaves. */
    f = (struct recover_faults){ .before_file = dest_goes };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("Destination failure"));
    KCHECK(strstr(said_text, "is gone (unplugged or unmounted?)") != NULL);
    KCHECK(!exists(DST "/ktrec"));                  /* the bare mount point */
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_named_at("ktrc5", DST, where), 0);

    /* All well: "Complete", and the whole source was listed. */
    capture();
    cmd_recover(SRC " " DST);
    KCHECK(said("Complete: "));
    KCHECK(strstr(said_text, "All of " SRC " was listed") != NULL);
    KCHECK(same(SRC "/Pictures/beach.jpg", DST "/ktrec/Pictures/beach.jpg"));
    remove_source();
    drop_disk(disk);
}

/* More skipped than the report can hold: a few hundred symbolic links
 * with long targets, which a FAT32 disk can't hold (each a long line).
 * The report never grows past its buffer, ends with the line saying it
 * is full, and the copy goes on: the file after them is copied, every
 * link is counted. */
#define FILL     "/tmp/ktrecfill"
#define FILL_N   500

KTEST(shell_recover_a_full_report_stays_in_its_buffer)
{
    struct block_device *disk = make_fat_disk("ktrc7", 40 * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    static char target[FILE_PATH_MAX], name[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(FILL), 0);
    for (int i = 0; i < FILL_N; i++) {
        size_t length = 1 + (size_t)(i * 37) % 240;    /* lines of many lengths */
        for (size_t k = 0; k < length; k++)
            target[k] = (char)('a' + (i + k) % 26);
        target[length] = '\0';
        ksnprintf(name, sizeof name, FILL "/l%03d", i);
        KCHECK_EQ(vfs_symlink(target, name), 0);
    }
    put(FILL "/zz.txt", 5000, 9);

    recover_test_faults(NULL);
    capture();
    cmd_recover(FILL " " DST);
    KCHECK(said("Complete, with files skipped: 1 file copied"));
    KCHECK(strstr(said_text, "(500 symbolic links)") != NULL);
    KCHECK(strstr(said_text, "(the first part of it: the list was too long)") != NULL);
    KCHECK(same(FILL "/zz.txt", DST "/ktrecfill/zz.txt"));
    size_t most = recover_test_report_used();
    KCHECK(most > 60 * 1024);                   /* it did fill up ... */
    KCHECK(most < 64 * 1024);                   /* ... and stayed in its buffer */

    /* The saved report: whole lines, then the last line. */
    void *data;
    size_t size;
    KCHECK_EQ(vfs_read_whole(DST "/recover-report.txt", 128 * 1024, &data, &size), 0);
    if (data != NULL) {
        const char *last = "... and more, not listed: the report is full\n";
        size_t n = strlen(last);
        KCHECK(size == most && size > n);
        KCHECK(size > n && memcmp((char *)data + size - n, last, n) == 0);
        KCHECK(size > n && ((char *)data)[size - n - 1] == '\n');
        bool text = true;
        for (size_t i = 0; i < size; i++)
            text &= ((char *)data)[i] != '\0';
        KCHECK(text);
        kfree(data);
    }
    char problem[128];
    KCHECK(kheap_check_consistency(problem, sizeof problem));

    for (int i = 0; i < FILL_N; i++) {
        ksnprintf(name, sizeof name, FILL "/l%03d", i);
        vfs_unlink(name);
    }
    vfs_unlink(FILL "/zz.txt");
    vfs_rmdir(FILL);
    drop_disk(disk);
}

/* Links already in DEST: the same one is left; one pointing elsewhere is
 * replaced (and said so); a file with a link's name is never touched; a
 * replacement that fails keeps the older link. */
#define LN "/tmp/ktrecln"

static bool link_is(const char *path, const char *want)
{
    char target[FILE_PATH_MAX];
    return vfs_readlink(path, target) >= 0 && strcmp(target, want) == 0;
}

KTEST(shell_recover_replaces_a_link_that_points_elsewhere)
{
    KCHECK_EQ(vfs_mkdir(LN), 0);
    KCHECK_EQ(vfs_mkdir(LN "/src"), 0);
    KCHECK_EQ(vfs_mkdir(LN "/dst"), 0);
    KCHECK_EQ(vfs_mkdir(LN "/dst/src"), 0);
    KCHECK_EQ(vfs_symlink("one", LN "/src/a"), 0);
    KCHECK_EQ(vfs_symlink("same", LN "/src/b"), 0);
    KCHECK_EQ(vfs_symlink("x", LN "/src/c"), 0);
    KCHECK_EQ(vfs_symlink("two", LN "/dst/src/a"), 0);
    KCHECK_EQ(vfs_symlink("same", LN "/dst/src/b"), 0);
    put(LN "/dst/src/c", 10, 1);

    /* Making it again fails: the older link stays, nothing left over. */
    struct recover_faults f = { .relink_error = -EIO };
    recover_test_faults(&f);
    capture();
    cmd_recover(LN "/src " LN "/dst");
    recover_test_faults(NULL);
    KCHECK(said("skipped " LN "/src/a: a symbolic link (to one): "));
    KCHECK(link_is(LN "/dst/src/a", "two"));
    struct file_info info;
    KCHECK(vfs_lstat(LN "/dst/src/a.part", &info) < 0);
    KCHECK(vfs_lstat(LN "/dst/src/a.old", &info) < 0);

    capture();
    cmd_recover(LN "/src " LN "/dst");
    KCHECK(said("replaced the link " LN "/dst/src/a: pointed to two, now to one"));
    KCHECK(strstr(said_text, "1 symbolic link replaced") != NULL);
    KCHECK(strstr(said_text, "replaced the link " LN "/dst/src/b") == NULL);
    KCHECK(strstr(said_text, LN "/src/c: a symbolic link (to x): something that isn't a "
                             "link") != NULL);
    KCHECK(strstr(said_text, "skipped, replaced or renamed: " LN "/dst/recover-report.txt") != NULL);
    KCHECK(in_file(LN "/dst/recover-report.txt", "replaced the link " LN "/dst/src/a"));
    KCHECK(link_is(LN "/dst/src/a", "one"));
    KCHECK(link_is(LN "/dst/src/b", "same"));
    KCHECK(vfs_lstat(LN "/dst/src/c", &info) == 0 && info.type == FILE_TYPE_FILE);
    KCHECK(vfs_lstat(LN "/dst/src/a.part", &info) < 0);
    KCHECK(vfs_lstat(LN "/dst/src/a.old", &info) < 0);

    /* Again: nothing to replace. */
    capture();
    cmd_recover(LN "/src " LN "/dst");
    KCHECK(said("0 already there"));
    KCHECK(strstr(said_text, "replaced") == NULL);

    const char *gone[] = { LN "/src/a", LN "/src/b", LN "/src/c", LN "/dst/src/a",
                           LN "/dst/src/b", LN "/dst/src/c", LN "/dst/recover-report.txt" };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++)
        vfs_unlink(gone[i]);
    vfs_rmdir(LN "/dst/src");
    vfs_rmdir(LN "/dst");
    vfs_rmdir(LN "/src");
    vfs_rmdir(LN);
}

/* Another disk of the same name and size put in place of SOURCE or DEST
 * between two files (unmounted, the stick swapped, mounted again at the
 * same place): never taken for the one the copy started with. */
static struct block_device *swapped;    /* the disk swapped; then its successor */
static const char *swap_at;             /* where it is mounted                  */
static const char *swap_when;           /* before the file whose name holds this */

static void swap_disk(const char *from)
{
    if (strstr(from, swap_when) == NULL || swapped == NULL)
        return;
    char name[16], where[FILE_PATH_MAX];
    strlcpy(name, swapped->name, sizeof name);
    uint64_t sectors = swapped->sectors;
    if (storage_unmount(swap_at) < 0)
        return;
    block_unregister(swapped);
    ramdisk_destroy(swapped);
    swapped = ramdisk_create(name, sectors);
    if (swapped == NULL)
        return;
    swapped->ejected = true;
    if (block_register(swapped) < 0 || fat_format(swapped, "KTSWAP") < 0 ||
        storage_mount_named_at(name, swap_at, where) < 0)
        return;
    put(SRCVOL "/a.txt", 5000, 77);         /* (only lands on a swapped source) */
}

KTEST(shell_recover_another_disk_of_the_same_name_and_size_is_not_the_same)
{
    /* DEST swapped: "Destination failure", nothing written to the new disk. */
    swapped = make_fat_disk("ktrc8", 40 * 2048);
    KCHECK(swapped != NULL);
    if (swapped == NULL)
        return;
    make_source();
    swap_at = DST;
    swap_when = "beach";
    struct recover_faults f = { .before_file = swap_disk };
    recover_test_faults(&f);
    capture();
    cmd_recover(SRC " " DST);
    recover_test_faults(NULL);
    KCHECK(said("Destination failure"));
    KCHECK(strstr(said_text, "The disk being written to is gone") != NULL);
    KCHECK(swapped != NULL && !exists(DST "/ktrec"));
    remove_source();
    drop_disk(swapped);

    /* SOURCE swapped (a file on its own): "Source disappeared", and the
     * other disk's file of the same name is not copied. */
    struct block_device *disk = make_fat_disk("ktrc9", 40 * 2048);
    swapped = ramdisk_create("ktrcq", 40 * 2048);
    KCHECK(disk != NULL && swapped != NULL);
    if (disk == NULL || swapped == NULL)
        return;
    swapped->ejected = true;
    char where[FILE_PATH_MAX];
    KCHECK_EQ(block_register(swapped), 0);
    KCHECK_EQ(fat_format(swapped, "KTSWAP"), 0);
    KCHECK_EQ(storage_mount_named_at("ktrcq", SRCVOL, where), 0);
    put(SRCVOL "/a.txt", 5000, 1);
    swap_at = SRCVOL;
    swap_when = "a.txt";
    recover_test_faults(&f);
    capture();
    cmd_recover(SRCVOL "/a.txt " DST);
    recover_test_faults(NULL);
    KCHECK(said("Source disappeared"));
    KCHECK(!exists(DST "/a.txt"));

    storage_unmount(SRCVOL);
    vfs_rmdir(SRCVOL);
    if (swapped != NULL) {
        block_unregister(swapped);
        ramdisk_destroy(swapped);
        swapped = NULL;
    }
    drop_disk(disk);
}

/* ------------------------------------------- hostile names (audit 13) -- */

static bool file_is(const char *path, const char *text)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 4096, &data, &size) < 0)
        return false;
    bool equal = size == strlen(text) && memcmp(data, text, size) == 0;
    kfree(data);
    return equal;
}

static void put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return;
    vfs_write(f, text, strlen(text));
    vfs_close(f);
}

#define NM "/tmp/ktrecnm"

/* A real "a.old", "b.part" (listed before "b", so its copy comes first)
 * in SOURCE: each is copied as itself, and stays when "a" and "b" are
 * copied - also when "a" replaces an older copy of itself. Leftovers of a
 * cut run in the staging folder stop a run onto FAT (they are not deleted
 * blindly there) and are deleted on a file system whose renames can't be
 * cut half way. */
KTEST(shell_recover_names_like_old_and_part_are_files_like_any_other)
{
    struct block_device *disk = make_fat_disk("ktrcn", 40 * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(vfs_mkdir(NM), 0);
    put(NM "/a.old", 5000, 1);
    put(NM "/a", 6000, 2);
    put(NM "/b.part", 7000, 3);
    put(NM "/b", 8000, 4);
    capture();
    cmd_recover(NM " " DST);
    KCHECK(said("Complete: 4 files copied"));
    KCHECK(same(NM "/a.old", DST "/ktrecnm/a.old"));
    KCHECK(same(NM "/a", DST "/ktrecnm/a"));
    KCHECK(same(NM "/b.part", DST "/ktrecnm/b.part"));
    KCHECK(same(NM "/b", DST "/ktrecnm/b"));

    /* "a" changed: its copy is replaced; "a.old" is left as it is. */
    put(NM "/a", 6000, 9);
    capture();
    cmd_recover(NM " " DST);
    KCHECK(said("Complete: 1 file copied"));
    KCHECK(same(NM "/a", DST "/ktrecnm/a"));
    KCHECK(same(NM "/a.old", DST "/ktrecnm/a.old"));
    KCHECK(same(NM "/b.part", DST "/ktrecnm/b.part"));
    KCHECK(!exists(DST "/.recover-staging"));

    /* A cut run's leftover on FAT: refused, said how to go on; nothing
     * copied, the leftover kept. */
    put(NM "/c", 100, 5);
    KCHECK_EQ(vfs_mkdir(DST "/.recover-staging"), 0);
    put(DST "/.recover-staging/f0", 100, 6);
    capture();
    cmd_recover(NM " " DST);
    KCHECK(said("unfinished copy from a run that was cut off"));
    KCHECK(strstr(said_text, "'fsck ktrcn repair'") != NULL);
    KCHECK(!exists(DST "/ktrecnm/c"));
    KCHECK(exists(DST "/.recover-staging/f0"));
    vfs_unlink(DST "/.recover-staging/f0");
    vfs_rmdir(DST "/.recover-staging");

    /* The same onto a RAM volume: deleted, and the run goes on. */
    KCHECK_EQ(vfs_mkdir(NM "-dst"), 0);
    KCHECK_EQ(vfs_mkdir(NM "-dst/.recover-staging"), 0);
    put(NM "-dst/.recover-staging/f7", 100, 6);
    capture();
    cmd_recover(NM " " NM "-dst");
    KCHECK(said("from a run that was cut off: deleted"));
    KCHECK(strstr(said_text, "Complete: 5 files copied") != NULL);
    KCHECK(same(NM "/b.part", NM "-dst/ktrecnm/b.part"));
    KCHECK(!exists(NM "-dst/.recover-staging"));

    const char *gone[] = { "/a.old", "/a", "/b.part", "/b", "/c" };
    char path[64];
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
        ksnprintf(path, sizeof path, NM "%s", gone[i]);
        vfs_unlink(path);
        ksnprintf(path, sizeof path, NM "-dst/ktrecnm%s", gone[i]);
        vfs_unlink(path);
    }
    vfs_rmdir(NM "-dst/ktrecnm");
    vfs_rmdir(NM "-dst");
    vfs_rmdir(NM);
    drop_disk(disk);
}

#define LK "/tmp/ktreclk"

/* A hostile source can't make root write through a link in DEST: a link
 * "f.part" it holds (listed before "f") is made again as a link and never
 * written through; a link "x" an earlier run left in DEST, with a folder
 * "x" in SOURCE now, skips that folder; a link where recover's staging
 * folder goes stops the run. The victims stay as they were. */
KTEST(shell_recover_never_follows_links_in_the_destination)
{
    KCHECK_EQ(vfs_mkdir(LK), 0);
    KCHECK_EQ(vfs_mkdir(LK "/src"), 0);
    KCHECK_EQ(vfs_mkdir(LK "/src/x"), 0);
    KCHECK_EQ(vfs_mkdir(LK "/dst"), 0);
    KCHECK_EQ(vfs_mkdir(LK "/dst/src"), 0);
    KCHECK_EQ(vfs_mkdir(LK "/victimdir"), 0);
    put_text(LK "/victim", "untouched");
    KCHECK_EQ(vfs_symlink(LK "/victim", LK "/src/f.part"), 0);
    put_text(LK "/src/f", "the attacker's bytes");
    put_text(LK "/src/x/inside.txt", "planted");
    KCHECK_EQ(vfs_symlink(LK "/victimdir", LK "/dst/src/x"), 0);

    capture();
    cmd_recover(LK "/src " LK "/dst");
    KCHECK(said("skipped " LK "/src/x: a symbolic link has its name in the destination"));
    KCHECK(file_is(LK "/victim", "untouched"));
    KCHECK(!exists(LK "/victimdir/inside.txt"));
    KCHECK(file_is(LK "/dst/src/f", "the attacker's bytes"));
    char target[FILE_PATH_MAX];
    KCHECK(vfs_readlink(LK "/dst/src/f.part", target) >= 0 &&
           strcmp(target, LK "/victim") == 0);                  /* as in the source */
    KCHECK(strstr(said_text, "(1 folder, and all in it)") != NULL);

    /* Recover's own folder is a link: nothing copied, nothing followed. */
    KCHECK_EQ(vfs_mkdir(LK "/dst2"), 0);
    KCHECK_EQ(vfs_symlink(LK "/victimdir", LK "/dst2/.recover-staging"), 0);
    capture();
    cmd_recover(LK "/src " LK "/dst2");
    KCHECK(said("is not recover's own folder (it is a symbolic link)"));
    KCHECK(!exists(LK "/dst2/src/f"));
    struct vfs_file *dir;
    struct file_entry e;
    int entries = 0;
    if (vfs_open(LK "/victimdir", FILE_READ | FILE_DIRECTORY, &dir) == 0) {
        while (vfs_readdir(dir, &e) == 1)
            entries += strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0;
        vfs_close(dir);
    }
    KCHECK_EQ(entries, 0);

    const char *gone[] = { LK "/src/f.part", LK "/src/f", LK "/src/x/inside.txt",
                           LK "/dst/src/x", LK "/dst/src/f", LK "/dst/src/f.part",
                           LK "/dst/recover-report.txt", LK "/dst2/.recover-staging",
                           LK "/victim" };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++)
        vfs_unlink(gone[i]);
    const char *folders[] = { LK "/src/x", LK "/src", LK "/dst/src", LK "/dst", LK "/dst2",
                              LK "/victimdir", LK };
    for (size_t i = 0; i < sizeof folders / sizeof folders[0]; i++)
        vfs_rmdir(folders[i]);
}

#define CS "/tmp/ktreccs"
#define EVIL "esc\x1b]0;evil\x07.txt"

/* Onto FAT: "Notes.txt" and "notes.txt" both kept (the second as
 * "notes (2).txt"); a folder "a:b" FAT can't hold becomes "a_b" and the
 * real "a_b" after it "a_b (2)"; "backup." becomes "backup_"; a name
 * with terminal escapes is saved with '_' and shown escaped; the folder
 * after them is copied; each rename listed; a second run finds them all
 * (no flip). */
KTEST(shell_recover_onto_fat_keeps_names_that_differ_only_in_case_and_bad_names)
{
    struct block_device *disk = make_fat_disk("ktrcc", 40 * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(vfs_mkdir(CS), 0);
    put(CS "/Notes.txt", 3000, 1);
    put(CS "/notes.txt", 3000, 2);
    KCHECK_EQ(vfs_mkdir(CS "/a:b"), 0);
    put(CS "/a:b/in.txt", 100, 3);
    put(CS "/a_b", 200, 4);
    KCHECK_EQ(vfs_mkdir(CS "/backup."), 0);
    put(CS "/backup./x", 300, 5);
    put(CS "/" EVIL, 400, 6);
    KCHECK_EQ(vfs_mkdir(CS "/zz"), 0);
    put(CS "/zz/last.txt", 500, 7);

    capture();
    cmd_recover(CS " " DST);
    KCHECK(said("Complete, with names changed: 7 files copied"));
    KCHECK(strstr(said_text, "5 renamed") != NULL);
    KCHECK(strchr(said_text, '\x1b') == NULL && strchr(said_text, '\x07') == NULL);
    KCHECK(strstr(said_text, "esc\\x1b]0;evil\\x07.txt") != NULL);
    KCHECK(same(CS "/Notes.txt", DST "/ktreccs/Notes.txt"));
    KCHECK(same(CS "/notes.txt", DST "/ktreccs/notes (2).txt"));
    KCHECK(same(CS "/a:b/in.txt", DST "/ktreccs/a_b/in.txt"));
    KCHECK(same(CS "/a_b", DST "/ktreccs/a_b (2)"));
    KCHECK(same(CS "/backup./x", DST "/ktreccs/backup_/x"));
    KCHECK(same(CS "/" EVIL, DST "/ktreccs/esc_]0;evil_.txt"));
    KCHECK(same(CS "/zz/last.txt", DST "/ktreccs/zz/last.txt"));
    KCHECK(in_file(DST "/recover-report.txt", "renamed " CS "/notes.txt: now \"notes (2).txt\""));
    KCHECK(in_file(DST "/recover-report.txt", "renamed " CS "/a:b: now \"a_b\""));
    void *report;
    size_t size;
    if (vfs_read_whole(DST "/recover-report.txt", 64 * 1024, &report, &size) == 0) {
        KCHECK(memchr(report, '\x1b', size) == NULL);
        kfree(report);
    }

    /* Again: all there, the same names (never the other one in its place). */
    capture();
    cmd_recover(CS " " DST);
    KCHECK(said("0 files copied and checked (0 B), 7 already there"));
    KCHECK(same(CS "/Notes.txt", DST "/ktreccs/Notes.txt"));
    KCHECK(same(CS "/notes.txt", DST "/ktreccs/notes (2).txt"));

    const char *gone[] = { "/Notes.txt", "/notes.txt", "/a:b/in.txt", "/a_b", "/backup./x",
                           "/" EVIL, "/zz/last.txt" };
    char path[64];
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
        ksnprintf(path, sizeof path, CS "%s", gone[i]);
        vfs_unlink(path);
    }
    vfs_rmdir(CS "/a:b");
    vfs_rmdir(CS "/backup.");
    vfs_rmdir(CS "/zz");
    vfs_rmdir(CS);
    drop_disk(disk);
}

#define IN "/tmp/ktrecin"

/* DEST inside SOURCE: passed by, never copied into itself; DEST being
 * SOURCE: the copy's own folder passed by; a file copied onto itself:
 * refused. */
KTEST(shell_recover_dest_inside_source_is_passed_by)
{
    KCHECK_EQ(vfs_mkdir(IN), 0);
    KCHECK_EQ(vfs_mkdir(IN "/out"), 0);
    put(IN "/one", 1000, 1);
    capture();
    cmd_recover(IN " " IN "/out");
    KCHECK(said("passed by " IN "/out: the destination itself"));
    KCHECK(same(IN "/one", IN "/out/ktrecin/one"));
    KCHECK(!exists(IN "/out/ktrecin/out"));
    vfs_unlink(IN "/out/ktrecin/one");
    vfs_rmdir(IN "/out/ktrecin");
    vfs_rmdir(IN "/out");

    capture();
    cmd_recover(IN " " IN);
    KCHECK(said("passed by " IN "/ktrecin: the destination itself"));
    KCHECK(same(IN "/one", IN "/ktrecin/one"));
    KCHECK(!exists(IN "/ktrecin/ktrecin"));
    KCHECK(!exists(IN "/ktrecin/.recover-staging"));    /* its own folder: passed by */
    KCHECK(!exists(IN "/.recover-staging"));

    capture();
    cmd_recover(IN "/one " IN);
    KCHECK(said("would be copied onto itself"));

    vfs_unlink(IN "/ktrecin/one");
    vfs_unlink(IN "/one");
    vfs_rmdir(IN "/ktrecin");
    vfs_rmdir(IN);
}

#define VAULT "/ktrecvault"

/* A disk with two partitions: p1 FAT32 (the source), p2 an encrypted
 * volume with FAT32 inside (the destination). The encrypted volume is a
 * device of its own, with no partition parent: it still counts as the
 * disk under it. recover from p1 into it, from it onto p1, and image of
 * the disk or of p1 into it: all refused, nothing written. */
KTEST(shell_recover_and_image_refuse_an_encrypted_volume_on_the_source_disk)
{
    if (vault_present())
        KCHECK_EQ(vault_test_forget(), 0);
    vault_test_ignore_volumes(true);
    const uint64_t sectors = 96 * 2048;
    struct block_device *disk = ramdisk_create("ktrcx", sectors);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    if (disk == NULL || t == NULL) {
        kfree(t);
        vault_test_ignore_volumes(false);
        return;
    }
    disk->ejected = true;
    KCHECK_EQ(block_register(disk), 0);
    uint32_t n;
    char what[128];
    KCHECK_EQ(ptable_new(t, sectors, PT_MBR), 0);
    KCHECK_EQ(ptable_add(t, 2048, 40 * 2048, 0x0C, NULL, NULL, &n), 0);
    KCHECK_EQ(ptable_add(t, 44 * 2048, 50 * 2048, 0x83, NULL, NULL, &n), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    kfree(t);
    KCHECK_EQ(block_scan_partitions(disk), 2);
    struct block_device *p1 = block_get("ktrcxp1"), *p2 = block_get("ktrcxp2");
    KCHECK(p1 != NULL && p2 != NULL);
    struct crypt_volume *v = NULL;
    char where[FILE_PATH_MAX];
    if (p1 != NULL && p2 != NULL) {
        p1->ejected = p2->ejected = true;
        KCHECK_EQ(fat_format(p1, "KTRSRC"), 0);
        KCHECK_EQ(storage_mount_named_at("ktrcxp1", SRCVOL, where), 0);
        KCHECK_EQ(crypt_create(p2, "root", "pw", CRYPT_MIN_ITERATIONS, "ktrcv0", &v), 0);
    }
    if (v != NULL) {
        KCHECK_EQ(fat_format(crypt_device(v), "KTVAULT"), 0);
        KCHECK_EQ(storage_mount(crypt_device(v), VAULT, NULL), 0);
    }
    put(SRCVOL "/photo.jpg", 9000, 1);
    put(VAULT "/diary.txt", 900, 2);

    capture();
    cmd_recover(SRCVOL " " VAULT);
    KCHECK(said("are both on the disk ktrcx: a disk being rescued is never written"));
    KCHECK(!exists(VAULT "/ktrecsrc"));
    capture();
    cmd_recover(VAULT "/diary.txt " SRCVOL);
    KCHECK(said("are both on the disk ktrcx"));
    KCHECK(!exists(SRCVOL "/diary.txt"));
    capture();
    cmd_image("ktrcx " VAULT "/disk.img");
    KCHECK(said("the disk being copied: a disk being rescued is never written"));
    KCHECK(!exists(VAULT "/disk.img"));
    cmd_image("ktrcxp1 " VAULT "/p1.img");
    KCHECK(!exists(VAULT "/p1.img"));
    KCHECK(!exists(VAULT "/p1.img.map"));

    vfs_unlink(SRCVOL "/photo.jpg");
    vfs_unlink(VAULT "/diary.txt");
    storage_unmount(VAULT);
    vfs_rmdir(VAULT);
    if (v != NULL)
        KCHECK_EQ(crypt_close(v), 0);
    storage_unmount(SRCVOL);
    vfs_rmdir(SRCVOL);
    block_put(p1);
    block_put(p2);
    block_unregister(disk);
    ramdisk_destroy(disk);
    vault_test_ignore_volumes(false);
}
