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
 * own copy of securityd: the session's keeper never runs in test mode.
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

/* ------------------------------------------------------- the throttle -- */

KTEST(security_wrong_passwords_wait_longer_each_time_up_to_30_s)
{
    throttle_test_enable(true);
    throttle_test_reset();
    uint64_t now = 10000000;
    throttle_test_clock(now);
    const char *name = "ktthrottle";
    KCHECK_EQ(throttle_wait_ms(name), 0);
    static const uint64_t schedule[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000 };
    for (size_t i = 0; i < sizeof schedule / sizeof schedule[0]; i++) {
        KCHECK_EQ(throttle_begin(name), 0);
        KCHECK_EQ(throttle_failed(name), schedule[i]);
        KCHECK_EQ(throttle_wait_ms(name), schedule[i]);
        KCHECK_EQ(throttle_begin(name), schedule[i]);       /* too early */
        throttle_test_clock(now += schedule[i] / 2);
        KCHECK_EQ(throttle_wait_ms(name), schedule[i] - schedule[i] / 2);
        throttle_test_clock(now += schedule[i] - schedule[i] / 2);
        KCHECK_EQ(throttle_wait_ms(name), 0);
    }
    /* Never more than the longest wait: nobody is locked out for longer
     * by someone else's guesses. */
    KCHECK(SECURITY_THROTTLE_MAX_MS <= 30000);

    /* The right password: the count starts again. */
    KCHECK_EQ(throttle_begin(name), 0);
    throttle_succeeded(name);
    KCHECK_EQ(throttle_begin(name), 0);
    KCHECK_EQ(throttle_failed(name), 1000);

    /* Forgotten after a long quiet time. */
    throttle_test_clock(now += 1000);
    for (int i = 0; i < 4; i++) {
        KCHECK_EQ(throttle_begin(name), 0);
        throttle_failed(name);
        throttle_test_clock(now += SECURITY_THROTTLE_MAX_MS);
    }
    throttle_test_clock(now += SECURITY_THROTTLE_FORGET_MS);
    KCHECK_EQ(throttle_begin(name), 0);
    KCHECK_EQ(throttle_failed(name), 1000);

    throttle_test_clock(0);
    accounts_test_mode(true);       /* (the tests run in test mode: off again) */
}

KTEST(security_one_password_check_of_a_name_at_a_time)
{
    /* Many tries started at once (one `su` per terminal) must not all be
     * checked side by side: the second waits for the first's verdict. */
    throttle_test_enable(true);
    throttle_test_reset();
    throttle_test_clock(5000000);
    KCHECK_EQ(throttle_begin("ktbusy"), 0);
    KCHECK_EQ(throttle_begin("ktbusy"), THROTTLE_BUSY_MS);
    KCHECK_EQ(throttle_begin("ktbusy"), THROTTLE_BUSY_MS);
    throttle_succeeded("ktbusy");
    KCHECK_EQ(throttle_begin("ktbusy"), 0);
    throttle_failed("ktbusy");
    KCHECK_EQ(throttle_begin("ktbusy"), 1000);
    throttle_test_clock(0);
    accounts_test_mode(true);
}

static uint32_t throttle_test_bucket_n(uint32_t i)
{
    char name[24];
    ksnprintf(name, sizeof name, "ktcollide%u", i);
    return throttle_test_bucket(name);
}

/* K56: names that would have shared one of the old 64 buckets (the
 * bucket is still where a name's count goes if the table is full) keep
 * waits of their own, and the right password for one leaves the other's. */
KTEST(security_names_in_one_old_bucket_keep_separate_waits)
{
    throttle_test_enable(true);
    throttle_test_reset();
    uint64_t now = 30000000;
    throttle_test_clock(now);
    /* Two names in one bucket: with 64 buckets, a few dozen names hold
     * a pair for certain (pigeonhole: 65 names). */
    char a[24] = "", b[24] = "";
    uint32_t bucket_of[SECURITY_THROTTLE_BUCKETS + 1];
    for (uint32_t i = 0; i <= SECURITY_THROTTLE_BUCKETS && b[0] == '\0'; i++) {
        bucket_of[i] = throttle_test_bucket_n(i);
        for (uint32_t j = 0; j < i; j++) {
            if (bucket_of[j] == bucket_of[i]) {
                ksnprintf(a, sizeof a, "ktcollide%u", j);
                ksnprintf(b, sizeof b, "ktcollide%u", i);
                break;
            }
        }
    }
    KCHECK(a[0] != '\0' && b[0] != '\0');
    KCHECK_EQ(throttle_test_bucket(a), throttle_test_bucket(b));

    /* a: three wrong passwords (the third wait is 4 s); b: one (1 s). */
    for (int i = 0; i < 3; i++) {
        KCHECK_EQ(throttle_begin(a), 0);
        throttle_failed(a);
        throttle_test_clock(now += (1000ull << i));
    }
    KCHECK_EQ(throttle_begin(a), 0);
    KCHECK_EQ(throttle_failed(a), 8000);
    KCHECK_EQ(throttle_begin(b), 0);
    KCHECK_EQ(throttle_failed(b), 1000);    /* not a's count */
    KCHECK_EQ(throttle_wait_ms(a), 8000);
    KCHECK_EQ(throttle_wait_ms(b), 1000);

    /* The right password for b: b starts again, a still waits. */
    throttle_test_clock(now += 1000);
    KCHECK_EQ(throttle_begin(b), 0);
    throttle_succeeded(b);
    KCHECK_EQ(throttle_wait_ms(b), 0);
    KCHECK_EQ(throttle_wait_ms(a), 7000);
    KCHECK_EQ(throttle_begin(a), 7000);
    throttle_test_clock(now += 7000);
    KCHECK_EQ(throttle_begin(a), 0);
    KCHECK_EQ(throttle_failed(a), 16000);   /* a's count went on */
    KCHECK_EQ(throttle_begin(b), 0);
    KCHECK_EQ(throttle_failed(b), 1000);    /* b's started again */

    throttle_test_clock(0);
    accounts_test_mode(true);
}

/* Fail once on each of `count` made-up names, at the current clock. */
static void fail_on_names(const char *prefix, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        char name[32];
        ksnprintf(name, sizeof name, "%s%u", prefix, i);
        if (throttle_begin(name) == 0)      /* (a shared bucket may wait) */
            throttle_failed(name);
    }
}

/* K56: the table is bounded, but no flood of names resets a wait. */
KTEST(security_a_flood_of_names_does_not_reset_a_wait)
{
    throttle_test_enable(true);
    throttle_test_reset();
    uint64_t now = 40000000;
    throttle_test_clock(now);
    const char *victim = "ktvictim";
    for (int i = 0; i < 4; i++) {           /* 1, 2, 4, then 8 s to wait */
        KCHECK_EQ(throttle_begin(victim), 0);
        throttle_failed(victim);
        if (i < 3)
            throttle_test_clock(now += (1000ull << i));
    }
    KCHECK_EQ(throttle_wait_ms(victim), 8000);

    /* While its wait runs, more names than the table holds: its entry is
     * never taken, and its wait is still there. */
    throttle_test_clock(now += 1);
    fail_on_names("ktflood", SECURITY_THROTTLE_ENTRIES + 16);
    KCHECK(throttle_test_has_entry(victim));
    KCHECK_EQ(throttle_wait_ms(victim), 7999);

    /* Once every wait is over, a second flood takes the oldest entry -
     * the victim's - but its count went to its bucket: the next wrong
     * password still waits as long as a fifth one would (16 s), not 1 s. */
    throttle_test_clock(now += 60000);
    fail_on_names("ktdeluge", SECURITY_THROTTLE_ENTRIES);
    KCHECK(!throttle_test_has_entry(victim));
    uint64_t left = throttle_wait_ms(victim);
    throttle_test_clock(now += left);
    KCHECK_EQ(throttle_begin(victim), 0);
    KCHECK(throttle_failed(victim) >= 16000);

    throttle_test_clock(0);
    accounts_test_mode(true);
}

KTEST(security_the_wait_is_enforced_by_the_password_check)
{
    accounts_test_mode(true);
    account_delete("ktwait");
    KCHECK_EQ(account_create("ktwait", "right one", NULL), 0);
    throttle_test_enable(true);
    throttle_test_reset();
    uint64_t now = 20000000;
    throttle_test_clock(now);
    uint64_t before = security_events_last();

    KCHECK_EQ(account_check_password("ktwait", "wrong", NULL), -EACCES);
    KCHECK_EQ(account_wait_ms("ktwait"), 1000);
    /* Too early: refused without looking - even the right password. */
    KCHECK_EQ(account_check_password("ktwait", "right one", NULL), -EAGAIN);
    throttle_test_clock(now += 1000);
    KCHECK_EQ(account_check_password("ktwait", "wrong again", NULL), -EACCES);
    KCHECK_EQ(account_wait_ms("ktwait"), 2000);
    throttle_test_clock(now += 2000);
    struct cred c = { 99, 99 };
    KCHECK_EQ(account_check_password("ktwait", "right one", &c), 0);
    KCHECK(c.uid >= ACCOUNT_FIRST_UID);
    KCHECK_EQ(account_wait_ms("ktwait"), 0);

    /* Unknown names wait the same way (it doesn't tell which exist), and
     * are logged without the name (often a password typed in by mistake). */
    KCHECK_EQ(account_check_password("ktnosuchname", "x", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktnosuchname", "x", NULL), -EAGAIN);
    KCHECK(logged(SECURITY_EVENT_LOGIN_FAILED, before, "(unknown name)"));
    KCHECK(!logged(SECURITY_EVENT_LOGIN_FAILED, before, "ktnosuchname"));
    KCHECK(logged(SECURITY_EVENT_LOGIN_FAILED, before, "ktwait"));

    throttle_test_clock(0);
    accounts_test_mode(true);
    KCHECK_EQ(account_delete("ktwait"), 0);
}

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
    KCHECK(account_new_password_acceptable("abcd"));
    KCHECK(account_new_password_acceptable("a much longer one"));

    account_delete("ktchange");
    KCHECK_EQ(account_create("ktchange", "first", NULL), 0);
    KCHECK_EQ(account_change_password("ktchange", "wrong", "second"), -EACCES);
    KCHECK_EQ(account_change_password("ktchange", "first", "toor"), -EINVAL);
    KCHECK_EQ(account_change_password("ktchange", "first", "ab"), -EINVAL);
    KCHECK_EQ(account_change_password("ktchange", "first", "second"), 0);
    KCHECK_EQ(account_check_password("ktchange", "first", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktchange", "second", NULL), 0);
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
    KCHECK_EQ(exec_policy_allow("/tmp/ktexec", 0), 0);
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
    KCHECK_EQ(security_store_read("ktlog", 64, &data, &size), 0);
    KCHECK(size == 4 && memcmp(data, "a\nb\n", 4) == 0);
    kfree(data);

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
    vfs_unlink("/tmp/ktsecfat/Kovalen/System/" SECURITY_STORE_MARKER);
    vfs_rmdir("/tmp/ktsecfat/Kovalen/System");
    vfs_rmdir("/tmp/ktsecfat/Kovalen");
    KCHECK_EQ(storage_unmount("/tmp/ktsecfat"), 0);
    vfs_rmdir("/tmp/ktsecfat");
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* ------------------------------------------------------------ service -- */

KTEST(security_service_is_protected_and_writes_the_store)
{
    struct cred root = CRED_ROOT;
    struct process *p;
    /* Only securityd from /bin can be the protected process. */
    const char *spin_argv[] = { "spin", "sleep" };
    KCHECK_EQ(process_spawn_as("spin", spin_argv, 2, NULL, "/", SPAWN_PROTECTED, &root, &p),
              -EPERM);
    const char *argv[] = { SECURITY_SERVICE_PROGRAM };
    int err = process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/", SPAWN_PROTECTED,
                               &root, &p);
    KCHECK_EQ(err, 0);
    if (err < 0)
        return;
    KCHECK(security_process_protected(p));
    struct process *second;
    KCHECK_EQ(process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/", SPAWN_PROTECTED,
                               &root, &second), -EBUSY);           /* only one */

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
    KCHECK_EQ(run_as(CRED_ROOT, sched_control_argv, 3, 0), 0);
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
        security_store_attach(fs, "/tmp/ktsvc", "Kovalen/System");
        KCHECK_EQ(security_service_test_adopt(p), 0);
        KCHECK(security_service_running(NULL));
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
        restore_store(&saved);
    }
    /* The kernel may stop it (shutdown does), programs may not. */
    process_kill(p);
    int code = 0;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(5000)), 0);
    security_service_test_release(p);
    process_release(p);
    KCHECK(!security_service_running(NULL));
    KCHECK_EQ(security_service_request(SECURITY_REQUEST_REPLACE, "/x", "x", 1), -ENOENT);
    if (fs != NULL)
        empty_and_unmount("/tmp/ktsvc");
}

/* ------------------------------------- a service that misbehaves (K58) -- */

static bool service_up(void)
{
    return security_service_running(NULL);
}

static bool service_given_up(void)
{
    return security_service_failed();
}

/* Poll `condition` every 20 ms for up to `timeout_ms`. */
static bool wait_for(bool (*condition)(void), uint64_t timeout_ms)
{
    uint64_t end = timer_uptime_ms() + timeout_ms;
    while (!condition()) {
        if (timer_uptime_ms() > end)
            return false;
        thread_sleep_ms(20);
    }
    return true;
}

/* Stop the service the way the kernel does at shutdown (the keeper then
 * ends) and wait for the keeper. Tries for a while: the keeper may be
 * between two starts. Returns the keeper's exit code. */
static int stop_keeper(struct thread *keeper, bool already_ending)
{
    for (int i = 0; i < 40 && !already_ending; i++) {
        int64_t pid = 0;
        if (security_service_running(&pid) && pid != 0) {
            struct process *service = process_find(pid);
            if (service != NULL) {
                process_kill(service);
                process_put(service);
                break;
            }
        }
        thread_sleep_ms(250);
    }
    return thread_join(keeper);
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
 * The keeper's own loop (service.c: keep), with securityd told to
 * misbehave: first it takes a request and never answers, then it crashes
 * at start, twice. What must happen: the kernel waits 5 s for the answer,
 * stops the service and writes the file itself; the keeper starts the
 * service again after each failure; after the third failure within a
 * minute it gives up and the kernel writes alone. Then a healthy service
 * is started the same way, answers, and is stopped as at shutdown - so
 * the test leaves the service state exactly as it found it.
 */
KTEST(security_service_that_hangs_or_crashes_is_replaced_then_given_up)
{
    static const char *const misbehave[] = { "--test-stall", "--test-crash", "--test-crash" };
    static const char *const healthy[] = { NULL };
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
    security_store_attach(fs, "/tmp/ktkeep", "Kovalen/System");
    uint64_t after = security_events_last();
    security_service_test_restore(false, restarts_before);

    /* Every result is noted first and checked after the clean-up: a
     * failed check must not leave a keeper running or the store moved. */

    /* 1. It takes the request and never answers. */
    struct thread *keeper = security_service_test_keep(misbehave, 3);
    bool started = keeper != NULL && wait_for(service_up, 5000);
    uint64_t t0 = timer_uptime_ms();
    int wrote = started ? security_store_replace("ktkeep", "by the kernel", 13) : -1;
    uint64_t waited = timer_uptime_ms() - t0;
    bool kernel_wrote = store_holds("ktkeep", "by the kernel");
    bool stop_logged = logged(SECURITY_EVENT_SERVICE, after, "did not answer");

    /* 2. Started again, it crashes at once - twice: the third failure in
     * a minute, and the keeper gives up. */
    bool gave_up = keeper != NULL && wait_for(service_given_up, 15000);
    int keeper_end = keeper != NULL ? stop_keeper(keeper, gave_up) : 0;
    uint32_t restarted = security_service_restarts() - restarts_before;
    bool crash_logged = logged(SECURITY_EVENT_SERVICE, after, "crashed");
    bool give_up_logged = logged(SECURITY_EVENT_SERVICE, after, "gave up");
    bool none_left = !security_service_running(NULL);

    /* 3. No service: the kernel writes at once, without waiting. */
    t0 = timer_uptime_ms();
    int wrote_alone = security_store_replace("ktkeep", "no service", 10);
    uint64_t alone_ms = timer_uptime_ms() - t0;
    bool alone_wrote = store_holds("ktkeep", "no service");

    /* 4. A healthy service, started by the same keeper code, answers in
     * time; the kernel's stop (as at shutdown) ends the keeper. */
    security_service_test_restore(false, restarts_before);
    struct thread *again = security_service_test_keep(healthy, 1);
    bool up_again = again != NULL && wait_for(service_up, 5000);
    t0 = timer_uptime_ms();
    int answered = up_again ? security_store_replace("ktkeep", "by the service", 14) : -1;
    uint64_t answer_ms = timer_uptime_ms() - t0;
    bool service_wrote = store_holds("ktkeep", "by the service");
    int again_end = again != NULL ? stop_keeper(again, false) : 0;
    bool none_at_end = !security_service_running(NULL);

    /* Clean-up, then the checks. */
    security_service_test_restore(failed_before, restarts_before);
    restore_store(&saved);
    empty_and_unmount("/tmp/ktkeep");

    KCHECK(keeper != NULL && started);
    KCHECK_EQ(wrote, 0);                        /* the kernel wrote in its place */
    KCHECK(waited >= 5000 && waited < 8000);    /* after the 5 s deadline */
    KCHECK(kernel_wrote);
    KCHECK(stop_logged);
    KCHECK(gave_up);
    KCHECK_EQ(keeper_end, 1);                   /* KEEPER_GAVE_UP */
    KCHECK_EQ(restarted, 2);                    /* after the stop, after a crash */
    KCHECK(crash_logged);
    KCHECK(give_up_logged);
    KCHECK(none_left);
    KCHECK_EQ(wrote_alone, 0);
    KCHECK(alone_ms < 2000);
    KCHECK(alone_wrote);
    KCHECK(again != NULL && up_again);
    KCHECK_EQ(answered, 0);
    KCHECK(answer_ms < 4000);
    KCHECK(service_wrote);
    KCHECK_EQ(again_end, 2);                    /* KEEPER_STOPPED */
    KCHECK(none_at_end);
    KCHECK_EQ(security_service_failed(), failed_before);
}
