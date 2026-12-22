/*
 * tree_test.c - deleting whole trees (fs/tree.h, G8 item 5) and the
 * checked path builder (lib/path_join.h, G8 item 7):
 *
 *   tree_delete_takes_5000_files_in_linear_time
 *       on the RAM file system, ext4 and FAT32: a folder of 5,000 files
 *       goes completely, in about 5000/64 passes; on the RAM file system,
 *       ext4 and FAT32 it takes at most twice five times what 1,000 took (the
 *       one-name-per-pass loop before: 10.8 times on ext4, session.tree);
 *       on FAT32 too since its lookup keeps a hint (K431)
 *   tree_delete_on_fat_reads_each_slot_a_few_times
 *       FAT32's directory slots and cluster-chain steps while 3,000 files
 *       go: a few per file, not a share of the folder (K521)
 *   tree_delete_never_follows_a_link
 *       links to a folder outside, to a file outside, relative and
 *       absolute, and the tree's top being a link: each removed itself,
 *       everything outside still there (RAM file system and ext4)
 *   tree_delete_never_reaches_through_a_swap_or_a_mount
 *       a folder swapped for a link out while the tree is deleted, and a
 *       file system mounted inside: nothing outside or in the mount goes
 *   tree_delete_stops_when_a_folder_keeps_growing
 *       a name added for every one deleted: -EBUSY, not for ever
 *   tree_delete_limits_depth_shreds_files_and_keeps_the_top
 *       deeper than the limit: -ENAMETOOLONG; the look before each unlink
 *       sees every regular file and nothing else; keep_top keeps it
 *   path_join_never_gives_a_cut_path
 */
#include "test/ktest.h"
#include "lib/kprintf.h"
#include "test/ktest_disk.h"
#include "fs/tree.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "proc/cred.h"
#include "lib/path_join.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define RAM_TOP  "/tmp/kttree"          /* on /tmp's RAM file system */
#define OUTSIDE  "/tmp/kttree-out"
#define VOL      "/tmp/kttree-vol"
#define VOL_MIB  128u

static int put(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    size_t size = strlen(text);
    long n = vfs_write(f, text, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

static bool there(const char *path)
{
    struct file_info info;
    return vfs_lstat(path, &info) == 0;
}

/* `folder` made, with `count` empty files (8.3 names: no FAT long names). */
static int fill(const char *folder, uint32_t count)
{
    int err = vfs_mkdir(folder);
    char path[FILE_PATH_MAX];
    for (uint32_t i = 0; err == 0 && i < count; i++) {
        err = path_join(path, sizeof path, "%s/F%07u", folder, i);
        struct vfs_file *f;
        if (err == 0)
            err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
        if (err == 0)
            vfs_close(f);
    }
    return err;
}

/* `folder` of `count` files filled and deleted: how long the deletion took
 * (ns; 0 on failure) and how many passes it read. */
static uint64_t timed_delete(const char *folder, uint32_t count, uint64_t *passes)
{
    if (fill(folder, count) < 0)
        return 0;
    uint64_t p0, d0, p1, d1;
    tree_delete_counts(&p0, &d0);
    uint64_t start = timer_uptime_ns();
    int err = tree_delete(folder, NULL);
    uint64_t took = timer_uptime_ns() - start;
    tree_delete_counts(&p1, &d1);
    *passes = p1 - p0;
    if (err < 0 || there(folder) || d1 - d0 != count)
        return 0;
    return took > 0 ? took : 1;
}

/* ---------------------------------------------------- linear time -- */

static void linear_on(struct ktest_context *ktest_ctx, const char *top, const char *what,
                      bool timed)
{
    char folder[FILE_PATH_MAX];
    KCHECK_EQ(path_join(folder, sizeof folder, "%s/T", top), 0);
    uint64_t passes_1000, passes_5000;
    uint64_t t1000 = timed_delete(folder, 1000, &passes_1000);
    uint64_t t5000 = timed_delete(folder, 5000, &passes_5000);
    if (t1000 == 0 || t5000 == 0)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: a folder was not deleted whole", what);
    KCHECK(t1000 > 0 && t5000 > 0);
    /* The first pass reads the whole folder (counting it); each one after
     * takes a batch; the last finds it empty. */
    KCHECK(passes_5000 <= 5000 / TREE_BATCH + 3);
    KCHECK(passes_1000 <= 1000 / TREE_BATCH + 3);
    /* Linear: five times the files, at most twice five times the time
     * (QEMU's noise). Quadratic was 10-20 times (session.tree). */
    kprintf("      %s: 1,000 files %lu us, 5,000 files %lu us (%lu.%lu times)\n", what,
            t1000 / 1000, t5000 / 1000, t1000 ? t5000 / t1000 : 0,
            t1000 ? (t5000 * 10 / t1000) % 10 : 0);
    if (timed && t5000 > 10 * t1000)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: 1,000 files %lu us, 5,000 files %lu us",
                   what, t1000 / 1000, t5000 / 1000);
}

KTEST(tree_delete_takes_5000_files_in_linear_time)
{
    vfs_mkdir(RAM_TOP);
    linear_on(ktest_ctx, RAM_TOP, "ramfs", true);
    tree_delete(RAM_TOP, NULL);
    static const enum ktest_fs kinds[] = { KTEST_FS_EXT4, KTEST_FS_FAT32 };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        struct ktest_volume v;
        int err = ktest_volume_make(&v, kinds[i], "kttree", (uint64_t)VOL_MIB * 2048, VOL);
        if (err == 0)
            err = ktest_volume_mount(&v);
        KCHECK_EQ(err, 0);
        /* FAT32 too since K431: its lookup reads on from where the last
         * name it found in the folder starts (fs/fat.c, dir_lookup_named);
         * before, each unlink read the folder from its start (n^2). */
        linear_on(ktest_ctx, VOL, ktest_fs_name(kinds[i]), true);
        ktest_volume_drop(&v);
    }
}

/*
 * FAT32's listing goes on where the last batch ended (K521). Before, a
 * batch read from the folder's start read every slot freed before it
 * again (n^2/128 slot reads for n names), and each entry a listing gave
 * walked the folder's cluster chain from its first cluster (n^2 / slots
 * per cluster FAT lookups), as did each removal once the folder's own
 * entry above it had been written. Now both are a small, fixed number per file
 * (the counting pass, the sweep, the closing pass from the start, and
 * each name's own look-up and removal), whatever the folder's size.
 * Counted, not timed: the same answer on every run.
 */
#define SLOTS_FILES 3000u
#define SLOTS_PER_FILE_MAX 20u          /* measured 14; each batch read from
                                         * the start: 35 (PLAN.md K521)    */
#define CHAIN_PER_FILE_MAX 2u           /* measured 0.56; walking from the
                                         * first cluster: 282 (PLAN.md K521) */
#define SLOTS_VOL "/tmp/kttree-slots"

KTEST(tree_delete_on_fat_reads_each_slot_a_few_times)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_FAT32, "kttslots", (uint64_t)VOL_MIB * 2048,
                                SLOTS_VOL);
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    if (err != 0) {
        ktest_volume_drop(&v);
        return;
    }
    struct filesystem *fs = vfs_mounted_at(SLOTS_VOL);
    char folder[FILE_PATH_MAX];
    KCHECK_EQ(path_join(folder, sizeof folder, "%s/T", SLOTS_VOL), 0);
    KCHECK_EQ(fill(folder, SLOTS_FILES), 0);
    uint64_t slots0 = 0, slots1 = 0, chain0 = 0, chain1 = 0, p0, d0, p1, d1;
    KCHECK(fat_steps(fs, &slots0, &chain0));
    tree_delete_counts(&p0, &d0);
    KCHECK_EQ(tree_delete(folder, NULL), 0);
    tree_delete_counts(&p1, &d1);
    KCHECK(fat_steps(fs, &slots1, &chain1));
    KCHECK(!there(folder));
    KCHECK_EQ(d1 - d0, SLOTS_FILES);
    uint64_t slots = slots1 - slots0, chain = chain1 - chain0;
    kprintf("(%u files: %lu slots read, %lu chain steps, %lu passes) ", SLOTS_FILES, slots,
            chain, p1 - p0);
    KCHECK(slots <= (uint64_t)SLOTS_FILES * SLOTS_PER_FILE_MAX);
    KCHECK(chain <= (uint64_t)SLOTS_FILES * CHAIN_PER_FILE_MAX);
    KCHECK(p1 - p0 <= SLOTS_FILES / TREE_BATCH + 3);
    KCHECK_EQ(ktest_volume_unmount(&v), 0);     /* nothing left open */
    ktest_volume_drop(&v);
}

/* ------------------------------------------------------------- links -- */

/* OUTSIDE with a file, and at `top` a tree whose links lead there. */
static int links_up(const char *top)
{
    char path[FILE_PATH_MAX];
    int err = vfs_mkdir(OUTSIDE);
    if (err == 0)
        err = put(OUTSIDE "/keep", "keep me");
    if (err == 0)
        err = vfs_mkdir(OUTSIDE "/inner");
    if (err == 0)
        err = put(OUTSIDE "/inner/keep", "keep me too");
    if (err == 0)
        err = vfs_mkdir(top);
    static const char *const dirs[] = { "a", "a/b" };
    for (size_t i = 0; err == 0 && i < 2; i++)
        if ((err = path_join(path, sizeof path, "%s/%s", top, dirs[i])) == 0)
            err = vfs_mkdir(path);
    static const char *const files[] = { "f", "a/f", "a/b/f" };
    for (size_t i = 0; err == 0 && i < 3; i++)
        if ((err = path_join(path, sizeof path, "%s/%s", top, files[i])) == 0)
            err = put(path, "mine");
    /* Absolute and relative, to the folder and to a file, at each level. */
    static const char *const links[][2] = {
        { OUTSIDE, "out" }, { OUTSIDE "/keep", "a/outfile" },
        { OUTSIDE "/inner", "a/b/inner" }, { "../../../kttree-out", "a/b/rel" },
    };
    for (size_t i = 0; err == 0 && i < sizeof links / sizeof links[0]; i++)
        if ((err = path_join(path, sizeof path, "%s/%s", top, links[i][1])) == 0)
            err = vfs_symlink(links[i][0], path);
    return err;
}

static void outside_intact(struct ktest_context *ktest_ctx)
{
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUTSIDE "/keep", 64, &data, &size), 0);
    KCHECK(size == 7 && memcmp(data, "keep me", 7) == 0);
    kfree(data);
    KCHECK(there(OUTSIDE "/inner/keep"));
}

static void links_on(struct ktest_context *ktest_ctx, const char *top)
{
    KCHECK_EQ(links_up(top), 0);
    KCHECK_EQ(tree_delete(top, NULL), 0);
    KCHECK(!there(top));
    outside_intact(ktest_ctx);
    /* The top itself a link: the link goes, not what it leads to. */
    char link[FILE_PATH_MAX];
    KCHECK_EQ(path_join(link, sizeof link, "%s-link", top), 0);
    KCHECK_EQ(vfs_symlink(OUTSIDE, link), 0);
    KCHECK_EQ(tree_delete(link, NULL), 0);
    KCHECK(!there(link));
    outside_intact(ktest_ctx);
    KCHECK_EQ(tree_delete(OUTSIDE, NULL), 0);
}

KTEST(tree_delete_never_follows_a_link)
{
    tree_delete(OUTSIDE, NULL);
    links_on(ktest_ctx, RAM_TOP);
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_EXT4, "kttree", (uint64_t)VOL_MIB * 2048, VOL);
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    links_on(ktest_ctx, VOL "/T");
    tree_delete(OUTSIDE, NULL);
    ktest_volume_drop(&v);
}

/* ------------------------------------------------- swaps and mounts -- */

/* The confined lookups' test hook (fs/vfs.h): at call `at`, RAM_TOP/a is
 * swapped for a link to OUTSIDE - absolute, or relative and leading out. */
struct swap_state {
    uint32_t calls, at;
    bool relative;
    int err;
};

static void swap_hook(void *arg)
{
    struct swap_state *s = arg;
    if (++s->calls != s->at)
        return;
    s->err = vfs_rename(RAM_TOP "/a", RAM_TOP "/a_real");
    if (s->err == 0)
        s->err = vfs_symlink(s->relative ? "../kttree-out" : OUTSIDE, RAM_TOP "/a");
}

KTEST(tree_delete_never_reaches_through_a_swap_or_a_mount)
{
    tree_delete(OUTSIDE, NULL);
    tree_delete(RAM_TOP, NULL);
    /* At every point of the walk, both kinds of link: whatever the
     * deletion answers, nothing outside goes. */
    static struct swap_state s;         /* (static: a failed check returns
                                         * with the hook gone, see below) */
    for (uint32_t at = 1; at <= 24; at++) {
        for (int relative = 0; relative < 2; relative++) {
            KCHECK_EQ(links_up(RAM_TOP), 0);
            s = (struct swap_state){ .at = at, .relative = relative != 0 };
            vfs_beneath_set_test_hook(swap_hook, &s);
            int err = tree_delete(RAM_TOP, NULL);
            vfs_beneath_set_test_hook(NULL, NULL);
            /* (-ENOENT: the walk was past `a` already; nothing swapped.) */
            KCHECK(s.err == 0 || s.err == -ENOENT);
            KCHECK(err == 0 || err == -EXDEV || err == -ENOTDIR || err == -ELOOP ||
                   err == -ENOENT);
            outside_intact(ktest_ctx);
            int rest = tree_delete(RAM_TOP, NULL);      /* the rest, without the race */
            KCHECK(rest == 0 || (rest == -ENOENT && err == 0));
            KCHECK(!there(RAM_TOP));
            outside_intact(ktest_ctx);
            KCHECK_EQ(tree_delete(OUTSIDE, NULL), 0);
        }
    }

    /* A file system mounted inside: never deleted through. */
    KCHECK_EQ(vfs_mkdir(RAM_TOP), 0);
    KCHECK_EQ(put(RAM_TOP "/f", "mine"), 0);
    KCHECK_EQ(vfs_mkdir(RAM_TOP "/m"), 0);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    KCHECK_EQ(vfs_mount(RAM_TOP "/m", fs), 0);
    KCHECK_EQ(put(RAM_TOP "/m/theirs", "theirs"), 0);
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), -EXDEV);
    KCHECK(there(RAM_TOP "/m/theirs"));
    KCHECK_EQ(vfs_unmount(RAM_TOP "/m"), 0);
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), 0);
}

/* ------------------------------------------------------- growing -- */

static void grow_hook(void *arg)
{
    uint32_t *n = arg;
    char path[FILE_PATH_MAX];
    if (path_join(path, sizeof path, RAM_TOP "/G%07u", (*n)++) == 0)
        put(path, "more");
}

KTEST(tree_delete_stops_when_a_folder_keeps_growing)
{
    tree_delete(RAM_TOP, NULL);
    KCHECK_EQ(fill(RAM_TOP, 100), 0);
    static uint32_t added;
    added = 0;
    vfs_beneath_set_test_hook(grow_hook, &added);
    int err = tree_delete(RAM_TOP, NULL);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(err, -EBUSY);
    KCHECK(added > 0);
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), 0);   /* nothing adding now: all of it */
    KCHECK(!there(RAM_TOP));
}

/* ------------------------------------- depth, the look, keep_top -- */

static uint32_t looked;

static int look(struct vfs_file *file, const struct file_info *info, void *arg)
{
    (void)arg;
    if (info->type == FILE_TYPE_FILE && file != NULL)
        looked++;
    else
        looked += 1000;                 /* anything else: wrong */
    return 0;
}

KTEST(tree_delete_limits_depth_shreds_files_and_keeps_the_top)
{
    tree_delete(RAM_TOP, NULL);
    tree_delete(OUTSIDE, NULL);
    /* 34 levels below the top: deeper than TREE_DEPTH_MAX (32). */
    char path[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(RAM_TOP), 0);
    strlcpy(path, RAM_TOP, sizeof path);
    for (int i = 0; i < 34; i++) {
        size_t n = strlen(path);
        KCHECK(n + 3 < sizeof path);
        memcpy(path + n, "/d", 3);
        KCHECK_EQ(vfs_mkdir(path), 0);
    }
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), -ENAMETOOLONG);
    struct tree_delete deep = { 40, NULL, NULL, false };
    KCHECK_EQ(tree_delete(RAM_TOP, &deep), 0);

    /* The look before each unlink: the three files, not the links. */
    KCHECK_EQ(links_up(RAM_TOP), 0);
    looked = 0;
    struct tree_delete shred = { 0, look, NULL, true };
    KCHECK_EQ(tree_delete(RAM_TOP, &shred), 0);
    KCHECK_EQ(looked, 3);
    KCHECK(there(RAM_TOP));                     /* keep_top */
    struct vfs_file *dir;
    struct file_entry e;
    KCHECK_EQ(vfs_open(RAM_TOP, FILE_READ | FILE_DIRECTORY, &dir), 0);
    int r;
    bool empty = true;
    while ((r = vfs_readdir(dir, &e)) == 1)
        empty = empty && (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0);
    vfs_close(dir);
    KCHECK(empty);
    outside_intact(ktest_ctx);
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), 0);
    KCHECK_EQ(tree_delete(OUTSIDE, NULL), 0);
    KCHECK_EQ(tree_delete(RAM_TOP, NULL), -ENOENT);
}

/* ------------------------------------------------------- path_join -- */

KTEST(path_join_never_gives_a_cut_path)
{
    char out[16];
    KCHECK_EQ(path_join(out, sizeof out, "%s/%s", "/home", "alice"), 0);
    KCHECK_STR_EQ(out, "/home/alice");
    /* 15 characters fit (and the '\0'); 16 don't: nothing, not "/home/alexandr". */
    KCHECK_EQ(path_join(out, sizeof out, "/home/%s", "alexandr"), 0);
    KCHECK_EQ(strlen(out), 14);
    KCHECK_EQ(path_join(out, sizeof out, "/home/%s", "alexandra"), 0);
    KCHECK_EQ(path_join(out, sizeof out, "/home/%s", "alexandrax"), -ENAMETOOLONG);
    KCHECK_STR_EQ(out, "");
    KCHECK_EQ(path_join(out, 0, "x"), -EINVAL);
}
