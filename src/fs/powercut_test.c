/*
 * powercut_test.c - the power goes after every single write of a file
 * operation, on FAT32, exFAT and ext4 (G5 part 2; docs/SAFE_SAVING.md).
 *
 * safe_save_test.c cuts the programs' saves at 32 places and more around
 * the one write that matters. This harness is systematic instead: for an
 * operation it cuts the power after write request 0, 1, 2, ... of it -
 * every one, from the mount before it to the unmount after it - until a
 * run sees all its writes land. After each cut the machine "reboots": the
 * volume is unmounted (its writes going nowhere), everything the kernel
 * holds of the disk forgotten, and the disk mounted again as the cut left
 * it. Then:
 *
 *  1. the file system's own checker (test/ktest_disk.h ktest_volume_fsck:
 *     fat_check, exfat_fsck_device; ext4's journal replay and ext4_check)
 *     must find the volume clean, or repair it to clean;
 *  2. the files must say what the contract below says;
 *  3. a file the operation didn't touch (KEEP.TXT) must be whole.
 *
 * Each cut is tried twice: the writes past it DROPPED silently (the power
 * gone: the driver above can't tell) and FAILING with -EIO (a disk that
 * stops taking writes: the block layer keeps them, turns the disk
 * read-only and the file system sees errors - its error paths run).
 *
 * THE CONTRACT, per operation (docs/SAFE_SAVING.md section 1):
 *  create    FILE.DAT made and written with N (13,000 bytes), fsync'd:
 *            absent, or a prefix of N (empty included), or N whole.
 *            Never bytes that were not written.
 *  replace   NEW.TMP (N) replaces FILE.DAT (O, 9,000 bytes) - vfs_replace,
 *            "rename over an existing file": FILE.DAT is O whole or N
 *            whole; NEW.TMP absent or N.
 *  rename    A.DAT (O) renamed to B.DAT: one of them is O whole; the other
 *            absent or empty (FAT: a cut between the new entry and the
 *            old one's deletion leaves two names for one chain, which the
 *            repair cuts to one).
 *  grow      FILE.DAT (O) gets 12,000 more bytes, fsync'd: a prefix of
 *            O+X at least O long. Never bytes that were not written.
 *  delete    FILE.DAT (O) unlinked: absent or O whole.
 *  mkdir     DIR made: absent, or an empty folder.
 *  save      vfs_save_atomic(FILE.DAT, N) over O: O whole or N whole,
 *            never torn (FILE.DAT.new may be left: SAFE_SAVING.md 1).
 *  overwrite FILE.DAT (O) opened emptying (FILE_TRUNCATE) and written with
 *            N, fsync'd: O whole, empty, a prefix of N or N whole. Never
 *            O's entry over clusters already freed or holding N's bytes
 *            (audit 9, K1008: the emptied entry is written before the
 *            clusters are freed).
 *  mkdir2    DIR made where the free clusters still hold an old file's
 *            bytes laid out as folder entries: absent or an EMPTY folder,
 *            never the old bytes read as its entries (K1008: the folder's
 *            zeroed cluster reaches the disk before the entry naming it).
 * And when a run lost no write, the result must be the new state.
 *
 * Results are printed per file system, operation and mode: how many cuts,
 * and how many left the old state, the new one, or something between
 * (allowed only where the contract says so).
 */
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/storage.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "test/ktest.h"
#include "test/ktest_disk.h"

#define MOUNT          "/tmp/ktcut"
#define FAT_SECTORS    (40u * 2048)          /* FAT32 needs 65525 clusters */
#define SMALL_SECTORS  (16u * 2048)
#define OLD_SIZE       9000u
#define NEW_SIZE       13000u
#define GROW_SIZE      12000u
#define MAX_CUTS       4000u                 /* a run that never ends: a bug */
#define FILE_MAX       (1u << 20)

/* ------------------------------------------------------------- content -- */

static uint8_t *old_data, *new_data, *grown_data;    /* O, N, O+X */

static void fill(uint8_t *data, size_t size, uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < size; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        data[i] = (uint8_t)x;
    }
}

static int content_make(void)
{
    old_data = kmalloc(OLD_SIZE);
    new_data = kmalloc(NEW_SIZE);
    grown_data = kmalloc(OLD_SIZE + GROW_SIZE);
    if (old_data == NULL || new_data == NULL || grown_data == NULL)
        return -ENOMEM;
    fill(old_data, OLD_SIZE, 1);
    fill(new_data, NEW_SIZE, 2);
    memcpy(grown_data, old_data, OLD_SIZE);
    fill(grown_data + OLD_SIZE, GROW_SIZE, 3);
    return 0;
}

static void content_drop(void)
{
    kfree(old_data);
    kfree(new_data);
    kfree(grown_data);
    old_data = new_data = grown_data = NULL;
}

static int put(const char *name, const void *data, size_t size)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, MOUNT "/%s", name);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    err = n < 0 ? (int)n : (size_t)n != size ? -EIO : 0;
    if (err == 0)
        err = vfs_file_sync(f);
    vfs_close(f);
    return err;
}

/* What a file holds now. */
enum state { ABSENT, EMPTY, IS_OLD, IS_NEW, PREFIX_OF_NEW, OTHER, UNREADABLE };

static const char *state_name(enum state s)
{
    static const char *const names[] = { "absent", "empty", "the old content",
                                         "the new content", "a prefix of the new content",
                                         "other bytes", "unreadable" };
    return names[s];
}

/* FILE compared with `old` and `new` (either may be NULL). */
static enum state file_state(const char *name, const uint8_t *old, size_t old_size,
                             const uint8_t *new, size_t new_size)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, MOUNT "/%s", name);
    void *data;
    size_t size;
    int err = vfs_read_whole(path, FILE_MAX, &data, &size);
    if (err == -ENOENT)
        return ABSENT;
    if (err < 0)
        return UNREADABLE;
    enum state s = OTHER;
    if (size == 0)
        s = EMPTY;
    else if (old != NULL && size == old_size && memcmp(data, old, size) == 0)
        s = IS_OLD;
    else if (new != NULL && size == new_size && memcmp(data, new, size) == 0)
        s = IS_NEW;
    else if (new != NULL && size < new_size && memcmp(data, new, size) == 0)
        s = PREFIX_OF_NEW;
    kfree(data);
    return s;
}

/* ---------------------------------------------------------- operations -- */

/* What a cut left, as the contract sees it. */
enum outcome { OUT_OLD, OUT_NEW, OUT_BETWEEN, OUT_BROKEN };

struct op {
    const char *name;
    int (*prepare)(void);                   /* on the mounted fresh volume */
    int (*run)(void);                       /* the operation               */
    enum outcome (*judge)(char *why, size_t size);
    /* The check after a cut may find lost space only, nothing worse: an
     * operation whose order of writes is the point (K1008). */
    bool strict;
};

static int prepare_nothing(void) { return 0; }
static int prepare_old(void) { return put("FILE.DAT", old_data, OLD_SIZE); }

static int run_create(void) { return put("FILE.DAT", new_data, NEW_SIZE); }

static enum outcome judge_create(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", NULL, 0, new_data, NEW_SIZE);
    ksnprintf(why, size, "FILE.DAT is %s", state_name(s));
    return s == ABSENT ? OUT_OLD : s == IS_NEW ? OUT_NEW
         : s == EMPTY || s == PREFIX_OF_NEW ? OUT_BETWEEN : OUT_BROKEN;
}

static int prepare_replace(void)
{
    int err = put("FILE.DAT", old_data, OLD_SIZE);
    return err < 0 ? err : put("NEW.TMP", new_data, NEW_SIZE);
}

static int run_replace(void) { return vfs_replace(MOUNT "/NEW.TMP", MOUNT "/FILE.DAT"); }

static enum outcome judge_replace(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", old_data, OLD_SIZE, new_data, NEW_SIZE);
    enum state t = file_state("NEW.TMP", NULL, 0, new_data, NEW_SIZE);
    ksnprintf(why, size, "FILE.DAT is %s, NEW.TMP %s", state_name(s), state_name(t));
    if (t != ABSENT && t != IS_NEW)
        return OUT_BROKEN;
    return s == IS_OLD ? OUT_OLD : s == IS_NEW ? OUT_NEW : OUT_BROKEN;
}

static int prepare_rename(void) { return put("A.DAT", old_data, OLD_SIZE); }

static int run_rename(void)
{
    int err = vfs_rename(MOUNT "/A.DAT", MOUNT "/B.DAT");
    return err < 0 ? err : vfs_sync_path(MOUNT);
}

static enum outcome judge_rename(char *why, size_t size)
{
    enum state a = file_state("A.DAT", old_data, OLD_SIZE, NULL, 0);
    enum state b = file_state("B.DAT", old_data, OLD_SIZE, NULL, 0);
    ksnprintf(why, size, "A.DAT is %s, B.DAT %s", state_name(a), state_name(b));
    if (a == IS_OLD && b == ABSENT)
        return OUT_OLD;
    if (a == ABSENT && b == IS_OLD)
        return OUT_NEW;
    if ((a == IS_OLD && b == EMPTY) || (a == EMPTY && b == IS_OLD))
        return OUT_BETWEEN;
    return OUT_BROKEN;
}

static int run_grow(void)
{
    struct vfs_file *f;
    int err = vfs_open(MOUNT "/FILE.DAT", FILE_WRITE, &f);
    if (err < 0)
        return err;
    long n = vfs_pwrite(f, OLD_SIZE, grown_data + OLD_SIZE, GROW_SIZE);
    err = n < 0 ? (int)n : n != GROW_SIZE ? -EIO : 0;
    if (err == 0)
        err = vfs_file_sync(f);
    vfs_close(f);
    return err;
}

static enum outcome judge_grow(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", NULL, 0, grown_data, OLD_SIZE + GROW_SIZE);
    struct file_info info;
    int err = vfs_stat(MOUNT "/FILE.DAT", &info);
    ksnprintf(why, size, "FILE.DAT is %s (%lu bytes)", state_name(s),
              err == 0 ? (unsigned long)info.size : 0ul);
    if (s == IS_NEW)
        return OUT_NEW;
    if (s == PREFIX_OF_NEW && info.size == OLD_SIZE)
        return OUT_OLD;
    if (s == PREFIX_OF_NEW && info.size > OLD_SIZE)
        return OUT_BETWEEN;
    return OUT_BROKEN;
}

static int run_delete(void)
{
    int err = vfs_unlink(MOUNT "/FILE.DAT");
    return err < 0 ? err : vfs_sync_path(MOUNT);
}

static enum outcome judge_delete(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", old_data, OLD_SIZE, NULL, 0);
    ksnprintf(why, size, "FILE.DAT is %s", state_name(s));
    return s == IS_OLD ? OUT_OLD : s == ABSENT ? OUT_NEW : OUT_BROKEN;
}

static int run_mkdir(void)
{
    int err = vfs_mkdir(MOUNT "/DIR");
    return err < 0 ? err : vfs_sync_path(MOUNT);
}

static enum outcome judge_mkdir(char *why, size_t size)
{
    struct file_info info;
    int err = vfs_stat(MOUNT "/DIR", &info);
    if (err == -ENOENT) {
        ksnprintf(why, size, "DIR is absent");
        return OUT_OLD;
    }
    if (err < 0 || info.type != FILE_TYPE_DIR) {
        ksnprintf(why, size, "DIR: %s", err < 0 ? error_name(err) : "not a folder");
        return OUT_BROKEN;
    }
    struct vfs_file *dir;
    err = vfs_open(MOUNT "/DIR", FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0) {
        ksnprintf(why, size, "DIR can't be opened: %s", error_name(err));
        return OUT_BROKEN;
    }
    struct file_entry e;
    int r, others = 0;
    while ((r = vfs_readdir(dir, &e)) > 0)
        others += strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0;
    vfs_close(dir);
    ksnprintf(why, size, "DIR is a folder with %d entries (%s)", others,
              r < 0 ? error_name(r) : "listed");
    return r == 0 && others == 0 ? OUT_NEW : OUT_BROKEN;
}

static int run_overwrite(void) { return put("FILE.DAT", new_data, NEW_SIZE); }

static enum outcome judge_overwrite(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", old_data, OLD_SIZE, new_data, NEW_SIZE);
    ksnprintf(why, size, "FILE.DAT is %s", state_name(s));
    return s == IS_OLD ? OUT_OLD : s == IS_NEW ? OUT_NEW
         : s == EMPTY || s == PREFIX_OF_NEW ? OUT_BETWEEN : OUT_BROKEN;
}

/* Free clusters full of old bytes that look like folder entries: a file
 * of 64 KiB of 32-byte "STALEnnnTXT" entries naming cluster 3, written,
 * synced, deleted (its clusters free again, the bytes still there). The
 * next clusters handed out are these. */
static int prepare_stale(void)
{
    enum { STALE = 65536 };
    uint8_t *junk = kzalloc(STALE);
    if (junk == NULL)
        return -ENOMEM;
    for (unsigned i = 0; i < STALE / 32; i++) {
        uint8_t *e = junk + i * 32;
        ksnprintf((char *)e, 12, "STALE%03u", i % 1000);
        memcpy(e + 8, "TXT", 3);
        e[11] = 0x20;                   /* an archive file */
        e[26] = 3;                      /* first cluster 3 */
        e[28] = 100;                    /* 100 bytes */
    }
    int err = put("JUNK.DAT", junk, STALE);
    kfree(junk);
    if (err == 0)
        err = vfs_unlink(MOUNT "/JUNK.DAT");
    return err < 0 ? err : vfs_sync_path(MOUNT);
}

static int run_save(void) { return vfs_save_atomic(MOUNT "/FILE.DAT", new_data, NEW_SIZE, 0); }

static enum outcome judge_save(char *why, size_t size)
{
    enum state s = file_state("FILE.DAT", old_data, OLD_SIZE, new_data, NEW_SIZE);
    ksnprintf(why, size, "FILE.DAT is %s", state_name(s));
    return s == IS_OLD ? OUT_OLD : s == IS_NEW ? OUT_NEW : OUT_BROKEN;
}

static const struct op ops[] = {
    { "create",  prepare_nothing, run_create,  judge_create,  false },
    { "replace", prepare_replace, run_replace, judge_replace, false },
    { "rename",  prepare_rename,  run_rename,  judge_rename,  false },
    { "grow",    prepare_old,     run_grow,    judge_grow,    false },
    { "delete",  prepare_old,     run_delete,  judge_delete,  false },
    { "mkdir",   prepare_nothing, run_mkdir,   judge_mkdir,   false },
    { "save",    prepare_old,     run_save,    judge_save,    false },
    { "overwrite", prepare_old,   run_overwrite, judge_overwrite, true },
    { "mkdir2",  prepare_stale,   run_mkdir,   judge_mkdir,   true },
};

/* ------------------------------------------------------------ the cuts -- */

static const char keep_text[] = "a file nobody touches must survive every cut";

static bool keep_is_whole(void)
{
    void *data;
    size_t size;
    if (vfs_read_whole(MOUNT "/KEEP.TXT", FILE_MAX, &data, &size) < 0)
        return false;
    bool whole = size == sizeof keep_text && memcmp(data, keep_text, size) == 0;
    kfree(data);
    return whole;
}

/* Every cut of `op`, both modes, on the volume `v` (its known content
 * on the disk and marked). Returns at the first failed check; the
 * caller drops the volume either way. */
static void cuts(struct ktest_context *ktest_ctx, struct ktest_volume *v, const struct op *op)
{
    static const char *const mode_names[] = { "dropped", "failing" };
    const char *fs = ktest_fs_name(v->kind);
    for (int mode = POWERCUT_DROP; mode <= POWERCUT_FAIL; mode++) {
        unsigned count[4] = { 0 }, repaired = 0;
        uint64_t cut = 0;
        for (; cut < MAX_CUTS; cut++) {
            powercut_arm_writes(cut, (enum powercut_mode)mode);
            int result = ktest_volume_mount(v);
            if (result == 0)
                result = op->run();         /* may fail: the disk refused */
            ktest_volume_unmount(v);
            bool lost = powercut_dropped();
            bool clean_run = !lost && result == 0;
            if (!lost && result < 0)
                kprintf("\n    %s %s: the uncut run failed: %s", fs, op->name,
                        error_name(result));
            KCHECK(lost || result == 0);

            /* The reboot, the check and the repair. */
            KCHECK_EQ(ktest_volume_reboot(v), 0);
            struct ktest_fsck check;
            int err = ktest_volume_fsck(v, true, &check);
            if (err < 0 || check.left > 0)
                kprintf("\n    %s %s, writes %s after %lu: the check %s%s (%s)", fs, op->name,
                        mode_names[mode], (unsigned long)cut,
                        err < 0 ? "failed: " : "left problems",
                        err < 0 ? error_name(err) : "", check.what);
            KCHECK_EQ(err, 0);
            KCHECK_EQ(check.left, 0);
            if (err == 0 && op->strict && check.harmful > 0)
                kprintf("\n    %s %s, writes %s after %lu: before the repair: %s", fs, op->name,
                        mode_names[mode], (unsigned long)cut, check.what);
            KCHECK(!op->strict || check.harmful == 0);
            repaired += check.repaired;

            /* What the files say. */
            KCHECK_EQ(ktest_volume_mount(v), 0);
            char why[160];
            enum outcome o = op->judge(why, sizeof why);
            bool keep = keep_is_whole();
            KCHECK_EQ(ktest_volume_unmount(v), 0);
            if (o == OUT_BROKEN || !keep || (clean_run && o != OUT_NEW))
                kprintf("\n    %s %s, writes %s after %lu%s: %s%s", fs, op->name,
                        mode_names[mode], (unsigned long)cut, clean_run ? " (none lost)" : "",
                        why, keep ? "" : "; KEEP.TXT is damaged");
            KCHECK(o != OUT_BROKEN);
            KCHECK(keep);
            KCHECK(!clean_run || o == OUT_NEW);
            count[o]++;
            KCHECK_EQ(ktest_volume_rewind(v), 0);
            if (!lost)
                break;                      /* every write landed: done */
        }
        KCHECK(cut < MAX_CUTS);
        kprintf("\n    %s %-7s writes %s: %lu cuts: old %u, new %u, between %u; %u repaired",
                fs, op->name, mode_names[mode], (unsigned long)cut + 1, count[OUT_OLD],
                count[OUT_NEW], count[OUT_BETWEEN], repaired);
    }
}

static void cut_everywhere(struct ktest_context *ktest_ctx, enum ktest_fs kind,
                           const struct op *op)
{
    struct ktest_volume v;
    uint64_t sectors = kind == KTEST_FS_FAT32 ? FAT_SECTORS : SMALL_SECTORS;
    KCHECK_EQ(ktest_volume_make(&v, kind, "ktcut", sectors, MOUNT), 0);
    /* The known content, on the disk: where every cut starts from. */
    int err = ktest_volume_mount(&v);
    if (err == 0)
        err = put("KEEP.TXT", keep_text, sizeof keep_text);
    if (err == 0)
        err = op->prepare();
    int unmount = ktest_volume_unmount(&v);
    if (err == 0 && unmount == 0) {
        powercut_mark();
        cuts(ktest_ctx, &v, op);
    }
    /* Whatever happened: the power on, unmounted, the disk freed. */
    powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    ktest_volume_drop(&v);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(unmount, 0);
}

static void every_operation(struct ktest_context *ktest_ctx, enum ktest_fs kind)
{
    KCHECK_EQ(content_make(), 0);
    for (size_t i = 0; i < sizeof ops / sizeof ops[0] && !ktest_ctx->failed; i++)
        cut_everywhere(ktest_ctx, kind, &ops[i]);
    content_drop();
    vfs_rmdir(MOUNT);
}

KTEST(powercut_every_write_fat32)
{
    every_operation(ktest_ctx, KTEST_FS_FAT32);
}

KTEST(powercut_every_write_exfat)
{
    every_operation(ktest_ctx, KTEST_FS_EXFAT);
}

KTEST(powercut_every_write_ext4)
{
    every_operation(ktest_ctx, KTEST_FS_EXT4);
}
