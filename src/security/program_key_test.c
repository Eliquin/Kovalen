/*
 * program_key_test.c - the boot programs' keys (security/program_key.h,
 * K814) on a security store of the test's own: a RAM file system at
 * /tmp/ktpkey with Kovalen/System in it, attached in place of the real
 * one and put back after (random_seed_test.c's fixture).
 *
 * Who may have a key (never an agent, only /bin), that a key is per
 * account and per program, that the master is kept in the store and the
 * same key comes back after a "restart", that this boot's master is
 * carried into a store that has none (K822's move), that a damaged
 * master is kept aside and never reused, a read-only store, and that a
 * master read on one store is never taken for another's.
 */
#include "test/ktest.h"
#include "security/program_key.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "proc/cred.h"

#define TOP     "/tmp/ktpkey"
#define TOP2    "/tmp/ktpkey2"
#define STORE   "/Kovalen/System"
#define KEYFILE STORE "/" PROGRAM_KEY_FILE

struct fixture {
    struct filesystem *fs, *saved_fs;
    char *saved_mount, *saved_folder;
    uint8_t boot[PROGRAM_KEY_SIZE];
    bool had_boot;
};

static bool mount_store(const char *top, struct filesystem **out)
{
    char path[FILE_PATH_MAX];
    *out = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (*out == NULL || vfs_mkdir(top) < 0 || vfs_mount(top, *out) < 0)
        return false;
    ksnprintf(path, sizeof path, "%s/Kovalen", top);
    vfs_mkdir(path);
    ksnprintf(path, sizeof path, "%s/Kovalen/System", top);
    vfs_mkdir(path);
    return true;
}

static void unmount_store(struct ktest_context *ktest_ctx, const char *top)
{
    int unmounted = vfs_unmount(top);
    for (int i = 0; i < 50 && unmounted == -EBUSY; i++) {
        thread_sleep_ms(100);
        unmounted = vfs_unmount(top);
    }
    KCHECK_EQ(unmounted, 0);
    vfs_rmdir(top);
}

/* `attach`: the test's store is attached; else none at all. */
static bool setup(struct fixture *f, bool attach)
{
    memset(f, 0, sizeof *f);
    f->saved_mount = kmalloc(2 * FILE_PATH_MAX);
    if (f->saved_mount == NULL)
        return false;
    f->saved_folder = f->saved_mount + FILE_PATH_MAX;
    security_store_test_get(&f->saved_fs, f->saved_mount, f->saved_folder);
    if (!mount_store(TOP, &f->fs)) {
        kfree(f->saved_mount);
        return false;
    }
    if (attach)
        security_store_attach(f->fs, TOP, "Kovalen/System");
    else
        security_store_detach();
    program_key_test_reset(f->boot, &f->had_boot);      /* a new boot */
    return true;
}

static void teardown(struct ktest_context *ktest_ctx, struct fixture *f)
{
    f->fs->read_only = false;
    if (f->saved_fs != NULL)
        security_store_attach(f->saved_fs, f->saved_mount, f->saved_folder);
    else
        security_store_detach();
    program_key_test_restore_boot(f->boot, f->had_boot);
    unmount_store(ktest_ctx, TOP);
    kfree(f->saved_mount);
}

static int key(uint32_t uid, const char *path, uint8_t out[PROGRAM_KEY_SIZE])
{
    return program_key_for(uid, 0, true, path, out);
}

static bool file_there(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

KTEST(program_key_is_only_for_boot_programs_never_agents)
{
    uint8_t k[PROGRAM_KEY_SIZE];
    KCHECK_EQ(program_key_for(1000, 7, true, "/bin/transferk", k), -EACCES);
    KCHECK_EQ(program_key_for(1000, 0, false, "/bin/transferk", k), -EPERM);
    KCHECK_EQ(program_key_for(1000, 0, true, "/disk/transferk", k), -EPERM);
    KCHECK_EQ(program_key_for(1000, 0, true, NULL, k), -EPERM);
}

KTEST(program_key_is_per_account_and_program_and_survives_a_restart)
{
    struct fixture f;
    KCHECK(setup(&f, true));
    uint8_t a[PROGRAM_KEY_SIZE], again[PROGRAM_KEY_SIZE], other_uid[PROGRAM_KEY_SIZE],
            other_prog[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", a), 0);
    KCHECK_EQ(key(1000, "/bin/transferk", again), 0);
    KCHECK(memcmp(a, again, sizeof a) == 0);
    KCHECK_EQ(key(1001, "/bin/transferk", other_uid), 0);
    KCHECK_EQ(key(1000, "/bin/transfertest", other_prog), 0);
    KCHECK(memcmp(a, other_uid, sizeof a) != 0);
    KCHECK(memcmp(a, other_prog, sizeof a) != 0);
    /* Kept in the store, in its one spelling. */
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(TOP KEYFILE, 4096, &data, &size), 0);
    KCHECK_EQ(size, PROGRAM_KEY_FILE_SIZE);
    KCHECK(data != NULL && memcmp(data, PROGRAM_KEY_MAGIC, sizeof PROGRAM_KEY_MAGIC - 1) == 0);
    kfree(data);
    KCHECK(!file_there(TOP KEYFILE ".new"));
    /* A restart: this boot's master is gone; the store's comes back. */
    uint8_t scratch[PROGRAM_KEY_SIZE];
    bool had;
    program_key_test_reset(scratch, &had);
    KCHECK_EQ(key(1000, "/bin/transferk", again), 0);
    KCHECK(memcmp(a, again, sizeof a) == 0);
    teardown(ktest_ctx, &f);
}

/* Homes in RAM first (no store), then Keep files brings a store with no
 * master (K822): what was sealed before still opens. */
KTEST(program_key_carries_this_boots_master_into_a_new_store)
{
    struct fixture f;
    KCHECK(setup(&f, false));
    uint8_t before[PROGRAM_KEY_SIZE], after[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", before), 0);
    KCHECK(!file_there(TOP KEYFILE));
    security_store_attach(f.fs, TOP, "Kovalen/System");
    KCHECK_EQ(key(1000, "/bin/transferk", after), 0);
    KCHECK(memcmp(before, after, sizeof before) == 0);
    KCHECK(file_there(TOP KEYFILE));
    teardown(ktest_ctx, &f);
}

KTEST(program_key_keeps_a_damaged_master_aside_and_never_uses_it)
{
    struct fixture f;
    KCHECK(setup(&f, true));
    uint8_t first[PROGRAM_KEY_SIZE], now[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", first), 0);
    /* One digit made upper case: no longer the one spelling. */
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(TOP KEYFILE, 4096, &data, &size), 0);
    char *text = data;
    size_t at = sizeof PROGRAM_KEY_MAGIC - 1;
    while (at < size && !(text[at] >= 'a' && text[at] <= 'f'))
        at++;
    KCHECK(at < size);
    text[at] = (char)(text[at] - 'a' + 'A');
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, PROGRAM_KEY_FILE, text, size),
              0);
    kfree(data);
    uint8_t scratch[PROGRAM_KEY_SIZE];
    bool had;
    program_key_test_reset(scratch, &had);              /* a restart */
    KCHECK_EQ(key(1000, "/bin/transferk", now), 0);
    KCHECK(memcmp(first, now, sizeof first) != 0);
    KCHECK(file_there(TOP KEYFILE ".damaged-1"));
    KCHECK(file_there(TOP KEYFILE));                    /* a new one */
    teardown(ktest_ctx, &f);
}

/* The review of K814: a read that fails (-EIO) once is not damage - the
 * key is refused that time, and the saved master stays, never set aside. */
KTEST(program_key_survives_a_read_error_and_keeps_its_master)
{
    struct fixture f;
    KCHECK(setup(&f, true));
    uint8_t first[PROGRAM_KEY_SIZE], now[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", first), 0);
    uint8_t scratch[PROGRAM_KEY_SIZE];
    bool had;
    program_key_test_reset(scratch, &had);              /* a restart */
    security_store_test_fail_reads(PROGRAM_KEY_FILE, -EIO, 1);
    KCHECK_EQ(key(1000, "/bin/transferk", now), -EIO);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK(!file_there(TOP KEYFILE ".damaged-1"));
    KCHECK_EQ(key(1000, "/bin/transferk", now), 0);
    KCHECK(memcmp(first, now, sizeof first) == 0);
    teardown(ktest_ctx, &f);
}

KTEST(program_key_on_a_read_only_store_writes_nothing)
{
    struct fixture f;
    KCHECK(setup(&f, true));
    f.fs->read_only = true;
    uint8_t a[PROGRAM_KEY_SIZE], b[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", a), 0);
    KCHECK_EQ(key(1000, "/bin/transferk", b), 0);
    KCHECK(memcmp(a, b, sizeof a) == 0);
    f.fs->read_only = false;
    KCHECK(!file_there(TOP KEYFILE));
    teardown(ktest_ctx, &f);
}

/* A master read on one store is never taken for another's: each store's
 * own file decides. */
KTEST(program_key_follows_the_store_attached_now)
{
    struct fixture f;
    KCHECK(setup(&f, true));
    uint8_t one[PROGRAM_KEY_SIZE], two[PROGRAM_KEY_SIZE], back[PROGRAM_KEY_SIZE];
    KCHECK_EQ(key(1000, "/bin/transferk", one), 0);
    struct filesystem *fs2 = NULL;
    KCHECK(mount_store(TOP2, &fs2));
    /* The second store's master, written by hand: another one. */
    char text[PROGRAM_KEY_FILE_SIZE];
    memcpy(text, PROGRAM_KEY_MAGIC, sizeof PROGRAM_KEY_MAGIC - 1);
    memset(text + sizeof PROGRAM_KEY_MAGIC - 1, 'c', 2 * PROGRAM_KEY_SIZE);
    text[sizeof text - 1] = '\n';
    security_store_attach(fs2, TOP2, "Kovalen/System");
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, PROGRAM_KEY_FILE, text,
                                          sizeof text), 0);
    KCHECK_EQ(key(1000, "/bin/transferk", two), 0);
    KCHECK(memcmp(one, two, sizeof one) != 0);
    security_store_attach(f.fs, TOP, "Kovalen/System");
    KCHECK_EQ(key(1000, "/bin/transferk", back), 0);
    KCHECK(memcmp(one, back, sizeof one) == 0);
    teardown(ktest_ctx, &f);
    unmount_store(ktest_ctx, TOP2);
}
