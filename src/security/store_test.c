/*
 * store_test.c - the security store's G8 fixes (PLAN.md G8 items 2, 6
 * and 7; security.h):
 *
 *   - the kernel's own whole-file write survives a power cut after every
 *     single write request, on FAT32, exFAT and ext4, writes dropped and
 *     writes failing (the harness of src/net/firewall_test.c and
 *     src/fs/powercut_test.c): the file is the whole old one or the whole
 *     new one; for a first save, none, the new one, or (cut before its
 *     rename) NAME.new - a prefix of the new bytes, never anything else -
 *     left by the attach for the file's reader, which settles it (K426):
 *     whole, it becomes NAME; short, it is kept aside as
 *     NAME.unfinished-N and NAME stays missing;
 *   - what an attach does with a leftover NAME.new (left for its reader
 *     when NAME is missing, deleted when it is there), and the verdict;
 *   - a damaged file kept aside as NAME.damaged-N, never written over;
 *   - the guard against every spelling of a path into the store: 8.3
 *     short names and any case on FAT, "..", a trailing slash, a rename
 *     into it and out of it, a folder made in it, and a mount or bind
 *     over it or over the folder that holds it;
 *   - the budget for SECURITY_APP_CHECK and SECURITY_CHECK_EXEC.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define CUT_MOUNT      "/tmp/ktstorecut"
#define CUT_FILE       CUT_MOUNT "/ktfile"
#define FAT_SECTORS    (40u * 2048)           /* FAT32 needs 65525 clusters */
#define SMALL_SECTORS  (16u * 2048)
#define MAX_CUTS       2000u                  /* a save that never ends: a bug */

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static int put(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

/* Is `path` exactly `want` (size bytes)? */
static bool holds(const char *path, const void *want, size_t size)
{
    void *data;
    size_t got;
    if (vfs_read_whole(path, 1u << 20, &data, &got) < 0)
        return false;
    bool same = got == size && memcmp(data, want, size) == 0;
    kfree(data);
    return same;
}

/* ------------------------------------------------- power cuts (item 2) -- */

static uint8_t old_bytes[3000], new_bytes[7000];

static void fill(uint8_t *p, size_t n, uint8_t seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(seed + i * 7 + (i >> 9));
}

/*
 * After the attach's tidy and the reader's verdict (K426): 0 the old
 * file, 1 the new one, 2 none, 3 none, with a proper prefix of the new
 * one kept aside as NAME.unfinished-1 (a first save cut before its
 * rename, judged short by its reader: never made NAME), -1 anything else
 * (printed). The reader here knows the new bytes; a real one judges by
 * the file's format (the accounts: it parses and ends with its end line).
 */
static int judge(bool first_save, const char *when)
{
    unsigned left = 0, removed = 0;
    int tidy = security_store_test_tidy(CUT_MOUNT, &left, &removed);
    if (tidy < 0)
        kprintf("\n      %s: the tidy failed: %s", when, error_name(tidy));
    void *data = NULL;
    size_t size = 0;
    bool lone = false;
    if (exists(CUT_FILE ".new")) {
        if (exists(CUT_FILE) || !first_save) {
            kprintf("\n      %s: NAME.new is left after the tidy, beside NAME", when);
            return -1;
        }
        /* Left for its reader: a prefix of the new bytes, or all of them. */
        lone = true;
        int err = vfs_read_whole(CUT_FILE ".new", 1u << 20, &data, &size);
        bool prefix = err == 0 && size <= sizeof new_bytes && memcmp(data, new_bytes, size) == 0;
        kfree(data);
        data = NULL;
        if (!prefix) {
            kprintf("\n      %s: the lone NAME.new is not a prefix of the new file (%s, %lu "
                    "bytes)", when, error_name(err), (unsigned long)size);
            return -1;
        }
        unsigned number = 0;
        int settled = security_store_test_settle(CUT_FILE, size == sizeof new_bytes, &number);
        if (settled != 1 || exists(CUT_FILE ".new")) {
            kprintf("\n      %s: the verdict was not taken (%d)", when, settled);
            return -1;
        }
        if (size < sizeof new_bytes &&
            (number != 1 || !exists(CUT_FILE ".unfinished-1") || exists(CUT_FILE))) {
            kprintf("\n      %s: a short NAME.new was not kept aside (%u)", when, number);
            return -1;
        }
    }
    int err = vfs_read_whole(CUT_FILE, 1u << 20, &data, &size);
    int state = -1;
    if (err == -ENOENT && first_save)
        state = lone ? 3 : 2;
    else if (err == 0 && !first_save && size == sizeof old_bytes &&
             memcmp(data, old_bytes, size) == 0)
        state = 0;
    else if (err == 0 && size == sizeof new_bytes && memcmp(data, new_bytes, size) == 0)
        state = 1;
    if (state < 0)
        kprintf("\n      %s: read %s, %lu bytes (left %u, removed %u)", when,
                error_name(err), (unsigned long)size, left, removed);
    kfree(data);
    return state;
}

static void cuts(struct ktest_context *ktest_ctx, struct ktest_volume *v, bool first_save)
{
    static const char *const mode_names[] = { "dropped", "failing" };
    const char *fs = ktest_fs_name(v->kind);
    for (int mode = POWERCUT_DROP; mode <= POWERCUT_FAIL; mode++) {
        unsigned seen[4] = { 0 };
        uint64_t cut = 0;
        for (; cut < MAX_CUTS; cut++) {
            char when[96];
            ksnprintf(when, sizeof when, "%s, %s save, writes %s after %lu", fs,
                      first_save ? "first" : "a", mode_names[mode], (unsigned long)cut);
            powercut_arm_writes(cut, (enum powercut_mode)mode);
            int result = ktest_volume_mount(v);
            if (result == 0)
                result = security_store_test_write(CUT_FILE, new_bytes, sizeof new_bytes);
            bool lost = powercut_dropped();
            ktest_volume_unmount(v);
            lost |= powercut_dropped();
            if (!lost && result < 0)
                kprintf("\n      %s: the uncut save failed: %s", when, error_name(result));
            KCHECK(lost || result == 0);

            KCHECK_EQ(ktest_volume_reboot(v), 0);
            struct ktest_fsck check;
            int err = ktest_volume_fsck(v, true, &check);
            if (err < 0 || check.left > 0)
                kprintf("\n      %s: the check %s (%s)", when,
                        err < 0 ? error_name(err) : "left problems", check.what);
            KCHECK_EQ(err, 0);
            KCHECK_EQ(check.left, 0);
            KCHECK_EQ(ktest_volume_mount(v), 0);
            int state = judge(first_save, when);
            KCHECK_EQ(ktest_volume_unmount(v), 0);
            KCHECK(state >= 0);
            if (!lost && state != 1)
                kprintf("\n      %s: nothing lost, but the file isn't the new one", when);
            KCHECK(lost || state == 1);
            if (state >= 0)
                seen[state]++;
            KCHECK_EQ(ktest_volume_rewind(v), 0);
            if (!lost || ktest_ctx->failed)
                break;
        }
        KCHECK(cut < MAX_CUTS);
        kprintf("\n      %s %s save, writes %s: %lu cuts: old %u, new %u, none %u, "
                "short kept aside %u",
                fs, first_save ? "first" : "a", mode_names[mode], (unsigned long)cut + 1,
                seen[0], seen[1], seen[2], seen[3]);
    }
}

static void power_cuts(struct ktest_context *ktest_ctx, enum ktest_fs kind)
{
    fill(old_bytes, sizeof old_bytes, 1);
    fill(new_bytes, sizeof new_bytes, 2);
    bool set_up = true;
    for (int first_save = 0; first_save <= 1 && set_up && !ktest_ctx->failed; first_save++) {
        struct ktest_volume v;
        uint64_t sectors = kind == KTEST_FS_FAT32 ? FAT_SECTORS : SMALL_SECTORS;
        int err = ktest_volume_make(&v, kind, "ktstcut", sectors, CUT_MOUNT);
        KCHECK_EQ(err, 0);
        if (err < 0)
            break;
        err = ktest_volume_mount(&v);
        if (err == 0 && !first_save)
            err = security_store_test_write(CUT_FILE, old_bytes, sizeof old_bytes);
        int unmount = ktest_volume_unmount(&v);
        if (err == 0 && unmount == 0) {
            powercut_mark();
            cuts(ktest_ctx, &v, first_save);
        }
        powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
        ktest_volume_drop(&v);
        if (err != 0 || unmount != 0) {
            kprintf("\n      %s: setting up: %s, %s", ktest_fs_name(kind), error_name(err),
                    error_name(unmount));
            set_up = false;
        }
    }
    vfs_rmdir(CUT_MOUNT);
    KCHECK(set_up);
}

KTEST(security_store_write_survives_power_cuts_fat32) { power_cuts(ktest_ctx, KTEST_FS_FAT32); }
KTEST(security_store_write_survives_power_cuts_exfat) { power_cuts(ktest_ctx, KTEST_FS_EXFAT); }
KTEST(security_store_write_survives_power_cuts_ext4)  { power_cuts(ktest_ctx, KTEST_FS_EXT4); }

/* ------------------------------------- leftovers, kept aside (1 and 2) -- */

#define RAM_TOP     "/tmp/ktstoreram"
#define RAM_FOLDER  RAM_TOP "/Kovalen/System"

struct saved_store {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
};

static void save_store(struct saved_store *s)
{
    security_store_test_get(&s->fs, s->mount, s->folder);
}

static void restore_store(const struct saved_store *s)
{
    if (s->fs != NULL)
        security_store_attach(s->fs, s->mount, s->folder);
    else
        security_store_detach();
}

/* A RAM file system at RAM_TOP with an empty Kovalen/System. */
static bool ram_store(void)
{
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (fs == NULL)
        return false;
    vfs_unmount(RAM_TOP);               /* (an earlier run that failed) */
    vfs_mkdir(RAM_TOP);
    if (vfs_mount(RAM_TOP, fs) < 0)
        return false;
    return vfs_mkdir(RAM_TOP "/Kovalen") == 0 && vfs_mkdir(RAM_FOLDER) == 0 &&
           vfs_chmod(RAM_FOLDER, 0700) == 0;
}

static void ram_store_gone(void)
{
    vfs_unmount(RAM_TOP);
    vfs_rmdir(RAM_TOP);
}

KTEST(security_store_attach_finishes_or_undoes_a_cut_save)
{
    KCHECK(ram_store());
    /* NAME and NAME.new: the save never reached its replace - NAME is
     * whole, NAME.new goes. NAME.new alone: left for its reader (K426). */
    KCHECK_EQ(put(RAM_FOLDER "/both", "whole", 5), 0);
    KCHECK_EQ(put(RAM_FOLDER "/both.new", "half", 4), 0);
    KCHECK_EQ(put(RAM_FOLDER "/alone.new", "only copy", 9), 0);
    KCHECK_EQ(put(RAM_FOLDER "/short.new", "cut sh", 6), 0);
    KCHECK_EQ(put(RAM_FOLDER "/.new", "x", 1), 0);           /* (no NAME: left) */
    unsigned left = 0, removed = 0;
    KCHECK_EQ(security_store_test_tidy(RAM_FOLDER, &left, &removed), 0);
    KCHECK_EQ(left, 2u);                 /* (".new" names no file: not counted) */
    KCHECK_EQ(removed, 1u);
    KCHECK(holds(RAM_FOLDER "/both", "whole", 5));
    KCHECK(!exists(RAM_FOLDER "/both.new"));
    KCHECK(!exists(RAM_FOLDER "/alone"));
    KCHECK(holds(RAM_FOLDER "/alone.new", "only copy", 9));
    KCHECK(exists(RAM_FOLDER "/.new"));
    /* Again: nothing more to do. */
    KCHECK_EQ(security_store_test_tidy(RAM_FOLDER, &left, &removed), 0);
    KCHECK_EQ(removed, 0u);
    /* The reader's verdict: whole - it is the file; not - kept aside as
     * NAME.unfinished-N, and there is no file, as before that save. */
    unsigned number = 99;
    KCHECK_EQ(security_store_test_settle(RAM_FOLDER "/alone", true, &number), 1);
    KCHECK(holds(RAM_FOLDER "/alone", "only copy", 9));
    KCHECK(!exists(RAM_FOLDER "/alone.new"));
    KCHECK_EQ(security_store_test_settle(RAM_FOLDER "/short", false, &number), 1);
    KCHECK_EQ(number, 1u);
    KCHECK(!exists(RAM_FOLDER "/short"));
    KCHECK(!exists(RAM_FOLDER "/short.new"));
    KCHECK(holds(RAM_FOLDER "/short.unfinished-1", "cut sh", 6));
    /* A second one goes to the next number, never over the first. */
    KCHECK_EQ(put(RAM_FOLDER "/short.new", "cut 2", 5), 0);
    KCHECK_EQ(security_store_test_settle(RAM_FOLDER "/short", false, &number), 1);
    KCHECK_EQ(number, 2u);
    KCHECK(holds(RAM_FOLDER "/short.unfinished-1", "cut sh", 6));
    /* Nothing unfinished: NAME is the file, whatever the verdict (a
     * damaged NAME is its reader's to keep aside), or nothing at all. */
    KCHECK_EQ(put(RAM_FOLDER "/both.new", "half", 4), 0);
    KCHECK_EQ(security_store_test_settle(RAM_FOLDER "/both", false, &number), 0);
    KCHECK(holds(RAM_FOLDER "/both", "whole", 5));
    KCHECK(exists(RAM_FOLDER "/both.new"));
    KCHECK_EQ(security_store_test_settle(RAM_FOLDER "/nothing", false, &number), 0);

    /* Through the attach itself, with the store's readers after it: a
     * lone NAME.new is read in NAME's place, and settled by its reader. */
    struct saved_store saved;
    save_store(&saved);
    KCHECK_EQ(put(RAM_FOLDER "/attach.new", "left at attach", 14), 0);
    struct filesystem *fs = vfs_mounted_at(RAM_TOP);
    KCHECK(fs != NULL);
    if (fs != NULL) {
        security_store_attach(fs, RAM_TOP, "Kovalen/System");
        KCHECK(!exists(RAM_FOLDER "/attach"));
        void *data = NULL;
        size_t size = 0;
        KCHECK_EQ(security_store_read("attach", 100, &data, &size), 0);
        KCHECK(size == 14 && data != NULL && memcmp(data, "left at attach", 14) == 0);
        kfree(data);
        KCHECK_EQ(security_store_settle("attach", true, &number), 1);
        KCHECK(holds(RAM_FOLDER "/attach", "left at attach", 14));
        KCHECK(!exists(RAM_FOLDER "/attach.new"));
        /* The kernel's write leaves no NAME.new behind. */
        KCHECK_EQ(security_store_replace("ktw", "one", 3), 0);
        KCHECK_EQ(security_store_replace("ktw", "two!", 4), 0);
        KCHECK(holds(RAM_FOLDER "/ktw", "two!", 4));
        KCHECK(!exists(RAM_FOLDER "/ktw.new"));
        restore_store(&saved);
    }
    ram_store_gone();
}

/* K500: the execution policy's own verdict on a lone exec-policy.new.
 * A prefix cut between two lines parses, so "it parses" is not "whole":
 * only a file ending with the end line is promoted; a cut one is kept
 * aside and trusts nothing. A file saved before K500 (no end line) is
 * still read when it is `exec-policy` itself. Every result is taken
 * first and checked after the real store and policy are back. */
KTEST(security_policy_promotes_only_a_whole_first_save)
{
    KCHECK(ram_store());
    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = vfs_mounted_at(RAM_TOP);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        ram_store_gone();
        return;
    }
    static const char head[] = "# Kovalen execution control\n";
    static const char one[] = "allow\t-\t0\t/tmp/ktpolicy-a\n";
    static const char two[] = "allow\t-\t0\t/tmp/ktpolicy-b\n";
    static const char end[] = "# end of the execution policy\n";
    static char text[512];
    exec_policy_test_reset();
    security_store_attach(fs, RAM_TOP, "Kovalen/System");

    /* Cut between its two lines: it parses, but has no end line. */
    ksnprintf(text, sizeof text, "%s%s", head, one);
    int wrote_cut = security_store_test_write(RAM_FOLDER "/exec-policy.new", text, strlen(text));
    exec_policy_load_store();
    size_t cut_places = exec_policy_places(NULL, 0);
    bool cut_aside = holds(RAM_FOLDER "/exec-policy.unfinished-1", text, strlen(text));
    bool cut_gone = !exists(RAM_FOLDER "/exec-policy") && !exists(RAM_FOLDER "/exec-policy.new");

    /* Whole, with its end line: it becomes the file. */
    ksnprintf(text, sizeof text, "%s%s%s%s", head, one, two, end);
    int wrote_whole = security_store_test_write(RAM_FOLDER "/exec-policy.new", text,
                                                strlen(text));
    exec_policy_load_store();
    size_t whole_places = exec_policy_places(NULL, 0);
    bool whole_kept = holds(RAM_FOLDER "/exec-policy", text, strlen(text)) &&
                      !exists(RAM_FOLDER "/exec-policy.new") &&
                      !exists(RAM_FOLDER "/exec-policy.unfinished-2");

    /* The file itself saved before K500 (no end line): read as before. */
    exec_policy_test_reset();
    ksnprintf(text, sizeof text, "%s%s", head, one);
    int wrote_old = security_store_test_write(RAM_FOLDER "/exec-policy", text, strlen(text));
    exec_policy_load_store();
    size_t old_places = exec_policy_places(NULL, 0);

    /* A save writes the end line last. */
    exec_policy_test_reset();
    int allowed = exec_policy_allow(RAM_TOP "/Kovalen", 0);
    void *data = NULL;
    size_t size = 0;
    int read = security_store_read("exec-policy", 8192, &data, &size);
    bool saved_end = read == 0 && size >= sizeof end - 1 &&
                     memcmp((char *)data + size - (sizeof end - 1), end, sizeof end - 1) == 0;
    kfree(data);
    int disallowed = exec_policy_disallow(RAM_TOP "/Kovalen");

    exec_policy_test_reset();           /* (the real store's policy is read again) */
    restore_store(&saved);
    ram_store_gone();
    KCHECK_EQ(wrote_cut, 0);
    KCHECK_EQ(cut_places, 0u);
    KCHECK(cut_aside);
    KCHECK(cut_gone);
    KCHECK_EQ(wrote_whole, 0);
    KCHECK_EQ(whole_places, 2u);
    KCHECK(whole_kept);
    KCHECK_EQ(wrote_old, 0);
    KCHECK_EQ(old_places, 1u);
    KCHECK_EQ(allowed, 0);
    KCHECK_EQ(read, 0);
    KCHECK(saved_end);
    KCHECK_EQ(disallowed, 0);
}

/* K432: every store path through path_join - a name or a store folder
 * too long for FILE_PATH_MAX is refused (-ENAMETOOLONG, or no store at
 * all), never cut short into the path of another file. The results are
 * taken first and checked after the store is put back (a KCHECK returns). */
KTEST(security_store_refuses_paths_too_long_never_cuts_them)
{
    KCHECK(ram_store());
    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = vfs_mounted_at(RAM_TOP);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        ram_store_gone();
        return;
    }
    static char long_name[241], long_folder[251];
    memset(long_name, 'n', sizeof long_name - 1);
    memset(long_folder, 'f', sizeof long_folder - 1);
    char path[FILE_PATH_MAX];
    void *data = NULL;
    size_t size = 0;

    /* A name too long in a store that fits. */
    security_store_attach(fs, RAM_TOP, "Kovalen/System");
    bool attached = security_store_path(path);
    int read_long = security_store_read(long_name, 64, &data, &size);
    int replace_long = security_store_replace(long_name, "x", 1);
    int kernel_long = security_store_write_kernel(SECURITY_REQUEST_REPLACE, long_name, "x", 1);
    bool aside_long = security_store_has_aside(long_name);

    /* A store folder too long: not attached, so no store path at all. */
    security_store_attach(fs, RAM_TOP, long_folder);
    bool long_store = security_store_path(path);
    int read_none = security_store_read("anything", 64, &data, &size);
    restore_store(&saved);
    ram_store_gone();

    KCHECK(attached);
    KCHECK_EQ(read_long, -ENAMETOOLONG);
    KCHECK_EQ(replace_long, -ENAMETOOLONG);
    KCHECK_EQ(kernel_long, -ENAMETOOLONG);
    KCHECK(!aside_long);
    KCHECK(!long_store);
    KCHECK_EQ(read_none, -ENOENT);
}

KTEST(security_store_keeps_a_damaged_file_aside)
{
    KCHECK(ram_store());
    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = vfs_mounted_at(RAM_TOP);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        ram_store_gone();
        return;
    }
    security_store_attach(fs, RAM_TOP, "Kovalen/System");
    unsigned n = 0;
    KCHECK_EQ(security_store_set_aside("ktacc", &n), -ENOENT);
    KCHECK(!security_store_has_aside("ktacc"));
    KCHECK_EQ(security_store_replace("ktacc", "damaged 1", 9), 0);
    KCHECK_EQ(security_store_set_aside("ktacc", &n), 0);
    KCHECK_EQ(n, 1u);
    KCHECK(!exists(RAM_FOLDER "/ktacc"));
    KCHECK(holds(RAM_FOLDER "/ktacc.damaged-1", "damaged 1", 9));
    KCHECK(security_store_has_aside("ktacc"));
    /* The next one gets the next number; the first is never written over. */
    KCHECK_EQ(security_store_replace("ktacc", "damaged 2", 9), 0);
    KCHECK_EQ(security_store_set_aside("ktacc", &n), 0);
    KCHECK_EQ(n, 2u);
    KCHECK(holds(RAM_FOLDER "/ktacc.damaged-1", "damaged 1", 9));
    KCHECK(holds(RAM_FOLDER "/ktacc.damaged-2", "damaged 2", 9));
    /* Only NAME.new (what the readers took): that one goes aside. */
    /* (Root's programs can't put a file there: the kernel's own write.) */
    KCHECK_EQ(put(RAM_FOLDER "/ktacc.new", "damaged 3", 9), -EPERM);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, "ktacc.new", "damaged 3", 9),
              0);
    KCHECK_EQ(security_store_set_aside("ktacc", &n), 0);
    KCHECK_EQ(n, 3u);
    KCHECK(!exists(RAM_FOLDER "/ktacc.new"));
    /* Every place taken: -ENOSPC, and the file stays where it is. */
    for (unsigned i = 4; i <= SECURITY_STORE_ASIDE_MAX; i++) {
        char name[32];
        ksnprintf(name, sizeof name, "ktacc.damaged-%u", i);
        KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, name, "x", 1), 0);
    }
    KCHECK_EQ(security_store_replace("ktacc", "damaged 17", 10), 0);
    KCHECK_EQ(security_store_set_aside("ktacc", &n), -ENOSPC);
    KCHECK(holds(RAM_FOLDER "/ktacc", "damaged 17", 10));
    /* Root's programs can't touch the copies (they are in the store). */
    KCHECK_EQ(vfs_unlink(RAM_FOLDER "/ktacc.damaged-1"), -EPERM);

    /* A read that fails (the fault injection the accounts' tests use). */
    void *data;
    size_t size;
    security_store_test_fail_reads("ktacc", -EIO, 2);
    KCHECK_EQ(security_store_read("ktacc", 64, &data, &size), -EIO);
    KCHECK_EQ(security_store_read("ktacc", 64, &data, &size), -EIO);
    KCHECK_EQ(security_store_read("ktacc", 64, &data, &size), 0);
    kfree(data);
    security_store_test_fail_reads(NULL, 0, 0);
    restore_store(&saved);
    ram_store_gone();
}

/* ---------------------------------------- every spelling (item 7 part) -- */

#define SP_TOP      "/tmp/ktstorefat"
/* Long names, so that each part has an 8.3 alias of its own. */
#define SP_FOLDER   "KovalenStore/SystemFolder"

KTEST(security_store_guard_sees_every_spelling)
{
    struct saved_store saved;
    save_store(&saved);
    struct block_device *disk = ramdisk_create("ktstsp", FAT_SECTORS);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(fat_format(disk, "KTSTSP"), 0);
    vfs_mkdir(SP_TOP);
    KCHECK_EQ(storage_mount(disk, SP_TOP, NULL), 0);
    KCHECK_EQ(vfs_mkdir(SP_TOP "/KovalenStore"), 0);
    KCHECK_EQ(vfs_mkdir(SP_TOP "/" SP_FOLDER), 0);
    KCHECK_EQ(vfs_mkdir(SP_TOP "/Elsewhere"), 0);
    KCHECK_EQ(put(SP_TOP "/Elsewhere/plant", "fake accounts", 13), 0);
    struct filesystem *fs = vfs_mounted_at(SP_TOP);
    KCHECK(fs != NULL);
    if (fs != NULL) {
        security_store_attach(fs, SP_TOP, SP_FOLDER);
        KCHECK_EQ(security_store_replace("accounts", "real", 4), 0);
        struct vfs_file *f;
        /* Every spelling of the file, opened for writing as root. */
        static const char *const spellings[] = {
            SP_TOP "/KovalenStore/SystemFolder/accounts",
            SP_TOP "/kovalenstore/systemfolder/ACCOUNTS",
            SP_TOP "/KOVALE~1/SYSTEM~1/accounts",          /* 8.3 aliases */
            SP_TOP "/kovale~1/system~1/accounts",
            SP_TOP "/Elsewhere/../KovalenStore/SystemFolder/accounts",
            SP_TOP "/KovalenStore/./SystemFolder/accounts",
            SP_TOP "//KovalenStore//SystemFolder//accounts",
            SP_TOP "/KovalenStore/SystemFolder/new-file",
        };
        for (size_t i = 0; i < sizeof spellings / sizeof spellings[0]; i++) {
            int err = vfs_open(spellings[i], FILE_WRITE | FILE_CREATE, &f);
            if (err == 0)
                vfs_close(f);
            if (err != -EPERM)
                kprintf("\n      %s: %s", spellings[i], error_name(err));
            KCHECK_EQ(err, -EPERM);
            if (strstr(spellings[i], "new-file") == NULL)   /* (only what is there) */
                KCHECK_EQ(vfs_unlink(spellings[i]), -EPERM);
        }
        /* The folder itself, with a trailing slash, by its alias. */
        KCHECK_EQ(vfs_rmdir(SP_TOP "/KovalenStore/SystemFolder/"), -EPERM);
        KCHECK_EQ(vfs_rmdir(SP_TOP "/KOVALE~1/SYSTEM~1"), -EPERM);
        KCHECK_EQ(vfs_mkdir(SP_TOP "/kovale~1/system~1/sub"), -EPERM);
        /* A rename into it (a planted file), out of it, and of the folder
         * or the one holding it. */
        KCHECK_EQ(vfs_rename(SP_TOP "/Elsewhere/plant", SP_TOP "/KOVALE~1/SYSTEM~1/accounts"),
                  -EPERM);
        KCHECK_EQ(vfs_rename(SP_TOP "/Elsewhere/plant", SP_TOP "/kovalenstore/systemfolder/x"),
                  -EPERM);
        KCHECK_EQ(vfs_rename(SP_TOP "/KovalenStore/SystemFolder/accounts",
                             SP_TOP "/Elsewhere/taken"), -EPERM);
        KCHECK_EQ(vfs_rename(SP_TOP "/KOVALE~1/SYSTEM~1", SP_TOP "/Elsewhere/moved"), -EPERM);
        KCHECK_EQ(vfs_rename(SP_TOP "/kovalenstore", SP_TOP "/Moved"), -EPERM);
        KCHECK_EQ(vfs_rename(SP_TOP "/Elsewhere", SP_TOP "/KovalenStore"), -EPERM);
        /* Nobody can mark a folder of theirs as a store either. */
        KCHECK_EQ(vfs_open(SP_TOP "/Elsewhere/" SECURITY_STORE_MARKER,
                           FILE_WRITE | FILE_CREATE, &f), -EPERM);
        /* A mount or bind over the store, a folder in it, or the folder
         * that holds it, by any spelling (G8: it would hide the store). */
        KCHECK_EQ(vfs_bind(SP_TOP "/KovalenStore/SystemFolder", SP_TOP "/Elsewhere"), -EPERM);
        KCHECK_EQ(vfs_bind(SP_TOP "/KOVALE~1/SYSTEM~1/", SP_TOP "/Elsewhere"), -EPERM);
        KCHECK_EQ(vfs_bind(SP_TOP "/kovalenstore", SP_TOP "/Elsewhere"), -EPERM);
        KCHECK_EQ(vfs_bind(SP_TOP "/Elsewhere/../KovalenStore", SP_TOP "/Elsewhere"), -EPERM);
        struct filesystem *ram = ramfs_create(UID_ROOT, GID_ROOT, 0755);
        KCHECK(ram != NULL);
        if (ram != NULL) {
            int err = vfs_mount(SP_TOP "/KOVALE~1", ram);
            KCHECK_EQ(err, -EPERM);
            if (err == 0)
                vfs_unmount(SP_TOP "/KOVALE~1");
            /* (Not mounted: the RAM file system is freed by a mount of
             * it elsewhere and its unmount.) */
            vfs_mkdir("/tmp/ktstoreram2");
            if (vfs_mount("/tmp/ktstoreram2", ram) == 0)
                vfs_unmount("/tmp/ktstoreram2");
            vfs_rmdir("/tmp/ktstoreram2");
        }
        /* The store is still exactly what the service wrote; a folder
         * outside it is not guarded. */
        KCHECK(holds(SP_TOP "/" SP_FOLDER "/accounts", "real", 4));
        KCHECK_EQ(vfs_bind(SP_TOP "/Elsewhere", "/tmp"), 0);
        KCHECK_EQ(vfs_unmount(SP_TOP "/Elsewhere"), 0);
        restore_store(&saved);
    }
    /* Clean up as the writer would: the store isn't ours any more. */
    vfs_unlink(SP_TOP "/" SP_FOLDER "/accounts");
    vfs_unlink(SP_TOP "/" SP_FOLDER "/" SECURITY_STORE_MARKER);
    KCHECK_EQ(storage_unmount(SP_TOP), 0);
    vfs_rmdir(SP_TOP);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* ------------------------------------------------ the budget (item 6) -- */

KTEST(security_app_checks_are_budgeted_per_account)
{
    security_check_budget_test_reset();
    /* Root: never limited. */
    for (int i = 0; i < 100; i++)
        KCHECK_EQ(security_check_budget(UID_ROOT, SECURITY_BUDGET_APP_CHECK), 0);
    /* An account: its burst, then -EAGAIN at once. */
    int allowed = 0;
    for (int i = 0; i < 20; i++)
        allowed += security_check_budget(1000, SECURITY_BUDGET_APP_CHECK) == 0;
    KCHECK_EQ(allowed, 4);
    /* Another account has its own; the other kind is apart. */
    KCHECK_EQ(security_check_budget(1001, SECURITY_BUDGET_APP_CHECK), 0);
    KCHECK_EQ(security_check_budget(1000, SECURITY_BUDGET_CHECK_EXEC), 0);
    allowed = 0;
    for (int i = 0; i < 100; i++)
        allowed += security_check_budget(1002, SECURITY_BUDGET_CHECK_EXEC) == 0;
    KCHECK(allowed >= 32 && allowed <= 34);     /* (a token may come back meanwhile) */
    /* A token comes back after its time. */
    thread_sleep_ms(2100);
    KCHECK_EQ(security_check_budget(1000, SECURITY_BUDGET_APP_CHECK), 0);
    KCHECK_EQ(security_check_budget(1000, SECURITY_BUDGET_APP_CHECK), -EAGAIN);
    /* A flood of accounts can't give 1000 a fresh burst: its record is
     * not taken while it is not full again. */
    for (uint32_t uid = 2000; uid < 2100; uid++)
        security_check_budget(uid, SECURITY_BUDGET_APP_CHECK);
    KCHECK_EQ(security_check_budget(1000, SECURITY_BUDGET_APP_CHECK), -EAGAIN);
    KCHECK_EQ(security_check_budget(1000, 7), -EINVAL);
    security_check_budget_test_reset();
}
