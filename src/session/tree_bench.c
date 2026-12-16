/*
 * tree_bench.c - what a session's folders cost to clear away: G8 item 5
 * (PLAN.md; docs/BENCHMARKS.md), the "before" and "after" of the batched
 * tree deletion, and G8 item 7 (d), the locks the logout and an app
 * install hold.
 *
 *   session.tree   - a folder of 100, 1,000 and 5,000 empty files deleted
 *                    whole (homes_delete_tree: what deleting an account's
 *                    files, the vault's shred and the apps' folders do) on
 *                    a FAT32 and an ext4 volume on a RAM disk, and on the
 *                    RAM file system (what the logout's /tmp cleanup does);
 *                    time per file, judged.
 *                  - homes_holders() (the logout and `homes release` name
 *                    the programs with files open) with 0, 16 and 64
 *                    sleeping programs: one walk over every process.
 *                  - the installed apps' lock (security/apps.c, apps_mutex)
 *                    while an app of 16 MiB is installed: how long another
 *                    caller waits for it (apps_available again and again,
 *                    on another thread) - what an app starting meanwhile waits.
 *
 * Names are 8.3 (F0000001), as in fs_bench.c: FAT stores no long name for
 * them, so the directory code is measured and not the alias rule.
 *
 * Every return is checked; a failure ends the case with kbench_fail.
 * Nothing is left behind: the volumes are unmounted and their RAM disks
 * freed, the programs ended and collected, the apps' test store detached
 * and the real one put back.
 */
#include "test/kbench.h"
#include "test/ktest_disk.h"
#include "session/homes.h"
#include "security/security.h"
#include "security/apps.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define MOUNT       "/tmp/kbtree"
#define RAM_FOLDER  "/tmp/kbtree-ram"
#define DISK_MIB    256u
#define MIB_SECTORS 2048u
#define SAMPLES     3u
#define HOLDERS_MAX 64u
#define APP_MIB     16u
#define APPS_TOP    "/tmp/kbtree-apps"
#define APPS_DIR    APPS_TOP "/Kovalen/Apps"

/* ----------------------------------------------------- tree deletion -- */

/* `folder` with `count` empty files F0000000... in it. */
static int fill(const char *folder, uint32_t count)
{
    int err = vfs_mkdir(folder);
    if (err < 0)
        return err;
    char path[FILE_PATH_MAX];
    for (uint32_t i = 0; i < count; i++) {
        if ((size_t)ksnprintf(path, sizeof path, "%s/F%07u", folder, i) >= sizeof path)
            return -ENAMETOOLONG;
        struct vfs_file *f;
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
        if (err < 0)
            return err;
        vfs_close(f);
    }
    return 0;
}

/* SAMPLES times: fill `root`/T with `count` files, then time its deletion.
 * Reported per file. */
static void delete_case(struct kbench_context *kb, const char *root, const char *label,
                        uint32_t count)
{
    char folder[FILE_PATH_MAX];
    ksnprintf(folder, sizeof folder, "%s/T", root);
    uint64_t ps[SAMPLES];
    for (uint32_t s = 0; s < SAMPLES; s++) {
        int err = fill(folder, count);
        if (err < 0) {
            homes_delete_tree(folder);
            kbench_fail(kb, "%s: filling %s failed (%s)", label, folder, error_name(err));
            return;
        }
        uint64_t start = kbench_now_ns();
        err = homes_delete_tree(folder);
        uint64_t took = kbench_now_ns() - start;
        struct file_info info;
        if (err == 0 && vfs_lstat(folder, &info) != -ENOENT)
            err = -EEXIST;
        if (err < 0) {
            kbench_fail(kb, "%s: deleting %s failed (%s)", label, folder, error_name(err));
            return;
        }
        ps[s] = took * 1000u / count;
    }
    kbench_time_samples(kb, label, ps, SAMPLES, count);
}

static void on_volume(struct kbench_context *kb, enum ktest_fs kind, const char *kind_name)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, kind, "kbtree", (uint64_t)DISK_MIB * MIB_SECTORS, MOUNT);
    if (err == 0)
        err = ktest_volume_mount(&v);
    if (err < 0) {
        ktest_volume_drop(&v);
        kbench_fail(kb, "%s: no volume (%s)", kind_name, error_name(err));
        return;
    }
    static const uint32_t sizes[] = { 100, 1000, 5000 };
    char label[64];
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        ksnprintf(label, sizeof label, "%s_delete_%u", kind_name, sizes[i]);
        delete_case(kb, MOUNT, label, sizes[i]);
    }
    ktest_volume_drop(&v);
}

/* The logout's /tmp cleanup: the RAM file system. */
static void on_ramfs(struct kbench_context *kb)
{
    int err = vfs_mkdir(RAM_FOLDER);
    if (err < 0) {
        kbench_fail(kb, "ramfs: %s (%s)", RAM_FOLDER, error_name(err));
        return;
    }
    delete_case(kb, RAM_FOLDER, "ramfs_delete_1000", 1000);
    delete_case(kb, RAM_FOLDER, "ramfs_delete_5000", 5000);
    vfs_rmdir(RAM_FOLDER);
}

/* ------------------------------------------------------------ holders -- */

static void holders_case(struct kbench_context *kb, uint32_t programs)
{
    struct process **list = kzalloc(sizeof *list * HOLDERS_MAX);
    if (list == NULL) {
        kbench_fail(kb, "holders: no memory");
        return;
    }
    const char *argv[] = { "spin", "sleep" };
    int err = 0;
    uint32_t started = 0;
    for (; started < programs && err == 0; started++)
        err = process_spawn("spin", argv, 2, NULL, &list[started]);
    if (err < 0)
        started--;
    struct filesystem *fs = vfs_mounted_at("/tmp");
    char busy[160];
    if (err == 0) {
        kbench_latency_begin(kb);
        for (int i = 0; i < 200; i++) {
            uint64_t start = kbench_now_ns();
            homes_holders(fs, busy, sizeof busy);
            kbench_record(kb, kbench_now_ns() - start);
        }
        char label[48];
        ksnprintf(label, sizeof label, "holders_%u_programs", programs);
        kbench_latency_end(kb, label);
    }
    for (uint32_t i = 0; i < started; i++) {
        process_kill(list[i]);
        int code;
        process_wait(list[i], &code, false, WAIT_FOREVER);
        process_release(list[i]);
    }
    kfree(list);
    if (err < 0)
        kbench_fail(kb, "holders: spin did not start (%s)", error_name(err));
}

/* -------------------------------------------------- the apps' lock -- */

struct prober {
    volatile bool stop;
    struct kbench_context *kb;
    uint64_t calls, longest;
};

static int probe(void *arg)
{
    struct prober *p = arg;
    while (!__atomic_load_n(&p->stop, __ATOMIC_ACQUIRE)) {
        uint64_t start = kbench_now_ns();
        apps_available();
        uint64_t took = kbench_now_ns() - start;
        kbench_record(p->kb, took);
        p->calls++;
        if (took > p->longest)
            p->longest = took;
        thread_yield();
    }
    return 0;
}

static int write_big(const char *path, uint32_t mib)
{
    uint8_t *chunk = kmalloc(1u << 20);
    if (chunk == NULL)
        return -ENOMEM;
    for (size_t i = 0; i < (1u << 20); i++)
        chunk[i] = (uint8_t)(i * 31u);
    struct vfs_file *f = NULL;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    for (uint32_t m = 0; err == 0 && m < mib; m++) {
        long w = vfs_write(f, chunk, 1u << 20);
        err = w < 0 ? (int)w : w == (1 << 20) ? 0 : -EIO;
    }
    if (f != NULL)
        vfs_close(f);
    kfree(chunk);
    return err;
}

static int copy_hello(const char *to)
{
    void *image;
    size_t size;
    int err = vfs_read_whole("/bin/hello", 4u << 20, &image, &size);
    if (err < 0)
        return err;
    struct vfs_file *f;
    err = vfs_open(to, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long w = vfs_write(f, image, size);
        err = w < 0 ? (int)w : (size_t)w == size ? 0 : -EIO;
        vfs_close(f);
    }
    kfree(image);
    return err;
}

static void apps_lock_case(struct kbench_context *kb)
{
    struct filesystem *saved_fs;
    char *saved = kmalloc(2 * FILE_PATH_MAX);
    if (saved == NULL) {
        kbench_fail(kb, "apps: no memory");
        return;
    }
    security_store_test_get(&saved_fs, saved, saved + FILE_PATH_MAX);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    int err = fs == NULL ? -ENOMEM : 0;
    vfs_mkdir(APPS_TOP);
    if (err == 0 && (err = vfs_mount(APPS_TOP, fs)) < 0) {
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
    }
    bool mounted = err == 0;
    if (err == 0)
        err = vfs_mkdir(APPS_TOP "/Kovalen");
    if (err == 0)
        err = vfs_mkdir(APPS_TOP "/Kovalen/System");
    if (err == 0)
        err = vfs_mkdir(APPS_DIR);
    if (err == 0) {
        apps_attach(fs, APPS_DIR);
        security_store_attach(fs, APPS_TOP, "Kovalen/System");
    }
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX];
    if (err == 0)
        err = apps_begin("kbbig", staging);
    if (err == 0) {
        ksnprintf(path, sizeof path, "%s/kbbig", staging);
        err = copy_hello(path);
    }
    if (err == 0) {
        ksnprintf(path, sizeof path, "%s/data.bin", staging);
        err = write_big(path, APP_MIB);
    }
    struct prober p = { .stop = false, .kb = kb };
    uint64_t commit_ns = 0;
    if (err == 0) {
        kbench_latency_begin(kb);
        struct thread *t = thread_create("kbench apps probe", probe, &p);
        if (t == NULL) {
            err = -ENOMEM;
        } else {
            thread_sleep_ms(5);
            uint64_t start = kbench_now_ns();
            err = apps_commit("kbbig", staging, "kbbig");
            commit_ns = kbench_now_ns() - start;
            __atomic_store_n(&p.stop, true, __ATOMIC_RELEASE);
            thread_join(t);
        }
        kbench_latency_end(kb, "apps_lock_wait_during_16MiB_install");
        kbench_value(kb, "apps_install_16MiB_ms", "ms", commit_ns / 1000000u);
        kbench_value(kb, "apps_lock_longest_wait_us", "us", p.longest / 1000u);
        if (err == 0)
            err = apps_remove("kbbig");
    }
    if (mounted) {
        apps_detach();
        if (saved_fs != NULL)
            security_store_attach(saved_fs, saved, saved + FILE_PATH_MAX);
        else
            security_store_detach();
        vfs_unmount(APPS_TOP);
    }
    vfs_rmdir(APPS_TOP);
    kfree(saved);
    if (err < 0)
        kbench_fail(kb, "apps: the install failed (%s)", error_name(err));
}

KBENCH(session_tree)
{
    on_volume(kb, KTEST_FS_FAT32, "fat32");
    on_volume(kb, KTEST_FS_EXT4, "ext4");
    on_ramfs(kb);
    holders_case(kb, 0);
    holders_case(kb, 16);
    holders_case(kb, HOLDERS_MAX);
    apps_lock_case(kb);
}
