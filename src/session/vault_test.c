/*
 * vault_test.c - the encrypted homes (session/vault.h) on RAM disks.
 *
 * vault_setup_moves_the_homes_and_logins_open_them
 *     `homes setup` on a blank RAM disk: the homes are copied in, /home
 *     moves onto the volume, nothing of them is readable on the disk, and
 *     each home is its owner's only (ext4 with private_dir). Then the
 *     "restarts" (the volume closed and forgotten): a wrong password and
 *     an account without a slot open nothing, root's password does, every
 *     account gets its slot at its next login, passwd re-wraps it,
 *     deleting an account removes it, the recovery key opens the volume
 *     (and becomes root's password), and wrong passwords make one wait.
 *
 * vault_setup_survives_power_cuts
 *     The move from a FAT32 system disk, with the power cut at points all
 *     through it (sectors not written, or written only in part): after
 *     each, either the volume is ready, holds everything and the FAT32
 *     disk's old folders go at the next login, or it isn't, and the FAT32
 *     disk is used as before, with all its files.
 */
#include "test/ktest.h"
#include "lib/panic.h"
#include "session/vault.h"
#include "session/homes.h"
#include "security/security.h"
#include "abi/accountservice.h"
#include "block/crypt.h"
#include "block/block.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "mm/page_cache.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/sha256.h"
#include "lib/kprintf.h"
#include "shell/homes_cmds.h"
#include "fs/diskman.h"
#include "drivers/timer.h"
#include "session/homes_sys.h"
#include "session/keepfiles.h"
#include "sched/thread.h"

#define VAULT_SECTORS  (16u * 2048)        /* 16 MiB */
#define FAT_SECTORS    (40u * 2048)
#define FATM           "/tmp/ktvfat"
#define ROOT_PW        "toor"

#define AS(as, part) do {                                                    \
        struct cred as_old_ = cred_set_current(as);                          \
        part(ktest_ctx);                                                     \
        cred_set_current(as_old_);                                           \
    } while (0)

/* ------------------------------------------------------------ helpers -- */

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

/* The file's text (NUL-terminated), or an error. */
static int get(const char *path, char *out, size_t size)
{
    struct vfs_file *f;
    out[0] = '\0';
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_read(f, out, size - 1);
    vfs_close(f);
    if (n < 0)
        return (int)n;
    out[n] = '\0';
    return 0;
}

static bool has(const char *path, const char *text)
{
    char got[128];
    return get(path, got, sizeof got) == 0 && strcmp(got, text) == 0;
}

static int stat_of(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info);
}

static int list(const char *dir, char *out, size_t size)
{
    out[0] = '\0';
    struct vfs_file *d;
    int err = vfs_open(dir, FILE_READ | FILE_DIRECTORY, &d);
    if (err < 0)
        return err;
    struct file_entry e;
    int n;
    while ((n = vfs_readdir(d, &e)) == 1) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        size_t used = strlen(out);
        ksnprintf(out + used, size - used, "%s/", e.name);
    }
    vfs_close(d);
    return n < 0 ? n : 0;
}

/* Does the disk itself (under its cache) hold `text` anywhere? */
static bool disk_shows(struct block_device *dev, const struct block_ops *ops, const char *text)
{
    const size_t chunk = 128;               /* sectors */
    size_t n = strlen(text);
    uint8_t *buffer = kmalloc(chunk * SECTOR_SIZE + 64);
    if (buffer == NULL)
        return true;
    bool seen = false;
    for (uint64_t at = 0; at < dev->sectors && !seen; at += chunk) {
        size_t count = dev->sectors - at < chunk ? (size_t)(dev->sectors - at) : chunk;
        if (ops->read(dev, at, count, buffer) < 0) {
            seen = true;
            break;
        }
        for (size_t i = 0; i + n <= count * SECTOR_SIZE && !seen; i++)
            seen = memcmp(buffer + i, text, n) == 0;
    }
    kfree(buffer);
    return seen;
}

static bool contains(const char *text, const char *part)
{
    size_t n = strlen(part);
    for (; *text != '\0'; text++)
        if (strncmp(text, part, n) == 0)
            return true;
    return false;
}

static struct block_device *new_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    dev->ejected = true;                    /* (nobody mounts it by itself) */
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_disk(struct block_device **dev)
{
    if (*dev == NULL)
        return;
    block_unregister(*dev);
    ramdisk_destroy(*dev);
    *dev = NULL;
}

struct heard {
    int lines;
    bool switched;
    bool probe;                 /* K993: check a password during the copy */
    bool checked_during_copy;
};

/* K993: a password check during the setup's copy answers at once (it
 * waited for the whole copy on work_lock before: an unlock of the lock
 * screen could not happen until a setup ended). Static: a check that
 * still waits when the setup gives up on it ends later. */
static int  copy_check_result = 1;
static bool copy_check_done;

static int check_during_copy(void *argument)
{
    (void)argument;
    copy_check_result = account_check_password("ktvalice", "alice pw", NULL);
    __atomic_store_n(&copy_check_done, true, __ATOMIC_RELEASE);
    return 0;
}

static void hear(const char *line, void *arg)
{
    struct heard *h = arg;
    if (h->probe && strncmp(line, "Copying", 7) == 0) {
        copy_check_done = false;
        struct thread *t = thread_create("kt-vault-check", check_during_copy, NULL);
        for (int i = 0; t != NULL && i < 300 &&
                        !__atomic_load_n(&copy_check_done, __ATOMIC_ACQUIRE); i++)
            thread_sleep_ms(10);
        h->checked_during_copy = __atomic_load_n(&copy_check_done, __ATOMIC_ACQUIRE) &&
                                 copy_check_result == 0;
        if (t != NULL)
            thread_detach(t);
    }
    h->lines++;
    if (strncmp(line, "Done.", 5) == 0)
        h->switched = true;
}

/* -------------------------------------------- setup, logins, the slots -- */

static struct cred as_alice, as_bob;

static void alice_in_the_vault(struct ktest_context *ktest_ctx)
{
    char text[512];
    KCHECK_EQ(list(HOME_PATH, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktvalice/");
    KCHECK(has(HOME_PATH "/ktvalice/note.txt", "Alice's vault secret"));
    KCHECK(has(VAULT_PATH "/Kovalen/Home/ktvalice/note.txt", "Alice's vault secret"));
    KCHECK_EQ(put(HOME_PATH "/ktvalice/new.txt", "new"), 0);
    /* Bob's home isn't there for her, however she asks. */
    static const char *const bobs[] = {
        HOME_PATH "/ktvbob", HOME_PATH "/ktvbob/b.txt", HOME_PATH "/ktvalice/../ktvbob/b.txt",
        VAULT_PATH "/Kovalen/Home/ktvbob", VAULT_PATH "/Kovalen/Home/ktvbob/b.txt",
        HOME_PATH "/root",
    };
    for (size_t i = 0; i < sizeof bobs / sizeof bobs[0]; i++) {
        int got = stat_of(bobs[i]);
        if (got != -ENOENT)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: got %d", bobs[i], got);
    }
    KCHECK_EQ(put(HOME_PATH "/ktvbob/planted.txt", "x"), -ENOENT);
    KCHECK_EQ(vfs_mkdir(HOME_PATH "/ktvbob/new"), -ENOENT);
    KCHECK_EQ(vfs_unlink(HOME_PATH "/ktvbob/b.txt"), -ENOENT);
    KCHECK_EQ(vfs_rename(HOME_PATH "/ktvalice/new.txt", HOME_PATH "/ktvbob/new.txt"),
              -ENOENT);
    KCHECK_EQ(list(HOME_PATH "/ktvbob", text, sizeof text), -ENOENT);
    /* The volume's own folders. */
    KCHECK_EQ(list(VAULT_PATH, text, sizeof text), -EACCES);
    KCHECK_EQ(list(VAULT_PATH "/Kovalen/System", text, sizeof text), -EACCES);
    KCHECK_EQ(list(VAULT_PATH "/Kovalen/Logs", text, sizeof text), -EACCES);
    /* Her home wide open: still hers only. */
    KCHECK_EQ(vfs_chmod(HOME_PATH "/ktvalice", 0777), 0);
}

static void bob_in_the_vault(struct ktest_context *ktest_ctx)
{
    char text[512];
    KCHECK_EQ(list(HOME_PATH, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktvbob/");
    KCHECK_EQ(stat_of(HOME_PATH "/ktvalice"), -ENOENT);       /* even 0777 */
    KCHECK_EQ(stat_of(HOME_PATH "/ktvalice/note.txt"), -ENOENT);
    KCHECK_EQ(put(HOME_PATH "/ktvalice/x.txt", "x"), -ENOENT);
    KCHECK(has(HOME_PATH "/ktvbob/b.txt", "bob's"));
}

/* A restart, as far as the volume goes: closed, its key gone. */
static int restart(void)
{
    return vault_test_forget();
}

KTEST(vault_setup_moves_the_homes_and_logins_open_them)
{
    uint32_t alice = 0, bob = 0, carol = 0;
    accounts_test_mode(true);
    account_delete("ktvalice");
    account_delete("ktvbob");
    account_delete("ktvcarol");
    KCHECK(!vault_scan());
    KCHECK_EQ(account_create("ktvalice", "alice pw", &alice), 0);
    KCHECK_EQ(account_create("ktvbob", "bob pw 1", &bob), 0);
    as_alice = (struct cred){ alice, alice, 0 };
    as_bob = (struct cred){ bob, bob, 0 };
    KCHECK_EQ(homes_create("ktvalice", alice), 0);
    KCHECK_EQ(homes_create("ktvbob", bob), 0);
    KCHECK_EQ(put(HOME_PATH "/ktvalice/note.txt", "Alice's vault secret"), 0);
    vfs_chown(HOME_PATH "/ktvalice/note.txt", alice, alice);    /* (FAT32: by position) */
    KCHECK_EQ(put(HOME_PATH "/ktvbob/b.txt", "bob's"), 0);
    vfs_chown(HOME_PATH "/ktvbob/b.txt", bob, bob);

    struct block_device *disk = new_disk("ktvault", VAULT_SECTORS);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    const struct block_ops *raw = disk->ops;
    char recovery[CRYPT_RECOVERY_TEXT];
    struct heard heard = { 0 };

    /* Not root's password; then the real thing. */
    KCHECK_EQ(vault_test_setup("ktvault", "wrong", NULL, recovery, hear, &heard), -EACCES);
    uint64_t start = timer_uptime_ms();
    heard.probe = true;
    int err = vault_test_setup("ktvault", ROOT_PW, NULL, recovery, hear, &heard);
    klog_info("vault test: set up in %lu ms, %d lines of progress", timer_uptime_ms() - start,
              heard.lines);
    /* The disk goes before the check: KCHECK returns at once, and a disk
     * left behind fails every later test that makes one by this name. */
    if (err != 0)
        drop_disk(&disk);
    KCHECK_EQ(err, 0);
    KCHECK(heard.switched && heard.lines >= 5);
    KCHECK(heard.checked_during_copy);
    KCHECK_EQ(strlen(recovery), 39u);
    KCHECK_EQ(vault_test_setup("ktvault", ROOT_PW, NULL, recovery, NULL, NULL), -EEXIST);

    char where[FILE_PATH_MAX];
    KCHECK(homes_where(where, sizeof where));
    KCHECK_STR_EQ(where, VAULT_PATH "/" HOMES_DISK_FOLDER);
    KCHECK(vault_is_open() && vault_ready_open());
    KCHECK(vault_has_slot("root"));
    KCHECK(!vault_has_slot("ktvalice"));
    KCHECK(has(HOME_PATH "/ktvalice/note.txt", "Alice's vault secret"));
    struct vault_status st;
    vault_get_status(&st);
    KCHECK(st.present && st.open && st.ready && st.recovery);
    KCHECK_EQ(st.slots_used, 2u);                  /* root and the recovery key */
    KCHECK_STR_EQ(st.device, "ktvault");

    /* Nothing readable underneath (after a sync, so it is all there). */
    KCHECK_EQ(vfs_sync_path(VAULT_PATH), 0);
    KCHECK_EQ(block_sync(disk), 0);
    KCHECK(!disk_shows(disk, raw, "Alice's vault secret"));
    KCHECK(!disk_shows(disk, raw, "ktvalice"));
    KCHECK(disk_shows(disk, raw, "KOVCRYPT"));

    /* Private homes, on ext4. */
    AS(as_alice, alice_in_the_vault);
    AS(as_bob, bob_in_the_vault);

    /* A new account while it is open: its slot at once. */
    KCHECK_EQ(account_create("ktvcarol", "carol pw", &carol), 0);
    KCHECK(vault_has_slot("ktvcarol"));

    /* Restart: locked. Alice has no slot yet (made at her next login with
     * the volume open): told so (K157); a wrong password opens nothing. */
    KCHECK_EQ(restart(), 0);
    KCHECK(vault_scan() && !vault_is_open());
    KCHECK(!homes_where(where, sizeof where) || strcmp(where, VAULT_PATH "/Kovalen/Home") != 0);
    KCHECK_EQ(account_check_password("ktvalice", "alice pw", NULL), -ENOKEY);
    KCHECK_EQ(account_check_password("root", "not it", NULL), -EACCES);
    KCHECK(!vault_is_open());
    struct cred c;
    KCHECK_EQ(account_check_password("root", ROOT_PW, &c), 0);
    KCHECK(vault_is_open());
    KCHECK(homes_where(where, sizeof where));
    KCHECK_STR_EQ(where, VAULT_PATH "/" HOMES_DISK_FOLDER);
    KCHECK(has(HOME_PATH "/ktvalice/note.txt", "Alice's vault secret"));
    KCHECK(has(HOME_PATH "/ktvalice/new.txt", "new"));
    vault_get_status(&st);
    KCHECK_EQ(st.failures, 0u);

    /* Her login now gives her a slot; after a restart it opens it. */
    KCHECK_EQ(account_check_password("ktvalice", "alice pw", NULL), 0);
    KCHECK(vault_has_slot("ktvalice"));
    KCHECK_EQ(account_check_password("ktvbob", "bob pw 1", NULL), 0);
    KCHECK(vault_has_slot("ktvbob"));
    KCHECK_EQ(restart(), 0);
    KCHECK_EQ(account_check_password("ktvalice", "alice pw", NULL), 0);
    KCHECK(vault_is_open());

    /* passwd re-wraps her slot: the new password opens it, the old not. */
    KCHECK_EQ(account_change_password("ktvalice", "alice pw", "alice pw 2"), 0);
    KCHECK_EQ(restart(), 0);
    KCHECK_EQ(account_check_password("ktvalice", "alice pw", NULL), -EACCES);
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("ktvalice", "alice pw 2", NULL), 0);
    KCHECK(vault_is_open());

    /* Bob deleted: his slot goes. */
    KCHECK_EQ(account_delete("ktvbob"), 0);
    KCHECK(!vault_has_slot("ktvbob"));
    KCHECK_EQ(restart(), 0);
    /* Locked: no account can be deleted (the file is inside; G8). */
    KCHECK(vault_scan() && !vault_is_open());
    KCHECK_EQ(account_delete("ktvalice"), -EBUSY);
    /* (-ENOKEY when the "restart" put /home back on a FAT32 disk whose
     * accounts file still has him: no key, and his password - true.) */
    int bob_err = account_check_password("ktvbob", "bob pw 1", NULL);
    KCHECK(bob_err == -EACCES || bob_err == -ENOKEY);
    KCHECK(!vault_is_open());

    /* Wrong passwords: three free, then a wait. */
    KCHECK_EQ(restart(), 0);                  /* (bob's try forgotten) */
    for (int i = 0; i < 3; i++)
        account_check_password("ktvalice", "guess", NULL);
    KCHECK_EQ(vault_wait_ms("ktvalice"), 0u);
    for (int i = 0; i < 1; i++)
        account_check_password("ktvalice", "guess", NULL);
    KCHECK(vault_wait_ms("ktvalice") > 0);
    /* Per name (G8): another name is not kept waiting by alice's. */
    KCHECK_EQ(vault_wait_ms("ktvbob"), 0u);
    KCHECK_EQ(account_check_password("ktvbob", "guess", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktvalice", "alice pw 2", NULL), -EAGAIN);
    KCHECK(!vault_is_open());
    vault_get_status(&st);
    KCHECK_EQ(st.failures, 5u);
    KCHECK_EQ(restart(), 0);                  /* (the wait forgotten) */

    /* Root's password forgotten: the recovery key (spelled loosely) opens
     * it and is root's password from then on. */
    char loose[CRYPT_RECOVERY_TEXT];
    size_t j = 0;
    for (size_t i = 0; recovery[i] != '\0'; i++)
        if (recovery[i] != '-')
            loose[j++] = (char)(recovery[i] >= 'A' && recovery[i] <= 'Z' ? recovery[i] + 32
                                                                          : recovery[i]);
    loose[j] = '\0';
    KCHECK_EQ(account_check_password("ktvalice", recovery, NULL), -EACCES);  /* root's only */
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("root", loose, NULL), 0);
    KCHECK(vault_is_open());
    KCHECK_EQ(account_check_password("root", loose, NULL), 0);
    KCHECK_EQ(account_set_password("root", ROOT_PW), 0);
    KCHECK_EQ(restart(), 0);
    KCHECK_EQ(account_check_password("root", loose, NULL), 0);     /* still the key */
    KCHECK_EQ(account_set_password("root", ROOT_PW), 0);
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);

    /* A new recovery key: the old one stops working. */
    char fresh[CRYPT_RECOVERY_TEXT];
    KCHECK_EQ(vault_new_recovery_key(fresh), 0);
    KCHECK(strcmp(fresh, recovery) != 0);
    KCHECK_EQ(restart(), 0);
    KCHECK_EQ(account_check_password("root", recovery, NULL), -EACCES);
    KCHECK_EQ(account_check_password("root", fresh, NULL), 0);
    KCHECK_EQ(account_set_password("root", ROOT_PW), 0);
    secure_zero(recovery, sizeof recovery);
    secure_zero(fresh, sizeof fresh);
    secure_zero(loose, sizeof loose);

    /* The accounts were kept on the volume, encrypted. */
    KCHECK_EQ(stat_of(VAULT_PATH "/" SYSTEM_DISK_FOLDER "/accounts"), 0);
    KCHECK_EQ(account_delete("ktvcarol"), 0);
    KCHECK_EQ(account_delete("ktvalice"), 0);

    /* Back as it was. */
    KCHECK_EQ(restart(), 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
    account_delete("ktvalice");
    account_delete("ktvbob");
    account_delete("ktvcarol");
    homes_delete_tree(HOME_PATH "/ktvalice");
    homes_delete_tree(HOME_PATH "/ktvbob");
    homes_delete_tree(HOME_PATH "/ktvcarol");
}

/* --------------------------------------------------------- power cuts -- */

static const struct block_ops *real_ops;
static struct block_ops cut_ops;
static uint64_t budget, written;

static int cut_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    if (written >= budget)
        return 0;                       /* the power is gone: nothing lands */
    size_t n = count;
    if (written + n > budget)
        n = (size_t)(budget - written);  /* torn: only the first sectors */
    written += n;
    return real_ops->write(dev, lba, n, buffer);
}

/* A FAT32 system disk with homes, the security store and logs. */
static struct block_device *make_fat(void)
{
    struct block_device *dev = new_disk("ktvfat", FAT_SECTORS);
    if (dev == NULL)
        return NULL;
    int err = fat_format(dev, "KTVFAT");
    if (err == 0)
        err = storage_mount(dev, FATM, NULL);
    static const char *const dirs[] = {
        FATM "/Kovalen", FATM "/Kovalen/Home", FATM "/Kovalen/Home/ktvalice",
        FATM "/Kovalen/System", FATM "/Kovalen/Logs",
    };
    for (size_t i = 0; err == 0 && i < sizeof dirs / sizeof dirs[0]; i++)
        err = vfs_mkdir(dirs[i]);
    if (err == 0)
        err = put(FATM "/Kovalen/Home/ktvalice/a.txt", "alice's file on the FAT disk");
    if (err == 0)
        err = put(FATM "/Kovalen/System/policy", "the policy");
    if (err == 0)
        err = put(FATM "/Kovalen/Logs/kernel.log", "the log");
    if (err == 0)
        err = vfs_sync_path(FATM);
    if (err < 0) {
        storage_unmount(FATM);
        drop_disk(&dev);
        vfs_rmdir(FATM);                /* (/tmp is every later test's) */
    }
    return dev;
}

struct cut_marks {
    uint64_t copied, switched;
};

static void mark(const char *line, void *arg)
{
    struct cut_marks *m = arg;
    if (strncmp(line, "Copied and checked", 18) == 0)
        m->copied = written;
    if (strncmp(line, "Switching", 9) == 0)
        m->switched = written;
}

/*
 * One setup with the power cut after `cut` sectors, then a "restart"
 * (the caches dropped, the disks as they are) and the checks. *result:
 * 1 if the volume was ready after it, 0 if not, -1 on a failed check.
 */
static void one_cut(struct ktest_context *ktest_ctx, uint64_t cut, struct cut_marks *marks,
                    int *result)
{
    *result = -1;
    struct block_device *fat = make_fat(), *disk = new_disk("ktvault", VAULT_SECTORS);
    KCHECK(fat != NULL && disk != NULL);
    if (fat == NULL || disk == NULL) {
        if (fat != NULL)
            storage_unmount(FATM);
        drop_disk(&fat);
        drop_disk(&disk);
        return;
    }
    real_ops = disk->ops;
    cut_ops = *real_ops;
    cut_ops.write = cut_write;
    budget = cut;
    written = 0;
    fat->ops = &cut_ops;
    disk->ops = &cut_ops;
    char recovery[CRYPT_RECOVERY_TEXT];
    int err = vault_test_setup("ktvault", ROOT_PW, FATM, recovery, mark, marks);
    secure_zero(recovery, sizeof recovery);

    /* The power is gone: all that was in memory with it. A setup refused
     * when the whole of it should run is a failure, said at the end like
     * the others: a KCHECK here would return with both disks registered
     * (with the cut writes) and the FAT32 disk mounted under /tmp. */
    int failed = 0, why = 0;
    if (cut == UINT64_MAX && err != 0)
        failed = -1, why = 514;
    if (vault_test_forget() != 0)
        failed = -1, why = 493;
    storage_unmount(FATM);
    block_unregister(fat);
    block_unregister(disk);
    fat->ops = real_ops;
    disk->ops = real_ops;
    uint64_t total = written;
    if (cut == UINT64_MAX)
        marks->switched = marks->switched != 0 ? marks->switched : total;

    /* And back on. */
    fat->ejected = disk->ejected = true;
    KCHECK_EQ(block_register(fat), 0);
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(storage_mount(fat, FATM, NULL), 0);
    bool ready = vault_scan();
    char where[FILE_PATH_MAX];
    if (ready) {
        /* Ready: everything is in it, and the FAT32 disk isn't used. */
        if (vault_fat_usable(FATM))
            failed = -1, why = 513;
        if (account_check_password("root", ROOT_PW, NULL) != 0 || !vault_is_open())
            failed = -1, why = 515;
        if (!has(VAULT_PATH "/Kovalen/Home/ktvalice/a.txt", "alice's file on the FAT disk") ||
            !has(VAULT_PATH "/Kovalen/System/policy", "the policy") ||
            !has(VAULT_PATH "/Kovalen/Logs/kernel.log", "the log"))
            failed = -1, why = 519;
        /* The login moved /home onto it; the old folders are gone. */
        if (!homes_where(where, sizeof where) || strncmp(where, VAULT_PATH, 6) != 0)
            failed = -1, why = 522;
        if (stat_of(FATM "/Kovalen/Home") != -ENOENT || stat_of(FATM "/Kovalen/System") != -ENOENT
            || stat_of(FATM "/Kovalen/Logs") != -ENOENT || stat_of(FATM "/" VAULT_FAT_NOTE) != 0)
            failed = -1, why = 525;
        if (vault_test_forget() != 0)
            failed = -1, why = 527;
    } else {
        /* Not ready: the FAT32 disk as before, its note taken back. */
        if (!vault_fat_usable(FATM))
            failed = -1, why = 531;
        if (stat_of(FATM "/" VAULT_FAT_NOTE) != -ENOENT)
            failed = -1, why = 533;
        if (!has(FATM "/Kovalen/Home/ktvalice/a.txt", "alice's file on the FAT disk") ||
            !has(FATM "/Kovalen/System/policy", "the policy") ||
            !has(FATM "/Kovalen/Logs/kernel.log", "the log"))
            failed = -1, why = 537;
        if (account_check_password("root", ROOT_PW, NULL) != 0 || vault_is_open())
            failed = -1, why = 539;
    }
    if (failed < 0)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "power cut after %lu of %lu sectors: %s, check %d "
                   "failed", cut, total, ready ? "ready" : "not ready", why);
    storage_unmount(FATM);
    drop_disk(&fat);
    drop_disk(&disk);
    vfs_rmdir(FATM);
    homes_refresh();
    *result = failed < 0 ? -1 : ready ? 1 : 0;
}

/*
 * K822: Keep files with /home in memory and a file open there (a document
 * left open): /home can't move onto the volume until the next login, but
 * the accounts must be on it before it is marked ready - or a restart
 * opens it with root's new password and finds no accounts file (root
 * locked out). And a change while /home waits is written there too.
 */
KTEST(vault_setup_keeps_the_accounts_when_home_must_wait)
{
    accounts_test_mode(true);
    account_delete("ktvkeep");
    KCHECK(!vault_scan());
    char where[FILE_PATH_MAX];
    bool was_on_disk = homes_where(where, sizeof where);
    if (was_on_disk)
        KCHECK_EQ(homes_to_memory(), 0);
    KCHECK(!homes_where(where, sizeof where));
    uint32_t uid = 0;
    KCHECK_EQ(account_create("ktvkeep", "keep pw 1", &uid), 0);
    KCHECK_EQ(homes_create("ktvkeep", uid), 0);
    KCHECK_EQ(put(HOME_PATH "/ktvkeep/open.txt", "left open"), 0);
    struct vfs_file *held = NULL;
    KCHECK_EQ(vfs_open(HOME_PATH "/ktvkeep/open.txt", FILE_READ, &held), 0);

    struct block_device *disk = new_disk("ktvault", VAULT_SECTORS);
    KCHECK(disk != NULL);
    char recovery[CRYPT_RECOVERY_TEXT];
    struct heard heard = { 0 };
    int err = disk != NULL ? vault_test_setup("ktvault", ROOT_PW, NULL, recovery, hear, &heard)
                           : -ENODEV;
    if (err != 0) {                         /* (nothing left for later tests) */
        if (held != NULL)
            vfs_close(held);
        drop_disk(&disk);
    }
    KCHECK_EQ(err, 0);
    /* /home waited (the open file)... */
    KCHECK(!heard.switched);
    KCHECK(!homes_where(where, sizeof where));
    KCHECK(vault_ready_open());
    /* ...the accounts did not: on the volume, the account in them. */
    KCHECK_EQ(stat_of(VAULT_PATH "/" SYSTEM_DISK_FOLDER "/accounts"), 0);
    void *before = NULL, *after = NULL;
    size_t before_size = 0, after_size = 0;
    KCHECK_EQ(security_store_read(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &before, &before_size),
              0);
    char *text = kmalloc(before_size + 1);
    if (text != NULL && before != NULL) {
        memcpy(text, before, before_size);
        text[before_size] = '\0';
        KCHECK(contains(text, "ktvkeep"));
    }
    kfree(text);
    /* A change while /home waits goes onto the volume too. */
    KCHECK_EQ(account_change_password("ktvkeep", "keep pw 1", "keep pw 2"), 0);
    KCHECK_EQ(security_store_read(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &after, &after_size), 0);
    KCHECK(before != NULL && after != NULL &&
           (before_size != after_size || memcmp(before, after, before_size) != 0));
    kfree(before);
    kfree(after);
    secure_zero(recovery, sizeof recovery);

    /* /vault unmounted while /home still waits (root's unmount, or the
     * stick pulled): the store comes off it first (the fresh review: it
     * named a file system that was gone). */
    if (held != NULL)
        vfs_close(held);
    struct cred saved_cred = cred_begin_system_work();
    KCHECK_EQ(storage_unmount(VAULT_PATH), 0);
    cred_end_system_work(saved_cred);
    struct filesystem *store_fs = NULL;
    char m[FILE_PATH_MAX], f[FILE_PATH_MAX];
    KCHECK(!security_store_test_get(&store_fs, m, f) || strcmp(m, VAULT_PATH) != 0);
    /* Back as it was. */
    KCHECK_EQ(restart(), 0);
    KCHECK(!security_store_test_get(&store_fs, m, f) || strcmp(m, VAULT_PATH) != 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_test_choose();
    account_delete("ktvkeep");
    homes_delete_tree(HOME_PATH "/ktvkeep");
    if (was_on_disk)
        KCHECK(homes_where(where, sizeof where));
}

KTEST(vault_setup_survives_power_cuts)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    /* The whole of it, to know where its parts are. */
    struct cut_marks marks = { 0 };
    uint64_t start = timer_uptime_ms();
    int whole;
    one_cut(ktest_ctx, UINT64_MAX, &marks, &whole);
    KCHECK_EQ(whole, 1);
    uint64_t ms = timer_uptime_ms() - start;
    uint64_t copied = marks.copied, end = marks.switched;
    klog_info("vault test: a setup from FAT32 writes %lu sectors (%lu by the end of the copy, "
              "%lu when ready) in %lu ms", written, copied, end, ms);
    KCHECK(copied > 0 && end > copied);
    if (ktest_ctx->failed)
        return;

    /* Cuts all through it, more of them near the end (the recovery slot,
     * the note, READY), and a few in the wiping of the old folders. */
    uint64_t cuts[48];
    size_t count = 0;
    for (int i = 0; i < 8; i++)
        cuts[count++] = copied * (uint64_t)i / 8;
    uint64_t tail = end - copied;
    for (int i = 0; i <= 16; i++)
        cuts[count++] = copied + tail * (uint64_t)i / 16;
    for (int i = 0; i < 6 && end > 1; i++)
        cuts[count++] = end - 1 - (uint64_t)i * 2;
    for (int i = 1; i <= 4; i++)
        cuts[count++] = end + (uint64_t)i * 8;
    int ready = 0, not_ready = 0;
    for (size_t i = 0; i < count && !ktest_ctx->failed; i++) {
        struct cut_marks ignored = { 0 };
        int r;
        one_cut(ktest_ctx, cuts[i], &ignored, &r);
        ready += r == 1;
        not_ready += r == 0;
    }
    klog_info("vault test: %lu power cuts during the setup: %d left the encrypted homes ready, "
              "%d the FAT32 disk as it was", count, ready, not_ready);
    KCHECK(ready > 0 && not_ready > 0);
    KCHECK(!vault_scan());
}

/* ------------------------------------------------------ `homes` itself -- */

static char said_text[1024];

static const char *said(const char *args)
{
    kprintf_capture(said_text, sizeof said_text);
    cmd_homes(args);
    kprintf_capture(NULL, 0);
    return said_text;
}

static bool says(const char *args, const char *part)
{
    const char *text = said(args);
    if (contains(text, part))
        return true;
    kprintf("  [homes %s] \"%s\"\n", args, text);
    return false;
}

static void homes_as_a_user(struct ktest_context *ktest_ctx)
{
    KCHECK(says("", "only root"));
    KCHECK(says("setup ktvault", "only root"));
}

KTEST(vault_homes_command_refuses_what_it_must)
{
    AS(CRED_USER, homes_as_a_user);
    const char *text = said("");
    KCHECK(contains(text, "NOT encrypted") || contains(text, "in memory only"));
    KCHECK(says("setup ktnosuch", "there is no disk"));
    struct block_device *disk = new_disk("ktvault", VAULT_SECTORS);
    KCHECK(disk != NULL);
    /* A whole disk: refused before anything is asked or written. */
    KCHECK(says("setup ktvault", "is a whole disk"));
    KCHECK(!vault_scan());
    KCHECK(says("recovery-key", "no open encrypted homes"));
    drop_disk(&disk);
}

/* ------------------------------------------- locking, release, reminder -- */

/* Set up the encrypted homes on the whole of `name` (made here). */
static struct block_device *vault_on(const char *name, char *recovery)
{
    accounts_test_mode(true);
    if (vault_scan())
        return NULL;
    struct block_device *disk = new_disk(name, VAULT_SECTORS);
    if (disk != NULL && vault_test_setup(name, ROOT_PW, NULL, recovery, NULL, NULL) != 0)
        drop_disk(&disk);
    return disk;
}

/* The test run's own session for root again (kernel.c starts one). */
static void session_again(void)
{
    char home[FILE_PATH_MAX];
    homes_session_begin("root", UID_ROOT, home);
}

static bool crypt_device_gone(void)
{
    struct block_device *dev = block_get(VAULT_DEVICE);
    if (dev != NULL)
        block_put(dev);
    return dev == NULL;
}

/*
 * K495: a ready volume found while the homes are locked (or /home is in
 * memory) is known by its name, never held. Before, vault_scan kept a
 * reference to its disk, and a USB disk with a ready Kovalen volume could
 * not be removed: block_unregister waited for that reference for ever.
 * Now each use takes one and gives it back; a disk that went is
 * forgotten, and one that comes back under the same name with something
 * else on it is not taken for the homes.
 */
/* A ready volume (root's slot) on a new RAM disk `name`; NULL if it
 * can't be made (nothing left behind). */
static struct block_device *ready_disk(const char *name)
{
    struct block_device *disk = new_disk(name, VAULT_SECTORS);
    if (disk == NULL)
        return NULL;
    struct crypt_volume *v = NULL;
    int err = crypt_create(disk, "root", ROOT_PW, CRYPT_MIN_ITERATIONS, "ktvheldc", &v);
    if (err == 0)
        err = crypt_set_ready(v);
    int closed = v != NULL ? crypt_close(v) : 0;
    if (err < 0 || closed < 0) {
        drop_disk(&disk);
        return NULL;
    }
    return disk;
}

/* `disk` off the list and freed - only when nothing holds it (the old bug
 * would wait in block_unregister for ever): false if something does. */
static bool unplug(struct block_device **disk, uint32_t refs)
{
    if ((*disk)->refs != refs || block_in_use(*disk))
        return false;
    if (block_unregister(*disk) < 0)
        return false;
    ramdisk_destroy(*disk);
    *disk = NULL;
    return true;
}

/*
 * K495: a ready volume found while the homes are locked (or /home is in
 * memory) is known by its name, never held. Before, vault_scan kept a
 * reference to its disk, and a USB disk with a ready Kovalen volume could
 * not be removed: block_unregister waited for that reference for ever.
 * Now each use takes one and gives it back; a disk that went is
 * forgotten, and another under the same name is not taken for the homes.
 */
KTEST(vault_never_keeps_a_reference_to_a_found_disk)
{
    if (vault_present())
        KCHECK_EQ(vault_test_forget(), 0);
    KCHECK(!vault_scan());
    struct block_device *disk = ready_disk("ktvheld");
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    uint32_t refs = 0;                  /* registered, nobody holding it */
    KCHECK_EQ(disk->refs, refs);
    /* Found: present, by its name, no reference kept. */
    KCHECK(vault_scan());
    KCHECK(vault_present() && !vault_is_open());
    struct vault_status st;
    vault_get_status(&st);
    KCHECK_STR_EQ(st.device, "ktvheld");
    KCHECK_EQ(disk->refs, refs);
    /* A use takes one and gives it back. */
    KCHECK(vault_locked_without_key("ktuser"));
    KCHECK_EQ(disk->refs, refs);
    KCHECK(vault_scan());
    KCHECK_EQ(disk->refs, refs);

    /* The disk can go, and the vault forgets it. */
    bool gone = unplug(&disk, refs);
    KCHECK(gone);
    if (gone) {
        KCHECK(!vault_scan());
        KCHECK(!vault_present());
        /* Found again; then another disk under the same name, blank, takes
         * its place before the vault looks: not the homes. */
        disk = ready_disk("ktvheld");
        KCHECK(disk != NULL && vault_scan());
        if (disk != NULL && unplug(&disk, refs)) {
            disk = new_disk("ktvheld", VAULT_SECTORS);
            KCHECK(disk != NULL);
            KCHECK(!vault_locked_without_key("ktuser"));
            KCHECK(!vault_scan());
            KCHECK(!vault_present());
        }
    }
    if (disk != NULL && disk->refs == refs)
        drop_disk(&disk);
    KCHECK(disk == NULL);
    KCHECK(!vault_present());
    homes_refresh();
}

static const struct block_ops *unread_real;
static int never_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    (void)dev; (void)lba; (void)count; (void)buffer;
    return -EIO;
}

/*
 * Review of K495: with no reference kept, a found vault whose disk can't
 * be read for a moment must refuse a login (-EAGAIN), not let it go on to
 * accountk without the accounts inside the homes; and stays known.
 */
KTEST(vault_a_read_error_refuses_the_login_instead_of_skipping_the_homes)
{
    if (vault_present())
        KCHECK_EQ(vault_test_forget(), 0);
    struct block_device *disk = ready_disk("ktvunread");
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK(vault_scan());
    unread_real = disk->ops;
    struct block_ops failing = *unread_real;
    failing.read = never_read;
    block_cache_forget_disk(disk);
    disk->ops = &failing;
    KCHECK_EQ(vault_before_password_check("ktuser", "wrong"), -EAGAIN);
    KCHECK(vault_present());            /* still known: not forgotten */
    disk->ops = unread_real;
    /* Readable again: the password is checked (and is wrong). */
    KCHECK(vault_before_password_check("ktuser", "wrong") != -EAGAIN);
    KCHECK(vault_present());
    drop_disk(&disk);
    KCHECK(disk == NULL);
    KCHECK(!vault_scan());
    homes_refresh();
}

/*
 * K1186: encrypted homes whose disk is missing or can't be read must never
 * look like none. The FAT32 system disk's note says the homes moved into a
 * volume: with the volume not here, vault_noted_on/vault_noted_missing/
 * vault_known say so (the rescue console refuses its empty-password root
 * reset then), and the disk is not used for homes - also when the note
 * can't be read, and when it is damaged but the move had finished (the
 * old folders gone). Only a damaged note beside all the old folders (a
 * setup cut before the volume was ready) is taken back, as before.
 */
#define NOTED_DISK "/disk97"
static void noted_volume_checks(struct ktest_context *ktest_ctx, struct block_device *fat)
{
    const char *note = FATM "/" VAULT_FAT_NOTE;
    /* No note: no vault, the disk is usable. */
    KCHECK(!vault_noted_on(FATM));
    KCHECK(vault_fat_usable(FATM));

    /* A whole note naming a volume that isn't here. */
    KCHECK_EQ(put(note, "volume 00112233445566778899aabbccddeeff\n"), 0);
    KCHECK(vault_noted_on(FATM));
    KCHECK(!vault_fat_usable(FATM));
    KCHECK_EQ(stat_of(note), 0);

    /* The same disk as a system disk (/diskN): the vault is known. */
    KCHECK(!vault_noted_missing());     /* (only /diskN mounts count) */
    storage_unmount(FATM);
    KCHECK_EQ(storage_mount(fat, NOTED_DISK, NULL), 0);
    /* K1410 review L1: only a note on a volume that may be the system
     * disk counts - with the run's own system disk pinned, this one is
     * just a stick carrying a note: no vault known from it. */
    KCHECK(!vault_noted_missing());
    KCHECK(!vault_known());
    storage_test_identity(true);        /* (the pin aside: it may be one) */
    KCHECK(!vault_present());
    bool noted = vault_noted_missing(), known = vault_known();
    storage_test_identity(false);
    KCHECK(noted);
    KCHECK(known);
    storage_unmount(NOTED_DISK);
    vfs_rmdir(NOTED_DISK);
    KCHECK(!vault_noted_missing());
    KCHECK(!vault_known());
    KCHECK_EQ(storage_mount(fat, FATM, NULL), 0);

    /* A note that can't be read (a folder in its place): still a note -
     * never "no vault", never deleted. */
    KCHECK_EQ(vfs_unlink(note), 0);
    KCHECK_EQ(vfs_mkdir(note), 0);
    KCHECK(vault_noted_on(FATM));
    KCHECK(!vault_fat_usable(FATM));
    KCHECK_EQ(stat_of(note), 0);
    KCHECK_EQ(vfs_rmdir(note), 0);

    /* A damaged note beside the old folders: a setup cut before its volume
     * was ready - the note goes, the disk is used as before. */
    KCHECK_EQ(put(note, "volu"), 0);
    KCHECK(vault_noted_on(FATM));
    KCHECK(vault_fat_usable(FATM));
    KCHECK_EQ(stat_of(note), -ENOENT);

    /* A damaged note with the old folders gone: the move had finished, its
     * volume isn't here - not used, the note kept. */
    KCHECK_EQ(homes_delete_tree(FATM "/Kovalen/Home"), 0);
    KCHECK_EQ(homes_delete_tree(FATM "/Kovalen/System"), 0);
    KCHECK_EQ(homes_delete_tree(FATM "/Kovalen/Logs"), 0);
    KCHECK_EQ(put(note, "volu"), 0);
    KCHECK(!vault_fat_usable(FATM));
    KCHECK_EQ(stat_of(note), 0);
}

KTEST(vault_a_missing_or_unreadable_volume_is_never_taken_for_none)
{
    if (vault_present())
        KCHECK_EQ(vault_test_forget(), 0);
    KCHECK(!vault_scan());
    /* The run's own system disks carry no note: a test that set up the
     * encrypted homes from the real /disk and left its note (and wiped its
     * homes) is caught here, not taken for this test's own disk. */
    KCHECK(!vault_noted_missing());
    struct block_device *fat = make_fat();
    KCHECK(fat != NULL);
    if (fat == NULL)
        return;
    /* The checks in a function of their own: a failed one returns from
     * it, and the disk and its mount points still go (a leftover /tmp/
     * ktvfat failed every later vault test that makes one). */
    noted_volume_checks(ktest_ctx, fat);
    storage_unmount(NOTED_DISK);
    vfs_rmdir(NOTED_DISK);
    storage_unmount(FATM);
    drop_disk(&fat);
    vfs_rmdir(FATM);
    homes_refresh();
}

KTEST(vault_logout_locks_the_volume)
{
    char recovery[CRYPT_RECOVERY_TEXT], where[FILE_PATH_MAX];
    struct block_device *disk = vault_on("ktvault", recovery);
    secure_zero(recovery, sizeof recovery);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    const struct block_ops *raw = disk->ops;
    KCHECK_EQ(put(HOME_PATH "/root/locked.txt", "the secret behind the lock"), 0);

    /* The logout locks it: nothing of it is mounted or registered, its
     * files aren't anywhere, and the disk shows only the header. */
    homes_session_end();
    KCHECK(!vault_is_open());
    KCHECK(vault_present());
    KCHECK(crypt_device_gone());
    KCHECK(vfs_mounted_at(VAULT_PATH) == NULL);
    KCHECK(!homes_where(where, sizeof where));
    KCHECK_EQ(stat_of(HOME_PATH "/root/locked.txt"), -ENOENT);
    KCHECK_EQ(stat_of(VAULT_PATH "/Kovalen"), -ENOENT);
    KCHECK(!disk_shows(disk, raw, "the secret behind the lock"));
    struct vault_status st;
    vault_get_status(&st);
    KCHECK(st.present && !st.open);

    /* The next login needs the password: a wrong one opens nothing. */
    KCHECK_EQ(account_check_password("root", "not it", NULL), -EACCES);
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(vault_is_open());
    session_again();
    KCHECK(homes_where(where, sizeof where));
    KCHECK_STR_EQ(where, VAULT_PATH "/" HOMES_DISK_FOLDER);
    KCHECK(has(HOME_PATH "/root/locked.txt", "the secret behind the lock"));

    /* A file still open there: it stays open (and /home on it). */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(HOME_PATH "/root/locked.txt", FILE_READ, &f), 0);
    homes_session_end();
    KCHECK(vault_is_open());
    KCHECK(homes_where(where, sizeof where));
    vfs_close(f);
    session_again();
    KCHECK(has(HOME_PATH "/root/locked.txt", "the secret behind the lock"));
    /* ...and the next logout locks it. */
    homes_session_end();
    KCHECK(!vault_is_open());
    KCHECK(crypt_device_gone());
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    session_again();
    KCHECK(vault_is_open());

    KCHECK_EQ(restart(), 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
}

/* A file of the volume read once is kept in RAM (debt K91, mm/
 * page_cache.h): locking the volume drops it, its page cleared - no plain
 * text of the homes is left in memory. */
KTEST(vault_lock_drops_the_volume_page_cache)
{
    char recovery[CRYPT_RECOVERY_TEXT];
    struct block_device *disk = vault_on("ktvault", recovery);
    secure_zero(recovery, sizeof recovery);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    static const char secret[] = "K91: plain text that must not stay in RAM";
    KCHECK_EQ(put(HOME_PATH "/root/kept.txt", secret), 0);
    KCHECK(has(HOME_PATH "/root/kept.txt", secret));      /* read: kept */
    uint64_t frame = 0;
    bool cached = false;
    struct vfs_file *f;
    if (vfs_open(HOME_PATH "/root/kept.txt", FILE_READ, &f) == 0) {
        cached = page_cache_frame_for_tests(f, 0, &frame);
        vfs_close(f);
    }
    const struct filesystem *fs = vfs_mounted_at(VAULT_PATH);
    size_t idle = page_cache_idle_count(fs);

    homes_session_end();
    bool locked = !vault_is_open() && crypt_device_gone();
    bool dropped = idle > 0 && page_cache_idle_count(fs) == 0;
    bool shows = false;
    if (cached) {
        const uint8_t *page = phys_to_virt(frame);
        size_t n = sizeof secret - 1;
        for (size_t i = 0; i + n <= PAGE_SIZE && !shows; i++)
            shows = memcmp(page + i, secret, n) == 0;
    }

    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    session_again();
    bool back = has(HOME_PATH "/root/kept.txt", secret);
    KCHECK_EQ(restart(), 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
    KCHECK(cached);
    KCHECK(locked);
    KCHECK(dropped);
    KCHECK(!shows);
    KCHECK(back);
}

/* A GPT on `name` with one partition: 1 MiB in, `mib` MiB long. */
static int one_partition(const char *name, uint64_t mib)
{
    struct disk_job job;
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_NEW_TABLE;
    r.table = DISK_TABLE_GPT;
    strlcpy(r.disk, name, sizeof r.disk);
    strlcpy(r.confirm, name, sizeof r.confirm);
    int err = diskman_run(&r, &job);
    if (err < 0)
        return err;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CREATE;
    strlcpy(r.disk, name, sizeof r.disk);
    r.start = 2048;
    r.sectors = mib * 2048;
    return diskman_run(&r, &job);
}

/* A second partition after the first (the repartitioning). */
static int second_partition(const char *name, uint64_t start_mib, uint64_t mib)
{
    struct disk_job job;
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CREATE;
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    strlcpy(r.disk, name, sizeof r.disk);
    r.start = start_mib * 2048;
    r.sectors = mib * 2048;
    int err = diskman_run(&r, &job);
    if (err < 0)
        kprintf("  [disk] %s\n", job.message);
    return err;
}

KTEST(homes_release_lets_the_encrypted_disk_be_repartitioned)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    struct block_device *disk = new_disk("ktvrel", 2 * VAULT_SECTORS);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    char recovery[CRYPT_RECOVERY_TEXT], where[FILE_PATH_MAX], busy[200];
    KCHECK_EQ(one_partition("ktvrel", 18), 0);
    int err = vault_test_setup("ktvrelp1", ROOT_PW, NULL, recovery, NULL, NULL);
    secure_zero(recovery, sizeof recovery);
    if (err != 0) {                     /* cleaned up first: KCHECK returns */
        block_remove_partitions(disk);
        drop_disk(&disk);
    }
    KCHECK_EQ(err, 0);
    KCHECK_EQ(put(HOME_PATH "/root/kept.txt", "kept through the release"), 0);
    uint32_t bob = 0;
    KCHECK_EQ(account_create("ktvrelbob", "bob password 1", &bob), 0);

    /* In use: its disk can't be repartitioned. */
    KCHECK_EQ(second_partition("ktvrel", 20, 8), -EBUSY);

    /* Released: in memory, the volume locked and forgotten. */
    KCHECK(says("release", "Your homes are now in memory; nothing is lost on the disk"));
    KCHECK(!vault_is_open());
    KCHECK(!vault_present());
    KCHECK(crypt_device_gone());
    KCHECK(homes_released());
    KCHECK(!homes_where(where, sizeof where));
    KCHECK_EQ(stat_of(HOME_PATH "/root"), 0);       /* root's home, in memory */
    KCHECK_EQ(stat_of(HOME_PATH "/root/kept.txt"), -ENOENT);
    KCHECK(says("", "RELEASED"));
    KCHECK(says("release", "in memory already"));
    /* A password check (sudo) works and doesn't open it again. */
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(!vault_is_open());
    /* K986: the accounts can't change while released - the change would
     * be in memory only, and the account (its key slot and home too)
     * back as it was at the next login. Refused, nothing changed. */
    KCHECK_EQ(account_delete("ktvrelbob"), -EROFS);
    KCHECK_EQ(account_set_password("ktvrelbob", "bob password 2"), -EROFS);
    KCHECK_EQ(account_create("ktvrelcarl", "carl password 1", NULL), -EROFS);
    KCHECK_EQ(account_change_password("ktvrelbob", "bob password 1", "bob password 3"), -EROFS);
    /* -EROFS only once the old password was checked: the login screen's
     * forced change logs in on it (session.c unsaved_change). */
    KCHECK_EQ(account_change_password("ktvrelnone", "any old one", "bob password 3"), -EACCES);
    struct account_entry still;
    KCHECK(account_by_name("ktvrelbob", &still));
    KCHECK(!account_by_name("ktvrelcarl", &still));

    /* Now the disk can change. */
    KCHECK_EQ(second_partition("ktvrel", 20, 8), 0);

    /* `homes attach`: findable again; root's password opens it. */
    KCHECK_EQ(homes_reattach(), 0);
    KCHECK(!homes_released());
    KCHECK(vault_scan());
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(vault_is_open());
    KCHECK(homes_where(where, sizeof where));
    KCHECK_STR_EQ(where, VAULT_PATH "/" HOMES_DISK_FOLDER);
    KCHECK(has(HOME_PATH "/root/kept.txt", "kept through the release"));
    KCHECK_EQ(homes_reattach(), -EALREADY);
    /* Attached again: the accounts change as ever. */
    KCHECK_EQ(account_check_password("ktvrelbob", "bob password 1", NULL), 0);
    KCHECK_EQ(account_delete("ktvrelbob"), 0);

    /* A file open there: refused, nothing changed. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(HOME_PATH "/root/kept.txt", FILE_READ, &f), 0);
    KCHECK_EQ(homes_release(busy, sizeof busy), -EBUSY);
    KCHECK(vault_is_open());
    KCHECK(!homes_released());
    KCHECK(homes_where(where, sizeof where));
    vfs_close(f);

    /* Released again; the next login brings it back. */
    KCHECK_EQ(homes_release(busy, sizeof busy), 0);
    homes_session_end();
    KCHECK(!homes_released());
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(vault_is_open());
    session_again();
    KCHECK(has(HOME_PATH "/root/kept.txt", "kept through the release"));

    KCHECK_EQ(restart(), 0);
    block_remove_partitions(disk);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
}

static bool reminded(void)
{
    kprintf_capture(said_text, sizeof said_text);
    shell_recovery_key_reminder();
    kprintf_capture(NULL, 0);
    return contains(said_text, "RECOVERY KEY") && contains(said_text, "passwd");
}

KTEST(vault_recovery_key_login_reminds_root_until_changed)
{
    char recovery[CRYPT_RECOVERY_TEXT];
    struct block_device *disk = vault_on("ktvault", recovery);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK(!vault_root_password_is_recovery_key());
    KCHECK(!reminded());

    /* Root's password forgotten: the recovery key opens it, and is root's
     * password now - reminded. */
    KCHECK_EQ(restart(), 0);
    /* K985: the recovery slot's own name typed as a login name opens
     * nothing (before, it went straight to that slot: a guessing budget
     * of its own, and no recovery record or reset of root's password). */
    char slot_key[40];
    KCHECK(crypt_recovery_normalize(recovery, slot_key, sizeof slot_key));
    KCHECK_EQ(account_check_password(CRYPT_RECOVERY, slot_key, NULL), -EACCES);
    secure_zero(slot_key, sizeof slot_key);
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password(CRYPT_RECOVERY, recovery, NULL), -EACCES);
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("ro\x02ot", ROOT_PW, NULL), -EACCES);
    KCHECK(!vault_is_open());
    /* K987: a typed name no account has is logged as "(unknown name)",
     * never as typed (often a password in the wrong field). */
    uint64_t before = security_events_last();
    KCHECK_EQ(account_check_password("hunter2secret", "not it", NULL), -EACCES);
    KCHECK_EQ(account_check_password("root", "not it either", NULL), -EACCES);
    static struct security_event events[64];
    size_t n = security_events_copy(events, 64, before);
    bool unknown = false, root = false, typed = false;
    for (size_t i = 0; i < n; i++) {
        if (events[i].kind != SECURITY_EVENT_LOGIN_FAILED)
            continue;
        unknown |= strcmp(events[i].subject, "(unknown name)") == 0;
        root |= strcmp(events[i].subject, "root") == 0;
        typed |= strstr(events[i].subject, "hunter2") != NULL ||
                 strstr(events[i].detail, "hunter2") != NULL;
    }
    KCHECK(unknown && root && !typed);
    KCHECK_EQ(account_check_password("root", recovery, NULL), 0);
    KCHECK(vault_is_open());
    KCHECK(vault_root_password_is_recovery_key());
    KCHECK(reminded());
    /* Every login until it changes, also after a restart (found again by
     * the recovery slot). */
    homes_session_end();
    KCHECK_EQ(account_check_password("root", recovery, NULL), 0);
    session_again();
    KCHECK(reminded());
    KCHECK_EQ(restart(), 0);
    KCHECK(!vault_root_password_is_recovery_key());
    KCHECK_EQ(account_check_password("root", recovery, NULL), 0);
    KCHECK(vault_root_password_is_recovery_key());

    /* Changed: no more reminders. */
    KCHECK_EQ(account_set_password("root", ROOT_PW), 0);
    KCHECK(!vault_root_password_is_recovery_key());
    KCHECK(!reminded());
    KCHECK_EQ(restart(), 0);
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(!vault_root_password_is_recovery_key());
    secure_zero(recovery, sizeof recovery);

    KCHECK_EQ(restart(), 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
}

/*
 * K157: an account made before `homes setup` has no key. Locked at every
 * logout, it couldn't ever open the volume; it is told so (only with its
 * right password), root's `passwd NAME` makes its key, and from then on
 * its own login opens the volume.
 */
KTEST(vault_account_without_a_key_gets_one_from_root)
{
    accounts_test_mode(true);
    account_delete("ktvdave");
    uint32_t dave = 0;
    KCHECK_EQ(account_create("ktvdave", "dave pw 1", &dave), 0);
    KCHECK_EQ(homes_create("ktvdave", dave), 0);
    char recovery[CRYPT_RECOVERY_TEXT];
    struct block_device *disk = vault_on("ktvault", recovery);
    secure_zero(recovery, sizeof recovery);
    KCHECK(disk != NULL);
    if (disk == NULL) {
        account_delete("ktvdave");
        return;
    }
    KCHECK(!vault_has_slot("ktvdave"));
    /* `homes` names him, and says what to do. */
    KCHECK(says("", "These accounts can't open the encrypted homes yet: "));
    KCHECK(says("", "ktvdave"));
    KCHECK(says("", "Set a new password for each\nwith 'passwd "));

    /* Locked: told he has no key - with his password only. */
    homes_session_end();
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("ktvdave", "dave pw 1", NULL), -ENOKEY);
    KCHECK_EQ(account_check_password("ktvdave", "a guess", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktvnobody", "dave pw 1", NULL), -EACCES);
    KCHECK(!vault_is_open());

    /* Root logs in and sets his password: his key is made. */
    KCHECK_EQ(restart(), 0);                  /* (the waits forgotten) */
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    session_again();
    KCHECK(vault_is_open());
    KCHECK_EQ(account_set_password("ktvdave", "dave new"), 0);
    KCHECK(vault_has_slot("ktvdave"));
    const char *text = said("");
    KCHECK(contains(text, "Who opens it with their password: root ktvdave"));
    KCHECK(!contains(text, "ktvdave.") && !contains(text, "ktvdave,"));

    /* Root logs out; Dave's login opens the volume. */
    homes_session_end();
    KCHECK(!vault_is_open());
    KCHECK_EQ(account_check_password("ktvdave", "dave new", NULL), 0);
    KCHECK(vault_is_open());
    session_again();

    KCHECK_EQ(account_delete("ktvdave"), 0);
    KCHECK_EQ(restart(), 0);
    drop_disk(&disk);
    KCHECK(!vault_scan());
    homes_refresh();
    homes_delete_tree(HOME_PATH "/ktvdave");
}

/* ------------------------------------------- the DISK_HOMES_* calls -- */
/*
 * session/homes_sys.c and keepfiles_setup_partition: the `homes` program's
 * calls (G8d stage 4). Driven here with kernel copies of the requests;
 * proc/syscall_disk.c only copies them.
 */

static struct disk_homes_request homes_req(const char *device, const char *password)
{
    struct disk_homes_request r;
    memset(&r, 0, sizeof r);
    strlcpy(r.device, device, sizeof r.device);
    strlcpy(r.password, password, sizeof r.password);
    return r;
}

static bool names_include(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; *p != '\0';) {
        if (strncmp(p, name, n) == 0 && (p[n] == ' ' || p[n] == '\0'))
            return true;
        while (*p != '\0' && *p != ' ')
            p++;
        while (*p == ' ')
            p++;
    }
    return false;
}

KTEST(homes_calls_are_roots_never_an_agents_and_refuse_bad_requests)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    struct cred user = CRED_USER, root = CRED_ROOT, agent = CRED_ROOT;
    agent.agent = 1;
    struct disk_homes_status st;
    struct disk_homes_key key;
    struct disk_homes_busy busy;
    struct disk_homes_request r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_status(&user, &st), -EPERM);
    KCHECK_EQ(homes_sys_status(&agent, &st), -EACCES);
    KCHECK_EQ(homes_sys_recovery(&user, &r, &key), -EPERM);
    KCHECK(r.password[0] == '\0');                      /* wiped all the same */
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_recovery(&agent, &r, &key), -EACCES);
    KCHECK_EQ(homes_sys_release(&user, &busy), -EPERM);
    KCHECK_EQ(homes_sys_release(&agent, &busy), -EACCES);
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_attach(&user, &r), -EPERM);
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_attach(&agent, &r), -EACCES);
    r = homes_req("ktvault", ROOT_PW);
    KCHECK_EQ(keepfiles_setup_partition(&r, &user), -EPERM);
    KCHECK_EQ(keepfiles_setup_partition(&r, &agent), -EACCES);

    /* Malformed: a device where none belongs, reserved bytes, no NUL. */
    r = homes_req("ktvault", ROOT_PW);
    KCHECK_EQ(homes_sys_recovery(&root, &r, &key), -EINVAL);
    r = homes_req("", ROOT_PW);
    r.reserved = 1;
    KCHECK_EQ(homes_sys_attach(&root, &r), -EINVAL);
    r = homes_req("", "");
    memset(r.password, 'x', sizeof r.password);
    KCHECK_EQ(homes_sys_recovery(&root, &r, &key), -EINVAL);
    r = homes_req("ktvault", ROOT_PW);
    r.reserved = 7;
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EINVAL);
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EINVAL);
    r = homes_req("", ROOT_PW);
    memset(r.device, 'a', sizeof r.device);
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EINVAL);

    /* Nothing encrypted: the status says so; the rest say why not. */
    KCHECK_EQ(homes_sys_status(&root, &st), 0);
    KCHECK(!(st.flags & (DISK_HOMES_ENCRYPTED | DISK_HOMES_OPEN | DISK_HOMES_RELEASED)));
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_recovery(&root, &r, &key), -ENOENT);
    KCHECK(key.key[0] == '\0');
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_attach(&root, &r), -EALREADY);
    r = homes_req("ktnosuch", ROOT_PW);
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -ENODEV);
    struct block_device *disk = new_disk("ktvault", VAULT_SECTORS);
    KCHECK(disk != NULL);
    r = homes_req("ktvault", ROOT_PW);
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EISDIR);   /* a whole disk */
    KCHECK(!vault_scan());
    drop_disk(&disk);
}

static void homes_calls_set_up(struct ktest_context *ktest_ctx)
{
    struct cred root = CRED_ROOT;
    KCHECK_EQ(one_partition("ktvhs", 18), 0);

    /* A wrong password: refused at once, nothing started. */
    struct disk_homes_request r = homes_req("ktvhsp1", "not root's");
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EACCES);
    KCHECK(!vault_scan());

    /* The setup runs in the background; its status hands the key once. */
    r = homes_req("ktvhsp1", ROOT_PW);
    int err = keepfiles_setup_partition(&r, &root);
    KCHECK_EQ(err, 0);
    struct disk_keep_status job;
    memset(&job, 0, sizeof job);
    for (int waited = 0; err == 0 && waited < 600; waited++) {
        KCHECK_EQ(keepfiles_status(&job, &root), 0);
        if (job.state != DISK_KEEP_WORKING)
            break;
        thread_sleep_ms(100);
    }
    KCHECK_EQ(job.state, DISK_KEEP_FINISHED);
    KCHECK_STR_EQ(job.device, "ktvhsp1");
    KCHECK(job.recovery_key[0] != '\0');
    char first_key[CRYPT_RECOVERY_TEXT];
    strlcpy(first_key, job.recovery_key, sizeof first_key);
    keepfiles_recovery_key_delivered(&job);
    secure_zero(&job, sizeof job);
    if (!vault_is_open()) {
        secure_zero(first_key, sizeof first_key);
        return;
    }
    r = homes_req("ktvhsp1", ROOT_PW);
    KCHECK_EQ(keepfiles_setup_partition(&r, &root), -EEXIST);

    struct disk_homes_status st;
    KCHECK_EQ(homes_sys_status(&root, &st), 0);
    KCHECK(st.flags & DISK_HOMES_ENCRYPTED);
    KCHECK(st.flags & DISK_HOMES_OPEN);
    KCHECK(st.flags & DISK_HOMES_RECOVERY_KEY);
    KCHECK_STR_EQ(st.device, "ktvhsp1");
    KCHECK_EQ(st.slots_max, (uint32_t)CRYPT_SLOTS);
    KCHECK(st.slots_used >= 2);                         /* root's and the key */
    KCHECK(names_include(st.with_key, "root"));
    KCHECK(!names_include(st.without_key, "root"));

    /* A new recovery key: the wrong password changes nothing. */
    struct disk_homes_key key;
    r = homes_req("", "not root's");
    KCHECK_EQ(homes_sys_recovery(&root, &r, &key), -EACCES);
    KCHECK(key.key[0] == '\0');
    KCHECK_EQ(vault_recovery_key_check(first_key), 0);
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_recovery(&root, &r, &key), 0);
    KCHECK(r.password[0] == '\0');                      /* the kernel copy wiped */
    KCHECK(key.key[0] != '\0');
    KCHECK_EQ(vault_recovery_key_check(key.key), 0);
    KCHECK_EQ(vault_recovery_key_check(first_key), -EACCES);
    secure_zero(first_key, sizeof first_key);
    secure_zero(&key, sizeof key);
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);   /* (the count reset) */

    /* Released: in memory and locked; attach without a password finds
     * it again but leaves it locked; root's password opens it. */
    struct disk_homes_busy busy;
    KCHECK_EQ(homes_sys_release(&root, &busy), 0);
    KCHECK_EQ(homes_sys_status(&root, &st), 0);
    KCHECK(st.flags & DISK_HOMES_RELEASED);
    KCHECK(!(st.flags & DISK_HOMES_OPEN));
    KCHECK_EQ(homes_sys_release(&root, &busy), -ENOENT);
    r = homes_req("", "");
    KCHECK_EQ(homes_sys_attach(&root, &r), -ENOKEY);
    KCHECK(!vault_is_open());
    KCHECK_EQ(homes_sys_status(&root, &st), 0);
    KCHECK(!(st.flags & DISK_HOMES_RELEASED));
    KCHECK(st.flags & DISK_HOMES_ENCRYPTED);
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(vault_is_open());

    KCHECK_EQ(homes_sys_release(&root, &busy), 0);
    r = homes_req("", "not root's");
    KCHECK_EQ(homes_sys_attach(&root, &r), -EACCES);
    KCHECK(!vault_is_open());
    KCHECK_EQ(homes_sys_release(&root, &busy), -ENOENT);  /* not on a disk now */
    KCHECK_EQ(account_check_password("root", ROOT_PW, NULL), 0);
    KCHECK(vault_is_open());
    KCHECK_EQ(homes_sys_release(&root, &busy), 0);
    r = homes_req("", ROOT_PW);
    KCHECK_EQ(homes_sys_attach(&root, &r), 0);
    KCHECK(vault_is_open());
    KCHECK_EQ(homes_sys_status(&root, &st), 0);
    KCHECK(st.flags & DISK_HOMES_ON_DISK);

    session_again();
    KCHECK_EQ(restart(), 0);
}

/*
 * keepfiles_setup_partition is the real setup (vault_setup): it takes the
 * homes from where they are now. On the test run's FAT32 system disk that
 * is /disk, and a finished setup writes /disk's Kovalen/ENCRYPTED note and
 * wipes its Kovalen/Home and System - every later test then ran with the
 * system disk's homes gone and its note naming a volume no longer here
 * (found by the K1186 test). So /home goes into memory first, and comes
 * back onto /disk at the end; the disk must be as it was.
 */
KTEST(homes_calls_set_up_a_partition_and_change_the_recovery_key)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    KCHECK(!vault_noted_missing());
    char where[FILE_PATH_MAX], before[FILE_PATH_MAX];
    bool was_on_disk = homes_where(before, sizeof before);
    if (was_on_disk)
        KCHECK_EQ(homes_to_memory(), 0);
    KCHECK(!homes_where(where, sizeof where));
    struct block_device *disk = new_disk("ktvhs", 2 * VAULT_SECTORS);
    KCHECK(disk != NULL);
    if (disk != NULL)
        homes_calls_set_up(ktest_ctx);     /* (a failed check returns here) */
    /* Back as it was, whatever the checks said. */
    if (vault_present())
        vault_test_forget();
    if (disk != NULL) {
        block_remove_partitions(disk);
        drop_disk(&disk);
    }
    homes_test_choose();
    KCHECK(!vault_scan());
    KCHECK(!vault_noted_missing());         /* no note left on the system disk */
    if (was_on_disk) {
        KCHECK(homes_where(where, sizeof where));
        KCHECK_STR_EQ(where, before);
        KCHECK_EQ(stat_of(HOME_PATH "/root"), 0);   /* its homes not wiped */
    }
}

/* Audit 13: setting up the encrypted homes takes a disk over; who did it,
 * on which disk, and what came of it are in the security log - a refused
 * try too (here: no such disk). */
KTEST(vault_setup_is_in_the_security_log)
{
    char recovery[CRYPT_RECOVERY_TEXT];
    uint64_t before = security_events_last();
    KCHECK(vault_test_setup("ktvnodisk", "not root's password", NULL, recovery, NULL, NULL) < 0);
    struct security_event *e = kcalloc(32, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 32, before);
    bool logged = false;
    for (size_t i = 0; i < n; i++)
        logged |= e[i].kind == SECURITY_EVENT_ADMIN && strcmp(e[i].subject, "ktvnodisk") == 0 &&
                  strncmp(e[i].detail, "encrypted homes set up on ktvnodisk: ", 37) == 0;
    kfree(e);
    KCHECK(logged);
}
