/*
 * ramfs_test.c - big folders on a RAM volume (K143): readdir reads every
 * name once in a linear number of steps, also while names come and go,
 * and a name lookup is found by the folder's hash table.
 *
 * Each test mounts a ramfs of its own under /tmp, so the work counted
 * (ramfs_steps) is only its own.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "mm/kheap.h"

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
