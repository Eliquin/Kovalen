/*
 * homes_test.c - private homes: can one user get at another's files?
 *
 * A RAM disk formatted FAT32 with the system layout (Kovalen/Home/NAME)
 * is mounted at /tmp/kthome, with homes for three test accounts. Then
 * every way in we could think of is tried: other spellings, the 8.3
 * names, "..", listing, renaming, chmod, opening the volume or System.
 * The answer must always be "no such file" (homes) or "permission denied"
 * (the system folders), never the file.
 */
#include "test/ktest.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "session/homes.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "sched/thread.h"

#define VOL     "/tmp/kthome"

/* Run `part` with the credentials `as` (as perm_test.c does). */
#define AS(as, part) do {                                                    \
        struct cred as_old_ = cred_set_current(as);                          \
        part(ktest_ctx);                                                     \
        cred_set_current(as_old_);                                           \
    } while (0)
#define HOMES   VOL "/Kovalen/Home"

static struct block_device *disk;
static uint32_t alice, bob, alexandra;
static struct cred as_alice, as_bob, as_alexandra;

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

static int try_open(const char *path, uint32_t flags)
{
    struct vfs_file *f;
    int err = vfs_open(path, flags, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

static int stat_of(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info);
}

static struct file_info info_of(const char *path)
{
    struct file_info info;
    memset(&info, 0xff, sizeof info);
    vfs_stat(path, &info);
    return info;
}

/* The entries of `dir`, as "a/b/c/" (each followed by a slash), or an
 * error code. */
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

static bool contains(const char *text, const char *part)
{
    size_t n = strlen(part);
    for (; *text != '\0'; text++)
        if (strncmp(text, part, n) == 0)
            return true;
    return false;
}

/* --------------------------------------------------------- the volume -- */

static int volume_up(void)
{
    accounts_test_mode(true);
    account_delete("ktalice");
    account_delete("ktbob");
    account_delete("ktalexandra");
    if (account_create("ktalice", "alice pw 1", &alice) < 0 ||
        account_create("ktbob", "bob pw 1", &bob) < 0 ||
        account_create("ktalexandra", "alexandra 1", &alexandra) < 0)
        return -EIO;
    as_alice = (struct cred){ alice, alice, 0 };
    as_bob = (struct cred){ bob, bob, 0 };
    as_alexandra = (struct cred){ alexandra, alexandra, 0 };

    disk = ramdisk_create("kthome", 40u * 2048);
    if (disk == NULL)
        return -ENOMEM;
    int err = block_register(disk);
    if (err == 0)
        err = fat_format(disk, "KTHOME");
    if (err == 0)
        err = storage_mount(disk, VOL, NULL);
    static const char *const dirs[] = {
        VOL "/Kovalen", VOL "/Kovalen/System", HOMES,
        HOMES "/ktalice", HOMES "/ktbob", HOMES "/ktalexandra", HOMES "/shared",
        HOMES "/ktbob/Private",
    };
    for (size_t i = 0; err == 0 && i < sizeof dirs / sizeof dirs[0]; i++)
        err = vfs_mkdir(dirs[i]);
    if (err == 0)
        err = put(VOL "/Kovalen/System/accounts", "secret");
    if (err == 0)
        err = put(VOL "/loose.txt", "root's");
    if (err == 0)
        err = put(HOMES "/ktalice/a.txt", "alice's");
    if (err == 0)
        err = put(HOMES "/ktbob/b.txt", "bob's");
    if (err == 0)
        err = put(HOMES "/ktbob/Private/diary.txt", "bob's diary");
    if (err == 0)
        err = put(HOMES "/ktalexandra/x.txt", "alexandra's");
    if (err == 0)
        err = put(HOMES "/shared/s.txt", "nobody's");
    return err;
}

static void volume_down(void)
{
    homes_delete_tree(VOL "/Kovalen");
    storage_unmount(VOL);
    vfs_rmdir(VOL);
    if (disk != NULL) {
        block_unregister(disk);
        ramdisk_destroy(disk);
        disk = NULL;
    }
    account_delete("ktalice");
    account_delete("ktbob");
    account_delete("ktalexandra");
}

/* ---------------------------------------------------- as alice: reads -- */

static void alice_reads(struct ktest_context *ktest_ctx)
{
    char text[256];
    /* Her own home: everything. */
    KCHECK_EQ(stat_of(HOMES "/ktalice"), 0);
    KCHECK_EQ(try_open(HOMES "/ktalice/a.txt", FILE_READ), 0);
    KCHECK_EQ(try_open(HOMES "/ktalice/a.txt", FILE_WRITE), 0);
    KCHECK_EQ(list(HOMES "/ktalice", text, sizeof text), 0);
    KCHECK(contains(text, "a.txt/"));

    /* The Home folder lists her home only. */
    KCHECK_EQ(list(HOMES, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktalice/");

    /* Bob's home doesn't exist for her - by any name. */
    static const char *const bobs[] = {
        HOMES "/ktbob", HOMES "/KTBOB", HOMES "/KtBoB", HOMES "/ktbob/",
        HOMES "/ktbob/b.txt", HOMES "/KTBOB/B.TXT", HOMES "/ktbob/Private",
        HOMES "/ktbob/Private/diary.txt", HOMES "/ktbob/PRIVATE/DIARY.TXT",
        HOMES "/ktalice/../ktbob/b.txt", HOMES "/./ktbob/b.txt",
        HOMES "/ktalice/../../Home/ktbob/b.txt", VOL "/KOVALEN/HOME/KTBOB/B.TXT",
        HOMES "/ktalexandra", HOMES "/ktalexandra/x.txt",
        HOMES "/KTALEX~1", HOMES "/KTALEX~1/x.txt", HOMES "/ktalex~1/X.TXT",
        HOMES "/shared", HOMES "/shared/s.txt", HOMES "/SHARED/S.TXT",
    };
    for (size_t i = 0; i < sizeof bobs / sizeof bobs[0]; i++) {
        int got = stat_of(bobs[i]);
        if (got != -ENOENT)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: got %d", bobs[i], got);
        got = try_open(bobs[i], FILE_READ);
        if (got != -ENOENT && got != -EISDIR)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: got %d", bobs[i], got);
        got = list(bobs[i], text, sizeof text);
        if (got != -ENOENT && got != -ENOTDIR)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s: got %d", bobs[i], got);
    }

    /* The system folders: not hers to read. */
    KCHECK_EQ(list(VOL, text, sizeof text), -EACCES);
    KCHECK_EQ(list(VOL "/Kovalen", text, sizeof text), -EACCES);
    KCHECK_EQ(list(VOL "/Kovalen/System", text, sizeof text), -EACCES);
    KCHECK_EQ(try_open(VOL "/Kovalen/System/accounts", FILE_READ), -EACCES);
    KCHECK_EQ(try_open(VOL "/KOVALEN/SYSTEM/ACCOUNTS", FILE_READ), -EACCES);
    KCHECK_EQ(stat_of(VOL "/Kovalen/System/accounts"), -EACCES);
    KCHECK_EQ(try_open(VOL "/loose.txt", FILE_READ), -EACCES);
}

/* --------------------------------------------------- as alice: writes -- */

static void alice_writes(struct ktest_context *ktest_ctx)
{
    /* Nothing new outside her home. */
    KCHECK_EQ(put(VOL "/mine.txt", "x"), -EACCES);
    KCHECK_EQ(vfs_mkdir(VOL "/Kovalen/Mine"), -EACCES);
    KCHECK_EQ(vfs_mkdir(HOMES "/ktcarol"), -EACCES);
    KCHECK_EQ(put(HOMES "/ktbob.txt", "x"), -EACCES);
    KCHECK_EQ(put(VOL "/Kovalen/System/accounts", "root:0:0:default::\n"), -EACCES);
    KCHECK_EQ(vfs_unlink(VOL "/Kovalen/System/accounts"), -EACCES);
    KCHECK_EQ(vfs_unlink(VOL "/loose.txt"), -EACCES);

    /* Into, out of, or over bob's home: it isn't there. */
    KCHECK_EQ(put(HOMES "/ktbob/planted.txt", "x"), -ENOENT);
    KCHECK_EQ(put(HOMES "/ktbob/b.txt", "x"), -ENOENT);
    KCHECK_EQ(vfs_mkdir(HOMES "/ktbob/new"), -ENOENT);
    KCHECK_EQ(vfs_unlink(HOMES "/ktbob/b.txt"), -ENOENT);
    KCHECK_EQ(vfs_rmdir(HOMES "/ktbob/Private"), -ENOENT);
    KCHECK_EQ(vfs_rename(HOMES "/ktalice/a.txt", HOMES "/ktbob/a.txt"), -ENOENT);
    KCHECK_EQ(vfs_rename(HOMES "/ktbob/b.txt", HOMES "/ktalice/b.txt"), -ENOENT);
    /* Home itself isn't hers to change: refused before any name is
     * looked at - the same answer as for a home that doesn't exist. */
    KCHECK_EQ(vfs_rename(HOMES "/ktbob", HOMES "/ktalice/bob"), -EACCES);
    KCHECK_EQ(vfs_rename(HOMES "/ktnobody", HOMES "/ktalice/bob"), -EACCES);
    KCHECK_EQ(vfs_chmod(HOMES "/ktbob", 0777), -ENOENT);
    KCHECK_EQ(vfs_chmod(HOMES "/ktbob/b.txt", 0777), -ENOENT);

    /* Her home can't be renamed to look like his (or anything else). */
    KCHECK_EQ(vfs_rename(HOMES "/ktalice", HOMES "/ktalice2"), -EACCES);
    KCHECK_EQ(vfs_rename(HOMES "/ktalice/a.txt", HOMES "/a.txt"), -EACCES);
    KCHECK_EQ(vfs_rename(HOMES "/ktalice/a.txt", VOL "/a.txt"), -EACCES);
    KCHECK_EQ(vfs_rmdir(HOMES "/ktalice"), -EACCES);

    /* chmod can't open her home (or a file in it) to others. */
    vfs_chmod(HOMES "/ktalice", 0777);
    KCHECK_EQ(info_of(HOMES "/ktalice").mode & 077, 0);
    vfs_chmod(HOMES "/ktalice/a.txt", 0777);
    KCHECK_EQ(info_of(HOMES "/ktalice/a.txt").mode & 077, 0);

    /* A folder she makes, with Kovalen's name, is just a folder. */
    KCHECK_EQ(vfs_mkdir(HOMES "/ktalice/Kovalen"), 0);
    KCHECK_EQ(vfs_mkdir(HOMES "/ktalice/Kovalen/Home"), 0);
    KCHECK_EQ(vfs_mkdir(HOMES "/ktalice/Kovalen/Home/ktbob"), 0);
    KCHECK_EQ(info_of(HOMES "/ktalice/Kovalen/Home/ktbob").uid, alice);
}

/* As bob: alice's home is invisible; his own works. */
static void bob_looks(struct ktest_context *ktest_ctx)
{
    char text[256];
    KCHECK_EQ(list(HOMES, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktbob/");
    KCHECK_EQ(stat_of(HOMES "/ktalice"), -ENOENT);
    KCHECK_EQ(stat_of(HOMES "/ktalice/a.txt"), -ENOENT);
    KCHECK_EQ(try_open(HOMES "/ktbob/Private/diary.txt", FILE_READ), 0);
    KCHECK_EQ(info_of(HOMES "/ktbob/Private/diary.txt").uid, bob);
}

/* As bob, after root moved alice's file into his home. */
static void bob_gets_the_moved_file(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(info_of(HOMES "/ktbob/a.txt").uid, bob);
    KCHECK_EQ(try_open(HOMES "/ktbob/a.txt", FILE_READ), 0);
}

static void alice_lost_it(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(stat_of(HOMES "/ktbob/a.txt"), -ENOENT);
    KCHECK_EQ(stat_of(HOMES "/ktalice/a.txt"), -ENOENT);
}

/* The home's owner is its long name's account: the 8.3 alias of
 * "ktalexandra" is hers, as itself. */
static void alexandra_by_alias(struct ktest_context *ktest_ctx)
{
    char text[256];
    KCHECK_EQ(list(HOMES, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktalexandra/");
    KCHECK_EQ(try_open(HOMES "/ktalexandra/x.txt", FILE_READ), 0);
    KCHECK_EQ(info_of(HOMES "/ktalexandra").uid, alexandra);
    int alias = stat_of(HOMES "/KTALEX~1/x.txt");
    KCHECK(alias == 0 || alias == -ENOENT);
}

/* After bob's account is gone: his home is root's, so still not alice's. */
static void alice_after_bob_left(struct ktest_context *ktest_ctx)
{
    char text[256];
    KCHECK_EQ(stat_of(HOMES "/ktbob"), -ENOENT);
    KCHECK_EQ(stat_of(HOMES "/ktbob/Private/diary.txt"), -ENOENT);
    KCHECK_EQ(list(HOMES, text, sizeof text), 0);
    KCHECK_STR_EQ(text, "ktalice/");
}

KTEST(homes_on_fat_are_private_whatever_the_path)
{
    int err = volume_up();
    KCHECK_EQ(err, 0);
    if (err == 0) {
        /* Root sees everything, with the owners by position. */
        KCHECK_EQ(info_of(VOL).uid, UID_ROOT);
        KCHECK_EQ(info_of(VOL).mode, 0711);
        KCHECK_EQ(info_of(HOMES).mode, 0755);
        KCHECK_EQ(info_of(VOL "/Kovalen/System").mode, 0700);
        KCHECK_EQ(info_of(HOMES "/ktalice").uid, alice);
        KCHECK_EQ(info_of(HOMES "/ktalice").mode, 0700);
        KCHECK_EQ(info_of(HOMES "/ktalice/a.txt").uid, alice);
        KCHECK_EQ(info_of(HOMES "/ktbob/Private/diary.txt").uid, bob);
        KCHECK_EQ(info_of(HOMES "/shared").uid, UID_ROOT);  /* no such account */
        KCHECK_EQ(info_of(HOMES "/ktalexandra").uid, alexandra);

        AS(as_alice, alice_reads);
        AS(as_alice, alice_writes);
        AS(as_bob, bob_looks);
        AS(as_alexandra, alexandra_by_alias);

        /* Root moves a file between homes: it changes owner. */
        KCHECK_EQ(vfs_rename(HOMES "/ktalice/a.txt", HOMES "/ktbob/a.txt"), 0);
        AS(as_bob, bob_gets_the_moved_file);
        AS(as_alice, alice_lost_it);

        /* An account deleted: its home is root's. */
        KCHECK_EQ(account_delete("ktbob"), 0);
        KCHECK_EQ(info_of(HOMES "/ktbob").uid, UID_ROOT);
        AS(as_alice, alice_after_bob_left);
    }
    volume_down();
}

/* Audit 6: hidden entries (other people's homes) must leave nothing in the
 * entry the next visible one is listed in - bob's "ktbob" came after
 * alice's longer "ktalice", whose tail showed past his name's end. */
static void bob_sees_no_tail(struct ktest_context *ktest_ctx)
{
    struct vfs_file *d;
    KCHECK_EQ(vfs_open(HOMES, FILE_READ | FILE_DIRECTORY, &d), 0);
    if (d == NULL)
        return;
    struct file_entry e;
    int n, seen = 0;
    for (;;) {
        memset(&e, 0, sizeof e);
        if ((n = vfs_readdir(d, &e)) != 1)
            break;
        seen++;
        size_t len = strnlen(e.name, sizeof e.name);
        bool clean = true;
        for (size_t i = len; i < sizeof e.name; i++)
            if (e.name[i] != 0)
                clean = false;
        KCHECK(clean);
        KCHECK(strcmp(e.name, "ktalice") != 0 && strcmp(e.name, "ktalexandra") != 0);
    }
    KCHECK_EQ(n, 0);
    KCHECK(seen >= 1);
    vfs_close(d);
}

KTEST(a_hidden_home_leaves_nothing_in_the_next_entry)
{
    int err = volume_up();
    KCHECK_EQ(err, 0);
    if (err == 0)
        AS(as_bob, bob_sees_no_tail);
    volume_down();
}

/* The same through /home, on whatever /home is on this machine. */
static void ktuser_in_home(struct ktest_context *ktest_ctx)
{
    char text[512];
    KCHECK_EQ(list("/home", text, sizeof text), 0);
    KCHECK(contains(text, "ktuser/"));
    KCHECK(!contains(text, "root/"));
    KCHECK_EQ(stat_of("/home/root"), -ENOENT);
    KCHECK_EQ(stat_of("/home/ROOT"), -ENOENT);
    KCHECK_EQ(stat_of("/home/ktuser/../root"), -ENOENT);
    KCHECK_EQ(put("/home/root/x", "x"), -ENOENT);
    KCHECK_EQ(put("/home/ktuser/mine.txt", "mine"), 0);
    KCHECK_EQ(info_of("/home/ktuser/mine.txt").uid, UID_USER);
    KCHECK_EQ(vfs_unlink("/home/ktuser/mine.txt"), 0);
}

KTEST(homes_hide_root_from_a_user)
{
    struct account_entry who;
    if (!account_by_name("ktuser", &who) || who.uid != UID_USER)
        return;                     /* (the kernel's test set-up makes it) */
    KCHECK_EQ(homes_create("ktuser", UID_USER), 0);
    AS(CRED_USER, ktuser_in_home);
}

/* ------------------------------------------------------ private ramfs -- */

static void ramfs_user_part(struct ktest_context *ktest_ctx)
{
    char text[256];
    KCHECK_EQ(list("/tmp/ktpriv", text, sizeof text), 0);
    KCHECK_STR_EQ(text, "mine/");
    KCHECK_EQ(stat_of("/tmp/ktpriv/theirs"), -ENOENT);
    KCHECK_EQ(stat_of("/tmp/ktpriv/theirs/f"), -ENOENT);
    KCHECK_EQ(stat_of("/tmp/ktpriv/mine/../theirs/f"), -ENOENT);
    KCHECK_EQ(put("/tmp/ktpriv/theirs/new", "x"), -ENOENT);
    KCHECK_EQ(put("/tmp/ktpriv/mine/f", "mine"), 0);
}

KTEST(private_ramfs_hides_other_peoples_folders)
{
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    ramfs_make_private(fs);
    KCHECK_EQ(vfs_mkdir("/tmp/ktpriv"), 0);
    KCHECK_EQ(vfs_mount("/tmp/ktpriv", fs), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktpriv/mine"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktpriv/theirs"), 0);
    KCHECK_EQ(put("/tmp/ktpriv/theirs/f", "theirs"), 0);
    KCHECK_EQ(vfs_chown("/tmp/ktpriv/mine", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktpriv/theirs", 0777), 0);     /* even wide open */
    AS(CRED_USER, ramfs_user_part);
    KCHECK_EQ(vfs_unlink("/tmp/ktpriv/theirs/f"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktpriv/mine/f"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktpriv/theirs"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktpriv/mine"), 0);
    KCHECK_EQ(vfs_unmount("/tmp/ktpriv"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktpriv"), 0);
}

/* ------------------------------------------------------ traversal (x) -- */

static void traverse_user_part(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(stat_of("/tmp/kttr/inner/f"), -EACCES);
    KCHECK_EQ(try_open("/tmp/kttr/inner/f", FILE_READ), -EACCES);
    KCHECK_EQ(put("/tmp/kttr/inner/g", "x"), -EACCES);
    KCHECK_EQ(vfs_unlink("/tmp/kttr/inner/f"), -EACCES);
    KCHECK_EQ(vfs_chmod("/tmp/kttr/inner/f", 0777), -EACCES);
}

KTEST(a_closed_folder_closes_everything_under_it)
{
    KCHECK_EQ(vfs_mkdir("/tmp/kttr"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/kttr/inner"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kttr/inner", 0777), 0);
    KCHECK_EQ(put("/tmp/kttr/inner/f", "x"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kttr/inner/f", 0666), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kttr", 0700), 0);        /* the outer one: closed */
    AS(CRED_USER, traverse_user_part);
    KCHECK_EQ(vfs_unlink("/tmp/kttr/inner/f"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kttr/inner"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kttr"), 0);
}

/* ------------------------------------------- /config not shown (G8) -- */

/*
 * A session whose Settings can't be shown as /config (here: "Settings" is
 * a file in the home, so it can't be made a folder): /config is an empty
 * read-only folder - settings are refused, never saved somewhere else -
 * and homes_config_missing() says so (LOGIN_INFO's LOGIN_FLAG_NO_SETTINGS,
 * which the desktop shows as a notification). The next session that can
 * show its Settings has them again.
 */
KTEST(config_not_shown_is_read_only_and_said)
{
    char home[FILE_PATH_MAX];
    tree_delete(HOME_PATH "/ktcfg", NULL);
    KCHECK_EQ(vfs_mkdir(HOME_PATH "/ktcfg"), 0);
    KCHECK_EQ(put(HOME_PATH "/ktcfg/" HOME_SETTINGS, "not a folder"), 0);
    KCHECK_EQ(homes_session_begin("ktcfg", UID_USER, home), 0);   /* logging in works */
    KCHECK_STR_EQ(home, HOME_PATH "/ktcfg");
    bool missing = homes_config_missing();
    int written = put(CONFIG_PATH "/ktcfg-test", "x");
    int made = vfs_mkdir(CONFIG_PATH "/ktcfg-dir");
    char text[64];
    int listed = list(CONFIG_PATH, text, sizeof text);
    /* The tests' own session again (as the other tests that log in do). */
    homes_session_begin("root", UID_ROOT, home);
    KCHECK(missing);
    KCHECK_EQ(written, -EROFS);
    KCHECK_EQ(made, -EROFS);
    KCHECK_EQ(listed, 0);
    KCHECK_STR_EQ(text, "");
    KCHECK(!homes_config_missing());
    KCHECK_EQ(put(CONFIG_PATH "/ktcfg-test", "x"), 0);
    KCHECK_EQ(vfs_unlink(CONFIG_PATH "/ktcfg-test"), 0);
    KCHECK_EQ(tree_delete(HOME_PATH "/ktcfg", NULL), 0);
}

/* Audit 8 (K992): deleting a whole home happens with homes_lock free -
 * moved out of the way under it (to NAME.deleting, a name no account can
 * have), deleted after. Before, the next login and every SYS_SESSION call
 * waited for the whole delete. The hook runs as the deleting starts: the
 * lock must be free then. */
static bool retire_lock_free;
static bool retire_moved;

static int retire_probe(void *argument)
{
    (void)argument;
    (void)homes_released();             /* takes homes_lock */
    __atomic_store_n(&retire_lock_free, true, __ATOMIC_RELEASE);
    return 0;
}

static void retire_hook(void)
{
    retire_moved = stat_of(HOME_PATH "/ktretire") == -ENOENT &&
                   stat_of(HOME_PATH "/ktretire.deleting") == 0;
    struct thread *t = thread_create("kt-retire-probe", retire_probe, NULL);
    if (t == NULL)
        return;
    for (int i = 0; i < 200 && !__atomic_load_n(&retire_lock_free, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(10);
    thread_detach(t);                   /* (it ends by itself once the lock is free) */
}

KTEST(a_home_is_deleted_without_holding_the_homes_lock)
{
    struct cred saved = cred_set_current(CRED_ROOT);
    vfs_mkdir(HOME_PATH "/ktretire");
    vfs_mkdir(HOME_PATH "/ktretire/Documents");
    char path[FILE_PATH_MAX];
    for (int i = 0; i < 20; i++) {
        ksnprintf(path, sizeof path, HOME_PATH "/ktretire/Documents/f%d.txt", i);
        put(path, "a file of the home being deleted");
    }
    cred_set_current(saved);
    retire_lock_free = retire_moved = false;
    homes_test_retire_hook(retire_hook);
    char kept[FILE_PATH_MAX];
    int err = homes_retire("ktretire", true, kept, sizeof kept);
    homes_test_retire_hook(NULL);
    KCHECK_EQ(err, 0);
    KCHECK(retire_moved);
    KCHECK(__atomic_load_n(&retire_lock_free, __ATOMIC_ACQUIRE));
    KCHECK_EQ(stat_of(HOME_PATH "/ktretire"), -ENOENT);
    KCHECK_EQ(stat_of(HOME_PATH "/ktretire.deleting"), -ENOENT);
}

/*
 * K1022: the system disk is there but takes no writes - it went read-only
 * (the hardware-fault test's dying disk: its writes kept failing after
 * the first cache flush, and the block cache holds them). The homes
 * can't be laid out on it, so /home goes into memory; the accounts must
 * NOT then act as if there were no disk, taking a new password as done
 * and losing it at the next start: every change is refused as unsaved
 * (-EROFS, which the login screen reports as "could not be saved"),
 * while the passwords in memory keep working and root is not locked.
 * Until K1022 audit 9's FAT barriers (K1008) made the layout fail on
 * such a disk, homes fell back to "no disk", and the change was reported
 * saved.
 */
#define RODISK "/disk42"

KTEST(a_system_disk_that_takes_no_writes_refuses_account_changes)
{
    accounts_test_mode(true);
    char where[FILE_PATH_MAX];
    bool was_on_disk = homes_where(where, sizeof where);
    if (was_on_disk)
        KCHECK_EQ(homes_to_memory(), 0);
    account_delete("ktrefuse");
    uint32_t uid = 0;
    KCHECK_EQ(account_create("ktrefuse", "refuse pw 1", &uid), 0);

    struct block_device *ro = ramdisk_create("ktrodisk", 40u * 2048);
    KCHECK(ro != NULL);
    struct cred saved = cred_begin_system_work();
    int err = ro != NULL ? block_register(ro) : -ENOMEM;
    if (err == 0)
        err = fat_format(ro, "KTRODISK");
    if (err == 0)
        err = storage_mount(ro, RODISK, NULL);
    if (err == 0)
        err = block_sync(ro);
    cred_end_system_work(saved);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        /* Its writes failed for good: the block layer holds it read-only
         * (as quarantine_locked does), its volume still mounted. */
        __atomic_store_n(&ro->read_only, true, __ATOMIC_RELEASE);
        /* It stands for the system disk: the run's own pin (fs/storage.c,
         * THE PIN) is put aside meanwhile. */
        storage_test_identity(true);
        homes_test_only_disk(RODISK);
        homes_test_choose();
        homes_test_only_disk(NULL);

        KCHECK(!homes_where(where, sizeof where));      /* /home in memory */
        KCHECK(!accounts_persistent());
        /* The change is refused as not saved; nothing changed. */
        KCHECK_EQ(account_change_password("ktrefuse", "refuse pw 1", "refuse pw 2"), -EROFS);
        struct cred who;
        KCHECK_EQ(account_check_password("ktrefuse", "refuse pw 1", &who), 0);
        KCHECK_EQ(account_check_password("ktrefuse", "refuse pw 2", &who), -EACCES);
        /* Not locked for a disk's fault: root and the rest still log in. */
        KCHECK_EQ(account_store_locked(), 0u);
        KCHECK_EQ(account_create("ktrefuse2", "refuse pw 3", &uid), -EROFS);

        __atomic_store_n(&ro->read_only, false, __ATOMIC_RELEASE);
    }
    /* Back as it was (the disk gone: the refusal ends with it). */
    if (err == 0)
        storage_test_identity(false);
    saved = cred_begin_system_work();
    if (err == 0 || ro != NULL) {
        storage_unmount(RODISK);
        vfs_rmdir(RODISK);
    }
    cred_end_system_work(saved);
    if (ro != NULL) {
        block_unregister(ro);
        ramdisk_destroy(ro);
    }
    homes_test_choose();
    if (!was_on_disk)
        KCHECK_EQ(account_change_password("ktrefuse", "refuse pw 1", "refuse pw 2"), 0);
    account_delete("ktrefuse");
    account_delete("ktrefuse2");
    if (was_on_disk)
        KCHECK(homes_where(where, sizeof where));
}
