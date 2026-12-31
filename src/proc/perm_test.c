/*
 * perm_test.c - tests for file permissions and accounts (proc/cred.h).
 *
 * What is checked:
 *   - the check itself (owner / group / others, root, x for running, the
 *     sticky rule) and the account table, on made-up files;
 *   - each file system: ramfs (modes stored, owners from the creator),
 *     bootfs (root's, read-only for everyone), FAT (the user's; w bits
 *     are the READ_ONLY attribute; no owners to change);
 *   - chmod and chown, and who may use them;
 *   - the sticky /tmp;
 *   - running a program needs r and x; ending another user's program is
 *     refused;
 *   - the shell's parsing of modes and owners, and its `cd`;
 *   - a program running as `user` sees all of the above through the
 *     system calls (user/programs/permtest.c).
 *
 * The tests run as root (a kernel thread); the parts that act as `user`
 * switch with cred_set_current() and switch back - in a helper, so a
 * failed check (which returns at once) can't leave the thread as `user`.
 * (ktest.c also checks that after every test.)
 */
#include "test/ktest.h"
#include "security/security.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/terminal.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "proc/accounts.h"
#include "shell/users.h"
#include "shell/common.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

/* Make (or replace) a file holding `text`; 0 or an error. */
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

/* Open a file with `flags` and close it again: 0 or the error. */
static int try_open(const char *path, uint32_t flags)
{
    struct vfs_file *f;
    int err = vfs_open(path, flags, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

static struct file_info info_of(const char *path)
{
    struct file_info info;
    memset(&info, 0xff, sizeof info);       /* garbage, if stat fails */
    vfs_stat(path, &info);
    return info;
}

/* Run `part` as `as`, then put the thread back - even if `part` stopped at
 * a failed check. */
#define AS(as, part) do {                                                    \
        struct cred as_old_ = cred_set_current(as);                          \
        part(ktest_ctx);                                                     \
        cred_set_current(as_old_);                                           \
        if (ktest_ctx->failed)                                               \
            return;                                                          \
    } while (0)

/* ----------------------------------------------------------- the check -- */

KTEST(cred_check_uses_the_owner_group_or_others_bits)
{
    struct file_info f = { .type = FILE_TYPE_FILE, .mode = 0640, .uid = 1000, .gid = 100 };
    struct cred owner = { 1000, 100, 0 }, member = { 2000, 100, 0 }, other = { 2000, 200, 0 };
    struct cred root = CRED_ROOT;

    KCHECK_EQ(cred_check(&owner, &f, ACCESS_READ | ACCESS_WRITE), 0);
    KCHECK_EQ(cred_check(&owner, &f, ACCESS_EXEC), -EACCES);
    KCHECK_EQ(cred_check(&member, &f, ACCESS_READ), 0);
    KCHECK_EQ(cred_check(&member, &f, ACCESS_WRITE), -EACCES);
    KCHECK_EQ(cred_check(&other, &f, ACCESS_READ), -EACCES);

    /* Only ONE set of bits applies: an owner with no bits is refused even
     * when everyone else may (as on Unix). */
    f.mode = 0077;
    KCHECK_EQ(cred_check(&owner, &f, ACCESS_READ), -EACCES);
    KCHECK_EQ(cred_check(&other, &f, ACCESS_READ), 0);

    /* root: read and write anything; run only what has some x bit. */
    f.mode = 0000;
    KCHECK_EQ(cred_check(&root, &f, ACCESS_READ | ACCESS_WRITE), 0);
    KCHECK_EQ(cred_check(&root, &f, ACCESS_EXEC), -EACCES);
    f.mode = 0001;
    KCHECK_EQ(cred_check(&root, &f, ACCESS_EXEC), 0);
    struct file_info d = { .type = FILE_TYPE_DIR, .mode = 0000, .uid = 0, .gid = 0 };
    KCHECK_EQ(cred_check(&root, &d, ACCESS_EXEC), 0);       /* cd: always */
}

KTEST(cred_sticky_rule_protects_other_peoples_entries)
{
    struct file_info tmp = { .type = FILE_TYPE_DIR, .mode = 01777, .uid = 0, .gid = 0 };
    struct file_info mine = { .type = FILE_TYPE_FILE, .mode = 0644, .uid = 1000, .gid = 100 };
    struct file_info roots = { .type = FILE_TYPE_FILE, .mode = 0666, .uid = 0, .gid = 0 };
    struct cred user = CRED_USER, root = CRED_ROOT;

    KCHECK_EQ(cred_check_sticky(&user, &tmp, &mine), 0);
    KCHECK_EQ(cred_check_sticky(&user, &tmp, &roots), -EACCES);
    KCHECK_EQ(cred_check_sticky(&root, &tmp, &mine), 0);
    tmp.uid = 1000;                                         /* the dir's owner */
    KCHECK_EQ(cred_check_sticky(&user, &tmp, &roots), 0);
    tmp.mode = 0777;                                        /* not sticky */
    tmp.uid = 0;
    KCHECK_EQ(cred_check_sticky(&user, &tmp, &roots), 0);
}

KTEST(accounts_and_mode_strings)
{
    struct account_entry a;
    KCHECK(account_by_name("root", &a));
    KCHECK_EQ(a.uid, 0);
    KCHECK_STR_EQ(a.group, "root");
    KCHECK(account_by_name("ktuser", &a));
    KCHECK_EQ(a.uid, 1000);
    KCHECK_EQ(a.gid, GID_USERS);
    KCHECK(account_by_name("nobody", &a));          /* a name, not a login */
    KCHECK(account_by_uid(1000, &a));
    KCHECK_STR_EQ(a.name, "ktuser");
    KCHECK(!account_by_uid(5, &a));
    KCHECK(account_count() >= 2 && account_count() <= ACCOUNT_LIST_MAX);
    KCHECK(account_group_exists(GID_USERS));
    KCHECK(!account_group_exists(4242));

    char buffer[16];
    KCHECK_STR_EQ(account_user_name(0, buffer, sizeof buffer), "root");
    KCHECK_STR_EQ(account_user_name(4242, buffer, sizeof buffer), "4242");
    KCHECK_STR_EQ(account_group_name(GID_USERS, buffer, sizeof buffer), "ktuser");

    char mode[11];
    mode_string(FILE_TYPE_DIR, 0755, mode);
    KCHECK_STR_EQ(mode, "drwxr-xr-x");
    mode_string(FILE_TYPE_FILE, 0640, mode);
    KCHECK_STR_EQ(mode, "-rw-r-----");
    mode_string(FILE_TYPE_DIR, 01777, mode);
    KCHECK_STR_EQ(mode, "drwxrwxrwt");
    mode_string(FILE_TYPE_DIR, 01770, mode);
    KCHECK_STR_EQ(mode, "drwxrwx--T");
}

/* --------------------------------------------------------------- ramfs -- */

/* As `user`, in /tmp/pt (root's, 0755) holding root's file "r" (0644). */
static void ramfs_user_in_roots_folder(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(try_open("/tmp/pt/r", FILE_READ), 0);               /* r for others */
    KCHECK_EQ(try_open("/tmp/pt/r", FILE_WRITE), -EACCES);
    KCHECK_EQ(try_open("/tmp/pt/r", FILE_WRITE | FILE_TRUNCATE), -EACCES);
    KCHECK_EQ(try_open("/tmp/pt/r", FILE_WRITE | FILE_APPEND), -EACCES);
    KCHECK_EQ(put("/tmp/pt/new", "x"), -EACCES);                  /* no w on the dir */
    KCHECK_EQ(vfs_mkdir("/tmp/pt/sub"), -EACCES);
    KCHECK_EQ(vfs_unlink("/tmp/pt/r"), -EACCES);
    KCHECK_EQ(vfs_rename("/tmp/pt/r", "/tmp/pt/r2"), -EACCES);
    KCHECK_EQ(vfs_chmod("/tmp/pt/r", 0666), -EPERM);              /* not the owner */
    KCHECK_EQ(vfs_chown("/tmp/pt/r", 1000, GID_USERS), -EPERM);         /* not root */
    /* A missing file is still "no such file", not "permission denied". */
    KCHECK_EQ(try_open("/tmp/pt/missing", FILE_READ), -ENOENT);
}

/* As `user`, after root made /tmp/pt 0777. */
static void ramfs_user_makes_files(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(put("/tmp/pt/mine", "hello"), 0);
    struct file_info i = info_of("/tmp/pt/mine");
    KCHECK_EQ(i.uid, 1000);                                       /* the creator's */
    KCHECK_EQ(i.gid, GID_USERS);
    KCHECK_EQ(i.mode, 0644);
    KCHECK_EQ(vfs_mkdir("/tmp/pt/dir"), 0);
    i = info_of("/tmp/pt/dir");
    KCHECK_EQ(i.uid, 1000);
    KCHECK_EQ(i.mode, 0755);

    /* The owner may change the mode, also to lock themselves out... */
    KCHECK_EQ(vfs_chmod("/tmp/pt/mine", 0200), 0);
    KCHECK_EQ(try_open("/tmp/pt/mine", FILE_READ), -EACCES);
    KCHECK_EQ(try_open("/tmp/pt/mine", FILE_WRITE), 0);
    /* ...and back in. */
    KCHECK_EQ(vfs_chmod("/tmp/pt/mine", 0600), 0);
    KCHECK_EQ(try_open("/tmp/pt/mine", FILE_READ), 0);
    KCHECK_EQ(vfs_chmod("/tmp/pt/mine", 04755), -EINVAL);         /* setuid: no */
    KCHECK_EQ(vfs_chown("/tmp/pt/mine", 0, 0), -EPERM);           /* giving away: root only */

    /* In their own folder without w, even the owner can't add files. */
    KCHECK_EQ(vfs_chmod("/tmp/pt/dir", 0555), 0);
    KCHECK_EQ(put("/tmp/pt/dir/f", "x"), -EACCES);
    KCHECK_EQ(vfs_chmod("/tmp/pt/dir", 0755), 0);
    KCHECK_EQ(put("/tmp/pt/dir/f", "x"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/pt/dir/f"), 0);
}

KTEST(ramfs_permissions_follow_mode_and_owner)
{
    vfs_unlink("/tmp/pt/r");
    vfs_unlink("/tmp/pt/mine");
    vfs_rmdir("/tmp/pt/dir");
    vfs_rmdir("/tmp/pt");

    KCHECK_EQ(vfs_mkdir("/tmp/pt"), 0);
    struct file_info i = info_of("/tmp/pt");
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.mode, 0755);
    KCHECK_EQ(put("/tmp/pt/r", "root's"), 0);
    KCHECK_EQ(info_of("/tmp/pt/r").mode, 0644);

    AS(CRED_USER, ramfs_user_in_roots_folder);

    KCHECK_EQ(vfs_chmod("/tmp/pt", 0777), 0);
    AS(CRED_USER, ramfs_user_makes_files);

    /* root reads the user's 0600 file anyway, and may give files away. */
    KCHECK_EQ(try_open("/tmp/pt/mine", FILE_READ | FILE_WRITE), 0);
    KCHECK_EQ(vfs_chown("/tmp/pt/mine", 0, 0), 0);
    i = info_of("/tmp/pt/mine");
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.gid, 0);
    KCHECK_EQ(i.mode, 0600);                                      /* mode kept */
    KCHECK_EQ(vfs_chown("/tmp/pt/mine", 4242, GID_USERS), -EINVAL);     /* no such account */
    KCHECK_EQ(vfs_chown("/tmp/pt/mine", 1000, 4242), -EINVAL);
    KCHECK_EQ(vfs_chmod("/tmp/pt/nothing", 0644), -ENOENT);

    /* The listing shows the same as stat. */
    struct vfs_file *d;
    KCHECK_EQ(vfs_open("/tmp/pt", FILE_READ | FILE_DIRECTORY, &d), 0);
    struct file_entry e;
    bool seen = false;
    while (vfs_readdir(d, &e) == 1)
        if (strcmp(e.name, "dir") == 0)
            seen = e.uid == 1000 && e.gid == GID_USERS && e.mode == 0755;
    vfs_close(d);
    KCHECK(seen);

    KCHECK_EQ(vfs_unlink("/tmp/pt/r"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/pt/mine"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/pt/dir"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/pt"), 0);
}

/* ---------------------------------------------------------- sticky /tmp -- */

static void sticky_user_part(struct ktest_context *ktest_ctx)
{
    /* root's file in /tmp: writable by all (0666), but not deletable. */
    KCHECK_EQ(try_open("/tmp/st-root", FILE_WRITE), 0);
    KCHECK_EQ(vfs_unlink("/tmp/st-root"), -EACCES);
    KCHECK_EQ(vfs_rename("/tmp/st-root", "/tmp/st-stolen"), -EACCES);
    /* Their own: anything. */
    KCHECK_EQ(put("/tmp/st-mine", "x"), 0);
    KCHECK_EQ(vfs_rename("/tmp/st-mine", "/tmp/st-mine2"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/st-mine2"), 0);
    /* And /tmp itself is root's. */
    KCHECK_EQ(vfs_chmod("/tmp", 0777), -EPERM);
}

KTEST(tmp_is_sticky_only_owners_delete)
{
    struct file_info t = info_of("/tmp");
    KCHECK_EQ(t.mode, 01777);
    KCHECK_EQ(t.uid, 0);
    vfs_unlink("/tmp/st-root");
    KCHECK_EQ(put("/tmp/st-root", "root's"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/st-root", 0666), 0);
    AS(CRED_USER, sticky_user_part);
    KCHECK_EQ(vfs_unlink("/tmp/st-root"), 0);                     /* root may */
}

/* -------------------------------------------------------------- bootfs -- */

/* The boot files are a read-only file system: changing them is "read-only
 * file system" (EROFS) for everyone, before any permission is looked at -
 * the same order as Linux, and the more useful answer. */
static void bootfs_user_part(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(try_open("/bin/hello", FILE_READ), 0);
    KCHECK_EQ(try_open("/bin/hello", FILE_WRITE), -EROFS);
    KCHECK_EQ(vfs_unlink("/bin/hello"), -EROFS);
    KCHECK_EQ(put("/bin/new", "x"), -EROFS);
    KCHECK_EQ(vfs_chmod("/bin/hello", 0777), -EROFS);
    KCHECK_EQ(put("/new-in-root", "x"), -EACCES);                 /* / is root's 0755 */
}

KTEST(bootfs_and_root_belong_to_root)
{
    struct file_info i = info_of("/bin");
    KCHECK_EQ(i.type, FILE_TYPE_DIR);
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.mode, 0555);
    i = info_of("/bin/hello");
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.mode, 0555);
    i = info_of("/res/defaults/desktop.conf");
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.mode, 0444);
    i = info_of("/");
    KCHECK_EQ(i.uid, 0);
    KCHECK_EQ(i.mode, 0755);
    AS(CRED_USER, bootfs_user_part);
    /* Even root can't change what the bootloader loaded. */
    KCHECK_EQ(try_open("/bin/hello", FILE_WRITE), -EROFS);
    KCHECK_EQ(vfs_chmod("/bin/hello", 0755), -EROFS);
}

/* ----------------------------------------------------------------- FAT -- */

/* A FAT volume that isn't the system disk (no Kovalen/Home): a USB stick,
 * say. Its files belong to whoever is logged in. */
#define PFAT        "/tmp/ktpfat"
#define PFAT_FILE   PFAT "/permtest.txt"

static void fat_user_part(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(put(PFAT_FILE, "on the disk"), 0);
    struct file_info i = info_of(PFAT_FILE);
    KCHECK_EQ(i.uid, UID_USER);                 /* the logged-in user's */
    KCHECK_EQ(i.gid, GID_USERS);
    KCHECK_EQ(i.mode, 0755);
    /* No w bits = the READ_ONLY attribute. */
    KCHECK_EQ(vfs_chmod(PFAT_FILE, 0555), 0);
    KCHECK_EQ(info_of(PFAT_FILE).mode, 0555);
    KCHECK_EQ(try_open(PFAT_FILE, FILE_WRITE), -EACCES);
    KCHECK_EQ(try_open(PFAT_FILE, FILE_READ), 0);
    /* Any w bit clears it again; the rest of the mode isn't stored. */
    KCHECK_EQ(vfs_chmod(PFAT_FILE, 0600), 0);
    KCHECK_EQ(info_of(PFAT_FILE).mode, 0755);
    KCHECK_EQ(vfs_chown(PFAT_FILE, 0, 0), -EPERM);    /* not root */
}

KTEST(fat_disk_belongs_to_the_user_and_maps_read_only)
{
    struct block_device *disk = ramdisk_create("ktpfat", 40u * 2048);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_register(disk), 0);
    KCHECK_EQ(fat_format(disk, "KTPERM"), 0);
    KCHECK_EQ(storage_mount(disk, PFAT, NULL), 0);

    account_session_set(UID_USER);
    AS(CRED_USER, fat_user_part);
    account_session_set(UID_ROOT);
    /* Between sessions: root's. */
    KCHECK_EQ(info_of(PFAT_FILE).uid, UID_ROOT);

    /* A read-only file is read-only for root too (the attribute is the
     * disk's own, as on Windows) - until root clears it. */
    KCHECK_EQ(vfs_chmod(PFAT_FILE, 0444), 0);
    KCHECK_EQ(try_open(PFAT_FILE, FILE_WRITE), -EACCES);
    KCHECK_EQ(vfs_unlink(PFAT_FILE), -EACCES);
    KCHECK_EQ(vfs_chown(PFAT_FILE, 0, 0), -ENOSYS);   /* no owners on FAT */
    KCHECK_EQ(vfs_chmod(PFAT_FILE, 0644), 0);
    KCHECK_EQ(vfs_unlink(PFAT_FILE), 0);

    KCHECK_EQ(storage_unmount(PFAT), 0);
    vfs_rmdir(PFAT);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* ------------------------------------------------------------ programs -- */

static int spawn_as(const char *program, struct cred cred, unsigned flags, struct process **p)
{
    const char *argv[] = { program, "sleep" };
    return process_spawn_as(program, argv, 2, NULL, "/", flags, &cred, p);
}

static void finish(struct process *p)
{
    int code;
    process_kill(p);
    process_wait(p, &code, false, timer_deadline_ms(5000));
    process_release(p);
}

KTEST(running_a_program_needs_read_and_exec)
{
    /* A copy of a real program, in /tmp, without x. */
    void *image;
    size_t size;
    KCHECK_EQ(vfs_read_whole("/bin/hello", 4u << 20, &image, &size), 0);
    struct vfs_file *f;
    vfs_unlink("/tmp/px");
    int err = vfs_open("/tmp/px", FILE_WRITE | FILE_CREATE, &f);
    if (err == 0) {
        long n = vfs_write(f, image, size);
        vfs_close(f);
        err = n == (long)size ? 0 : -EIO;
    }
    kfree(image);
    KCHECK_EQ(err, 0);

    struct process *p;
    KCHECK_EQ(spawn_as("/tmp/px", CRED_USER, 0, &p), -EACCES);
    KCHECK_EQ(spawn_as("/tmp/px", CRED_ROOT, 0, &p), -EACCES);    /* no x at all */
    KCHECK_EQ(vfs_chmod("/tmp/px", 0700), 0);
    KCHECK_EQ(spawn_as("/tmp/px", CRED_USER, 0, &p), -EACCES);    /* root's only */
    /* r and x are not enough: /tmp is not a place programs may run from
     * (execution control, security/policy.c) - not even for root. */
    KCHECK_EQ(spawn_as("/tmp/px", CRED_ROOT, 0, &p), -EUNTRUSTED);
    /* The rest is about permissions alone, so execution control is off
     * for it, as with the execpolicy=off boot option. */
    exec_policy_test_open(true);
    KCHECK_EQ(spawn_as("/tmp/px", CRED_ROOT, 0, &p), 0);
    finish(p);
    KCHECK_EQ(vfs_chmod("/tmp/px", 0755), 0);
    KCHECK_EQ(spawn_as("/tmp/px", CRED_USER, 0, &p), 0);
    KCHECK_EQ(process_cred(p).uid, 1000);
    finish(p);
    exec_policy_test_open(false);
    KCHECK_EQ(spawn_as("/tmp/px", CRED_USER, 0, &p), -EUNTRUSTED);
    KCHECK_EQ(vfs_unlink("/tmp/px"), 0);
}

KTEST(a_user_cannot_end_another_users_program)
{
    struct process *mine, *other, *roots;
    KCHECK_EQ(spawn_as("spin", CRED_USER, SPAWN_FOREGROUND, &mine), 0);
    KCHECK_EQ(spawn_as("spin", CRED_USER, 0, &other), 0);
    KCHECK_EQ(spawn_as("spin", CRED_ROOT, 0, &roots), 0);
    /* `mine` is in the foreground, so only the account decides. */
    int against_root = process_end(mine, roots->pid);
    int against_own = process_end(mine, other->pid);
    process_set_foreground(0);
    finish(mine);
    finish(other);
    finish(roots);
    KCHECK_EQ(against_root, -EPERM);
    KCHECK_EQ(against_own, 0);
}

/* The system calls, from a program running as `user`. */
KTEST(permissions_work_for_a_user_program)
{
    const char *argv[] = { "permtest" };
    struct cred user = CRED_USER;
    struct process *p;
    KCHECK_EQ(process_spawn_as("permtest", argv, 1, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(20000)), 0);
    process_release(p);
    KCHECK_EQ(code, 0);
}

/* --------------------------------------------------------------- shell -- */

KTEST(chmod_and_chown_specs_parse_like_unix)
{
    unsigned m;
    KCHECK_EQ(chmod_parse("755", 0, &m), 0);
    KCHECK_EQ(m, 0755);
    KCHECK_EQ(chmod_parse("1777", 0, &m), 0);
    KCHECK_EQ(m, 01777);
    KCHECK_EQ(chmod_parse("0", 0777, &m), 0);
    KCHECK_EQ(m, 0);
    KCHECK_EQ(chmod_parse("4755", 0, &m), -EINVAL);               /* setuid */
    KCHECK_EQ(chmod_parse("12345", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("78", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("u+x", 0644, &m), 0);
    KCHECK_EQ(m, 0744);
    KCHECK_EQ(chmod_parse("+x", 0644, &m), 0);
    KCHECK_EQ(m, 0755);
    KCHECK_EQ(chmod_parse("go-w", 0666, &m), 0);
    KCHECK_EQ(m, 0644);
    KCHECK_EQ(chmod_parse("a=r,u+w", 0777, &m), 0);
    KCHECK_EQ(m, 0644);
    KCHECK_EQ(chmod_parse("o=", 0777, &m), 0);
    KCHECK_EQ(m, 0770);
    KCHECK_EQ(chmod_parse("+t", 0777, &m), 0);
    KCHECK_EQ(m, 01777);
    KCHECK_EQ(chmod_parse("u=rw", 01777, &m), 0);                 /* sticky stays */
    KCHECK_EQ(m, 01677);
    KCHECK_EQ(chmod_parse("u+r-w", 0222, &m), 0);                 /* two ops */
    KCHECK_EQ(m, 0422);
    KCHECK_EQ(chmod_parse("", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("u", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("u+x,", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("u+q", 0, &m), -EINVAL);
    KCHECK_EQ(chmod_parse("z+x", 0, &m), -EINVAL);

    unsigned uid = 7, gid = 8;
    KCHECK_EQ(chown_parse("root", &uid, &gid), 0);
    KCHECK_EQ(uid, 0);
    KCHECK_EQ(gid, 8);                                            /* kept */
    KCHECK_EQ(chown_parse("ktuser:ktuser", &uid, &gid), 0);
    KCHECK_EQ(uid, 1000);
    KCHECK_EQ(gid, GID_USERS);
    KCHECK_EQ(chown_parse(":root", &uid, &gid), 0);
    KCHECK_EQ(uid, 1000);
    KCHECK_EQ(gid, 0);
    KCHECK_EQ(chown_parse("ktuser:", &uid, &gid), 0);               /* the user's group */
    KCHECK_EQ(gid, GID_USERS);
    KCHECK_EQ(chown_parse("0:0", &uid, &gid), 0);
    KCHECK_EQ(uid, 0);
    KCHECK_EQ(gid, 0);
    KCHECK_EQ(chown_parse("nosuchname", &uid, &gid), -EINVAL);
    KCHECK_EQ(chown_parse("ktuser:nogroup", &uid, &gid), -EINVAL);
    KCHECK_EQ(chown_parse(":", &uid, &gid), -EINVAL);
    KCHECK_EQ(chown_parse("", &uid, &gid), -EINVAL);
    KCHECK_EQ(chown_parse("4242", &uid, &gid), -EINVAL);
    KCHECK_EQ(uid, 0);                                            /* untouched on error */
}

static void shell_cd_user_part(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(shell_set_cwd("/tmp/cdx"), -EACCES);
    KCHECK_EQ(shell_set_cwd("/tmp"), 0);
}

KTEST(shell_cd_needs_x_on_the_directory)
{
    vfs_rmdir("/tmp/cdx");
    KCHECK_EQ(vfs_mkdir("/tmp/cdx"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/cdx", 0700), 0);
    AS(CRED_USER, shell_cd_user_part);
    KCHECK_EQ(shell_set_cwd("/tmp/cdx"), 0);                      /* root may */
    KCHECK_EQ(shell_set_cwd("/"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/cdx"), 0);
}

/*
 * K1217: a terminal's start folder and a new program's (PROCESS_SPAWN's
 * cwd, also started as another account by root) get the checks `cd`
 * makes, for the account that will work there - search on the way, not
 * only x on the last folder - and the path with its links resolved.
 * Asked from a root thread, as root's PROCESS_SPAWN_AS is: the way was
 * once checked as the caller (root: no check at all).
 */
KTEST(work_folders_are_checked_for_their_account_and_resolved)
{
    struct cred user = CRED_USER, root = CRED_ROOT;
    char out[FILE_PATH_MAX];
    vfs_unlink("/tmp/kwplink");
    vfs_unlink("/tmp/kwpub/file");
    vfs_rmdir("/tmp/kwpub");
    vfs_rmdir("/tmp/kwf/in");
    vfs_rmdir("/tmp/kwf");
    KCHECK_EQ(vfs_mkdir("/tmp/kwf"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kwf", 0700), 0);              /* root's only */
    KCHECK_EQ(vfs_mkdir("/tmp/kwf/in"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kwf/in", 0755), 0);           /* open, behind it */
    KCHECK_EQ(vfs_mkdir("/tmp/kwpub"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/kwpub", 0755), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/kwpub/file", FILE_WRITE | FILE_CREATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_symlink("/tmp/kwpub", "/tmp/kwplink"), 0);

    /* Behind a folder it can't search: refused for the account... */
    KCHECK_EQ(vfs_work_folder(&user, "/tmp/kwf/in", out), -EACCES);
    terminal_start_folder(&user, "/tmp", "kwf/in", out);
    KCHECK_STR_EQ(out, "/tmp");                             /* its own folder instead */
    terminal_start_folder(&user, "/tmp/kwf/in", NULL, out);
    KCHECK_STR_EQ(out, "/");                                /* nor its own: "/" */
    /* ... not for root. */
    KCHECK_EQ(vfs_work_folder(&root, "/tmp/kwf/in", out), 0);
    KCHECK_STR_EQ(out, "/tmp/kwf/in");
    /* Resolved: the link's target, as `pwd -P`. */
    terminal_start_folder(&user, "/", "/tmp/kwplink", out);
    KCHECK_STR_EQ(out, "/tmp/kwpub");
    KCHECK_EQ(vfs_work_folder(&user, "/tmp/kwplink", out), 0);
    KCHECK_STR_EQ(out, "/tmp/kwpub");
    /* A file is no folder; a missing one is missing. */
    KCHECK_EQ(vfs_work_folder(&user, "/tmp/kwpub/file", out), -ENOTDIR);
    KCHECK_EQ(vfs_work_folder(&user, "/tmp/kwnothing", out), -ENOENT);

    KCHECK_EQ(vfs_unlink("/tmp/kwplink"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/kwpub/file"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kwpub"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kwf/in"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kwf"), 0);
}

/* The same program as root: what root may that `user` may not. */
KTEST(permissions_work_for_a_root_program)
{
    const char *argv[] = { "permtest" };
    struct cred root = CRED_ROOT;
    struct process *p;
    KCHECK_EQ(process_spawn_as("permtest", argv, 1, NULL, "/", 0, &root, &p), 0);
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(20000)), 0);
    process_release(p);
    KCHECK_EQ(code, 0);
}
