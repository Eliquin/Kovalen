/*
 * security_test.c - tests for execution control (S3), the protected
 * security service and its store (S4), and the wait after wrong
 * passwords and the forced change of root's password (S10).
 *
 * PLAN.md section 5, threat 3 (a malicious or buggy program): a program
 * copied to /tmp, a folder that is only "allowed" by its spelling, a
 * stranger's disk mounted where an allowed one was, a USB stick, code
 * written into memory, ending the service, writing the store under
 * another spelling. Threat 4 (someone guessing passwords): the waits,
 * many guesses at once, a guess on someone else's name.
 *
 * The tests attach their own security store (a RAM file system, or a
 * FAT32 RAM disk) and put the real one back afterwards, and start their
 * own copy of securityk: the session's keeper never runs in test mode.
 */
#include "test/ktest.h"
#include "security/security.h"
#include "proc/accounts.h"
#include "proc/process.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "sync/mutex.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/log_chain.h"
#include "abi/exceptions.h"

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

/* /bin/hello copied to `to`, rwxr-xr-x. */
static int copy_hello(const char *to)
{
    void *image;
    size_t size;
    int err = vfs_read_whole("/bin/hello", 4u << 20, &image, &size);
    if (err < 0)
        return err;
    err = put(to, image, size);
    kfree(image);
    return err == 0 ? vfs_chmod(to, 0755) : err;
}

/* Run a program as `cred` and wait: its exit code, or the spawn error. */
static int run_as(struct cred cred, const char *const *argv, size_t argc, unsigned flags)
{
    struct process *p;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", flags, &cred, &p);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(20000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    if (flags & SPAWN_FOREGROUND)
        process_set_foreground(0);
    return code;
}

static bool holds(const char *text, const char *part)
{
    size_t length = strlen(part);
    for (; *text != '\0'; text++)
        if (strncmp(text, part, length) == 0)
            return true;
    return false;
}

/* Is there an event of `kind` after `after` whose subject or detail
 * holds `part`? */
static bool logged(uint32_t kind, uint64_t after, const char *part)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, after);
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == kind &&
            (holds(events[i].subject, part) || holds(events[i].detail, part)))
            return true;
    return false;
}

/* The store attached before a test, to put back after it. */
struct saved_store {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX];
    char folder[FILE_PATH_MAX];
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

/* The guard's verdict, called the way the VFS calls it (fs lock held). */
static int guard(struct filesystem *fs, const char *relative)
{
    mutex_lock(&fs->lock);
    int err = security_store_guard(fs, relative);
    mutex_unlock(&fs->lock);
    return err;
}

/* Delete what the store tests leave in their RAM file system, unmount
 * it and remove the mount point. */
static void empty_and_unmount(const char *mount)
{
    static const char *const names[] = {
        SECURITY_STORE_MARKER, "ktfile", "ktfile.new", "ktlog", "ktsvc", "ktsvc.new",
        "ktkeep", "ktkeep.new",
        SECURITY_LOG_FILE, SECURITY_LOG_FILE ".old", EXEC_POLICY_FILE,
    };
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        ksnprintf(path, sizeof path, "%s/Kovalen/System/%s", mount, names[i]);
        vfs_unlink(path);
    }
    ksnprintf(path, sizeof path, "%s/Kovalen/System", mount);
    vfs_rmdir(path);
    ksnprintf(path, sizeof path, "%s/Kovalen/Home", mount);
    vfs_rmdir(path);
    ksnprintf(path, sizeof path, "%s/Kovalen", mount);
    vfs_rmdir(path);
    vfs_unmount(mount);
    vfs_rmdir(mount);
}

/* The wait after wrong passwords (S10) is accountk's now: its tests are
 * in `accountk --selftest` (user/programs/accountk/selftest.c). */

/* ------------------------------------------- root's forced change (S10) -- */

KTEST(security_root_must_replace_the_built_in_password)
{
    accounts_test_mode(true);
    /* (Root keeps toor in test mode; the check itself is what matters.) */
    KCHECK_EQ(account_must_change_password("root"), account_root_password_is_default());
    KCHECK(!account_must_change_password("ktuser"));
    KCHECK(!account_must_change_password("ktnosuchname"));

    KCHECK(!account_new_password_acceptable("toor"));       /* the built-in one */
    KCHECK(!account_new_password_acceptable("abc"));        /* too short */
    KCHECK(!account_new_password_acceptable(""));
    KCHECK(!account_new_password_acceptable("tab\there"));
    KCHECK(account_new_password_acceptable("a much longer one"));
    /* K1435: at least 8 characters - characters, not bytes - and not one
     * of the most common, a-z case ignored. */
    KCHECK(!account_new_password_acceptable("abcd"));       /* the old minimum */
    KCHECK(!account_new_password_acceptable("abcdefg"));    /* 7 */
    KCHECK(account_new_password_acceptable("abcdefgx"));    /* 8 */
    KCHECK(!account_new_password_acceptable("\xC5\xBC\xC3\xB3\xC5\x82wiak"));  /* 7 (10 bytes) */
    KCHECK(account_new_password_acceptable("\xC5\xBC\xC3\xB3\xC5\x82wiaki"));  /* 8 */
    KCHECK(!account_new_password_acceptable("password"));
    KCHECK(!account_new_password_acceptable("PassWord"));
    KCHECK(!account_new_password_acceptable("12345678"));
    KCHECK(!account_new_password_acceptable("123456789"));
    KCHECK(!account_new_password_acceptable("QwertyUiop"));
    KCHECK(!account_new_password_acceptable("11111111"));
    KCHECK(!account_new_password_acceptable("00000000"));
    KCHECK(!account_new_password_acceptable("iloveyou"));
    KCHECK(!account_new_password_acceptable("Kovalen1"));
    KCHECK(account_new_password_acceptable("password!"));   /* not on the list */

    account_delete("ktchange");
    /* Every new password: a create, a set and a change alike. */
    KCHECK_EQ(account_create("ktchange", "short", NULL), -EINVAL);
    KCHECK_EQ(account_create("ktchange", "Password", NULL), -EINVAL);
    KCHECK_EQ(account_create("ktchange", "first one", NULL), 0);
    KCHECK_EQ(account_set_password("ktchange", "1234567"), -EINVAL);
    KCHECK_EQ(account_set_password("ktchange", "iloveyou"), -EINVAL);
    KCHECK_EQ(account_check_password("ktchange", "first one", NULL), 0);   /* unchanged */
    KCHECK_EQ(account_change_password("ktchange", "wrong", "second one"), -EACCES);
    KCHECK_EQ(account_change_password("ktchange", "first one", "toor"), -EINVAL);
    KCHECK_EQ(account_change_password("ktchange", "first one", "ab"), -EINVAL);
    KCHECK_EQ(account_change_password("ktchange", "first one", "12345678"), -EINVAL);
    KCHECK_EQ(account_change_password("ktchange", "first one", "second one"), 0);
    KCHECK_EQ(account_check_password("ktchange", "first one", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktchange", "second one", NULL), 0);
    KCHECK_EQ(account_delete("ktchange"), 0);
}

/* ------------------------------------------------------------- events -- */

KTEST(security_events_are_kept_cleaned_and_rate_limited)
{
    uint64_t before = security_events_last();
    security_event(SECURITY_EVENT_ACCOUNT, UID_ROOT, 0, "kttest", "a test event %d", 42);
    KCHECK(security_events_last() > before);
    KCHECK(logged(SECURITY_EVENT_ACCOUNT, before, "a test event 42"));

    /* What a program reports can't forge lines or colour the log. */
    uint64_t mark = security_events_last();
    int err = security_events_report(UID_USER, 0, "kttest", "one\nfake line\x1b[31m");
    if (err == 0) {
        static struct security_event e[4];
        size_t n = security_events_copy(e, 4, mark);
        KCHECK(n >= 1);
        for (const char *t = e[n - 1].detail; *t; t++)
            KCHECK((unsigned char)*t >= 0x20);
    }
    /* At most SECURITY_REPORTS_PER_SECOND a second. */
    int refused = 0;
    for (int i = 0; i < 3 * SECURITY_REPORTS_PER_SECOND; i++)
        refused += security_events_report(UID_USER, 0, "kttest", "flood") == -EAGAIN;
    KCHECK(refused > 0);

    /* The service's text: log lines, and nothing again once written. */
    char *text = kmalloc(SECURITY_REQUEST_DATA_MAX);
    KCHECK(text != NULL);
    if (text != NULL) {
        uint64_t last = 0;
        size_t n = security_events_pending_text(text, SECURITY_REQUEST_DATA_MAX, &last);
        KCHECK(n > 0);
        KCHECK(last >= mark);
        KCHECK(text[n - 1] == '\n');
        security_events_written(security_events_last());
        KCHECK_EQ(security_events_pending_text(text, SECURITY_REQUEST_DATA_MAX, &last), 0);
        kfree(text);
    }
}

/* -------------------------------------------------- execution control -- */

static int unsaved_check = 1;

static void check_while_unsaved(void)
{
    unsaved_check = exec_policy_check("/tmp/ktexec/hello");
}

KTEST(security_programs_run_only_from_trusted_places)
{
    exec_policy_test_open(false);
    size_t places_before = exec_policy_places(NULL, 0);
    uint32_t refused_before = exec_policy_refused();
    uint64_t before = security_events_last();
    vfs_mkdir("/tmp/ktexec");
    KCHECK_EQ(copy_hello("/tmp/ktexec/hello"), 0);

    KCHECK_EQ(exec_policy_check("/bin/hello"), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/hello"), -EUNTRUSTED);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/../ktexec/hello"), -EUNTRUSTED);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/nothing"), -ENOENT);
    const char *argv[] = { "/tmp/ktexec/hello" };
    KCHECK_EQ(run_as(CRED_ROOT, argv, 1, 0), -EUNTRUSTED);      /* root too */
    KCHECK_EQ(run_as(CRED_USER, argv, 1, 0), -EUNTRUSTED);
    KCHECK(exec_policy_refused() >= refused_before + 2);
    KCHECK(logged(SECURITY_EVENT_EXEC_REFUSED, before, "/tmp/ktexec/hello"));

    /* Root allows the folder: now it runs, for everyone. */
    KCHECK_EQ(exec_policy_allow("/", 0), -EINVAL);                 /* = execpolicy=off */
    KCHECK_EQ(exec_policy_allow("/tmp/ktexec", 0x8000), -EINVAL);  /* unknown flag */
    KCHECK_EQ(exec_policy_allow("/tmp/ktnothing", 0), -ENOENT);
    /* K994: trusted only once saved - not between the add and the save. */
    unsaved_check = 1;
    exec_policy_test_allow_hook(check_while_unsaved);
    KCHECK_EQ(exec_policy_allow("/tmp/ktexec", 0), 0);
    exec_policy_test_allow_hook(NULL);
    KCHECK_EQ(unsaved_check, -EUNTRUSTED);
    KCHECK_EQ(exec_policy_allow("/tmp/ktexec", 0), -EEXIST);
    KCHECK_EQ(exec_policy_places(NULL, 0), places_before + 1);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/hello"), 0);
    KCHECK_EQ(run_as(CRED_USER, argv, 1, 0), 0);
    /* In an allowed place a program must still be root's and writable by
     * nobody else: what an ordinary account put there is refused. */
    KCHECK_EQ(copy_hello("/tmp/ktexec/theirs"), 0);
    KCHECK_EQ(vfs_chown("/tmp/ktexec/theirs", UID_USER, GID_USERS), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/theirs"), -EUNTRUSTED);
    const char *theirs_argv[] = { "/tmp/ktexec/theirs" };
    KCHECK_EQ(run_as(CRED_USER, theirs_argv, 1, 0), -EUNTRUSTED);
    KCHECK_EQ(vfs_chown("/tmp/ktexec/theirs", UID_ROOT, GID_ROOT), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktexec/theirs", 0775), 0);           /* group may write */
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/theirs"), -EUNTRUSTED);
    KCHECK_EQ(vfs_chmod("/tmp/ktexec/theirs", 0755), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/theirs"), 0);
    vfs_unlink("/tmp/ktexec/theirs");
    /* Only that folder: not one whose name merely starts the same. */
    vfs_mkdir("/tmp/ktexecx");
    KCHECK_EQ(copy_hello("/tmp/ktexecx/hello"), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktexecx/hello"), -EUNTRUSTED);

    /* A stranger's disk mounted inside the allowed folder: the path is
     * allowed, the disk is not (allowed places are tied to their disk). */
    struct block_device *disk = ramdisk_create("ktexecd", 40u * 2048);
    KCHECK(disk != NULL);
    if (disk != NULL) {
        KCHECK_EQ(block_register(disk), 0);
        KCHECK_EQ(fat_format(disk, "KTEXEC"), 0);
        KCHECK_EQ(vfs_mkdir("/tmp/ktexec/stick"), 0);
        KCHECK_EQ(storage_mount(disk, "/tmp/ktexec/stick", NULL), 0);
        KCHECK_EQ(copy_hello("/tmp/ktexec/stick/hello"), 0);
        KCHECK_EQ(exec_policy_check("/tmp/ktexec/stick/hello"), -EUNTRUSTED);
        KCHECK_EQ(exec_policy_allow("/tmp/ktexec/stick", 0), 0);    /* its own entry */
        KCHECK_EQ(exec_policy_check("/tmp/ktexec/stick/hello"), 0);
        KCHECK_EQ(exec_policy_disallow("/tmp/ktexec/stick"), 0);
        vfs_unlink("/tmp/ktexec/stick/hello");
        KCHECK_EQ(storage_unmount("/tmp/ktexec/stick"), 0);
        vfs_rmdir("/tmp/ktexec/stick");
        block_unregister(disk);
        ramdisk_destroy(disk);
    }

    /* A USB stick only when root says so explicitly. */
    struct block_device *usb = ramdisk_create("usbkt", 40u * 2048);
    KCHECK(usb != NULL);
    if (usb != NULL) {
        KCHECK_EQ(block_register(usb), 0);
        KCHECK_EQ(fat_format(usb, "KTUSB"), 0);
        KCHECK_EQ(vfs_mkdir("/tmp/ktusb"), 0);
        KCHECK_EQ(storage_mount(usb, "/tmp/ktusb", NULL), 0);
        KCHECK_EQ(copy_hello("/tmp/ktusb/hello"), 0);
        struct fs_info info;
        KCHECK_EQ(vfs_statfs("/tmp/ktusb", &info), 0);
        KCHECK(strncmp(info.device, "usb", 3) == 0);
        KCHECK_EQ(exec_policy_allow("/tmp/ktusb", 0), -EPERM);
        KCHECK_EQ(exec_policy_check("/tmp/ktusb/hello"), -EUNTRUSTED);
        KCHECK_EQ(exec_policy_allow("/tmp/ktusb", SECURITY_ALLOW_REMOVABLE), 0);
        KCHECK_EQ(exec_policy_check("/tmp/ktusb/hello"), 0);
        /* K52: the place remembers the volume, not just the slot... */
        struct security_place kept[SECURITY_PLACES_MAX];
        size_t count = exec_policy_places(kept, SECURITY_PLACES_MAX);
        uint32_t volume = 0;
        for (size_t i = 0; i < count && i < SECURITY_PLACES_MAX; i++)
            if (strcmp(kept[i].path, "/tmp/ktusb") == 0)
                volume = kept[i].volume;
        KCHECK(volume != 0);
        /* ... and keeps it in the saved file ("usb..@serial"): read back. */
        exec_policy_load_store();
        count = exec_policy_places(kept, SECURITY_PLACES_MAX);
        uint32_t reread = 0;
        for (size_t i = 0; i < count && i < SECURITY_PLACES_MAX; i++)
            if (strcmp(kept[i].path, "/tmp/ktusb") == 0)
                reread = kept[i].volume;
        KCHECK_EQ(reread, volume);
        KCHECK_EQ(exec_policy_check("/tmp/ktusb/hello"), 0);
        vfs_unlink("/tmp/ktusb/hello");
        KCHECK_EQ(storage_unmount("/tmp/ktusb"), 0);
        block_unregister(usb);
        ramdisk_destroy(usb);
        /* ... so another stick, with the same name in the same slot (and
         * the same program on it), is not trusted. Another size: another
         * volume serial (fat_format mixes the size in). */
        usb = ramdisk_create("usbkt", 41u * 2048);
        KCHECK(usb != NULL);
        if (usb != NULL) {
            KCHECK_EQ(block_register(usb), 0);
            KCHECK_EQ(fat_format(usb, "KTUSB"), 0);
            KCHECK_EQ(storage_mount(usb, "/tmp/ktusb", NULL), 0);
            KCHECK_EQ(copy_hello("/tmp/ktusb/hello"), 0);
            KCHECK_EQ(vfs_statfs("/tmp/ktusb", &info), 0);
            KCHECK(strncmp(info.device, "usb", 3) == 0);
            KCHECK_EQ(exec_policy_check("/tmp/ktusb/hello"), -EUNTRUSTED);
            vfs_unlink("/tmp/ktusb/hello");
            KCHECK_EQ(storage_unmount("/tmp/ktusb"), 0);
            block_unregister(usb);
            ramdisk_destroy(usb);
        }
        KCHECK_EQ(exec_policy_disallow("/tmp/ktusb"), 0);
        vfs_rmdir("/tmp/ktusb");
    }

    /* At most SECURITY_PLACES_MAX places. */
    char path[64];
    size_t added = 0;
    int err = 0;
    for (size_t i = 0; i < SECURITY_PLACES_MAX + 1 && err == 0; i++) {
        ksnprintf(path, sizeof path, "/tmp/ktexec/d%lu", (uint64_t)i);
        vfs_mkdir(path);
        err = exec_policy_allow(path, 0);
        added += err == 0;
    }
    KCHECK_EQ(err, -ENOSPC);
    KCHECK_EQ(exec_policy_places(NULL, 0), SECURITY_PLACES_MAX);
    for (size_t i = 0; i < SECURITY_PLACES_MAX + 1; i++) {
        ksnprintf(path, sizeof path, "/tmp/ktexec/d%lu", (uint64_t)i);
        if (i < added)
            KCHECK_EQ(exec_policy_disallow(path), 0);
        vfs_rmdir(path);
    }

    /* Disallowed again: refused again. */
    KCHECK_EQ(exec_policy_disallow("/tmp/ktexec"), 0);
    KCHECK_EQ(exec_policy_disallow("/tmp/ktexec"), -ENOENT);
    KCHECK_EQ(exec_policy_places(NULL, 0), places_before);
    KCHECK_EQ(run_as(CRED_ROOT, argv, 1, 0), -EUNTRUSTED);
    KCHECK(logged(SECURITY_EVENT_POLICY_CHANGED, before, "/tmp/ktexec"));

    /* execpolicy=off (the recovery boot option) lets everything run. */
    exec_policy_test_open(true);
    KCHECK_EQ(exec_policy_check("/tmp/ktexec/hello"), 0);
    exec_policy_test_open(false);

    vfs_unlink("/tmp/ktexecx/hello");
    vfs_rmdir("/tmp/ktexecx");
    vfs_unlink("/tmp/ktexec/hello");
    vfs_rmdir("/tmp/ktexec");
}

KTEST(security_code_written_into_memory_never_runs)
{
    /* W^X: SYS_MEMORY_MAP and shared memory are never executable. */
    const char *mapped[] = { "sectest", "exec-mapped" };
    const char *shared[] = { "sectest", "exec-shared" };
    KCHECK_EQ(run_as(CRED_USER, mapped, 2, 0), EXIT_CRASHED(EXCEPTION_PAGE_FAULT));
    KCHECK_EQ(run_as(CRED_USER, shared, 2, 0), EXIT_CRASHED(EXCEPTION_PAGE_FAULT));
}

KTEST(security_execution_control_from_a_user_program)
{
    const char *argv[] = { "sectest" };
    KCHECK_EQ(run_as(CRED_USER, argv, 1, 0), 0);
}

KTEST(security_execution_control_from_a_root_program)
{
    exec_policy_test_open(false);
    size_t places = exec_policy_places(NULL, 0);
    const char *argv[] = { "sectest" };
    KCHECK_EQ(run_as(CRED_ROOT, argv, 1, 0), 0);
    KCHECK_EQ(exec_policy_places(NULL, 0), places);      /* it tidied up */
}

/* -------------------------------------------------------------- store -- */

KTEST(security_store_guard_keeps_roots_programs_out)
{
    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(vfs_mkdir("/tmp/ktstore"), 0);
    KCHECK_EQ(vfs_mount("/tmp/ktstore", fs), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktstore/Kovalen"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktstore/Kovalen/System"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktstore/Kovalen/Home"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktstore/Kovalen/System", 0700), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    char path[FILE_PATH_MAX];
    KCHECK(security_store_path(path));
    KCHECK_STR_EQ(path, "/tmp/ktstore/Kovalen/System");
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/ktstore/Kovalen/System/" SECURITY_STORE_MARKER, &info), 0);

    /* Refusals are logged at most 5 a second, and the FAT test may just
     * have used them up: start in a fresh second. */
    thread_sleep_ms(1010 - timer_uptime_ms() % 1000);
    uint64_t before = security_events_last();
    /* This thread is not the service: everything in the store is refused,
     * and so is the folder itself and the one that holds it. */
    KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), -EPERM);
    KCHECK_EQ(guard(fs, "Kovalen/System/" SECURITY_STORE_MARKER), -EPERM);
    KCHECK_EQ(guard(fs, "Kovalen/System"), -EPERM);
    KCHECK_EQ(guard(fs, "Kovalen"), -EPERM);
    KCHECK(logged(SECURITY_EVENT_STORE_REFUSED, before, "Kovalen/System/accounts"));
    /* Everything else is not the guard's business. */
    KCHECK_EQ(guard(fs, "Kovalen/Home/x"), 0);
    KCHECK_EQ(guard(fs, "Kovalen/Systemx/a"), 0);
    KCHECK_EQ(guard(fs, "loose.txt"), 0);
    KCHECK_EQ(guard(fs, ""), 0);
    /* Nobody may make a marker of their own, anywhere, in any case. */
    KCHECK_EQ(guard(fs, "Kovalen/Home/" SECURITY_STORE_MARKER), -EPERM);
    KCHECK_EQ(guard(fs, ".KOVALEN-Security-Store"), -EPERM);
    /* Another file system with the same names: not the store. */
    struct filesystem *tmp = vfs_mounted_at("/tmp");
    if (tmp != NULL)
        KCHECK_EQ(guard(tmp, "Kovalen/System/accounts"), 0);

    /* The VFS asks the guard for root too (K50): root's programs can't
     * write, create, delete, rename or change the rights of anything in
     * the store, nor rename something into it - but can outside it. */
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktstore/Kovalen/System/accounts",
                       FILE_WRITE | FILE_CREATE, &f), -EPERM);
    KCHECK_EQ(vfs_open("/tmp/ktstore/Kovalen/System/" SECURITY_STORE_MARKER,
                       FILE_WRITE | FILE_TRUNCATE, &f), -EPERM);
    KCHECK_EQ(vfs_unlink("/tmp/ktstore/Kovalen/System/" SECURITY_STORE_MARKER), -EPERM);
    KCHECK_EQ(vfs_mkdir("/tmp/ktstore/Kovalen/System/sub"), -EPERM);
    KCHECK_EQ(vfs_chmod("/tmp/ktstore/Kovalen/System", 0777), -EPERM);
    KCHECK_EQ(vfs_rmdir("/tmp/ktstore/Kovalen/System"), -EPERM);
    KCHECK_EQ(vfs_rename("/tmp/ktstore/Kovalen/System", "/tmp/ktstore/Kovalen/Old"), -EPERM);
    KCHECK_EQ(vfs_open("/tmp/ktstore/Kovalen/Home/ktplant", FILE_WRITE | FILE_CREATE, &f), 0);
    if (f != NULL)
        vfs_close(f);
    KCHECK_EQ(vfs_rename("/tmp/ktstore/Kovalen/Home/ktplant",
                         "/tmp/ktstore/Kovalen/System/accounts"), -EPERM);
    KCHECK_EQ(vfs_unlink("/tmp/ktstore/Kovalen/Home/ktplant"), 0);
    /* Reading is not the guard's business. */
    KCHECK_EQ(vfs_stat("/tmp/ktstore/Kovalen/System/" SECURITY_STORE_MARKER, &info), 0);

    /* A marker only counts in root's folder that nobody else may write.
     * (The test changes the folder with the store detached: attached,
     * the guard refuses exactly these changes, as checked above.) */
    security_store_detach();
    KCHECK_EQ(vfs_chmod("/tmp/ktstore/Kovalen/System", 0777), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), 0);
    security_store_detach();
    KCHECK_EQ(vfs_chmod("/tmp/ktstore/Kovalen/System", 0700), 0);
    KCHECK_EQ(vfs_chown("/tmp/ktstore/Kovalen/System", UID_USER, GID_USERS), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), 0);
    security_store_detach();
    /* The security service's own account counts as root does (K142). */
    KCHECK_EQ(vfs_chown("/tmp/ktstore/Kovalen/System", SECURITY_SERVICE_UID,
                        SECURITY_SERVICE_UID), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), -EPERM);
    security_store_detach();
    KCHECK_EQ(vfs_chown("/tmp/ktstore/Kovalen/System", UID_ROOT, GID_ROOT), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), -EPERM);

    /* The kernel writes the store itself (no service running here), and
     * reads back what it wrote - or the .new a crash left behind. */
    KCHECK_EQ(security_store_replace("ktfile", "one", 3), 0);
    void *data;
    size_t size;
    KCHECK_EQ(security_store_read("ktfile", 64, &data, &size), 0);
    KCHECK(size == 3 && memcmp(data, "one", 3) == 0);
    kfree(data);
    security_store_detach();                /* play the crash that left a .new */
    KCHECK_EQ(vfs_rename("/tmp/ktstore/Kovalen/System/ktfile",
                         "/tmp/ktstore/Kovalen/System/ktfile.new"), 0);
    security_store_attach(fs, "/tmp/ktstore", "Kovalen/System");
    KCHECK_EQ(security_store_read("ktfile", 64, &data, &size), 0);
    KCHECK(size == 3 && memcmp(data, "one", 3) == 0);
    kfree(data);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, "ktlog", "a\n", 2), 0);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, "ktlog", "b\n", 2), 0);
    /* Each line with its link in the log's chain (G8c, lib/log_chain.h):
     * "a chain=<64 hex>\n", then b's, linked to a's. */
    KCHECK_EQ(security_store_read("ktlog", 512, &data, &size), 0);
    bool two_linked = size == 2 * (2 + LOG_CHAIN_SUFFIX) &&
                      memcmp(data, "a" LOG_CHAIN_FIELD, 1 + LOG_CHAIN_FIELD_LEN) == 0 &&
                      memcmp((char *)data + 1 + LOG_CHAIN_SUFFIX, "\nb" LOG_CHAIN_FIELD,
                             2 + LOG_CHAIN_FIELD_LEN) == 0;
    struct log_chain_verify v;
    log_chain_verify_begin(&v);
    if (two_linked) {
        log_chain_verify_line(&v, "ktlog", 1, data, 1 + LOG_CHAIN_SUFFIX, true);
        log_chain_verify_line(&v, "ktlog", 2, (char *)data + 2 + LOG_CHAIN_SUFFIX,
                              1 + LOG_CHAIN_SUFFIX, true);
    }
    log_chain_verify_end(&v);
    kfree(data);
    KCHECK(two_linked);
    KCHECK(v.linked == 2 && v.broken == 0 && !v.started_mid_chain);

    restore_store(&saved);
    empty_and_unmount("/tmp/ktstore");
}

KTEST(security_store_guard_sees_every_spelling_on_fat)
{
    /* FAT ignores case: kovalen/SYSTEM is the same folder. The guard asks
     * the file system (the marker), so every spelling is refused. */
    struct saved_store saved;
    save_store(&saved);
    struct block_device *disk = ramdisk_create("ktsecfat", 40u * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(fat_format(disk, "KTSEC"), 0);
    KCHECK_EQ(storage_mount(disk, "/tmp/ktsecfat", NULL), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktsecfat/Kovalen"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktsecfat/Kovalen/System"), 0);
    struct filesystem *fs = vfs_mounted_at("/tmp/ktsecfat");
    KCHECK(fs != NULL);
    if (fs != NULL) {
        security_store_attach(fs, "/tmp/ktsecfat", "Kovalen/System");
        KCHECK_EQ(guard(fs, "Kovalen/System/accounts"), -EPERM);
        KCHECK_EQ(guard(fs, "kovalen/SYSTEM/accounts"), -EPERM);
        KCHECK_EQ(guard(fs, "KOVALEN/SYSTEM/ACCOUNTS"), -EPERM);
        KCHECK_EQ(guard(fs, "KOVALEN"), -EPERM);
        KCHECK_EQ(guard(fs, "kovalen/system"), -EPERM);
        KCHECK_EQ(guard(fs, "Kovalen/Other/x"), 0);
        restore_store(&saved);
    }
    /* With a Home it is a system disk: the store folder and all in it are
     * the security service's account's, 0700 (K142), whatever the case. */
    KCHECK_EQ(vfs_mkdir("/tmp/ktsecfat/Kovalen/Home"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/ktsecfat/kovalen/SYSTEM", &info), 0);
    KCHECK(info.uid == SECURITY_SERVICE_UID && (info.mode & 0777) == 0700);
    KCHECK_EQ(vfs_stat("/tmp/ktsecfat/Kovalen/System/" SECURITY_STORE_MARKER, &info), 0);
    KCHECK(info.uid == SECURITY_SERVICE_UID && (info.mode & 0077) == 0);
    KCHECK_EQ(vfs_stat("/tmp/ktsecfat/Kovalen", &info), 0);
    KCHECK_EQ(info.uid, UID_ROOT);
    vfs_rmdir("/tmp/ktsecfat/Kovalen/Home");
    vfs_unlink("/tmp/ktsecfat/Kovalen/System/" SECURITY_STORE_MARKER);
    vfs_rmdir("/tmp/ktsecfat/Kovalen/System");
    vfs_rmdir("/tmp/ktsecfat/Kovalen");
    KCHECK_EQ(storage_unmount("/tmp/ktsecfat"), 0);
    vfs_rmdir("/tmp/ktsecfat");
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* ------------------------------------------------------------ service -- */

/* reports.log holds `text`, and the kernel's record of it (K439) has
 * the link of its last line as the end. */
static bool text_in(const char *data, size_t size, const char *text)
{
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= size; i++)
        if (memcmp(data + i, text, n) == 0)
            return true;
    return false;
}

static bool service_log_anchored(const char *text)
{
    static struct security_log_anchor list[SECURITY_ANCHORS_MAX];
    void *data = NULL;
    size_t size = 0;
    if (security_store_read("reports.log", 1u << 20, &data, &size) < 0)
        return false;
    bool ok = false;
    const char *log = data;
    if (size > 1 && log[size - 1] == '\n' && text_in(log, size, text)) {
        size_t start = size - 1;
        while (start > 0 && log[start - 1] != '\n')
            start--;
        uint8_t link[LOG_CHAIN_HASH];
        size_t body;
        size_t n = security_store_log_anchors(list, SECURITY_ANCHORS_MAX);
        if (log_chain_parse(log + start, size - 1 - start, link, &body))
            for (size_t i = 0; i < n; i++)
                if (strcmp(list[i].name, "reports.log") == 0)
                    ok = list[i].writes > 0 && (list[i].flags & SECURITY_ANCHOR_END_KNOWN) &&
                         !(list[i].flags & (SECURITY_ANCHOR_LOST | SECURITY_ANCHOR_CHANGED)) &&
                         memcmp(list[i].end, link, LOG_CHAIN_HASH) == 0;
    }
    kfree(data);
    return ok;
}

KTEST(security_service_is_protected_and_writes_the_store)
{
    struct cred root = CRED_ROOT;
    struct process *p;
    /* Only securityk from /bin can be the protected process. */
    const char *spin_argv[] = { "spin", "sleep" };
    KCHECK_EQ(process_spawn_as("spin", spin_argv, 2, NULL, "/", SPAWN_PROTECTED, &root, &p),
              -EPERM);
    const char *argv[] = { SECURITY_SERVICE_PROGRAM };
    struct cred own = SECURITY_SERVICE_CRED;     /* as initk starts it (K142) */
    int err = process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/", SPAWN_PROTECTED,
                               &own, &p);
    KCHECK_EQ(err, 0);
    if (err < 0)
        return;
    KCHECK(security_process_protected(p));
    struct process *second;
    KCHECK_EQ(process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/", SPAWN_PROTECTED,
                               &own, &second), -EBUSY);           /* only one */

    /* No program can end it - not root's, not from the foreground.
     * (The control: the same program ends an unprotected one.) */
    char pid_text[24];
    ksnprintf(pid_text, sizeof pid_text, "%ld", process_pid(p));
    const char *end_argv[] = { "syscalltest", "end", pid_text };
    KCHECK_EQ(run_as(CRED_ROOT, end_argv, 3, SPAWN_FOREGROUND), EPERM);
    struct process *victim;
    KCHECK_EQ(process_spawn_as("spin", spin_argv, 2, NULL, "/", 0, &root, &victim), 0);
    char victim_text[24];
    ksnprintf(victim_text, sizeof victim_text, "%ld", process_pid(victim));
    const char *control_argv[] = { "syscalltest", "end", victim_text };
    /* Nor slow it down or suspend it (K54) - while the same calls work
     * on an ordinary program. */
    const char *sched_argv[] = { "syscalltest", "sched", pid_text };
    KCHECK_EQ(run_as(CRED_ROOT, sched_argv, 3, 0), EPERM);
    const char *sched_control_argv[] = { "syscalltest", "sched", victim_text };
    /* (From the foreground: suspending follows signals' foreground rule,
     * audit 7 K970.) */
    KCHECK_EQ(run_as(CRED_ROOT, sched_control_argv, 3, SPAWN_FOREGROUND), 0);
    KCHECK_EQ(run_as(CRED_ROOT, control_argv, 3, SPAWN_FOREGROUND), 0);
    process_wait(victim, NULL, false, timer_deadline_ms(2000));
    process_release(victim);

    /* It writes the store when the kernel asks. */
    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs != NULL && vfs_mkdir("/tmp/ktsvc") == 0 && vfs_mount("/tmp/ktsvc", fs) == 0) {
        vfs_mkdir("/tmp/ktsvc/Kovalen");
        vfs_mkdir("/tmp/ktsvc/Kovalen/System");
        vfs_chmod("/tmp/ktsvc/Kovalen/System", 0700);
        vfs_chown("/tmp/ktsvc/Kovalen/System", SECURITY_SERVICE_UID, SECURITY_SERVICE_UID);
        security_store_attach(fs, "/tmp/ktsvc", "Kovalen/System");
        /* Started protected: the kernel knows it is up (no keeper: process.c
         * tells service.c, whoever started it - normally initk). */
        int64_t up_pid = 0;
        KCHECK(security_service_running(&up_pid));
        KCHECK_EQ(up_pid, process_pid(p));
        KCHECK_EQ(security_service_request(SECURITY_REQUEST_REPLACE,
                                           "/tmp/ktsvc/Kovalen/System/ktsvc", "by the service",
                                           14), 0);
        void *data;
        size_t size;
        KCHECK_EQ(security_store_read("ktsvc", 64, &data, &size), 0);
        if (size == 14)
            KCHECK(memcmp(data, "by the service", 14) == 0);
        KCHECK_EQ(size, 14);
        kfree(data);
        KCHECK_EQ(security_store_replace("ktsvc", "again", 5), 0);
        KCHECK_EQ(security_store_read("ktsvc", 64, &data, &size), 0);
        KCHECK(size == 5 && memcmp(data, "again", 5) == 0);
        kfree(data);
        /* K439: the service's log writes are anchored too - the kernel's
         * record of reports.log (SECURITY_REPORT's) ends at the file's
         * last linked line. */
        KCHECK_EQ(security_events_report(UID_ROOT, 0, "kttest", "anchored by the service"), 0);
        bool anchored = false;
        for (int i = 0; i < 100 && !anchored; i++) {
            anchored = service_log_anchored("anchored by the service");
            if (!anchored)
                thread_sleep_ms(50);
        }
        KCHECK(anchored);
        restore_store(&saved);
    }
    /* The kernel may stop it (shutdown does), programs may not. */
    process_kill(p);
    int code = 0;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(5000)), 0);
    process_release(p);
    KCHECK(!security_service_running(NULL));
    KCHECK_EQ(security_service_request(SECURITY_REQUEST_REPLACE, "/x", "x", 1), -ENOENT);
    if (fs != NULL)
        empty_and_unmount("/tmp/ktsvc");
}

/* ------------------------------------- a service that misbehaves (K58) -- */

/* Start securityk protected, as initk does, with `mode` as its argument
 * ("--test-stall": takes a request and never answers; "--test-crash":
 * crashes at once; NULL: normal). NULL if it can't. */
static struct process *start_service(const char *mode)
{
    const char *argv[] = { SECURITY_SERVICE_PROGRAM, mode };
    struct cred own = SECURITY_SERVICE_CRED;
    struct process *p;
    if (process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, mode != NULL ? 2 : 1, NULL, "/",
                         SPAWN_PROTECTED, &own, &p) < 0)
        return NULL;
    return p;
}

/* Wait (at most 5 s) for `p` to end, and collect it. Its exit code. */
static int collect(struct process *p)
{
    int code = 0;
    if (process_wait(p, &code, false, timer_deadline_ms(5000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    return code;
}

/* Is the store file `name` exactly `text`? */
static bool store_holds(const char *name, const char *text)
{
    void *data = NULL;
    size_t size = 0;
    if (security_store_read(name, 64, &data, &size) != 0)
        return false;
    bool same = size == strlen(text) && memcmp(data, text, size) == 0;
    kfree(data);
    return same;
}

/*
 * What the kernel does when the service misbehaves - whoever supervises
 * it (initk restarts it; its giving up is initk's, tested with initk).
 * First it takes a request and never answers: the kernel waits 5 s,
 * stops it and writes the file itself. Then it crashes at start: the
 * crash is logged, the kernel does the work meanwhile and says so in
 * the status. Then a healthy one is started the same way and answers,
 * and counts as a restart.
 */
KTEST(security_service_that_hangs_or_crashes_is_stopped_and_replaced)
{
    bool failed_before = security_service_failed();
    uint32_t restarts_before = security_service_restarts();

    struct saved_store saved;
    save_store(&saved);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    bool mounted = vfs_mkdir("/tmp/ktkeep") == 0 && vfs_mount("/tmp/ktkeep", fs) == 0;
    KCHECK(mounted);
    vfs_mkdir("/tmp/ktkeep/Kovalen");
    vfs_mkdir("/tmp/ktkeep/Kovalen/System");
    vfs_chmod("/tmp/ktkeep/Kovalen/System", 0700);
    vfs_chown("/tmp/ktkeep/Kovalen/System", SECURITY_SERVICE_UID, SECURITY_SERVICE_UID);
    security_store_attach(fs, "/tmp/ktkeep", "Kovalen/System");
    uint64_t after = security_events_last();

    /* Every result is noted first and checked after the clean-up: a
     * failed check must not leave a service running or the store moved. */

    /* 1. It takes the request and never answers. */
    struct process *stall = start_service("--test-stall");
    bool started = stall != NULL && security_service_running(NULL);
    uint64_t t0 = timer_uptime_ms();
    int wrote = started ? security_store_replace("ktkeep", "by the kernel", 13) : -1;
    uint64_t waited = timer_uptime_ms() - t0;
    bool kernel_wrote = store_holds("ktkeep", "by the kernel");
    bool stop_logged = logged(SECURITY_EVENT_SERVICE, after, "did not answer");
    int stall_code = stall != NULL ? collect(stall) : 0;
    bool down_after_stop = !security_service_running(NULL) && security_service_failed();

    /* 2. Started again, it crashes at once. */
    struct process *crash = start_service("--test-crash");
    int crash_code = crash != NULL ? collect(crash) : 0;
    bool crash_logged = logged(SECURITY_EVENT_SERVICE, after, "crashed");
    bool none_left = !security_service_running(NULL);
    bool failed_flag = security_service_failed();

    /* 3. No service: the kernel writes at once, without waiting. */
    t0 = timer_uptime_ms();
    int wrote_alone = security_store_replace("ktkeep", "no service", 10);
    uint64_t alone_ms = timer_uptime_ms() - t0;
    bool alone_wrote = store_holds("ktkeep", "no service");

    /* 4. A healthy service answers in time; stopped (as at shutdown). */
    struct process *healthy = start_service(NULL);
    bool up_again = healthy != NULL && security_service_running(NULL) &&
                    !security_service_failed();
    t0 = timer_uptime_ms();
    int answered = up_again ? security_store_replace("ktkeep", "by the service", 14) : -1;
    uint64_t answer_ms = timer_uptime_ms() - t0;
    bool service_wrote = store_holds("ktkeep", "by the service");
    uint32_t restarted = security_service_restarts() - restarts_before;
    if (healthy != NULL) {
        process_kill(healthy);
        collect(healthy);
    }
    bool none_at_end = !security_service_running(NULL);

    /* Clean-up, then the checks. */
    security_service_test_restore(failed_before, restarts_before);
    restore_store(&saved);
    empty_and_unmount("/tmp/ktkeep");

    KCHECK(started);
    KCHECK_EQ(wrote, 0);                        /* the kernel wrote in its place */
    KCHECK(waited >= 5000 && waited < 8000);    /* after the 5 s deadline */
    KCHECK(kernel_wrote);
    KCHECK(stop_logged);
    KCHECK_EQ(stall_code, EXIT_KILLED);
    KCHECK(down_after_stop);
    KCHECK(EXIT_IS_CRASH(crash_code));
    KCHECK(crash_logged);
    KCHECK(none_left);
    KCHECK(failed_flag);                        /* the kernel does its work */
    KCHECK_EQ(wrote_alone, 0);
    KCHECK(alone_ms < 2000);
    KCHECK(alone_wrote);
    KCHECK(up_again);
    KCHECK_EQ(answered, 0);
    KCHECK(answer_ms < 4000);
    KCHECK(service_wrote);
    /* Three starts this test, (at least) two of them again - other
     * starts before it may count too. */
    KCHECK(restarted >= 2);
    KCHECK(none_at_end);
    KCHECK_EQ(security_service_failed(), failed_before);
}

/* Review r3, finding 1: a secret on a command line run as root (`wifi
 * connect NAME PASSWORD`) went word by word into the log - the ring, the
 * kernel log, the serial port, security.log. It is logged as
 * SECURITY_SECRET_TEXT, and the line's hash is taken over that text. */
KTEST(security_log_command_leaves_secret_arguments_out)
{
    uint64_t before = security_events_last();
    const char *wifi[] = { "connect", "ktnet", "ktwifipw1", "--once" };
    security_log_command(SECURITY_EVENT_ADMIN, 0, 0, "kt", "kt header", "kt", NULL,
                         "/bin/wifi", wifi, 4);
    KCHECK(!logged(SECURITY_EVENT_ADMIN, before, "ktwifipw1"));
    KCHECK(logged(SECURITY_EVENT_ADMIN, before, "kt argument 3: " SECURITY_SECRET_TEXT));
    KCHECK(logged(SECURITY_EVENT_ADMIN, before, "kt argument 2: ktnet"));
    KCHECK(logged(SECURITY_EVENT_ADMIN, before, "kt argument 4: --once"));

    /* The rule, form by form. */
    const char *once_first[] = { "connect", "--once", "ktnet", "pw" };
    KCHECK(!security_argument_is_secret("wifi", once_first, 4, 2));
    KCHECK(security_argument_is_secret("wifi", once_first, 4, 3));
    const char *scan[] = { "scan", "x", "y" };
    KCHECK(!security_argument_is_secret("wifi", scan, 3, 2));
    const char *create[] = { "create", "ktname", "my", "pass" };
    KCHECK(!security_argument_is_secret("users", create, 4, 1));
    KCHECK(security_argument_is_secret("users", create, 4, 2));
    KCHECK(security_argument_is_secret("/bin/users", create, 4, 3));
    const char *passwd_root[] = { "root" }, *passwd_typo[] = { "ktnotanaccount" };
    KCHECK(!security_argument_is_secret("passwd", passwd_root, 1, 0));
    KCHECK(security_argument_is_secret("passwd", passwd_typo, 1, 0));
    KCHECK(security_argument_is_secret("su", passwd_typo, 1, 0));
    const char *run[] = { "/bin/wifi", "connect", "ktnet", "pw" };
    KCHECK(!security_argument_is_secret("run", run, 4, 0));
    KCHECK(!security_argument_is_secret("run", run, 4, 2));
    KCHECK(security_argument_is_secret("run", run, 4, 3));
    const char *echo[] = { "connect", "ktnet", "pw" };
    KCHECK(!security_argument_is_secret("echo", echo, 3, 2));

    /* The hash doesn't depend on the secret (no guessing against it). */
    const char *a[] = { "connect", "ktnet", "first" }, *b[] = { "connect", "ktnet", "second" };
    uint8_t da[32], db[32];
    size_t na, nb;
    security_command_hash("wifi", a, 3, da, &na);
    security_command_hash("wifi", b, 3, db, &nb);
    KCHECK(memcmp(da, db, sizeof da) == 0 && na == nb);
}

/* Review r3, finding 11: C1 controls (UTF-8 C2 80-9F, raw 0x80-0x9F)
 * went into the log as they were. */
KTEST(security_events_clean_c1_controls)
{
    uint64_t before = security_events_last();
    security_event(SECURITY_EVENT_ADMIN, 0, 0, "kt\xc2\x9bsub", "ktc1 \xc2\x9b" "2J \x9b" "x");
    KCHECK(logged(SECURITY_EVENT_ADMIN, before, "ktc1 ??2J ?x"));
    KCHECK(logged(SECURITY_EVENT_ADMIN, before, "kt??sub"));
}
