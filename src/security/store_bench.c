/*
 * store_bench.c - what the security store's paths cost (suite
 * security.store; G8, PLAN.md, docs/BENCHMARKS.md). Written before G8
 * changed them, so the same labels measure the old code and the new.
 *
 *   replace_256          a store file of 256 bytes saved whole
 *                        (security_store_replace) on a FAT32 RAM disk, as
 *                        the store is on a system disk without encrypted
 *                        homes. No security service runs in a test boot,
 *                        so this is the kernel's own write: the path G8
 *                        made power-cut safe (a sync before the replace)
 *   replace_8k           the same with 8 KiB, the accounts file's largest
 *   account_check        account_check_password end to end: the request
 *                        to accountk and back, with the test boot's
 *                        PBKDF2 iterations (2), so the channel and the
 *                        checks around it dominate, not the hash
 *   account_check_wrong  the same with a wrong password (the test boot
 *                        has no waits after one)
 *   app_check_100_files  `apps check` (apps_check_files) of an app of
 *                        100 files of 4 KiB on a RAM file system: every
 *                        file hashed - what one SECURITY_APP_CHECK costs,
 *                        the cost G8's per-account limit bounds
 *
 * Everything is the benchmark's own (a RAM disk, a RAM file system, the
 * account "ktbench") and is taken away before the suite returns; the real
 * store is attached again as it was.
 */
#include "test/kbench.h"
#include "security/security.h"
#include "security/apps.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define FAT_TOP     "/tmp/kbsecfat"
#define APP_TOP     "/tmp/kbsecapps"
#define APP_FILES   100
#define APP_FILE_SIZE 4096

struct saved_store {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
};

static void store_back(const struct saved_store *s)
{
    if (s->fs != NULL)
        security_store_attach(s->fs, s->mount, s->folder);
    else
        security_store_detach();
}

struct replace_arg {
    const void *data;
    size_t size;
    int err;
};

static void replace(void *arg, uint64_t n)
{
    struct replace_arg *r = arg;
    for (uint64_t i = 0; i < n && r->err == 0; i++)
        r->err = security_store_replace("kbench-file", r->data, r->size);
}

static void bench_replace(struct kbench_context *kb)
{
    struct block_device *disk = ramdisk_create("kbsecfat", 40u * 2048);
    if (disk == NULL) {
        kbench_fail(kb, "no memory for a RAM disk");
        return;
    }
    struct saved_store saved;
    security_store_test_get(&saved.fs, saved.mount, saved.folder);
    bool registered = block_register(disk) == 0;
    bool mounted = registered && fat_format(disk, "KBSEC") == 0 &&
                   storage_mount(disk, FAT_TOP, NULL) == 0;
    struct filesystem *fs = mounted ? vfs_mounted_at(FAT_TOP) : NULL;
    if (fs == NULL || vfs_mkdir(FAT_TOP "/Kovalen") < 0 ||
        vfs_mkdir(FAT_TOP "/Kovalen/System") < 0) {
        kbench_fail(kb, "can't make a FAT32 RAM disk with a store folder");
    } else {
        security_store_attach(fs, FAT_TOP, "Kovalen/System");
        static uint8_t data[8192];
        for (size_t i = 0; i < sizeof data; i++)
            data[i] = (uint8_t)('a' + i % 26);
        struct replace_arg small = { data, 256, 0 }, large = { data, sizeof data, 0 };
        kbench_time(kb, "replace_256", replace, &small);
        kbench_time(kb, "replace_8k", replace, &large);
        if (small.err < 0 || large.err < 0)
            kbench_fail(kb, "a store write failed: %s",
                        error_name(small.err < 0 ? small.err : large.err));
        store_back(&saved);
    }
    if (mounted)
        storage_unmount(FAT_TOP);
    vfs_rmdir(FAT_TOP);
    if (registered)
        block_unregister(disk);
    ramdisk_destroy(disk);
}

struct check_arg {
    const char *password;
    int want, err;
};

static void check(void *arg, uint64_t n)
{
    struct check_arg *c = arg;
    for (uint64_t i = 0; i < n && c->err == c->want; i++)
        c->err = account_check_password("ktbench", c->password, NULL);
}

static void bench_accounts(struct kbench_context *kb)
{
    if (!accounts_service_attached()) {
        kbench_fail(kb, "no account service runs");
        return;
    }
    account_delete("ktbench");                  /* (an earlier run that failed) */
    int err = account_create("ktbench", "bench password", NULL);
    if (err < 0) {
        kbench_fail(kb, "can't make the account ktbench: %s", error_name(err));
        return;
    }
    struct check_arg right = { "bench password", 0, 0 };
    struct check_arg wrong = { "not it", -EACCES, -EACCES };
    kbench_time(kb, "account_check", check, &right);
    kbench_time(kb, "account_check_wrong", check, &wrong);
    if (right.err != 0 || wrong.err != -EACCES)
        kbench_fail(kb, "a password check went wrong: %s / %s", error_name(right.err),
                    error_name(wrong.err));
    account_delete("ktbench");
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

/* kbapp: /bin/hello as its program, app.conf, and 98 files of 4 KiB. */
static int install_app(void)
{
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX];
    int err = apps_begin("kbapp", staging);
    if (err < 0)
        return err;
    void *image = NULL;
    size_t size = 0;
    err = vfs_read_whole("/bin/hello", 4u << 20, &image, &size);
    ksnprintf(path, sizeof path, "%s/kbapp", staging);
    if (err == 0)
        err = put(path, image, size);
    kfree(image);
    static const char conf[] = "name = kbapp\nversion = 1\nprogram = kbapp\n";
    ksnprintf(path, sizeof path, "%s/app.conf", staging);
    if (err == 0)
        err = put(path, conf, sizeof conf - 1);
    static uint8_t block[APP_FILE_SIZE];
    for (unsigned i = 0; err == 0 && i < APP_FILES - 2; i++) {
        memset(block, (int)i, sizeof block);
        ksnprintf(path, sizeof path, "%s/data-%03u", staging, i);
        err = put(path, block, sizeof block);
    }
    if (err < 0) {
        apps_abort(staging);
        return err;
    }
    return apps_commit("kbapp", staging, "kbapp");
}

struct app_arg {
    char *out;
    long result;
};

static void app_check(void *arg, uint64_t n)
{
    struct app_arg *a = arg;
    for (uint64_t i = 0; i < n && a->result == 0; i++)
        a->result = apps_check_files("kbapp", a->out, 4096);
}

static void bench_apps(struct kbench_context *kb)
{
    struct saved_store saved;
    security_store_test_get(&saved.fs, saved.mount, saved.folder);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (fs == NULL) {
        kbench_fail(kb, "no memory for a RAM file system");
        return;
    }
    vfs_mkdir(APP_TOP);
    if (vfs_mount(APP_TOP, fs) < 0) {
        kbench_fail(kb, "can't mount a RAM file system at " APP_TOP);
        vfs_rmdir(APP_TOP);
        return;
    }
    vfs_mkdir(APP_TOP "/Kovalen");
    vfs_mkdir(APP_TOP "/Kovalen/System");
    vfs_mkdir(APP_TOP "/Kovalen/Apps");
    vfs_chmod(APP_TOP "/Kovalen/System", 0700);
    apps_attach(fs, APP_TOP "/Kovalen/Apps");
    security_store_attach(fs, APP_TOP, "Kovalen/System");
    int err = install_app();
    char *out = kmalloc(4096);
    if (err < 0 || out == NULL) {
        kbench_fail(kb, "can't install a 100-file app: %s",
                    error_name(err < 0 ? err : -ENOMEM));
    } else {
        struct app_arg a = { out, 0 };
        kbench_time(kb, "app_check_100_files", app_check, &a);
        if (a.result != 0)
            kbench_fail(kb, "apps check found %ld differences (%s)", a.result,
                        a.result < 0 ? error_name((int)a.result) : out);
    }
    kfree(out);
    apps_remove("kbapp");
    apps_detach();
    store_back(&saved);
    vfs_unmount(APP_TOP);                       /* the RAM file system goes with it */
    vfs_rmdir(APP_TOP);
}

KBENCH(security_store)
{
    bench_replace(kb);
    bench_accounts(kb);
    bench_apps(kb);
}
