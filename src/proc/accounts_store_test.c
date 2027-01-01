/*
 * accounts_store_test.c - the accounts FAIL CLOSED (G8 item 1, the
 * owner's decision; proc/accounts.h), su and sudo with root's built-in
 * password (item 4), and the keep-files recovery key handed over only
 * once it arrived (item 6).
 *
 * The accounts tests give the running accountk a store of their own: a
 * FAT32 RAM disk at TOP, laid out like a system disk, through the
 * power-cut wrapper (test/ktest_disk.h). The accounts in memory are
 * written there first (as on any new system disk), then:
 *   - DAMAGED: a file that breaks the rules - kept aside as
 *     accounts.damaged-N, never written over; root locked (not even
 *     "toor" opens it), nobody else in, no change; still so after a
 *     restart of accountk; recovered (RECOVER) with the people whose
 *     lines were whole, after a restart of accountk too (K427);
 *   - UNREADABLE (security_store_test_fail_reads): locked, the file not
 *     touched; unlocked once it reads; an error that passes is retried;
 *   - A POWER CUT after every write request of an account change: after
 *     the "reboot" and the volume's own repair, the accounts are never
 *     locked and hold the change or not;
 *   - the same for the accounts' first save on a new disk (K426, K498): a
 *     short accounts.new is kept aside as accounts.damaged-N, never made
 *     the file, and root is locked until a recovery (fail closed).
 * At the end the store, the accounts file and the accounts in memory are
 * as they were.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "proc/accounts.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "session/keepfiles.h"
#include "shell/users.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/sha256.h"           /* secure_zero */

#define TOP         "/tmp/ktacct"
#define FOLDER      TOP "/Kovalen/System"
#define FILE_       FOLDER "/" ACCOUNTS_FILE
#define FAT_SECTORS (40u * 2048)
#define MAX_CUTS    2000u

struct saved {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    bool persistent;
};

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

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

/* The test volume mounted: the security store and the accounts on it. */
static int use_volume(struct ktest_volume *v)
{
    int err = ktest_volume_mount(v);
    struct filesystem *fs = err == 0 ? vfs_mounted_at(TOP) : NULL;
    if (fs == NULL)
        return err < 0 ? err : -ENODEV;
    security_store_attach(fs, TOP, "Kovalen/System");
    return accounts_set_store(FOLDER);
}

/* ...and let go of again (the accounts stay in memory meanwhile). */
static int leave_volume(struct ktest_volume *v)
{
    security_store_detach();
    accounts_set_store(NULL);
    return ktest_volume_unmount(v);
}

static void restore(const struct saved *s)
{
    if (s->fs != NULL) {
        security_store_attach(s->fs, s->mount, s->folder);
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, "%s/%s", s->mount, s->folder);
        accounts_set_store(s->persistent ? path : NULL);
    } else {
        security_store_detach();
        accounts_set_store(NULL);
    }
}

/* Kill accountk and start another (as initk would). */
static bool restart_accountk(void)
{
    struct process *svc = accounts_service_process();
    if (svc == NULL)
        return false;
    process_kill(svc);
    process_put(svc);
    uint64_t end = timer_uptime_ms() + 3000;
    while (accounts_service_attached() && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    return accounts_service_start(false, 5000) == 0;
}

/* Root locked for `why`, nobody else in, no change possible. */
static void check_locked(struct ktest_context *ktest_ctx, uint32_t why)
{
    KCHECK_EQ(account_store_locked(), why);
    KCHECK(!account_root_password_is_default());
    KCHECK(!account_must_change_password("root"));
    struct cred c;
    KCHECK_EQ(account_check_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD, &c), -EACCES);
    KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, &c), -EACCES);
    struct account_entry e;
    KCHECK(!account_by_name("ktuser", &e));
    KCHECK_EQ(account_create("ktnew", "ktnew password", NULL), -EROFS);
    KCHECK_EQ(account_set_password("root", "anything else"), -EROFS);
}

static void damaged_and_unreadable(struct ktest_context *ktest_ctx, const char *good,
                                   size_t good_size)
{
    /* DAMAGED: garbage over the file (as a disk might leave it). */
    KCHECK_EQ(security_store_replace(ACCOUNTS_FILE, "garbage\n", 8), 0);
    KCHECK_EQ(accounts_reload(), 0);
    check_locked(ktest_ctx, ACCOUNT_ENTRY_STORE_DAMAGED);
    KCHECK(!exists(FILE_));
    KCHECK(holds(FILE_ ".damaged-1", "garbage\n", 8));
    /* A new accountk: the file is aside, none in its place - still
     * damaged, not a new disk (no "toor" again). */
    KCHECK(restart_accountk());
    check_locked(ktest_ctx, ACCOUNT_ENTRY_STORE_DAMAGED);
    KCHECK(!exists(FILE_));
    /* Recovery: only with an acceptable password, only once. */
    KCHECK_EQ(account_recover_root(ACCOUNT_DEFAULT_ROOT_PASSWORD, ACCOUNT_REQ_BY_RESCUE),
              -EINVAL);
    KCHECK_EQ(account_recover_root("kt recovered", 0), -EINVAL);
    KCHECK_EQ(account_recover_root("kt recovered", ACCOUNT_REQ_BY_RESCUE), 0);
    KCHECK_EQ(account_store_locked(), 0u);
    KCHECK_EQ(account_check_password("root", "kt recovered", NULL), 0);
    KCHECK(exists(FILE_));
    KCHECK(holds(FILE_ ".damaged-1", "garbage\n", 8));
    KCHECK_EQ(account_recover_root("kt again", ACCOUNT_REQ_BY_RESCUE), -EALREADY);

    /* Damaged with whole lines in it (root's broken): those people come
     * back with their own passwords at the recovery. */
    char *broken = kmalloc(good_size);
    KCHECK(broken != NULL);
    if (broken == NULL)
        return;
    memcpy(broken, good, good_size);
    char *root = NULL;
    for (size_t i = 0; i + 9 <= good_size && root == NULL; i++)
        if (memcmp(broken + i, "root:0:0:", 9) == 0 && (i == 0 || broken[i - 1] == '\n'))
            root = broken + i;
    KCHECK(root != NULL);
    if (root != NULL) {
        root[5] = 'X';
        KCHECK_EQ(security_store_replace(ACCOUNTS_FILE, broken, good_size), 0);
        KCHECK_EQ(accounts_reload(), 0);
        check_locked(ktest_ctx, ACCOUNT_ENTRY_STORE_DAMAGED);
        KCHECK(holds(FILE_ ".damaged-2", broken, good_size));
        /* K427: accountk restarted before the recovery - the whole lines
         * are read back from the newest file aside (damaged-2, not the
         * garbage of damaged-1), so the people still come back. */
        KCHECK(restart_accountk());
        check_locked(ktest_ctx, ACCOUNT_ENTRY_STORE_DAMAGED);
        KCHECK_EQ(account_recover_root("kt recovered 2", ACCOUNT_REQ_BY_RECOVERY_KEY), 0);
        KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
        KCHECK_EQ(account_check_password("root", "kt recovered 2", NULL), 0);
    }
    kfree(broken);

    /* UNREADABLE: locked, and the file is not touched. */
    void *before;
    size_t before_size;
    KCHECK_EQ(vfs_read_whole(FILE_, 1u << 20, &before, &before_size), 0);
    security_store_test_fail_reads(ACCOUNTS_FILE, -EIO, 1000000);
    KCHECK_EQ(accounts_reload(), 0);
    check_locked(ktest_ctx, ACCOUNT_ENTRY_STORE_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK(holds(FILE_, before, before_size));
    KCHECK(!exists(FILE_ ".damaged-3"));
    kfree(before);
    /* It reads again: unlocked, as it was. */
    KCHECK_EQ(accounts_reload(), 0);
    KCHECK_EQ(account_store_locked(), 0u);
    KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
    /* An error that passes is tried again: nothing locked. */
    security_store_test_fail_reads(ACCOUNTS_FILE, -EBUSY, 2);
    KCHECK_EQ(accounts_reload(), 0);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK_EQ(account_store_locked(), 0u);
    KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);

    /* Back to the file the test started with. */
    KCHECK_EQ(security_store_replace(ACCOUNTS_FILE, good, good_size), 0);
    KCHECK_EQ(accounts_reload(), 0);
    KCHECK_EQ(account_store_locked(), 0u);
}

/* A power cut after write request N of creating an account: never locked
 * after it, and the account is there whole or not at all. */
static void power_cuts(struct ktest_context *ktest_ctx, struct ktest_volume *v)
{
    unsigned had = 0, not = 0;
    uint64_t cut = 0;
    for (; cut < MAX_CUTS; cut++) {
        KCHECK_EQ(use_volume(v), 0);
        powercut_arm_writes(cut, POWERCUT_DROP);
        int made = account_create("ktpower", "power password", NULL);
        bool lost = powercut_dropped();
        leave_volume(v);
        lost |= powercut_dropped();
        KCHECK(lost || made == 0);
        KCHECK_EQ(ktest_volume_reboot(v), 0);
        struct ktest_fsck check;
        KCHECK_EQ(ktest_volume_fsck(v, true, &check), 0);
        KCHECK_EQ(check.left, 0);
        KCHECK_EQ(use_volume(v), 0);
        uint32_t locked = account_store_locked();
        if (locked != 0)
            kprintf("\n      cut after write %lu: the accounts are locked (%u)",
                    (unsigned long)cut, locked);
        KCHECK_EQ(locked, 0u);
        KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
        struct account_entry e;
        if (account_by_name("ktpower", &e)) {
            KCHECK_EQ(account_check_password("ktpower", "power password", NULL), 0);
            had++;
        } else {
            not++;
        }
        KCHECK(lost || account_by_name("ktpower", &e));
        leave_volume(v);
        KCHECK_EQ(ktest_volume_rewind(v), 0);
        if (!lost || ktest_ctx->failed)
            break;
    }
    KCHECK(cut < MAX_CUTS);
    kprintf("\n      %lu cuts: the account there %u, not there %u", (unsigned long)cut + 1,
            had, not);
    /* The accounts in memory as the file at the mark: read once more. */
    KCHECK_EQ(use_volume(v), 0);
    leave_volume(v);
}

KTEST(accounts_fail_closed_when_the_file_is_damaged_or_unreadable)
{
    struct saved saved;
    security_store_test_get(&saved.fs, saved.mount, saved.folder);
    saved.persistent = accounts_persistent();
    accounts_test_mode(true);
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_FAT32, "ktacct", FAT_SECTORS, TOP);
    KCHECK_EQ(err, 0);
    if (err < 0)
        return;
    bool ready = ktest_volume_mount(&v) == 0 && vfs_mkdir(TOP "/Kovalen") == 0 &&
                 vfs_mkdir(FOLDER) == 0 && vfs_chmod(FOLDER, 0700) == 0 &&
                 ktest_volume_unmount(&v) == 0;
    KCHECK(ready);
    void *good = NULL;
    size_t good_size = 0;
    if (ready) {
        /* A new system disk: the accounts in memory are written onto it. */
        KCHECK_EQ(use_volume(&v), 0);
        KCHECK(exists(FILE_));
        KCHECK_EQ(security_store_read(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &good, &good_size),
                  0);
    }
    if (good != NULL) {
        damaged_and_unreadable(ktest_ctx, good, good_size);
        leave_volume(&v);
        powercut_mark();
        if (!ktest_ctx->failed)
            power_cuts(ktest_ctx, &v);
        powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
        kfree(good);
    } else {
        leave_volume(&v);
    }
    ktest_volume_drop(&v);
    vfs_rmdir(TOP);
    restore(&saved);
    KCHECK_EQ(account_store_locked(), 0u);
    KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
}

/*
 * K426 and K498: a power cut after every write request of the accounts'
 * FIRST save (a new system disk: what is in memory goes onto it). After
 * the "reboot" and the volume's own repair: the accounts are whole
 * (promoted, or saved again from memory) - or a short leftover is kept
 * aside as accounts.damaged-N, never in the file's place, and root is
 * LOCKED until a recovery (K498, the owner's decision, 27 December 2026:
 * fail closed, never the built-in password of a new disk).
 */
KTEST(accounts_survive_a_power_cut_in_their_first_save)
{
    struct saved saved;
    security_store_test_get(&saved.fs, saved.mount, saved.folder);
    saved.persistent = accounts_persistent();
    accounts_test_mode(true);
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_FAT32, "ktacct1", FAT_SECTORS, TOP);
    KCHECK_EQ(err, 0);
    if (err < 0)
        return;
    bool ready = ktest_volume_mount(&v) == 0 && vfs_mkdir(TOP "/Kovalen") == 0 &&
                 vfs_mkdir(FOLDER) == 0 && vfs_chmod(FOLDER, 0700) == 0 &&
                 ktest_volume_unmount(&v) == 0;
    KCHECK(ready);
    unsigned whole = 0, kept_aside = 0;
    uint64_t cut = 0;
    if (ready) {
        powercut_mark();
        for (; cut < MAX_CUTS; cut++) {
            powercut_arm_writes(cut, POWERCUT_DROP);
            int used = use_volume(&v);          /* the first save, cut */
            bool lost = powercut_dropped();
            leave_volume(&v);
            lost |= powercut_dropped();
            KCHECK(lost || used == 0);
            KCHECK_EQ(ktest_volume_reboot(&v), 0);
            struct ktest_fsck check;
            KCHECK_EQ(ktest_volume_fsck(&v, true, &check), 0);
            KCHECK_EQ(check.left, 0);
            bool short_left = false;
            if (ktest_volume_mount(&v) == 0) {
                void *data = NULL;
                size_t size = 0;
                /* What the cut left, before anyone judged it. */
                if (!exists(FILE_) &&
                    vfs_read_whole(FILE_ ".new", 1u << 20, &data, &size) == 0) {
                    static const char end[] = "# end of the accounts\n";
                    short_left = size < sizeof end - 1 ||
                                 memcmp((char *)data + size - (sizeof end - 1), end,
                                        sizeof end - 1) != 0;
                    kfree(data);
                }
                ktest_volume_unmount(&v);
            }
            KCHECK_EQ(use_volume(&v), 0);
            uint32_t locked = account_store_locked();
            bool aside = exists(FILE_ ".damaged-1");
            KCHECK(!exists(FILE_ ".new"));
            KCHECK(!exists(FILE_ ".unfinished-1"));
            if (short_left) {
                /* K498: a cut first save is damage - kept aside, root
                 * locked until a recovery, never the built-in password. */
                KCHECK(aside);
                KCHECK(locked != 0);
                KCHECK(!exists(FILE_));
                KCHECK_EQ(account_check_password("root", "toor", NULL), -EACCES);
            } else {
                if (locked != 0)
                    kprintf("\n      cut after write %lu: the accounts are locked (%u)",
                            (unsigned long)cut, locked);
                KCHECK_EQ(locked, 0u);
                KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
                KCHECK(exists(FILE_));
                KCHECK(!aside);
            }
            kept_aside += aside;
            whole += !aside;
            leave_volume(&v);
            /* Locked: a real reboot starts accountk whole again; here the
             * system's own store unlocks it (its file reads), before the
             * next round's first save from memory. */
            if (short_left)
                restore(&saved);
            KCHECK_EQ(ktest_volume_rewind(&v), 0);
            if (!lost || ktest_ctx->failed)
                break;
        }
        KCHECK(cut < MAX_CUTS);
        kprintf("\n      %lu cuts: whole %u, a short one kept aside (locked) %u", (unsigned long)cut + 1,
                whole, kept_aside);
        powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    }
    ktest_volume_drop(&v);
    vfs_rmdir(TOP);
    restore(&saved);
    KCHECK_EQ(account_store_locked(), 0u);
    KCHECK_EQ(account_check_password("ktuser", KTUSER_PASSWORD, NULL), 0);
}

/* ------------------------------------------------- su, sudo (item 4) -- */

KTEST(su_and_sudo_refuse_while_root_has_the_built_in_password)
{
    if (!account_must_change_password("root"))
        return;                         /* (test-keep-default-password) */
    static char said[512];
    struct cred old = cred_set_current(CRED_USER);
    kprintf_capture(said, sizeof said);
    cmd_su("root");
    struct cred after_su = cred_current();
    cmd_sudo("id");
    struct cred after_sudo = cred_current();
    kprintf_capture(NULL, 0);
    cred_set_current(old);
    KCHECK_EQ(after_su.uid, UID_USER);
    KCHECK_EQ(after_sudo.uid, UID_USER);
    KCHECK(strstr(said, "su: root still has the built-in password") != NULL);
    KCHECK(strstr(said, "sudo: root still has the built-in password") != NULL);
    KCHECK(strstr(said, "uid=0") == NULL);
}

/* ------------------------------------------ the recovery key (item 6) -- */

KTEST(keepfiles_recovery_key_is_wiped_only_once_handed_over)
{
    struct cred root = CRED_ROOT, user = CRED_USER;
    struct disk_keep_status s;
    keepfiles_test_set_recovery_key("ABCD-EFGH-1234");
    KCHECK_EQ(keepfiles_status(&s, &user), -EPERM);
    /* Read, but not delivered (the copy to the program failed): kept. */
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK(strcmp(s.recovery_key, "ABCD-EFGH-1234") == 0);
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK(strcmp(s.recovery_key, "ABCD-EFGH-1234") == 0);
    /* Delivered: gone. */
    keepfiles_recovery_key_delivered(&s);
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK_EQ(s.recovery_key[0], '\0');
    /* A key delivered after a newer one was made: the newer one stays. */
    struct disk_keep_status older;
    memset(&older, 0, sizeof older);
    strlcpy(older.recovery_key, "OLD-KEY", sizeof older.recovery_key);
    keepfiles_test_set_recovery_key("NEW-KEY");
    keepfiles_recovery_key_delivered(&older);
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK(strcmp(s.recovery_key, "NEW-KEY") == 0);
    keepfiles_test_set_recovery_key(NULL);
}

/* What a root shell wrote into `path` (up to size - 1 bytes), or "". */
static void read_small_file(const char *path, char *out, size_t size)
{
    struct vfs_file *f;
    out[0] = '\0';
    if (vfs_open(path, FILE_READ, &f) < 0)
        return;
    long n = vfs_read(f, out, size - 1);
    vfs_close(f);
    out[n > 0 ? n : 0] = '\0';
}

static int root_shell(const char *line)
{
    const char *argv[] = { "kosh", "-c", line };
    struct process *p;
    if (process_spawn_as("kosh", argv, 3, NULL, "/", 0, NULL, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* K1447 (audit 16, L10): a setup that finished while nothing followed it
 * (its window closed) left its recovery key, shown only once, in the
 * kernel for good. Plain `homes` hands it out now - but only where it can
 * be shown: `homes > FILE` without --json never takes it (the kernel
 * wipes it once handed over), `homes --json` into a file does. */
KTEST(homes_hands_out_a_recovery_key_no_one_was_shown)
{
    struct cred root = CRED_ROOT;
    struct disk_keep_status s;
    static char out[4096];
    keepfiles_test_set_finished("KT1447-ABCD-EFGH");
    /* Redirected without --json: not taken, not written. */
    KCHECK_EQ(root_shell("homes > /tmp/kt1447.txt"), 0);
    read_small_file("/tmp/kt1447.txt", out, sizeof out);
    KCHECK(out[0] != '\0' && strstr(out, "KT1447") == NULL);
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK(strcmp(s.recovery_key, "KT1447-ABCD-EFGH") == 0);
    /* --json into a file: handed out there, once, under its own name. */
    KCHECK_EQ(root_shell("homes --json > /tmp/kt1447.txt"), 0);
    read_small_file("/tmp/kt1447.txt", out, sizeof out);
    KCHECK(strstr(out, "\"pending_recovery_key\":\"KT1447-ABCD-EFGH\"") != NULL);
    KCHECK_EQ(keepfiles_status(&s, &root), 0);
    KCHECK_EQ(s.recovery_key[0], '\0');
    /* Handed out: the next `homes --json` has none. */
    KCHECK_EQ(root_shell("homes --json > /tmp/kt1447.txt"), 0);
    read_small_file("/tmp/kt1447.txt", out, sizeof out);
    KCHECK(out[0] == '{' && strstr(out, "pending_recovery_key") == NULL);
    secure_zero(out, sizeof out);
    vfs_unlink("/tmp/kt1447.txt");
    keepfiles_test_set_finished(NULL);
}
