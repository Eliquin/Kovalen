/*
 * times_test.c - settable file times (SYS_FILE_TIMES, K236; abi/file.h,
 * FILE TIMES; fs/vfs.c vfs_get_times / vfs_set_times).
 *
 * What is checked:
 *   - on each writable file system (the RAM file system, ext4, FAT32,
 *     exFAT): explicit times set by path and by handle read back as the
 *     format keeps them (nanoseconds on RAM and ext4, rounded on FAT and
 *     exFAT), FILE_TIME_OMIT leaves a time, FILE_TIME_NOW is the clock's,
 *     and on disk volumes the times survive an unmount and a clean check
 *     by the file system's own checker;
 *   - the values: a nanosecond count of 1e9 or more, a time FAT/exFAT
 *     can't hold (before 1980, after 2107), and nonzero `changed`,
 *     `created`, `kept` or `reserved` are -EINVAL, nothing changed;
 *   - who: the owner and root set any times; someone who may only write
 *     the file may set "now" (and not an explicit time: -EPERM); someone
 *     who may not write it neither (-EACCES / -EPERM); by handle only
 *     through one opened to write (-EBADF), as the system call needs a
 *     handle with the right to write;
 *   - ext4's append-only files take "now" and no explicit time (-EPERM);
 *   - links: FILE_TIMES_NOFOLLOW on a link refuses to set (-ELOOP) and
 *     reads the link itself; without it the target is set;
 *   - refusals: a read-only file system (the boot image at /bin, -EROFS),
 *     one that keeps no times (/dev, -ENOSYS), a path through a device
 *     (-ENOTDIR, as through a file), the security store
 *     (-EPERM, root included), and reads never move the access time.
 *
 * The tests run as root (a kernel thread); the parts that act as someone
 * else switch with cred_set_current() in a helper (AS), as link_test.c.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "fs/ext4.h"
#include "proc/cred.h"
#include "security/security.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/time.h"

#define T       "/tmp/kttimes"
#define VOL     "/tmp/kttimes-vol"
#define VOL_MIB 64u

#define AS(as, part) do {                                                    \
        struct cred as_old_ = cred_set_current(as);                          \
        part(ktest_ctx);                                                     \
        cred_set_current(as_old_);                                           \
    } while (0)

/* An account that exists (vfs_chown wants one), and someone else. */
#define CRED_OWNER ((struct cred){ UID_USER, GID_USERS, 0 })
#define CRED_OTHER ((struct cred){ 1234, 1234, 0 })

/* 2001-09-09 01:46:40 UTC and 2020-02-02 20:20:20 UTC: inside every
 * format's range, an odd second in the second one. */
#define TIME_A  1000000000ll
#define TIME_M  1580674821ll

/* T made empty: what a failed run before left goes first. */
static void fresh(struct ktest_context *ktest_ctx)
{
    struct file_info info;
    if (vfs_stat(T, &info) == 0)
        KCHECK_EQ(tree_delete(T, NULL), 0);
    KCHECK_EQ(vfs_mkdir(T), 0);
}

static int put(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

static struct file_times want(int64_t accessed, uint32_t accessed_ns, int64_t modified,
                              uint32_t modified_ns)
{
    struct file_times t;
    memset(&t, 0, sizeof t);
    t.accessed = accessed;
    t.accessed_ns = accessed_ns;
    t.modified = modified;
    t.modified_ns = modified_ns;
    return t;
}

static int set(const char *path, int64_t a, uint32_t a_ns, int64_t m, uint32_t m_ns)
{
    struct file_times t = want(a, a_ns, m, m_ns);
    return vfs_set_times(path, true, &t);
}

static int64_t clock_seconds(void)
{
    int64_t now = 0;
    return time_now(&now) ? now : 0;
}

/* ------------------------------------------------- each file system -- */

/* How finely `kind` keeps the access and modification times (seconds
 * rounded down to a multiple, and whether the nanoseconds stay). */
struct grain {
    int64_t  accessed_step, modified_step;  /* 1, 2 or 86400 */
    uint32_t accessed_ns_step, modified_ns_step; /* 1 = kept, 0 = dropped, else 10 ms */
    uint32_t kept;
    bool     changed_kept;
};

static int64_t down(int64_t seconds, int64_t step)
{
    return seconds - seconds % step;
}

static uint32_t ns_kept(uint32_t ns, uint32_t step)
{
    return step == 0 ? 0 : ns - ns % step;
}

/* A modification time as kept: exFAT's 10 ms field holds the odd second,
 * so whole seconds stay; FAT rounds down to 2 s. */
static int64_t modified_kept(const struct grain *g, int64_t seconds)
{
    return g->modified_ns_step == 10000000u ? seconds : down(seconds, g->modified_step);
}

/* Set, read back, OMIT, NOW, by handle, the values refused - on the
 * volume at `root` whose file system keeps times as `g` says. */
static void exercise(struct ktest_context *ktest_ctx, const char *root, const struct grain *g,
                     bool fat_range)
{
    char path[FILE_PATH_MAX];
    KCHECK_EQ(path_join(path, sizeof path, "%s/times.txt", root), 0);
    KCHECK_EQ(put(path, "times"), 0);

    /* Explicit times, with nanoseconds. */
    KCHECK_EQ(set(path, TIME_A, 123456789u, TIME_M, 987654321u), 0);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(path, true, &t), 0);
    KCHECK_EQ(t.kept & g->kept, g->kept);
    KCHECK_EQ(t.accessed, down(TIME_A, g->accessed_step));
    KCHECK_EQ(t.accessed_ns, ns_kept(123456789u, g->accessed_ns_step));
    KCHECK_EQ(t.modified, modified_kept(g, TIME_M));
    KCHECK_EQ(t.modified_ns, ns_kept(987654321u, g->modified_ns_step));
    struct file_info info;
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.modified, t.modified);           /* stat agrees */
    if (g->changed_kept)
        KCHECK(t.changed >= clock_seconds() - 5);   /* set now by the change */

    /* OMIT leaves a time; the other one moves. */
    KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, TIME_A, 0), 0);
    struct file_times u;
    KCHECK_EQ(vfs_get_times(path, true, &u), 0);
    KCHECK_EQ(u.accessed, t.accessed);
    KCHECK_EQ(u.accessed_ns, t.accessed_ns);
    KCHECK_EQ(u.modified, modified_kept(g, TIME_A));
    /* Both left: nothing changes, not even the change time. */
    KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, 0, FILE_TIME_OMIT), 0);

    /* NOW: the clock's time. */
    int64_t before = clock_seconds();
    KCHECK_EQ(set(path, 0, FILE_TIME_NOW, 0, FILE_TIME_NOW), 0);
    KCHECK_EQ(vfs_get_times(path, true, &u), 0);
    KCHECK(u.modified >= down(before, g->modified_step) && u.modified <= clock_seconds() + 1);
    KCHECK(u.accessed >= down(before, g->accessed_step) && u.accessed <= clock_seconds() + 1);

    /* By handle: the same, and FGET agrees with GET. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), 0);
    struct file_times h = want(TIME_M, 0, TIME_M, 0);
    KCHECK_EQ(vfs_fset_times(f, &h), 0);
    KCHECK_EQ(vfs_fget_times(f, &h), 0);
    KCHECK_EQ(vfs_get_times(path, true, &u), 0);
    KCHECK_EQ(h.modified, u.modified);
    KCHECK_EQ(h.accessed, u.accessed);
    KCHECK_EQ(u.modified, modified_kept(g, TIME_M));
    /* The details in one walk (musl's stat) are stat's and GET's. */
    static struct file_details d, fd;
    memset(&d, 0, sizeof d);
    memset(&fd, 0, sizeof fd);
    memset(&info, 0, sizeof info);
    KCHECK_EQ(vfs_stat_details(path, true, &d), 0);
    KCHECK_EQ(vfs_fstat_details(f, &fd), 0);
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(memcmp(&d.info, &info, sizeof info), 0);
    KCHECK_EQ(memcmp(&d.times, &u, sizeof u), 0);
    KCHECK_EQ(memcmp(&fd.info, &info, sizeof info), 0);
    KCHECK_EQ(memcmp(&fd.times, &u, sizeof u), 0);
    /* Reading moves no time (abi/file.h: never on reads). */
    char buffer[8];
    KCHECK_EQ(vfs_read(f, buffer, sizeof buffer), 5);
    vfs_close(f);
    KCHECK_EQ(vfs_get_times(path, true, &h), 0);
    KCHECK_EQ(h.accessed, u.accessed);
    KCHECK_EQ(h.accessed_ns, u.accessed_ns);

    /* Values refused, nothing changed. */
    KCHECK_EQ(set(path, TIME_A, 1000000000u, TIME_A, 0), -EINVAL);
    struct file_times bad = want(TIME_A, 0, TIME_A, 0);
    bad.created = 1;
    KCHECK_EQ(vfs_set_times(path, true, &bad), -EINVAL);
    bad = want(TIME_A, 0, TIME_A, 0);
    bad.reserved = 1;
    KCHECK_EQ(vfs_set_times(path, true, &bad), -EINVAL);
    bad = want(TIME_A, 0, TIME_A, 0);
    bad.kept = FILE_TIME_ACCESSED;
    KCHECK_EQ(vfs_set_times(path, true, &bad), -EINVAL);
    if (fat_range) {
        KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, 315532799ll, 0), -EINVAL);   /* 1979 */
        KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, 4354819200ll, 0), -EINVAL);  /* 2108 */
        KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, 315532800ll, 0), 0);         /* 1980 */
        KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, TIME_M, 0), 0);
    } else {
        /* Before 1970 and past 2038 are fine on RAM and ext4. */
        KCHECK_EQ(set(path, -86400ll, 0, (int64_t)1 << 32, 5u), 0);
        KCHECK_EQ(vfs_get_times(path, true, &u), 0);
        KCHECK_EQ(u.accessed, -86400ll);
        KCHECK_EQ(u.modified, (int64_t)1 << 32);
        KCHECK_EQ(set(path, 0, FILE_TIME_OMIT, TIME_M, 0), 0);
    }
    KCHECK_EQ(vfs_get_times(path, true, &u), 0);
    KCHECK_EQ(u.modified, modified_kept(g, TIME_M));
}

/* After an unmount and the checker, the times are still there. */
static void times_survive(struct ktest_context *ktest_ctx, struct ktest_volume *v,
                          const struct grain *g)
{
    KCHECK_EQ(set(VOL "/times.txt", TIME_A, 0, TIME_M, 0), 0);
    struct file_times before;
    KCHECK_EQ(vfs_get_times(VOL "/times.txt", true, &before), 0);
    KCHECK_EQ(ktest_volume_unmount(v), 0);
    struct ktest_fsck check;
    KCHECK_EQ(ktest_volume_fsck(v, false, &check), 0);
    KCHECK_EQ(check.problems, 0);
    if (check.problems != 0)
        kprintf("(%s) ", check.what);
    KCHECK_EQ(ktest_volume_mount(v), 0);
    struct file_times after;
    KCHECK_EQ(vfs_get_times(VOL "/times.txt", true, &after), 0);
    KCHECK_EQ(after.modified, before.modified);
    KCHECK_EQ(after.modified_ns, before.modified_ns);
    KCHECK_EQ(after.accessed, before.accessed);
    KCHECK_EQ(after.accessed, down(TIME_A, g->accessed_step));
}

KTEST(file_times_set_and_read_back_on_the_ram_file_system)
{
    static const struct grain ram = {
        1, 1, 1, 1,
        FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CHANGED | FILE_TIME_CREATED, true,
    };
    fresh(ktest_ctx);
    exercise(ktest_ctx, T, &ram, false);
    /* A new file: its access time is its creation time. */
    KCHECK_EQ(put(T "/new.txt", "x"), 0);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(T "/new.txt", true, &t), 0);
    KCHECK_EQ(t.accessed, t.created);
    /* Writing moves the modified and change times, not the access time. */
    KCHECK_EQ(set(T "/new.txt", TIME_A, 0, TIME_A, 0), 0);
    KCHECK_EQ(put(T "/new.txt", "y"), 0);
    KCHECK_EQ(vfs_get_times(T "/new.txt", true, &t), 0);
    KCHECK_EQ(t.accessed, TIME_A);
    KCHECK(t.modified > TIME_A && t.changed > TIME_A);
    /* A folder's times too. */
    KCHECK_EQ(set(T, TIME_A, 7u, TIME_M, 8u), 0);
    KCHECK_EQ(vfs_get_times(T, true, &t), 0);
    KCHECK_EQ(t.modified_ns, 8);
    KCHECK_EQ(vfs_unlink(T "/new.txt"), 0);
    KCHECK_EQ(vfs_unlink(T "/times.txt"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

static void on_volume(struct ktest_context *ktest_ctx, enum ktest_fs kind, const struct grain *g,
                      bool fat_range)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, kind, "kttimes", (uint64_t)VOL_MIB * 2048, VOL);
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    if (err != 0) {
        ktest_volume_drop(&v);
        return;
    }
    exercise(ktest_ctx, VOL, g, fat_range);
    times_survive(ktest_ctx, &v, g);
    /* The root folder of FAT and exFAT has no entry to keep times in. */
    if (kind != KTEST_FS_EXT4)
        KCHECK_EQ(set(VOL, TIME_A, 0, TIME_A, 0), -ENOSYS);
    KCHECK_EQ(vfs_unlink(VOL "/times.txt"), 0);
    KCHECK_EQ(ktest_volume_unmount(&v), 0);
    ktest_volume_drop(&v);
}

KTEST(file_times_set_and_read_back_on_ext4)
{
    static const struct grain ext4 = {
        1, 1, 1, 1, FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CHANGED, true,
    };
    on_volume(ktest_ctx, KTEST_FS_EXT4, &ext4, false);
}

static int append_only_fn(struct filesystem *fs, void *arg)
{
    return ext4_test_set_append_only(fs, "ao.txt", *(bool *)arg);
}

static int append_only(bool on)
{
    return vfs_with_filesystem(VOL, append_only_fn, &on);
}

/* ext4's append-only files (chattr +a elsewhere): their times move only
 * to now - an explicit time would rewrite their history, which append-
 * only forbids as it forbids rewriting their bytes (K236 review). */
KTEST(file_times_append_only_ext4_files_take_only_now)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_EXT4, "kttimes", (uint64_t)VOL_MIB * 2048, VOL);
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    if (err != 0) {
        ktest_volume_drop(&v);
        return;
    }
    KCHECK_EQ(put(VOL "/ao.txt", "history"), 0);
    KCHECK_EQ(set(VOL "/ao.txt", TIME_A, 0, TIME_A, 0), 0);
    KCHECK_EQ(append_only(true), 0);
    KCHECK_EQ(set(VOL "/ao.txt", TIME_M, 0, TIME_M, 0), -EPERM);
    KCHECK_EQ(set(VOL "/ao.txt", 0, FILE_TIME_OMIT, TIME_M, 0), -EPERM);
    KCHECK_EQ(set(VOL "/ao.txt", TIME_M, 0, 0, FILE_TIME_OMIT), -EPERM);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(VOL "/ao.txt", true, &t), 0);
    KCHECK_EQ(t.modified, TIME_A);                      /* unchanged */
    KCHECK_EQ(t.accessed, TIME_A);
    KCHECK_EQ(set(VOL "/ao.txt", 0, FILE_TIME_NOW, 0, FILE_TIME_NOW), 0);
    KCHECK_EQ(set(VOL "/ao.txt", 0, FILE_TIME_OMIT, 0, FILE_TIME_NOW), 0);
    KCHECK_EQ(vfs_get_times(VOL "/ao.txt", true, &t), 0);
    KCHECK(t.modified > TIME_M);
    KCHECK_EQ(append_only(false), 0);
    KCHECK_EQ(set(VOL "/ao.txt", TIME_M, 0, TIME_M, 0), 0);
    KCHECK_EQ(vfs_unlink(VOL "/ao.txt"), 0);
    KCHECK_EQ(ktest_volume_unmount(&v), 0);
    ktest_volume_drop(&v);
}

KTEST(file_times_set_and_read_back_on_fat32)
{
    /* Modified: 2 s steps, no fraction; accessed: the day. */
    static const struct grain fat = {
        86400, 2, 0, 0, FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CREATED, false,
    };
    on_volume(ktest_ctx, KTEST_FS_FAT32, &fat, true);
}

KTEST(file_times_set_and_read_back_on_exfat)
{
    /* Modified: 10 ms (the increment holds the odd second); accessed:
     * 2 s steps. */
    static const struct grain exfat = {
        2, 2, 0, 10000000u, FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CREATED, false,
    };
    on_volume(ktest_ctx, KTEST_FS_EXFAT, &exfat, true);
}

/* ------------------------------------------------------------- who -- */

static void owner_sets_any(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(set(T "/owned", TIME_A, 0, TIME_A, 0), 0);
    KCHECK_EQ(set(T "/owned", 0, FILE_TIME_NOW, 0, FILE_TIME_OMIT), 0);
}

static void writer_sets_now_only(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(set(T "/owned", 0, FILE_TIME_NOW, 0, FILE_TIME_NOW), 0);
    KCHECK_EQ(set(T "/owned", 0, FILE_TIME_OMIT, 0, FILE_TIME_NOW), 0);
    KCHECK_EQ(set(T "/owned", TIME_A, 0, 0, FILE_TIME_NOW), -EPERM);
    KCHECK_EQ(set(T "/owned", TIME_A, 0, TIME_A, 0), -EPERM);
    /* And by handle the same - one opened to write: a handle given to
     * read sets nothing, not even "now" (K236 review). */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(T "/owned", FILE_WRITE, &f), 0);
    struct file_times t = want(0, FILE_TIME_NOW, 0, FILE_TIME_NOW);
    KCHECK_EQ(vfs_fset_times(f, &t), 0);
    t = want(TIME_A, 0, TIME_A, 0);
    KCHECK_EQ(vfs_fset_times(f, &t), -EPERM);
    vfs_close(f);
    KCHECK_EQ(vfs_open(T "/owned", FILE_READ, &f), 0);
    t = want(0, FILE_TIME_NOW, 0, FILE_TIME_NOW);
    KCHECK_EQ(vfs_fset_times(f, &t), -EBADF);
    vfs_close(f);
}

static void stranger_sets_nothing(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(set(T "/owned", 0, FILE_TIME_NOW, 0, FILE_TIME_NOW), -EACCES);
    KCHECK_EQ(set(T "/owned", TIME_A, 0, TIME_A, 0), -EPERM);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(T "/owned", true, &t), 0);     /* reading: anyone */
    KCHECK_EQ(t.modified, TIME_A);
}

KTEST(file_times_owner_root_and_writers)
{
    fresh(ktest_ctx);
    KCHECK_EQ(put(T "/owned", "x"), 0);
    KCHECK_EQ(vfs_chown(T "/owned", CRED_OWNER.uid, CRED_OWNER.gid), 0);
    KCHECK_EQ(vfs_chmod(T "/owned", 0644), 0);
    AS(CRED_OWNER, owner_sets_any);
    KCHECK_EQ(set(T "/owned", TIME_A, 0, TIME_A, 0), 0);        /* root */
    AS(CRED_OTHER, stranger_sets_nothing);
    KCHECK_EQ(vfs_chmod(T "/owned", 0666), 0);
    AS(CRED_OTHER, writer_sets_now_only);
    KCHECK_EQ(vfs_unlink(T "/owned"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

/* ------------------------------------------------- links, refusals -- */

KTEST(file_times_links_read_only_and_timeless_file_systems)
{
    fresh(ktest_ctx);
    KCHECK_EQ(put(T "/target", "x"), 0);
    KCHECK_EQ(vfs_symlink("target", T "/link"), 0);
    KCHECK_EQ(set(T "/target", TIME_A, 0, TIME_A, 0), 0);
    /* Followed: the target is set. */
    KCHECK_EQ(set(T "/link", TIME_M, 0, TIME_M, 0), 0);
    struct file_times t, l;
    KCHECK_EQ(vfs_get_times(T "/target", true, &t), 0);
    KCHECK_EQ(t.modified, TIME_M);
    /* Not followed: the link's own can't be set; read, they're its own. */
    struct file_times w = want(TIME_A, 0, TIME_A, 0);
    KCHECK_EQ(vfs_set_times(T "/link", false, &w), -ELOOP);
    KCHECK_EQ(vfs_get_times(T "/link", false, &l), 0);
    KCHECK(l.modified != TIME_M);
    KCHECK_EQ(vfs_get_times(T "/target", true, &t), 0);
    KCHECK_EQ(t.modified, TIME_M);                       /* unchanged */
    KCHECK_EQ(vfs_unlink(T "/link"), 0);
    KCHECK_EQ(vfs_unlink(T "/target"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
    KCHECK_EQ(set(T "/none", TIME_A, 0, TIME_A, 0), -ENOENT);

    /* The boot image is read-only; /dev keeps no times. */
    KCHECK_EQ(set("/bin/hello", TIME_A, 0, TIME_A, 0), -EROFS);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/bin/hello", FILE_READ, &f), 0);
    KCHECK_EQ(vfs_fset_times(f, &w), -EROFS);
    KCHECK_EQ(vfs_fget_times(f, &t), 0);                 /* reading: fine */
    vfs_close(f);
    KCHECK_EQ(set("/dev/null", 0, FILE_TIME_NOW, 0, FILE_TIME_NOW), -ENOSYS);
    /* Through a device, as through a file: not a folder (libc-test utime). */
    KCHECK_EQ(set("/dev/null/x", 0, FILE_TIME_OMIT, 0, FILE_TIME_OMIT), -ENOTDIR);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/dev/null/x", &info), -ENOTDIR);
    KCHECK_EQ(vfs_stat("/dev/nothing", &info), -ENOENT);
}

#define STORE "/tmp/kttimes-store"

KTEST(file_times_cannot_be_set_in_the_security_store)
{
    struct filesystem *saved_fs;
    char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(vfs_mkdir(STORE), 0);
    KCHECK_EQ(vfs_mount(STORE, fs), 0);
    KCHECK_EQ(vfs_mkdir(STORE "/Kovalen"), 0);
    KCHECK_EQ(vfs_mkdir(STORE "/Kovalen/System"), 0);
    KCHECK_EQ(put(STORE "/Kovalen/System/ktfile", "store"), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(STORE "/Kovalen/System/ktfile", FILE_WRITE, &f), 0);
    security_store_attach(fs, STORE, "Kovalen/System");

    /* By path and by handle (opened before the store was attached), root
     * included: a store file's times are the security service's. */
    KCHECK_EQ(set(STORE "/Kovalen/System/ktfile", TIME_A, 0, TIME_A, 0), -EPERM);
    struct file_times w = want(0, FILE_TIME_NOW, 0, FILE_TIME_NOW);
    KCHECK_EQ(vfs_fset_times(f, &w), -EPERM);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(STORE "/Kovalen/System/ktfile", true, &t), 0);
    KCHECK(t.modified != TIME_A);
    vfs_close(f);

    security_store_detach();
    vfs_unlink(STORE "/Kovalen/System/" SECURITY_STORE_MARKER);
    KCHECK_EQ(vfs_unlink(STORE "/Kovalen/System/ktfile"), 0);
    KCHECK_EQ(vfs_rmdir(STORE "/Kovalen/System"), 0);
    KCHECK_EQ(vfs_rmdir(STORE "/Kovalen"), 0);
    KCHECK_EQ(vfs_unmount(STORE), 0);
    KCHECK_EQ(vfs_rmdir(STORE), 0);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
}
