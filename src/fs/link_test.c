/*
 * link_test.c - symbolic and hard links (abi/file.h, LINKS; fs/vfs.c).
 *
 * What is checked:
 *   - resolving: relative and absolute targets, ".." in a target, links
 *     to folders, across mount points, mounting through a link;
 *   - loops and long chains: -ELOOP after LINK_FOLLOW_MAX links;
 *   - what follows and what doesn't: FILE_NOFOLLOW, lstat, unlink,
 *     rename, mkdir and rmdir act on the link; chmod follows it;
 *   - hard links: one file under two names (the same node: "open, so
 *     busy" and "a running program, so not writable" hold through either
 *     name), the data kept until the last name goes; never folders, never
 *     across file systems; FAT refuses links of both kinds;
 *   - the security rules: protected symlinks in a sticky world-writable
 *     folder (root included), protected hard links, private folders and
 *     closed (0700) folders not reachable through someone else's link,
 *     the security store not reachable through a hard link, and the
 *     execution policy judging the resolved path both ways;
 *   - the tools that walk trees: `recover` onto FAT lists links it can't
 *     copy, `du` and `rm -r` don't follow them, the Files app's copy,
 *     move and delete don't either (files --selftest-links), and the
 *     shell's `ln` and `readlink`.
 *
 * The tests run as root (a kernel thread); the parts that act as someone
 * else switch with cred_set_current() in a helper (AS), as perm_test.c.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "security/security.h"
#include "shell/files.h"
#include "shell/recover_cmds.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define T "/tmp/ktln"

/* Run `part` with the credentials `as`. */
#define AS(as, part) do {                                                    \
        struct cred as_old_ = cred_set_current(as);                          \
        part(ktest_ctx);                                                     \
        cred_set_current(as_old_);                                           \
    } while (0)

/* Someone who is neither root nor `user`. */
#define CRED_OTHER ((struct cred){ 1234, 1234, 0 })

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

/* The file's text (up to 63 bytes) into `out`; 0 or an error. */
static int get(const char *path, char out[64])
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_read(f, out, 63);
    vfs_close(f);
    if (n < 0)
        return (int)n;
    out[n] = '\0';
    return 0;
}

static int type_of(const char *path, bool follow)
{
    struct file_info info;
    int err = follow ? vfs_stat(path, &info) : vfs_lstat(path, &info);
    return err < 0 ? err : (int)info.type;
}

static int try_open(const char *path, unsigned flags)
{
    struct vfs_file *f;
    int err = vfs_open(path, flags, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

/* ------------------------------------------------------------ resolving -- */

KTEST(links_resolve_relative_and_absolute_targets)
{
    char text[64], real[FILE_PATH_MAX], target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/d"), 0);
    KCHECK_EQ(put(T "/a", "A"), 0);
    KCHECK_EQ(vfs_symlink("a", T "/rel"), 0);
    KCHECK_EQ(vfs_symlink(T "/a", T "/abs"), 0);
    KCHECK_EQ(vfs_symlink("../a", T "/d/up"), 0);       /* from the link's folder */
    KCHECK_EQ(vfs_symlink("d", T "/dl"), 0);            /* a folder */
    KCHECK_EQ(vfs_symlink("dl/up", T "/chain"), 0);     /* through a link */

    KCHECK_EQ(get(T "/rel", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(get(T "/abs", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(get(T "/d/up", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(get(T "/chain", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(vfs_realpath(T "/chain", true, real), 0);
    KCHECK_STR_EQ(real, T "/a");
    KCHECK_EQ(vfs_realpath(T "/chain", false, real), 0);
    KCHECK_STR_EQ(real, T "/chain");
    KCHECK_EQ(vfs_realpath(T "/dl/up", false, real), 0);   /* the folder part followed */
    KCHECK_STR_EQ(real, T "/d/up");
    KCHECK_EQ(vfs_realpath(T "/missing/x", true, real), 0); /* need not exist */
    KCHECK_STR_EQ(real, T "/missing/x");

    /* Through a link to a folder: create, list, stat. */
    KCHECK_EQ(put(T "/dl/new", "N"), 0);
    KCHECK_EQ(get(T "/d/new", text), 0);
    KCHECK_STR_EQ(text, "N");
    KCHECK_EQ(type_of(T "/dl", true), FILE_TYPE_DIR);
    KCHECK_EQ(type_of(T "/dl", false), FILE_TYPE_LINK);
    KCHECK_EQ(try_open(T "/dl", FILE_READ | FILE_DIRECTORY), 0);

    /* What a link says, and how it is described. */
    KCHECK_EQ(vfs_readlink(T "/d/up", target), 4);
    KCHECK_STR_EQ(target, "../a");
    KCHECK_EQ(vfs_readlink(T "/a", target), -EINVAL);
    KCHECK_EQ(vfs_readlink(T "/nothing", target), -ENOENT);
    struct file_info info;
    KCHECK_EQ(vfs_lstat(T "/abs", &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    KCHECK_EQ(info.mode, 0777);
    KCHECK_EQ(info.size, strlen(T "/a"));
    KCHECK_EQ(info.links, 1);

    /* A link to nothing: stat says so; creating through it makes the
     * target (as on Unix) - but only a new file, never with EXCLUSIVE. */
    KCHECK_EQ(vfs_symlink("later", T "/dangling"), 0);
    KCHECK_EQ(type_of(T "/dangling", true), -ENOENT);
    KCHECK_EQ(try_open(T "/dangling", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE), -EEXIST);
    KCHECK_EQ(put(T "/dangling", "L"), 0);
    KCHECK_EQ(get(T "/later", text), 0);
    KCHECK_STR_EQ(text, "L");

    static const char *const names[] = { "/dangling", "/later", "/chain", "/dl", "/d/up",
                                         "/d/new", "/abs", "/rel", "/a" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, T "%s", names[i]);
        KCHECK_EQ(vfs_unlink(path), 0);
    }
    KCHECK_EQ(vfs_rmdir(T "/d"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

KTEST(links_resolve_across_mount_points)
{
    char text[64], real[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(put(T "/a", "A"), 0);
    /* From /tmp into /bin (another file system, read-only). */
    KCHECK_EQ(vfs_symlink("/bin", T "/bin"), 0);
    KCHECK_EQ(type_of(T "/bin/hello", true), FILE_TYPE_FILE);
    KCHECK_EQ(vfs_realpath(T "/bin/hello", true, real), 0);
    KCHECK_STR_EQ(real, "/bin/hello");
    /* From / (the root RAM file system) into /tmp, relative. */
    KCHECK_EQ(vfs_symlink("tmp/ktln", "/ktln-root"), 0);
    KCHECK_EQ(get("/ktln-root/a", text), 0);
    KCHECK_STR_EQ(text, "A");
    /* Back out of a mounted file system with "..": the text decides. */
    KCHECK_EQ(vfs_symlink("../../ktln-root/a", T "/back"), 0);
    KCHECK_EQ(get(T "/back", text), 0);
    KCHECK_STR_EQ(text, "A");

    /* Mounting through a link mounts on the folder it names. */
    KCHECK_EQ(vfs_mkdir(T "/m"), 0);
    KCHECK_EQ(vfs_symlink("m", T "/ml"), 0);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    KCHECK_EQ(vfs_mount(T "/ml", fs), 0);
    KCHECK(vfs_mounted_at(T "/m") == fs);
    KCHECK_EQ(put(T "/ml/inside", "I"), 0);
    KCHECK_EQ(get(T "/m/inside", text), 0);
    KCHECK_STR_EQ(text, "I");
    /* A link inside the mounted one pointing out of it. */
    KCHECK_EQ(vfs_symlink("../a", T "/m/out"), 0);
    KCHECK_EQ(get(T "/m/out", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(vfs_unlink(T "/m/out"), 0);
    KCHECK_EQ(vfs_unlink(T "/m/inside"), 0);
    KCHECK_EQ(vfs_unmount(T "/ml"), 0);

    KCHECK_EQ(vfs_unlink(T "/ml"), 0);
    KCHECK_EQ(vfs_rmdir(T "/m"), 0);
    KCHECK_EQ(vfs_unlink(T "/back"), 0);
    KCHECK_EQ(vfs_unlink("/ktln-root"), 0);
    KCHECK_EQ(vfs_unlink(T "/bin"), 0);
    KCHECK_EQ(vfs_unlink(T "/a"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

KTEST(links_in_a_loop_give_eloop)
{
    char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(put(T "/f", "F"), 0);
    KCHECK_EQ(vfs_symlink("self", T "/self"), 0);
    KCHECK_EQ(vfs_symlink("pong", T "/ping"), 0);
    KCHECK_EQ(vfs_symlink("ping", T "/pong"), 0);
    KCHECK_EQ(vfs_symlink(".", T "/here"), 0);          /* a folder loop: fine */
    KCHECK_EQ(type_of(T "/self", true), -ELOOP);
    KCHECK_EQ(type_of(T "/ping", true), -ELOOP);
    KCHECK_EQ(try_open(T "/pong", FILE_READ), -ELOOP);
    KCHECK_EQ(type_of(T "/ping/x", false), -ELOOP);      /* in the middle too */
    KCHECK_EQ(type_of(T "/self", false), FILE_TYPE_LINK);
    KCHECK_EQ(type_of(T "/here/here/here/f", true), FILE_TYPE_FILE);

    /* LINK_FOLLOW_MAX links in a row are followed; one more is a loop. */
    KCHECK_EQ(vfs_symlink("f", T "/c0"), 0);
    for (int i = 1; i <= LINK_FOLLOW_MAX; i++) {
        ksnprintf(path, sizeof path, T "/c%d", i);
        ksnprintf(target, sizeof target, "c%d", i - 1);
        KCHECK_EQ(vfs_symlink(target, path), 0);
    }
    ksnprintf(path, sizeof path, T "/c%d", LINK_FOLLOW_MAX - 1);
    KCHECK_EQ(type_of(path, true), FILE_TYPE_FILE);
    ksnprintf(path, sizeof path, T "/c%d", LINK_FOLLOW_MAX);
    KCHECK_EQ(type_of(path, true), -ELOOP);
    for (int i = 0; i <= LINK_FOLLOW_MAX; i++) {
        ksnprintf(path, sizeof path, T "/c%d", i);
        KCHECK_EQ(vfs_unlink(path), 0);
    }
    KCHECK_EQ(vfs_unlink(T "/here"), 0);
    KCHECK_EQ(vfs_unlink(T "/pong"), 0);
    KCHECK_EQ(vfs_unlink(T "/ping"), 0);
    KCHECK_EQ(vfs_unlink(T "/self"), 0);
    KCHECK_EQ(vfs_unlink(T "/f"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

KTEST(links_nofollow_unlink_and_rename_act_on_the_link)
{
    char text[64];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/d"), 0);
    KCHECK_EQ(put(T "/f", "F"), 0);
    KCHECK_EQ(vfs_symlink("f", T "/l"), 0);
    KCHECK_EQ(vfs_symlink("d", T "/dl"), 0);
    KCHECK_EQ(try_open(T "/l", FILE_READ | FILE_NOFOLLOW), -ELOOP);
    KCHECK_EQ(try_open(T "/l", FILE_READ), 0);
    KCHECK_EQ(try_open(T "/dl/../f", FILE_READ | FILE_NOFOLLOW), 0);    /* ".." on the text */

    /* chmod follows the link; the link itself stays 0777. */
    KCHECK_EQ(vfs_chmod(T "/l", 0600), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(T "/f", &info), 0);
    KCHECK_EQ(info.mode, 0600);
    KCHECK_EQ(vfs_lstat(T "/l", &info), 0);
    KCHECK_EQ(info.mode, 0777);
    KCHECK_EQ(vfs_chown(T "/l", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_stat(T "/f", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(vfs_lstat(T "/l", &info), 0);
    KCHECK_EQ(info.uid, UID_ROOT);

    /* mkdir and symlink on a link's name: taken. rmdir: not a folder. */
    KCHECK_EQ(vfs_mkdir(T "/l"), -EEXIST);
    KCHECK_EQ(vfs_symlink("x", T "/l"), -EEXIST);
    KCHECK_EQ(vfs_rmdir(T "/dl"), -ENOTDIR);
    KCHECK_EQ(type_of(T "/d", false), FILE_TYPE_DIR);

    /* rename moves the link (now pointing at "f" in its new folder). */
    KCHECK_EQ(vfs_rename(T "/l", T "/d/l"), 0);
    KCHECK_EQ(type_of(T "/d/l", false), FILE_TYPE_LINK);
    KCHECK_EQ(type_of(T "/d/l", true), -ENOENT);
    KCHECK_EQ(type_of(T "/f", true), FILE_TYPE_FILE);
    KCHECK_EQ(vfs_rename(T "/d/l", T "/l"), 0);
    /* Deleting the link leaves what it pointed to. */
    KCHECK_EQ(vfs_unlink(T "/l"), 0);
    KCHECK_EQ(get(T "/f", text), 0);
    KCHECK_STR_EQ(text, "F");
    KCHECK_EQ(vfs_unlink(T "/dl"), 0);
    KCHECK_EQ(type_of(T "/d", true), FILE_TYPE_DIR);
    KCHECK_EQ(vfs_rmdir(T "/d"), 0);
    KCHECK_EQ(vfs_unlink(T "/f"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

/* ---------------------------------------------------------- hard links -- */

KTEST(hard_links_are_one_file_under_two_names)
{
    char text[64];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/d"), 0);
    KCHECK_EQ(put(T "/a", "one"), 0);
    KCHECK_EQ(vfs_link(T "/a", T "/d/b"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(T "/a", &info), 0);
    KCHECK_EQ(info.links, 2);
    KCHECK_EQ(put(T "/d/b", "two"), 0);
    KCHECK_EQ(get(T "/a", text), 0);
    KCHECK_STR_EQ(text, "two");
    KCHECK_EQ(vfs_link(T "/a", T "/d/b"), -EEXIST);

    /* One node: the VFS tells files apart by it. */
    struct vfs_file *fa, *fb;
    KCHECK_EQ(vfs_open(T "/a", FILE_READ, &fa), 0);
    KCHECK_EQ(vfs_open(T "/d/b", FILE_READ, &fb), 0);
    KCHECK(fa->node == fb->node);
    /* Open through one name: neither name may be deleted or renamed. */
    vfs_close(fb);
    KCHECK_EQ(vfs_unlink(T "/d/b"), -EBUSY);
    KCHECK_EQ(vfs_rename(T "/d/b", T "/d/c"), -EBUSY);
    /* A running program's file (K90): not writable through either name. */
    KCHECK_EQ(vfs_deny_write(fa), 0);
    KCHECK_EQ(try_open(T "/d/b", FILE_WRITE), -ETXTBSY);
    KCHECK_EQ(try_open(T "/a", FILE_WRITE), -ETXTBSY);
    vfs_allow_write(fa);
    vfs_close(fa);
    /* And the other way: open for writing through one, no deny. */
    struct vfs_file *w;
    KCHECK_EQ(vfs_open(T "/d/b", FILE_WRITE, &w), 0);
    KCHECK_EQ(vfs_open(T "/a", FILE_READ, &fa), 0);
    KCHECK_EQ(vfs_deny_write(fa), -ETXTBSY);
    vfs_close(fa);
    vfs_close(w);

    /* The last name keeps the data. */
    KCHECK_EQ(vfs_unlink(T "/a"), 0);
    KCHECK_EQ(vfs_stat(T "/d/b", &info), 0);
    KCHECK_EQ(info.links, 1);
    KCHECK_EQ(get(T "/d/b", text), 0);
    KCHECK_STR_EQ(text, "two");
    /* Through a symbolic link: the file it names gets the new name. */
    KCHECK_EQ(vfs_symlink("d/b", T "/s"), 0);
    KCHECK_EQ(vfs_link(T "/s", T "/c"), 0);
    KCHECK_EQ(type_of(T "/c", false), FILE_TYPE_FILE);
    KCHECK_EQ(vfs_stat(T "/d/b", &info), 0);
    KCHECK_EQ(info.links, 2);
    KCHECK_EQ(vfs_unlink(T "/s"), 0);
    KCHECK_EQ(vfs_unlink(T "/c"), 0);
    KCHECK_EQ(vfs_unlink(T "/d/b"), 0);
    KCHECK_EQ(vfs_rmdir(T "/d"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

KTEST(hard_links_refuse_folders_other_volumes_and_fat)
{
    char target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/d"), 0);
    KCHECK_EQ(put(T "/f", "F"), 0);
    KCHECK_EQ(vfs_link(T "/d", T "/d2"), -EPERM);           /* a folder */
    KCHECK_EQ(vfs_link("/tmp", T "/t2"), -EPERM);           /* a volume's root */
    KCHECK_EQ(vfs_link(T "/f", "/ktln-other"), -EXDEV);     /* / is another volume */
    KCHECK_EQ(vfs_link("/bin/hello", T "/h"), -EXDEV);
    KCHECK_EQ(vfs_link("/bin/hello", "/bin/h2"), -EROFS);
    KCHECK_EQ(vfs_symlink("x", "/bin/l"), -EROFS);

    /* FAT32 has no links at all: -EPERM, and nothing is made. */
    struct block_device *disk = ramdisk_create("ktlnfat", 40u * 2048);
    KCHECK(disk != NULL);
    if (disk != NULL) {
        KCHECK_EQ(block_register(disk), 0);
        KCHECK_EQ(fat_format(disk, "KTLN"), 0);
        KCHECK_EQ(vfs_mkdir(T "/fat"), 0);
        KCHECK_EQ(storage_mount(disk, T "/fat", NULL), 0);
        KCHECK_EQ(put(T "/fat/f.txt", "F"), 0);
        KCHECK_EQ(vfs_symlink("f.txt", T "/fat/l"), -EPERM);
        KCHECK_EQ(vfs_link(T "/fat/f.txt", T "/fat/g.txt"), -EPERM);
        KCHECK_EQ(type_of(T "/fat/l", false), -ENOENT);
        KCHECK_EQ(type_of(T "/fat/g.txt", false), -ENOENT);
        KCHECK_EQ(vfs_readlink(T "/fat/f.txt", target), -EINVAL);
        KCHECK_EQ(vfs_readlink(T "/fat/none", target), -ENOENT);
        struct file_info info;
        KCHECK_EQ(vfs_stat(T "/fat/f.txt", &info), 0);
        KCHECK_EQ(info.links, 1);
        /* A link elsewhere may point onto FAT all the same. */
        KCHECK_EQ(vfs_symlink("fat/f.txt", T "/tofat"), 0);
        KCHECK_EQ(type_of(T "/tofat", true), FILE_TYPE_FILE);
        KCHECK_EQ(vfs_unlink(T "/tofat"), 0);
        KCHECK_EQ(vfs_unlink(T "/fat/f.txt"), 0);
        KCHECK_EQ(storage_unmount(T "/fat"), 0);
        KCHECK_EQ(vfs_rmdir(T "/fat"), 0);
        block_unregister(disk);
        ramdisk_destroy(disk);
    }
    KCHECK_EQ(vfs_unlink(T "/f"), 0);
    KCHECK_EQ(vfs_rmdir(T "/d"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

/* ------------------------------------------------------------ security -- */

static void user_makes_links(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(vfs_symlink("/tmp/ktln-secret", "/tmp/ktln-users-link"), 0);
    KCHECK_EQ(type_of("/tmp/ktln-users-link", true), FILE_TYPE_FILE);  /* its own: fine */
    KCHECK_EQ(type_of("/tmp/ktln-roots-link", true), FILE_TYPE_FILE);  /* the folder owner's */
}

static void other_follows(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(type_of("/tmp/ktln-users-link", true), -EACCES);
    KCHECK_EQ(type_of("/tmp/ktln-users-link", false), FILE_TYPE_LINK); /* looking is fine */
    KCHECK_EQ(type_of("/tmp/ktln-roots-link", true), FILE_TYPE_FILE);
}

static void user_link_in_own_folder(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(vfs_symlink("/tmp/ktln-secret", T "/l"), 0);
}

static void other_deletes_users_link(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(vfs_unlink("/tmp/ktln-users-link"), -EACCES);
}

KTEST(links_protected_symlinks_in_sticky_folders)
{
    /* /tmp: sticky, everyone may write, root's. */
    struct file_info tmp;
    KCHECK_EQ(vfs_stat("/tmp", &tmp), 0);
    KCHECK_EQ(tmp.mode & (FILE_MODE_STICKY | FILE_MODE_OTHER_W), FILE_MODE_STICKY | 0002);
    KCHECK_EQ(put("/tmp/ktln-secret", "S"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktln-secret", 0644), 0);
    KCHECK_EQ(vfs_symlink("/tmp/ktln-secret", "/tmp/ktln-roots-link"), 0);
    AS(CRED_USER, user_makes_links);
    /* Root does not follow `user`'s link in /tmp: the name could have
     * been planted for it. Writing through it is refused too. */
    KCHECK_EQ(type_of("/tmp/ktln-users-link", true), -EACCES);
    KCHECK_EQ(try_open("/tmp/ktln-users-link", FILE_WRITE | FILE_TRUNCATE), -EACCES);
    KCHECK_EQ(vfs_chmod("/tmp/ktln-users-link", 0666), -EACCES);
    KCHECK_EQ(type_of("/tmp/ktln-users-link", false), FILE_TYPE_LINK);
    AS(CRED_OTHER, other_follows);
    /* In a folder that is not sticky and world-writable, links are
     * followed whoever made them. */
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_chown(T, UID_USER, GID_USERS), 0);
    AS(CRED_USER, user_link_in_own_folder);
    KCHECK_EQ(type_of(T "/l", true), FILE_TYPE_FILE);
    /* Deleting someone else's link from /tmp: the sticky rule. */
    AS(CRED_OTHER, other_deletes_users_link);
    KCHECK_EQ(vfs_unlink(T "/l"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-users-link"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-roots-link"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-secret"), 0);
}

static void user_hard_links(struct ktest_context *ktest_ctx)
{
    /* root's file, readable only: not the user's to pin elsewhere. */
    KCHECK_EQ(vfs_link("/tmp/ktln-roots", "/tmp/ktln-pinned"), -EPERM);
    /* Its own file: fine. */
    KCHECK_EQ(put("/tmp/ktln-mine", "M"), 0);
    KCHECK_EQ(vfs_link("/tmp/ktln-mine", "/tmp/ktln-mine2"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-mine2"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-mine"), 0);
}

static void user_hard_links_shared(struct ktest_context *ktest_ctx)
{
    /* One everyone may read and write: as good as its own. */
    KCHECK_EQ(vfs_link("/tmp/ktln-roots", "/tmp/ktln-pinned"), 0);
    /* But the new name is root's file in sticky /tmp, so the sticky
     * rule keeps the user from deleting it again, as on Linux. */
    KCHECK_EQ(vfs_unlink("/tmp/ktln-pinned"), -EACCES);
}

KTEST(links_protected_hardlinks)
{
    KCHECK_EQ(put("/tmp/ktln-roots", "R"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktln-roots", 0644), 0);
    AS(CRED_USER, user_hard_links);
    KCHECK_EQ(vfs_chmod("/tmp/ktln-roots", 0666), 0);
    AS(CRED_USER, user_hard_links_shared);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-pinned"), 0);
    /* Root may. */
    KCHECK_EQ(vfs_chmod("/tmp/ktln-roots", 0600), 0);
    KCHECK_EQ(vfs_link("/tmp/ktln-roots", "/tmp/ktln-pinned"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-pinned"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktln-roots"), 0);
}

static void user_reaches_for_private(struct ktest_context *ktest_ctx)
{
    char text[64], target[FILE_PATH_MAX];
    /* A link of its own into someone else's private folder: no way in. */
    KCHECK_EQ(vfs_symlink("/tmp/ktlnpriv/theirs/f", "/tmp/ktlnpriv/mine/peek"), 0);
    KCHECK_EQ(vfs_symlink("../theirs/f", "/tmp/ktlnpriv/mine/peek2"), 0);
    KCHECK_EQ(get("/tmp/ktlnpriv/mine/peek", text), -ENOENT);
    KCHECK_EQ(get("/tmp/ktlnpriv/mine/peek2", text), -ENOENT);
    KCHECK_EQ(put("/tmp/ktlnpriv/mine/peek", "x"), -ENOENT);
    KCHECK_EQ(vfs_link("/tmp/ktlnpriv/theirs/f", "/tmp/ktlnpriv/mine/pin"), -ENOENT);
    /* Root's link into it, followed by the user: still nothing. */
    KCHECK_EQ(get("/tmp/ktlnpriv/mine/roots", text), -ENOENT);
    /* A link inside a closed folder can't even be read or followed. */
    KCHECK_EQ(vfs_readlink("/tmp/ktlnclosed/l", target), -EACCES);
    KCHECK_EQ(get("/tmp/ktlnclosed/l", text), -EACCES);
    /* Root's link in /tmp pointing into the closed folder: the folder's
     * rights still count. */
    KCHECK_EQ(get("/tmp/ktlnto-closed", text), -EACCES);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnpriv/mine/peek"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnpriv/mine/peek2"), 0);
}

KTEST(links_cannot_reach_private_or_closed_folders)
{
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    ramfs_make_private(fs);
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnpriv"), 0);
    KCHECK_EQ(vfs_mount("/tmp/ktlnpriv", fs), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnpriv/mine"), 0);
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnpriv/theirs"), 0);
    KCHECK_EQ(put("/tmp/ktlnpriv/theirs/f", "theirs"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktlnpriv/theirs", 0777), 0);     /* even wide open */
    KCHECK_EQ(vfs_chmod("/tmp/ktlnpriv/theirs/f", 0666), 0);
    KCHECK_EQ(vfs_chown("/tmp/ktlnpriv/mine", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_symlink("../theirs/f", "/tmp/ktlnpriv/mine/roots"), 0);
    /* A closed folder (0700) of root's, with a link and a file in it. */
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnclosed"), 0);
    KCHECK_EQ(put("/tmp/ktlnclosed/f", "closed"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktlnclosed/f", 0666), 0);
    KCHECK_EQ(vfs_symlink("/tmp/ktlnpriv/mine", "/tmp/ktlnclosed/l"), 0);
    KCHECK_EQ(vfs_chmod("/tmp/ktlnclosed", 0700), 0);
    KCHECK_EQ(vfs_symlink("/tmp/ktlnclosed/f", "/tmp/ktlnto-closed"), 0);

    AS(CRED_USER, user_reaches_for_private);

    KCHECK_EQ(vfs_unlink("/tmp/ktlnto-closed"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnclosed/l"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnclosed/f"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnclosed"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnpriv/mine/roots"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnpriv/theirs/f"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnpriv/theirs"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnpriv/mine"), 0);
    KCHECK_EQ(vfs_unmount("/tmp/ktlnpriv"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnpriv"), 0);
}

#define STORE "/tmp/ktlnstore"

KTEST(links_cannot_get_into_the_security_store)
{
    struct filesystem *saved_fs;
    char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(vfs_mkdir(STORE), 0);
    KCHECK_EQ(vfs_mount(STORE, fs), 0);
    KCHECK_EQ(vfs_mkdir(STORE "/Kovalen"), 0);
    KCHECK_EQ(vfs_mkdir(STORE "/Kovalen/System"), 0);
    KCHECK_EQ(vfs_mkdir(STORE "/Kovalen/Home"), 0);
    KCHECK_EQ(vfs_chmod(STORE "/Kovalen/System", 0700), 0);
    KCHECK_EQ(put(STORE "/Kovalen/System/ktfile", "store"), 0);
    security_store_attach(fs, STORE, "Kovalen/System");

    /* A second name outside the store would let its file be changed
     * there: refused, root included. */
    KCHECK_EQ(vfs_link(STORE "/Kovalen/System/ktfile", STORE "/Kovalen/Home/pin"), -EPERM);
    KCHECK_EQ(type_of(STORE "/Kovalen/Home/pin", false), -ENOENT);
    /* A link into the store may exist - writing through it is refused,
     * as writing the store is. */
    KCHECK_EQ(vfs_symlink("../System/ktfile", STORE "/Kovalen/Home/sl"), 0);
    KCHECK_EQ(try_open(STORE "/Kovalen/Home/sl", FILE_WRITE | FILE_TRUNCATE), -EPERM);
    KCHECK_EQ(vfs_chmod(STORE "/Kovalen/Home/sl", 0777), -EPERM);
    /* And no link inside it. */
    KCHECK_EQ(vfs_symlink("x", STORE "/Kovalen/System/l"), -EPERM);
    KCHECK_EQ(vfs_unlink(STORE "/Kovalen/Home/sl"), 0);

    security_store_detach();
    vfs_unlink(STORE "/Kovalen/System/" SECURITY_STORE_MARKER);
    KCHECK_EQ(vfs_unlink(STORE "/Kovalen/System/ktfile"), 0);
    KCHECK_EQ(vfs_rmdir(STORE "/Kovalen/System"), 0);
    KCHECK_EQ(vfs_rmdir(STORE "/Kovalen/Home"), 0);
    KCHECK_EQ(vfs_rmdir(STORE "/Kovalen"), 0);
    KCHECK_EQ(vfs_unmount(STORE), 0);
    KCHECK_EQ(vfs_rmdir(STORE), 0);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
}

/* -------------------------------------------------- execution control -- */

/* /bin/hello copied to `to`, root's, rwxr-xr-x. */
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
        long n = vfs_write(f, image, size);
        vfs_close(f);
        err = n == (long)size ? 0 : -EIO;
    }
    kfree(image);
    return err == 0 ? vfs_chmod(to, 0755) : err;
}

/* Start `path` as root and wait for it; *path_out (FILE_PATH_MAX): what
 * the process is known as. The exit code, or the spawn error. */
static int run_path(const char *path, char *path_out)
{
    struct process *p;
    const char *argv[] = { path };
    struct cred root = CRED_ROOT;
    int err = process_spawn_as(path, argv, 1, NULL, "/", 0, &root, &p);
    if (err < 0)
        return err;
    if (path_out != NULL)
        strlcpy(path_out, p->path, FILE_PATH_MAX);
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(20000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    return code;
}

KTEST(links_execution_control_judges_the_real_path)
{
    exec_policy_test_open(false);
    size_t places_before = exec_policy_places(NULL, 0);
    char known[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnx"), 0);          /* allowed */
    KCHECK_EQ(vfs_mkdir("/tmp/ktlnx2"), 0);         /* allowed, through a link */
    KCHECK_EQ(vfs_mkdir("/tmp/ktlno"), 0);          /* not allowed */
    KCHECK_EQ(copy_hello("/tmp/ktlnx/hello"), 0);
    KCHECK_EQ(copy_hello("/tmp/ktlnx2/hello"), 0);
    KCHECK_EQ(copy_hello("/tmp/ktlno/hello"), 0);
    KCHECK_EQ(exec_policy_allow("/tmp/ktlnx", 0), 0);

    /* 1. A link INSIDE an allowed place pointing at a program elsewhere:
     *    judged where the program really is - refused. */
    KCHECK_EQ(vfs_symlink("/tmp/ktlno/hello", "/tmp/ktlnx/evil"), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktlnx/evil"), -EUNTRUSTED);
    KCHECK_EQ(run_path("/tmp/ktlnx/evil", NULL), -EUNTRUSTED);
    KCHECK_EQ(vfs_symlink("../ktlno", "/tmp/ktlnx/sub"), 0);          /* a folder too */
    KCHECK_EQ(exec_policy_check("/tmp/ktlnx/sub/hello"), -EUNTRUSTED);
    KCHECK_EQ(run_path("/tmp/ktlnx/sub/hello", NULL), -EUNTRUSTED);
    KCHECK_EQ(exec_policy_check("/tmp/ktlnx/hello"), 0);

    /* 2. A link ELSEWHERE pointing at an allowed program: that program,
     *    judged (and known) where it is - the link's place lends it
     *    nothing, and a link can't pass for /bin. */
    KCHECK_EQ(vfs_symlink("/tmp/ktlnx/hello", "/tmp/ktlno/good"), 0);
    KCHECK_EQ(exec_policy_check("/tmp/ktlno/good"), 0);
    KCHECK_EQ(run_path("/tmp/ktlno/good", known), 0);
    KCHECK_STR_EQ(known, "/tmp/ktlnx/hello");
    KCHECK_EQ(vfs_symlink("/bin/hello", "/tmp/ktlno/bin-hello"), 0);
    KCHECK_EQ(run_path("/tmp/ktlno/bin-hello", known), 0);
    KCHECK_STR_EQ(known, "/bin/hello");

    /* 3. A place allowed through a link is kept by its real path: moving
     *    the link later moves nothing. */
    KCHECK_EQ(vfs_symlink("ktlnx2", "/tmp/ktlnvia"), 0);
    KCHECK_EQ(exec_policy_allow("/tmp/ktlnvia", 0), 0);
    static struct security_place places[SECURITY_PLACES_MAX];
    size_t n = exec_policy_places(places, SECURITY_PLACES_MAX);
    bool real_kept = false, link_kept = false;
    for (size_t i = 0; i < n && i < SECURITY_PLACES_MAX; i++) {
        real_kept |= strcmp(places[i].path, "/tmp/ktlnx2") == 0;
        link_kept |= strcmp(places[i].path, "/tmp/ktlnvia") == 0;
    }
    KCHECK(real_kept && !link_kept);
    KCHECK_EQ(exec_policy_check("/tmp/ktlnvia/hello"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnvia"), 0);
    KCHECK_EQ(vfs_symlink("ktlno", "/tmp/ktlnvia"), 0);              /* re-pointed */
    KCHECK_EQ(exec_policy_check("/tmp/ktlnvia/hello"), -EUNTRUSTED);
    KCHECK_EQ(exec_policy_check("/tmp/ktlnx2/hello"), 0);
    KCHECK_EQ(exec_policy_disallow("/tmp/ktlnx2"), 0);
    KCHECK_EQ(exec_policy_disallow("/tmp/ktlnx"), 0);
    KCHECK_EQ(exec_policy_places(NULL, 0), places_before);

    KCHECK_EQ(vfs_unlink("/tmp/ktlnvia"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlno/bin-hello"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlno/good"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnx/sub"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnx/evil"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnx/hello"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlnx2/hello"), 0);
    KCHECK_EQ(vfs_unlink("/tmp/ktlno/hello"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnx"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlnx2"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/ktlno"), 0);
}

/* ------------------------------------------------- the tools that walk -- */

#define FATDST "/ktlnfat"

static struct block_device *fat_disk(const char *name)
{
    struct block_device *dev = ramdisk_create(name, 40u * 2048);
    if (dev == NULL)
        return NULL;
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    char where[FILE_PATH_MAX];
    if (fat_format(dev, "KTLN") < 0 || storage_mount_named_at(name, FATDST, where) < 0) {
        block_unregister(dev);
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_fat_disk(struct block_device *disk)
{
    storage_lock();
    char path[FILE_PATH_MAX];
    if (storage_mount_point(disk, path) == 0)
        storage_unmount_locked(path);
    storage_unlock();
    block_unregister(disk);
    ramdisk_destroy(disk);
}

static bool file_says(const char *path, const char *part)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 64 * 1024, &data, &size) < 0)
        return false;
    bool found = false;
    size_t n = strlen(part);
    for (size_t i = 0; i + n <= size && !found; i++)
        found = memcmp((char *)data + i, part, n) == 0;
    kfree(data);
    return found;
}

KTEST(links_recover_du_and_rm_never_follow_them)
{
    char text[64], target[FILE_PATH_MAX];
    struct block_device *disk = fat_disk("ktlnrec");
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    /* A tree with a link to the folder above it and one to a folder
     * outside it: following either would copy (or delete) far too much. */
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/src"), 0);
    KCHECK_EQ(vfs_mkdir(T "/src/in"), 0);
    KCHECK_EQ(vfs_mkdir(T "/outside"), 0);
    KCHECK_EQ(vfs_mkdir(T "/copy"), 0);
    KCHECK_EQ(put(T "/src/in/f.txt", "F"), 0);
    KCHECK_EQ(put(T "/outside/keep.txt", "K"), 0);
    KCHECK_EQ(vfs_symlink("..", T "/src/in/up"), 0);
    KCHECK_EQ(vfs_symlink("../outside", T "/src/out"), 0);

    /* Onto FAT: the files, and the links in the report. */
    cmd_recover(T "/src " FATDST);
    KCHECK_EQ(get(FATDST "/src/in/f.txt", text), 0);
    KCHECK_STR_EQ(text, "F");
    KCHECK_EQ(type_of(FATDST "/src/in/up", false), -ENOENT);
    KCHECK_EQ(type_of(FATDST "/src/out", false), -ENOENT);
    KCHECK(file_says(FATDST "/recover-report.txt", T "/src/in/up"));
    KCHECK(file_says(FATDST "/recover-report.txt", "can't hold links"));
    /* Onto a file system that holds links: the same links. */
    cmd_recover(T "/src " T "/copy");
    KCHECK_EQ(vfs_readlink(T "/copy/src/in/up", target), 2);
    KCHECK_STR_EQ(target, "..");
    KCHECK_EQ(get(T "/copy/src/in/f.txt", text), 0);

    cmd_du(T "/src");                     /* ends: it doesn't follow "up" */

    /* rm on a link to a folder deletes the link; rm -r deletes the links
     * in a tree, never what they point to. */
    KCHECK_EQ(vfs_symlink("outside", T "/tooutside"), 0);
    cmd_rm(T "/tooutside");
    KCHECK_EQ(type_of(T "/tooutside", false), -ENOENT);
    KCHECK_EQ(vfs_symlink("outside", T "/tooutside"), 0);
    cmd_rm("-r " T "/tooutside");
    KCHECK_EQ(type_of(T "/tooutside", false), -ENOENT);
    cmd_rm("-r " T "/copy/src");
    cmd_rm("-r " T "/src");
    KCHECK_EQ(type_of(T "/src", false), -ENOENT);
    KCHECK_EQ(get(T "/outside/keep.txt", text), 0);
    KCHECK_STR_EQ(text, "K");

    cmd_rm("-r " FATDST "/src");
    vfs_unlink(FATDST "/recover-report.txt");
    drop_fat_disk(disk);
    KCHECK_EQ(vfs_unlink(T "/outside/keep.txt"), 0);
    KCHECK_EQ(vfs_rmdir(T "/outside"), 0);
    KCHECK_EQ(vfs_rmdir(T "/copy"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

KTEST(links_shell_ln_and_readlink)
{
    char text[64], target[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(T), 0);
    KCHECK_EQ(vfs_mkdir(T "/d"), 0);
    KCHECK_EQ(put(T "/a.txt", "A"), 0);
    cmd_ln(T "/a.txt " T "/hard.txt");
    cmd_ln("-s a.txt " T "/soft");
    cmd_ln("-s ../a.txt " T "/d");                  /* into a folder: d/a.txt */
    cmd_ln(T "/d " T "/dhard");                     /* a folder: refused */
    cmd_ln("-s");                                   /* usage */
    struct file_info info;
    KCHECK_EQ(vfs_stat(T "/hard.txt", &info), 0);
    KCHECK_EQ(info.links, 2);
    KCHECK_EQ(vfs_readlink(T "/soft", target), 5);
    KCHECK_STR_EQ(target, "a.txt");
    KCHECK_EQ(get(T "/d/a.txt", text), 0);
    KCHECK_STR_EQ(text, "A");
    KCHECK_EQ(type_of(T "/dhard", false), -ENOENT);
    cmd_readlink(T "/soft " T "/a.txt " T "/none");
    cmd_ls("-l " T);
    cmd_ls(T "/soft");
    KCHECK_EQ(vfs_unlink(T "/d/a.txt"), 0);
    KCHECK_EQ(vfs_unlink(T "/soft"), 0);
    KCHECK_EQ(vfs_unlink(T "/hard.txt"), 0);
    KCHECK_EQ(vfs_unlink(T "/a.txt"), 0);
    KCHECK_EQ(vfs_rmdir(T "/d"), 0);
    KCHECK_EQ(vfs_rmdir(T), 0);
}

/* The Files app's copy, move and delete with links in the tree, onto a
 * FAT volume (user/programs/files/selftest.c, test_links; its RAM-only
 * half runs in `files --selftest`). */
KTEST(links_files_app_copy_onto_fat_skips_them)
{
    struct block_device *disk = fat_disk("ktlnfiles");
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    struct process *p;
    const char *argv[] = { "files", "--selftest-links", FATDST };
    int code = -1;
    int err = process_spawn("files", argv, 3, NULL, &p);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
    }
    drop_fat_disk(disk);
    KCHECK_EQ(code, 0);
}
