/*
 * ramfs_test.c - big folders on a RAM volume (K143): readdir reads every
 * name once in a linear number of steps, also while names come and go,
 * and a name lookup is found by the folder's hash table. And its limits
 * (G5): sparse files out to 4 GiB, the page, inode and name limits, every
 * allocation failing on purpose (ramfs_fail_allocations) leaving the file
 * system as it was, every page and heap block given back (mm/leakcheck.h),
 * a file living on through an open after its last name went, and readdir
 * cookies that stay good while names come and go.
 *
 * Each test mounts a ramfs of its own under /tmp, so the work counted
 * (ramfs_steps, ramfs_usage) is only its own.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"

static struct filesystem *mount_ramfs(const char *path)
{
    if (vfs_mkdir(path) < 0)
        return NULL;
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (fs != NULL && vfs_mount(path, fs) < 0) {
        fs->ops->unmount(fs);
        kfree(fs);
        return NULL;
    }
    return fs;
}

static int make_file(const char *dir, char prefix, unsigned i)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%c%04u", dir, prefix, i);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

static int remove_file(const char *dir, char prefix, unsigned i)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%c%04u", dir, prefix, i);
    return vfs_unlink(path);
}

static int stat_file(const char *dir, char prefix, unsigned i)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%c%04u", dir, prefix, i);
    struct file_info info;
    return vfs_stat(path, &info);
}

/* The number in a name "<prefix>NNNN", or -1 if it isn't one. */
static int number_of(const char *name, char prefix)
{
    if (name[0] != prefix || strlen(name) != 5)
        return -1;
    int n = 0;
    for (int i = 1; i < 5; i++) {
        if (name[i] < '0' || name[i] > '9')
            return -1;
        n = n * 10 + (name[i] - '0');
    }
    return n;
}

#define BIG 5000

KTEST(ramfs_readdir_reads_5000_names_once_in_linear_steps)
{
    struct filesystem *fs = mount_ramfs("/tmp/rdbig");
    KCHECK(fs != NULL);
    KCHECK_EQ(vfs_mkdir("/tmp/rdbig/d"), 0);
    for (unsigned i = 0; i < BIG; i++)
        KCHECK_EQ(make_file("/tmp/rdbig/d", 'f', i), 0);
    KCHECK_EQ(make_file("/tmp/rdbig/d", 'f', 7), -EEXIST);

    uint8_t *seen = kzalloc(BIG);
    KCHECK(seen != NULL);
    uint64_t readdir_before, lookup_before, readdir_after, lookup_after;
    ramfs_steps(fs, &readdir_before, &lookup_before);
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open("/tmp/rdbig/d", FILE_READ, &dir), 0);
    struct file_entry e;
    unsigned count = 0, bad = 0;
    while (vfs_readdir(dir, &e) == 1) {
        int n = number_of(e.name, 'f');
        if (n < 0 || seen[n]++)
            bad++;
        count++;
    }
    KCHECK_EQ(vfs_readdir(dir, &e), 0);             /* and stays at the end */
    vfs_close(dir);
    ramfs_steps(fs, &readdir_after, &lookup_after);
    unsigned missing = 0;
    for (unsigned i = 0; i < BIG; i++)
        missing += !seen[i];
    kfree(seen);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(missing, 0);
    KCHECK_EQ(count, BIG);
    /* One step per entry (and two at the end); the index walk took
     * n^2/2 = 12.5 million. */
    KCHECK(readdir_after - readdir_before <= 2 * BIG);

    /* Every name is found in a few steps (the hash table), not by
     * walking 5000 of them; a name not there too. One vfs_stat looks the
     * path up several times (its parts, then the name: about 5.4 steps
     * measured); a walk of the list would take 2500 each time. */
    ramfs_steps(fs, &readdir_before, &lookup_before);
    for (unsigned i = 0; i < BIG; i++)
        KCHECK_EQ(stat_file("/tmp/rdbig/d", 'f', i), 0);
    KCHECK_EQ(stat_file("/tmp/rdbig/d", 'g', 1), -ENOENT);
    ramfs_steps(fs, &readdir_after, &lookup_after);
    KCHECK(lookup_after - lookup_before <= 10 * BIG);

    for (unsigned i = 0; i < BIG; i++)
        KCHECK_EQ(remove_file("/tmp/rdbig/d", 'f', i), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdbig/d"), 0);
    KCHECK_EQ(vfs_unmount("/tmp/rdbig"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdbig"), 0);
}

#define SOME 1000

/*
 * Names removed and added while the folder is read: the one just read,
 * the next one, one further on; and a new one each time. Every name that
 * stays is read exactly once, a removed one never after it went, every
 * new one exactly once (it comes at the end).
 */
KTEST(ramfs_readdir_while_names_come_and_go)
{
    struct filesystem *fs = mount_ramfs("/tmp/rdmix");
    KCHECK(fs != NULL);
    for (unsigned i = 0; i < SOME; i++)
        KCHECK_EQ(make_file("/tmp/rdmix", 'f', i), 0);

    uint8_t *seen = kzalloc(SOME), *gone = kzalloc(SOME), *added_seen = kzalloc(SOME);
    KCHECK(seen != NULL && gone != NULL && added_seen != NULL);
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open("/tmp/rdmix", FILE_READ, &dir), 0);
    struct file_entry e;
    unsigned reads = 0, added = 0, bad = 0, failed = 0;
    uint64_t steps_before, steps_after, lookups;
    ramfs_steps(fs, &steps_before, &lookups);
    while (vfs_readdir(dir, &e) == 1) {
        int n = number_of(e.name, 'f'), a = number_of(e.name, 'n');
        if (n >= 0) {
            if (gone[n] || seen[n]++)
                bad++;
        } else if (a >= 0 && a < (int)added) {
            if (added_seen[a]++)
                bad++;
        } else {
            bad++;
        }
        if (++reads % 7 != 0 || n < 0)
            continue;
        /* The one just read (the cursor's entry). */
        failed += remove_file("/tmp/rdmix", 'f', (unsigned)n) != 0;
        gone[n] = 1;
        /* The next one and one further on, if not read and still there. */
        for (unsigned ahead = (unsigned)n + 1; ahead < SOME && ahead <= (unsigned)n + 9;
             ahead += 8) {
            if (!seen[ahead] && !gone[ahead]) {
                failed += remove_file("/tmp/rdmix", 'f', ahead) != 0;
                gone[ahead] = 1;
            }
        }
        if (added < SOME)
            failed += make_file("/tmp/rdmix", 'n', added++) != 0;
    }
    ramfs_steps(fs, &steps_after, &lookups);
    vfs_close(dir);
    unsigned missing = 0;
    for (unsigned i = 0; i < SOME; i++) {
        missing += !gone[i] && !seen[i];
        missing += i < added && !added_seen[i];
    }
    kfree(seen);
    kfree(gone);
    kfree(added_seen);
    KCHECK_EQ(failed, 0);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(missing, 0);
    KCHECK(added > 100);
    KCHECK(steps_after - steps_before <= 2 * (SOME + added));

    /* Removing the very first entry while the cursor is on it, then
     * reading on from the start. */
    KCHECK_EQ(vfs_open("/tmp/rdmix", FILE_READ, &dir), 0);
    KCHECK_EQ(vfs_readdir(dir, &e), 1);
    char first[FILE_NAME_MAX];
    strlcpy(first, e.name, sizeof first);
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "/tmp/rdmix/%s", first);
    KCHECK_EQ(vfs_unlink(path), 0);
    unsigned rest = 0;
    bool again = false;
    while (vfs_readdir(dir, &e) == 1) {
        rest++;
        again |= strcmp(e.name, first) == 0;
    }
    KCHECK(!again);
    KCHECK_EQ(vfs_seek(dir, 0, SEEK_SET), 0);
    unsigned all = 0;
    while (vfs_readdir(dir, &e) == 1)
        all++;
    KCHECK_EQ(all, rest);
    vfs_close(dir);

    KCHECK_EQ(vfs_unmount("/tmp/rdmix"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdmix"), 0);
}

/* Two readers of one folder taking turns: each reads every name once,
 * and the shared cursor moves between them in few steps. */
KTEST(ramfs_readdir_two_readers_take_turns)
{
    struct filesystem *fs = mount_ramfs("/tmp/rdtwo");
    KCHECK(fs != NULL);
    for (unsigned i = 0; i < SOME; i++)
        KCHECK_EQ(make_file("/tmp/rdtwo", 'f', i), 0);
    uint8_t *seen = kzalloc(SOME);
    KCHECK(seen != NULL);
    struct vfs_file *a, *b;
    KCHECK_EQ(vfs_open("/tmp/rdtwo", FILE_READ, &a), 0);
    KCHECK_EQ(vfs_open("/tmp/rdtwo", FILE_READ, &b), 0);
    struct file_entry e;
    /* b starts 100 behind a. */
    for (unsigned i = 0; i < 100; i++)
        KCHECK_EQ(vfs_readdir(a, &e), 1);
    uint64_t steps_before, steps_after, lookups;
    ramfs_steps(fs, &steps_before, &lookups);
    unsigned bad = 0, from_a = 100, from_b = 0;
    for (;;) {
        bool more = false;
        if (vfs_readdir(a, &e) == 1) {
            more = true;
            from_a++;
        }
        if (vfs_readdir(b, &e) == 1) {
            more = true;
            int n = number_of(e.name, 'f');
            if (n < 0 || seen[n]++)
                bad++;
            from_b++;
        }
        if (!more)
            break;
    }
    ramfs_steps(fs, &steps_after, &lookups);
    vfs_close(a);
    vfs_close(b);
    kfree(seen);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(from_a, SOME);
    KCHECK_EQ(from_b, SOME);
    /* Each turn moves the cursor back and forth by about 100. */
    KCHECK(steps_after - steps_before <= 2 * 105 * SOME);
    KCHECK_EQ(vfs_unmount("/tmp/rdtwo"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdtwo"), 0);
}

#define NAMES 300

/* Lookups stay right through renames and removals, while the folder's
 * table grows, shrinks and goes (below HASH_FROM names) and comes back. */
KTEST(ramfs_lookup_after_rename_and_remove)
{
    KCHECK(mount_ramfs("/tmp/rdname") != NULL);
    KCHECK_EQ(vfs_mkdir("/tmp/rdname/other"), 0);
    for (unsigned i = 0; i < NAMES; i++)
        KCHECK_EQ(make_file("/tmp/rdname", 'f', i), 0);

    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    /* Renamed in the folder (every third) and into another (every fifth). */
    for (unsigned i = 0; i < NAMES; i += 3) {
        ksnprintf(from, sizeof from, "/tmp/rdname/f%04u", i);
        ksnprintf(to, sizeof to, "/tmp/rdname/g%04u", i);
        KCHECK_EQ(vfs_rename(from, to), 0);
    }
    for (unsigned i = 1; i < NAMES; i += 5) {
        ksnprintf(from, sizeof from, "/tmp/rdname/f%04u", i);
        ksnprintf(to, sizeof to, "/tmp/rdname/other/f%04u", i);
        if (i % 3 != 0)
            KCHECK_EQ(vfs_rename(from, to), 0);
    }
    for (unsigned i = 0; i < NAMES; i++) {
        bool renamed = i % 3 == 0, moved = !renamed && i % 5 == 1;
        KCHECK_EQ(stat_file("/tmp/rdname", 'f', i), renamed || moved ? -ENOENT : 0);
        KCHECK_EQ(stat_file("/tmp/rdname", 'g', i), renamed ? 0 : -ENOENT);
        KCHECK_EQ(stat_file("/tmp/rdname/other", 'f', i), moved ? 0 : -ENOENT);
    }
    /* A renamed name is taken; its old one is free again. */
    ksnprintf(from, sizeof from, "/tmp/rdname/f%04u", 2u);
    ksnprintf(to, sizeof to, "/tmp/rdname/g%04u", 3u);
    KCHECK_EQ(vfs_rename(from, to), -EEXIST);
    KCHECK_EQ(make_file("/tmp/rdname", 'f', 0), 0);
    KCHECK_EQ(stat_file("/tmp/rdname", 'f', 0), 0);
    KCHECK_EQ(remove_file("/tmp/rdname", 'f', 0), 0);

    /* Remove the "f" names down to a few: the table shrinks and goes. */
    unsigned left = 0;
    for (unsigned i = 0; i < NAMES; i++) {
        if (i % 3 == 0 || i % 5 == 1)
            continue;
        if (left < 4) {
            left++;
            continue;
        }
        KCHECK_EQ(remove_file("/tmp/rdname", 'f', i), 0);
        KCHECK_EQ(stat_file("/tmp/rdname", 'f', i), -ENOENT);
    }
    for (unsigned i = 0; i < NAMES; i += 3)
        KCHECK_EQ(remove_file("/tmp/rdname", 'g', i), 0);
    /* Now: "other" and four names. */
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open("/tmp/rdname", FILE_READ, &dir), 0);
    struct file_entry e;
    unsigned count = 0;
    while (vfs_readdir(dir, &e) == 1)
        count++;
    vfs_close(dir);
    KCHECK_EQ(count, 5);
    left = 0;
    for (unsigned i = 0; i < NAMES; i++) {
        int err = stat_file("/tmp/rdname", 'f', i);
        KCHECK(err == 0 || err == -ENOENT);
        left += err == 0;
    }
    KCHECK_EQ(left, 4);
    /* And grows again. */
    for (unsigned i = 0; i < NAMES; i++)
        KCHECK_EQ(make_file("/tmp/rdname", 'h', i), 0);
    for (unsigned i = 0; i < NAMES; i++)
        KCHECK_EQ(stat_file("/tmp/rdname", 'h', i), 0);
    KCHECK_EQ(stat_file("/tmp/rdname", 'g', 3), -ENOENT);

    KCHECK_EQ(vfs_unmount("/tmp/rdname"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdname"), 0);
}

/* ------------------------------------------------------------ G5 limits -- */

static void drop_ramfs(const char *path)
{
    vfs_unmount(path);
    vfs_rmdir(path);
}

static long write_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err < 0)
        return err;
    long n = vfs_pwrite(f, offset, data, size);
    vfs_close(f);
    return n;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

#define GIB (1ull << 30)

/* A file written only at its very end (4 GiB - 4 KiB): one page of data,
 * zeros everywhere else, its size right; nothing past 4 GiB; cut back,
 * the page and the big page array go. */
KTEST(ramfs_sparse_file_out_to_4_gib)
{
    struct filesystem *fs = mount_ramfs("/tmp/rsparse");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    uint8_t *buf = kmalloc(8192);
    KCHECK(buf != NULL);
    if (buf == NULL) {
        drop_ramfs("/tmp/rsparse");
        return;
    }
    memset(buf, 'E', 4096);
    KCHECK_EQ(write_at("/tmp/rsparse/s", 4 * GIB - 4096, buf, 4096), 4096);
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 1);
    KCHECK_EQ(inodes, 2);                       /* the root and s */
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/rsparse/s", &info), 0);
    KCHECK_EQ(info.size, 4 * GIB);

    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/rsparse/s", FILE_READ | FILE_WRITE, &f), 0);
    /* Holes read as zeros: at the start, in the middle, right before the
     * data. And the data. */
    memset(buf, 0xAA, 8192);
    KCHECK_EQ(vfs_pread(f, 0, buf, 8192), 8192);
    KCHECK(all_zero(buf, 8192));
    memset(buf, 0xAA, 8192);
    KCHECK_EQ(vfs_pread(f, 2 * GIB + 123, buf, 8192), 8192);
    KCHECK(all_zero(buf, 8192));
    memset(buf, 0xAA, 8192);
    KCHECK_EQ(vfs_pread(f, 4 * GIB - 8192, buf, 8192), 8192);
    KCHECK(all_zero(buf, 4096));
    KCHECK(buf[4096] == 'E' && buf[8191] == 'E');
    /* At and past the end: nothing. */
    KCHECK_EQ(vfs_pread(f, 4 * GIB, buf, 1), 0);
    /* (Past 2^63 the VFS itself may refuse the offset first.) */
    long far = vfs_pread(f, UINT64_MAX - 1, buf, 1);
    KCHECK(far == 0 || far == -EINVAL);
    /* Nothing is written at or past 4 GiB; a write over the line is cut
     * short there. */
    KCHECK_EQ(vfs_pwrite(f, 4 * GIB, buf, 1), -EFBIG);
    far = vfs_pwrite(f, UINT64_MAX - 10, buf, 4);
    KCHECK(far == -EFBIG || far == -EINVAL);
    KCHECK_EQ(vfs_pwrite(f, 4 * GIB - 1, "xy", 2), 1);
    KCHECK_EQ(vfs_truncate(f, 4 * GIB + 1), -EFBIG);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 4 * GIB);

    /* Cut back to 8 KiB: the data page goes, and so does the page array
     * of 2^20 slots (8 MiB of heap) - checked by the heap's bytes. */
    struct kheap_stats before, after;
    kheap_get_stats(&before);
    KCHECK_EQ(vfs_truncate(f, 8192), 0);
    kheap_get_stats(&after);
    KCHECK(before.live_bytes - after.live_bytes >= 7 * 1024 * 1024);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 0);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 8192);
    memset(buf, 0xAA, 8192);
    KCHECK_EQ(vfs_pread(f, 0, buf, 8192), 8192);
    KCHECK(all_zero(buf, 8192));
    /* Growing again by truncate is a hole, and a write in it works. */
    KCHECK_EQ(vfs_truncate(f, 3 * GIB), 0);
    KCHECK_EQ(vfs_pwrite(f, 3 * GIB - 2, "ok", 2), 2);
    KCHECK_EQ(vfs_pread(f, 3 * GIB - 4, buf, 8), 4);
    KCHECK(buf[0] == 0 && buf[1] == 0 && buf[2] == 'o' && buf[3] == 'k');
    vfs_close(f);
    kfree(buf);
    KCHECK_EQ(vfs_unlink("/tmp/rsparse/s"), 0);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 0);
    KCHECK_EQ(inodes, 1);
    drop_ramfs("/tmp/rsparse");
}

/* The page, inode and per-folder name limits: each says -ENOSPC, and
 * what was refused left nothing behind. statfs tells the page limit. */
KTEST(ramfs_limits_refuse_cleanly)
{
    struct filesystem *fs = mount_ramfs("/tmp/rlimit");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    struct ramfs_limits bad = { .max_pages = 0, .max_inodes = 0, .max_entries = 4 };
    KCHECK_EQ(ramfs_set_limits(fs, &bad), -EINVAL);
    bad.max_inodes = (1ull << 20) + 1;
    KCHECK_EQ(ramfs_set_limits(fs, &bad), -EINVAL);
    struct ramfs_limits limits = { .max_pages = 8, .max_inodes = 6, .max_entries = 4 };
    KCHECK_EQ(ramfs_set_limits(fs, &limits), 0);
    struct fs_info fi;
    KCHECK_EQ(vfs_statfs("/tmp/rlimit", &fi), 0);
    KCHECK_EQ(fi.total_bytes, 8 * 4096);
    KCHECK_EQ(fi.free_bytes, 8 * 4096);

    /* Pages: 8, then a short write, then none. */
    static uint8_t page[4096];
    memset(page, 'p', sizeof page);
    KCHECK_EQ(write_at("/tmp/rlimit/a", 0, page, 4096), 4096);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/rlimit/a", FILE_READ | FILE_WRITE, &f), 0);
    for (unsigned i = 1; i < 7; i++)
        KCHECK_EQ(vfs_pwrite(f, i * 4096ull, page, 4096), 4096);
    KCHECK_EQ(vfs_pwrite(f, 7 * 4096ull + 100, page, 4096), 4096 - 100);  /* the 8th */
    KCHECK_EQ(vfs_pwrite(f, 8 * 4096ull, page, 1), -ENOSPC);
    /* Writing over pages it has needs none. */
    KCHECK_EQ(vfs_pwrite(f, 4096, page, 3 * 4096), 3 * 4096);
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 8 * 4096ull);
    KCHECK_EQ(vfs_statfs("/tmp/rlimit", &fi), 0);
    KCHECK_EQ(fi.free_bytes, 0);
    KCHECK_EQ(vfs_truncate(f, 4096), 0);          /* 7 pages back */
    KCHECK_EQ(vfs_pwrite(f, 6 * 4096ull, page, 4096), 4096);
    vfs_close(f);

    /* Inodes: the root, a, and four more; then none of any kind. */
    KCHECK_EQ(make_file("/tmp/rlimit", 'i', 0), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/rlimit/d"), 0);
    KCHECK_EQ(vfs_symlink("a", "/tmp/rlimit/l"), 0);
    KCHECK_EQ(make_file("/tmp/rlimit/d", 'i', 1), 0);
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(inodes, 6);
    KCHECK_EQ(make_file("/tmp/rlimit", 'i', 2), -ENOSPC);
    KCHECK_EQ(vfs_mkdir("/tmp/rlimit/e"), -ENOSPC);
    KCHECK_EQ(vfs_symlink("a", "/tmp/rlimit/m"), -ENOSPC);
    KCHECK_EQ(stat_file("/tmp/rlimit", 'i', 2), -ENOENT);
    struct file_info none;
    KCHECK_EQ(vfs_lstat("/tmp/rlimit/e", &none), -ENOENT);
    KCHECK_EQ(vfs_lstat("/tmp/rlimit/m", &none), -ENOENT);

    /* Names in one folder: the root has a, i0000, d, l = 4. A hard link
     * adds no inode but a name: refused there, fine in d. A rename into
     * the full folder is refused; inside it, it is not. */
    KCHECK_EQ(vfs_link("/tmp/rlimit/a", "/tmp/rlimit/b"), -ENOSPC);
    KCHECK_EQ(vfs_link("/tmp/rlimit/a", "/tmp/rlimit/d/b"), 0);
    KCHECK_EQ(vfs_rename("/tmp/rlimit/d/b", "/tmp/rlimit/b"), -ENOSPC);
    KCHECK_EQ(vfs_lstat("/tmp/rlimit/d/b", &none), 0);
    KCHECK_EQ(vfs_rename("/tmp/rlimit/l", "/tmp/rlimit/l2"), 0);
    /* Room again once something goes. */
    KCHECK_EQ(vfs_unlink("/tmp/rlimit/l2"), 0);
    KCHECK_EQ(vfs_rename("/tmp/rlimit/d/b", "/tmp/rlimit/b"), 0);
    KCHECK_EQ(vfs_stat("/tmp/rlimit/b", &info), 0);
    KCHECK_EQ(info.links, 2);

    KCHECK_EQ(vfs_unlink("/tmp/rlimit/b"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/rlimit/a"), 0);
    KCHECK_EQ(remove_file("/tmp/rlimit", 'i', 0), 0);
    KCHECK_EQ(remove_file("/tmp/rlimit/d", 'i', 1), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rlimit/d"), 0);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 0);
    KCHECK_EQ(inodes, 1);
    drop_ramfs("/tmp/rlimit");
}

/*
 * Every allocation the file system makes failing in turn: a new file, a
 * folder, a link, a hard link, a page array growing, a data page in the
 * middle of a write. Each failure is -ENOSPC (or a short write) and
 * leaves things exactly as they were: the names, the size, the bytes,
 * the pages and inodes counted.
 */
KTEST(ramfs_allocation_failures_leave_it_consistent)
{
    struct filesystem *fs = mount_ramfs("/tmp/rfail");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    static uint8_t data[3 * 4096];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7 + 1);
    KCHECK_EQ(write_at("/tmp/rfail/f", 0, data, 4096), 4096);
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 1);
    KCHECK_EQ(inodes, 2);
    struct file_info info, none;

    /* Names: the first allocation fails (the inode), then the second
     * (the name, with its inode already made: freed again). */
    for (int64_t after = 0; after < 2; after++) {
        ramfs_fail_allocations(fs, after);
        KCHECK_EQ(make_file("/tmp/rfail", 'n', 0), -ENOSPC);
        KCHECK_EQ(vfs_mkdir("/tmp/rfail/d"), -ENOSPC);
        ramfs_fail_allocations(fs, after);
        KCHECK_EQ(vfs_symlink("f", "/tmp/rfail/l"), -ENOSPC);
        ramfs_fail_allocations(fs, 0);
        KCHECK_EQ(vfs_link("/tmp/rfail/f", "/tmp/rfail/h"), -ENOSPC);
        ramfs_fail_allocations(fs, -1);
        KCHECK_EQ(stat_file("/tmp/rfail", 'n', 0), -ENOENT);
        KCHECK_EQ(vfs_lstat("/tmp/rfail/d", &none), -ENOENT);
        KCHECK_EQ(vfs_lstat("/tmp/rfail/l", &none), -ENOENT);
        KCHECK_EQ(vfs_lstat("/tmp/rfail/h", &none), -ENOENT);
        KCHECK_EQ(vfs_stat("/tmp/rfail/f", &info), 0);
        KCHECK_EQ(info.links, 1);
        ramfs_usage(fs, &pages, &inodes);
        KCHECK_EQ(inodes, 2);
    }

    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/rfail/f", FILE_READ | FILE_WRITE, &f), 0);
    /* The page array can't grow (a write far out): nothing changes. */
    ramfs_fail_allocations(fs, 0);
    KCHECK_EQ(vfs_pwrite(f, 1000 * 4096ull, data, 10), -ENOSPC);
    ramfs_fail_allocations(fs, -1);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 4096);
    /* A write over three new pages (the array has room: 4 slots) whose
     * second page fails: the first is written, the size grows that far,
     * no more. */
    ramfs_fail_allocations(fs, 1);
    KCHECK_EQ(vfs_pwrite(f, 4096, data, 3 * 4096), 4096);
    ramfs_fail_allocations(fs, -1);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 2 * 4096);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 2);
    static uint8_t back[3 * 4096];
    KCHECK_EQ(vfs_pread(f, 0, back, sizeof back), 2 * 4096);
    KCHECK_EQ(memcmp(back, data, 4096), 0);
    KCHECK_EQ(memcmp(back + 4096, data, 4096), 0);
    /* The first page of a write failing: -ENOSPC, no change. */
    ramfs_fail_allocations(fs, 0);
    KCHECK_EQ(vfs_pwrite(f, 2 * 4096, data, 100), -ENOSPC);
    ramfs_fail_allocations(fs, -1);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 2 * 4096);
    /* And without failures it all works again. */
    KCHECK_EQ(vfs_pwrite(f, 2 * 4096, data, 4096), 4096);
    vfs_close(f);
    KCHECK_EQ(vfs_unlink("/tmp/rfail/f"), 0);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 0);
    KCHECK_EQ(inodes, 1);
    drop_ramfs("/tmp/rfail");
}

/* One round of everything, near the page limit: create, write until
 * full, truncate, rename, hard links, symbolic links, failed
 * allocations, unlink - ending with the file system empty again. */
static void churn(struct ktest_context *ktest_ctx, struct filesystem *fs, unsigned round)
{
    static uint8_t page[4096];
    memset(page, (int)('a' + round % 26), sizeof page);
    char path[FILE_PATH_MAX], other[FILE_PATH_MAX];
    for (unsigned i = 0; i < 6; i++) {
        ksnprintf(path, sizeof path, "/tmp/rchurn/f%u", i);
        /* Each file 3 pages; the 6th file finds the limit (16) on its
         * second page. */
        long expect = i < 5 ? 3 * 4096 : 4096;
        long got = 0;
        for (unsigned p = 0; p < 3; p++) {
            long n = write_at(path, p * 4096ull, page, 4096);
            if (n > 0)
                got += n;
        }
        KCHECK_EQ(got, expect);
    }
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 16);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/rchurn/f0", FILE_WRITE | FILE_TRUNCATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_open("/tmp/rchurn/f1", FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 100), 0);
    KCHECK_EQ(vfs_truncate(f, 50000), 0);           /* a hole: no pages */
    vfs_close(f);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 11);
    KCHECK_EQ(vfs_mkdir("/tmp/rchurn/d"), 0);
    KCHECK_EQ(vfs_rename("/tmp/rchurn/f2", "/tmp/rchurn/d/g"), 0);
    KCHECK_EQ(vfs_link("/tmp/rchurn/d/g", "/tmp/rchurn/h"), 0);
    KCHECK_EQ(vfs_symlink("d/g", "/tmp/rchurn/s"), 0);
    ramfs_fail_allocations(fs, 0);
    KCHECK_EQ(write_at("/tmp/rchurn/f0", 0, page, 4096), -ENOSPC);
    KCHECK_EQ(vfs_mkdir("/tmp/rchurn/e"), -ENOSPC);
    ramfs_fail_allocations(fs, -1);
    for (unsigned i = 0; i < 6; i++) {
        if (i == 2)
            continue;
        ksnprintf(path, sizeof path, "/tmp/rchurn/f%u", i);
        ksnprintf(other, sizeof other, "/tmp/rchurn/r%u", i);
        KCHECK_EQ(vfs_rename(path, other), 0);
        KCHECK_EQ(vfs_unlink(other), 0);
    }
    KCHECK_EQ(vfs_unlink("/tmp/rchurn/s"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/rchurn/h"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/rchurn/d/g"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rchurn/d"), 0);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 0);
    KCHECK_EQ(inodes, 1);
}

/* Many rounds of churn near the limit give back every page and every
 * heap block (mm/leakcheck.h: exact, not "about"). */
KTEST(ramfs_churn_near_the_limit_leaks_nothing)
{
    struct filesystem *fs = mount_ramfs("/tmp/rchurn");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    struct ramfs_limits limits = { .max_pages = 16, .max_inodes = 1u << 20,
                                   .max_entries = 1u << 20 };
    KCHECK_EQ(ramfs_set_limits(fs, &limits), 0);
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    churn(ktest_ctx, fs, 0);                        /* warm-up */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    for (unsigned round = 1; round <= 20; round++)
        churn(ktest_ctx, fs, round);
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    drop_ramfs("/tmp/rchurn");
}

/*
 * Hard links and opens: a file open through one name is busy through
 * every name (the usual ramfs). Where names of open files may go (as in
 * /dev/shm), the data lives on through the open after its last name is
 * gone - inode and pages counted - and goes with the last close.
 */
KTEST(ramfs_hard_links_open_file_outlives_its_names)
{
    struct filesystem *fs = mount_ramfs("/tmp/rhard");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(write_at("/tmp/rhard/a", 0, "first", 5), 5);
    KCHECK_EQ(vfs_link("/tmp/rhard/a", "/tmp/rhard/b"), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/rhard/b", FILE_READ | FILE_WRITE, &f), 0);
    KCHECK_EQ(vfs_unlink("/tmp/rhard/a"), -EBUSY);   /* the same file */
    vfs_close(f);

    ramfs_unlink_open(fs);
    KCHECK_EQ(vfs_open("/tmp/rhard/a", FILE_READ | FILE_WRITE, &f), 0);
    struct vfs_file *g;
    KCHECK_EQ(vfs_open("/tmp/rhard/b", FILE_READ, &g), 0);
    KCHECK_EQ(vfs_unlink("/tmp/rhard/a"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.links, 1);
    KCHECK_EQ(vfs_unlink("/tmp/rhard/b"), 0);
    /* (vfs_fstat says 1 link for 0, as for a file system without links:
     * the names are checked instead.) */
    KCHECK_EQ(vfs_lstat("/tmp/rhard/a", &info), -ENOENT);
    KCHECK_EQ(vfs_lstat("/tmp/rhard/b", &info), -ENOENT);
    /* Nameless, still there: written through one open, read through
     * the other. */
    KCHECK_EQ(vfs_pwrite(f, 8192, "later", 5), 5);
    char back[8] = { 0 };
    KCHECK_EQ(vfs_pread(g, 0, back, 5), 5);
    KCHECK_EQ(memcmp(back, "first", 5), 0);
    KCHECK_EQ(vfs_pread(g, 8192, back, 5), 5);
    KCHECK_EQ(memcmp(back, "later", 5), 0);
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(pages, 2);
    KCHECK_EQ(inodes, 2);
    /* The name is free for a new file meanwhile. */
    KCHECK_EQ(write_at("/tmp/rhard/a", 0, "new", 3), 3);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(inodes, 3);
    vfs_close(f);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(inodes, 3);                           /* g still holds it */
    vfs_close(g);
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(inodes, 2);
    KCHECK_EQ(pages, 1);
    KCHECK_EQ(vfs_unlink("/tmp/rhard/a"), 0);
    drop_ramfs("/tmp/rhard");
}

/* One readdir step with a cookie of the caller's own, as two readers in
 * turn would do (the folder's cursor follows whoever read last). */
static int read_at(struct vfs_file *dir, uint64_t *cookie, struct file_entry *e)
{
    mutex_lock(&dir->fs->lock);
    int r = dir->fs->ops->readdir(dir, cookie, e);
    mutex_unlock(&dir->fs->lock);
    return r;
}

/*
 * A cookie kept while names come and go stays good: reading on from it
 * gives every name that was there all along and not read yet exactly
 * once, no name twice, and each name added meanwhile once - even when
 * the entry the cookie was taken at is gone and another reader moved the
 * folder's cursor elsewhere.
 */
KTEST(ramfs_readdir_cookie_survives_changes)
{
    struct filesystem *fs = mount_ramfs("/tmp/rcookie");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    enum { N = 200 };
    for (unsigned i = 0; i < N; i++)
        KCHECK_EQ(make_file("/tmp/rcookie", 'f', i), 0);
    struct vfs_file *dir, *other;
    KCHECK_EQ(vfs_open("/tmp/rcookie", FILE_READ, &dir), 0);
    KCHECK_EQ(vfs_open("/tmp/rcookie", FILE_READ, &other), 0);
    static uint8_t seen[N], added_seen[N];
    memset(seen, 0, sizeof seen);
    memset(added_seen, 0, sizeof added_seen);
    uint64_t cookie = 0, cookie2 = 0;
    struct file_entry e;
    unsigned bad = 0;
    for (unsigned i = 0; i < 50; i++) {
        KCHECK_EQ(read_at(dir, &cookie, &e), 1);
        int n = number_of(e.name, 'f');
        if (n < 0 || seen[n]++)
            bad++;
    }
    /* Meanwhile: the entry just read goes (f0049), and one not read yet
     * (f0100); 20 names are added; the other reader reads 150 names. */
    KCHECK_EQ(remove_file("/tmp/rcookie", 'f', 49), 0);
    KCHECK_EQ(remove_file("/tmp/rcookie", 'f', 100), 0);
    for (unsigned i = 0; i < 20; i++)
        KCHECK_EQ(make_file("/tmp/rcookie", 'n', i), 0);
    for (unsigned i = 0; i < 150; i++)
        KCHECK_EQ(read_at(other, &cookie2, &e), 1);
    /* Read on from the cookie. */
    unsigned more = 0;
    while (read_at(dir, &cookie, &e) == 1) {
        int n = number_of(e.name, 'f'), a = number_of(e.name, 'n');
        if (n >= 0 && n != 100 && !seen[n])
            seen[n] = 1;
        else if (a >= 0 && a < 20 && !added_seen[a])
            added_seen[a] = 1;
        else
            bad++;
        more++;
    }
    KCHECK_EQ(bad, 0);
    unsigned missing = 0;
    for (unsigned i = 0; i < N; i++)
        missing += i != 100 && !seen[i];
    for (unsigned i = 0; i < 20; i++)
        missing += !added_seen[i];
    KCHECK_EQ(missing, 0);
    KCHECK_EQ(more, (N - 50 - 1) + 20);
    /* A cookie past everything stays at the end; a cookie of 0 starts over. */
    KCHECK_EQ(read_at(dir, &cookie, &e), 0);
    uint64_t far = UINT64_MAX - 1;
    KCHECK_EQ(read_at(dir, &far, &e), 0);
    uint64_t start = 0;
    KCHECK_EQ(read_at(dir, &start, &e), 1);
    vfs_close(dir);
    vfs_close(other);
    drop_ramfs("/tmp/rcookie");
}

/*
 * Audit 9 (K1003): renames build a folder chain of any depth with short
 * paths - mkdir A; mkdir B; rename A -> B/A; mkdir A; rename B -> A/B;
 * ... - and the unmount freed the tree by recursion, one stack frame a
 * level: 3000 levels overflowed the 16 KiB kernel stack (a guard-page
 * fault, at power-off for /tmp). Unmounted now, iteratively.
 */
KTEST(ramfs_unmount_frees_a_tree_deeper_than_the_stack)
{
    struct filesystem *fs = mount_ramfs("/tmp/rddeep");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(vfs_mkdir("/tmp/rddeep/A"), 0);
    int err = 0;
    for (int i = 0; i < 1500 && err == 0; i++) {
        err = vfs_mkdir("/tmp/rddeep/B");
        if (err == 0)
            err = vfs_rename("/tmp/rddeep/A", "/tmp/rddeep/B/A");
        if (err == 0)
            err = vfs_mkdir("/tmp/rddeep/A");
        if (err == 0)
            err = vfs_rename("/tmp/rddeep/B", "/tmp/rddeep/A/B");
    }
    KCHECK_EQ(err, 0);
    uint64_t pages, inodes;
    ramfs_usage(fs, &pages, &inodes);
    KCHECK_EQ(inodes, 3002u);           /* the root, A, then 3000 levels */
    KCHECK_EQ(vfs_unmount("/tmp/rddeep"), 0);
    vfs_rmdir("/tmp/rddeep");
}

/*
 * Audit 9 (K1004): the files open for writing (and running programs'
 * images) were kept in one table of 256 for the whole machine, so one
 * account holding 256 files open for writing made every other open for
 * writing, and every start of an installed app, fail with -ENOMEM. Now
 * 600 files open for writing at once leave the next open and a running
 * program's mark working, and every entry goes with its last close.
 */
KTEST(files_open_for_writing_have_no_shared_limit_to_fill)
{
    enum { FILES = 600 };
    struct filesystem *fs = mount_ramfs("/tmp/rdwa");
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    struct vfs_file **open = kcalloc(FILES, sizeof *open);
    KCHECK(open != NULL);
    if (open == NULL) {
        vfs_unmount("/tmp/rdwa");
        vfs_rmdir("/tmp/rdwa");
        return;
    }
    uint64_t before = vfs_write_access_entries();
    char path[64];
    int err = 0;
    for (int i = 0; i < FILES && err == 0; i++) {
        ksnprintf(path, sizeof path, "/tmp/rdwa/w%03d", i);
        err = vfs_open(path, FILE_WRITE | FILE_CREATE, &open[i]);
    }
    KCHECK_EQ(err, 0);
    KCHECK(vfs_write_access_entries() >= before + FILES);
    /* Someone else's open for writing and a program's image still work. */
    struct vfs_file *other = NULL, *image = NULL;
    KCHECK_EQ(vfs_open("/tmp/rdwa/other", FILE_WRITE | FILE_CREATE, &other), 0);
    if (other != NULL)
        vfs_close(other);
    KCHECK_EQ(vfs_open("/tmp/rdwa/w000", FILE_READ, &image), 0);
    if (image != NULL) {
        KCHECK_EQ(vfs_deny_write(image), -ETXTBSY);     /* w000 is open for writing */
        vfs_close(image);
    }
    KCHECK_EQ(vfs_open("/tmp/rdwa/other", FILE_READ, &image), 0);
    if (image != NULL) {
        KCHECK_EQ(vfs_deny_write(image), 0);
        struct vfs_file *writer = NULL;
        KCHECK_EQ(vfs_open("/tmp/rdwa/other", FILE_WRITE, &writer), -ETXTBSY);
        vfs_allow_write(image);
        vfs_close(image);
    }
    for (int i = 0; i < FILES; i++)
        if (open[i] != NULL)
            vfs_close(open[i]);
    kfree(open);
    /* Back where it was (a few for whatever the services opened meanwhile). */
    KCHECK(vfs_write_access_entries() <= before + 4);
    KCHECK_EQ(vfs_unmount("/tmp/rdwa"), 0);
    vfs_rmdir("/tmp/rdwa");
}

/*
 * Audit 9 (K1012): /tmp and /dev/shm had no size limit and no share per
 * account: one account could take all their RAM (down to the kernel's 4
 * MiB) and every inode, from everybody. With per-account limits one
 * account stops at its share; another, and root, go on; what is freed
 * comes back to the account.
 */
static long write_pages(const char *path, unsigned pages)
{
    static uint8_t page[4096];
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err < 0)
        return err;
    long total = 0;
    for (unsigned i = 0; i < pages; i++) {
        long n = vfs_write(f, page, sizeof page);
        if (n <= 0)
            break;
        total += n;
    }
    vfs_close(f);
    return total;
}

KTEST(ramfs_one_account_takes_only_its_share)
{
    KCHECK_EQ(vfs_mkdir("/tmp/rdshare"), 0);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 01777);
    KCHECK(fs != NULL);
    if (fs == NULL || vfs_mount("/tmp/rdshare", fs) < 0) {
        if (fs != NULL) {
            fs->ops->unmount(fs);
            kfree(fs);
        }
        vfs_rmdir("/tmp/rdshare");
        return;
    }
    struct ramfs_limits limits = { .max_pages = 64, .max_inodes = 1000, .max_entries = 1000,
                                   .account_pages = 16, .account_inodes = 8 };
    KCHECK_EQ(ramfs_set_limits(fs, &limits), 0);
    struct cred old = cred_set_current((struct cred){ 1234, 1234, 0 });
    /* Pages: 16, then no more. */
    KCHECK_EQ(write_pages("/tmp/rdshare/a-big", 40), 16 * 4096);
    /* Inodes: 8 in all (a-big is one). */
    char path[64];
    int made = 0;
    for (int i = 0; i < 20; i++) {
        ksnprintf(path, sizeof path, "/tmp/rdshare/a-%02d", i);
        struct vfs_file *f;
        if (vfs_open(path, FILE_WRITE | FILE_CREATE, &f) < 0)
            break;
        vfs_close(f);
        made++;
    }
    KCHECK_EQ(made, 7);
    /* Another account has its own share. */
    cred_set_current((struct cred){ 1235, 1235, 0 });
    KCHECK_EQ(write_pages("/tmp/rdshare/b-big", 4), 4 * 4096);
    /* Freed comes back. */
    cred_set_current((struct cred){ 1234, 1234, 0 });
    KCHECK_EQ(vfs_unlink("/tmp/rdshare/a-big"), 0);
    KCHECK_EQ(write_pages("/tmp/rdshare/a-again", 10), 10 * 4096);
    cred_set_current(old);
    /* Root is held only by the whole file system's limit. */
    KCHECK_EQ(write_pages("/tmp/rdshare/root", 100), (64 - 14) * 4096);
    KCHECK_EQ(vfs_unmount("/tmp/rdshare"), 0);
    vfs_rmdir("/tmp/rdshare");
}

/* Fresh review of audit 9: the per-account records were a fixed table of
 * 64, and a 65th account holding something was refused outright. The
 * table grows now: 100 accounts each keep a file, and each is still held
 * to its own share. */
KTEST(ramfs_many_accounts_each_keep_their_share)
{
    KCHECK_EQ(vfs_mkdir("/tmp/rdmany"), 0);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 01777);
    KCHECK(fs != NULL);
    if (fs == NULL || vfs_mount("/tmp/rdmany", fs) < 0) {
        if (fs != NULL) {
            fs->ops->unmount(fs);
            kfree(fs);
        }
        vfs_rmdir("/tmp/rdmany");
        return;
    }
    struct ramfs_limits limits = { .max_pages = 4096, .max_inodes = 1000, .max_entries = 1000,
                                   .account_pages = 2, .account_inodes = 2 };
    KCHECK_EQ(ramfs_set_limits(fs, &limits), 0);
    char path[64];
    int kept = 0, held = 0;
    for (uint32_t u = 0; u < 100; u++) {
        struct cred old = cred_set_current((struct cred){ 2000 + u, 2000 + u, 0 });
        ksnprintf(path, sizeof path, "/tmp/rdmany/u%u", 2000 + u);
        if (write_pages(path, 1) == 4096)
            kept++;
        /* Its share is still its own: a third inode is refused. */
        ksnprintf(path, sizeof path, "/tmp/rdmany/v%u", 2000 + u);
        struct vfs_file *f;
        if (vfs_open(path, FILE_WRITE | FILE_CREATE, &f) == 0)
            vfs_close(f);
        ksnprintf(path, sizeof path, "/tmp/rdmany/w%u", 2000 + u);
        if (vfs_open(path, FILE_WRITE | FILE_CREATE, &f) == 0)
            vfs_close(f);
        else
            held++;
        cred_set_current(old);
    }
    KCHECK_EQ(kept, 100);
    KCHECK_EQ(held, 100);
    for (uint32_t u = 0; u < 100; u++) {
        static const char prefix[] = "uvw";
        for (int k = 0; k < 3; k++) {
            ksnprintf(path, sizeof path, "/tmp/rdmany/%c%u", prefix[k], 2000 + u);
            vfs_unlink(path);
        }
    }
    KCHECK_EQ(vfs_unmount("/tmp/rdmany"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/rdmany"), 0);
}
