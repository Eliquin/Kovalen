/*
 * beneath_test.c - confined lookups (vfs_open_beneath, vfs_stat_beneath;
 * fs/vfs.c, "confined lookups"): a path relative to an open folder that
 * must stay beneath it - the VFS part of giving an agent one folder
 * (docs/AI.md, FR-05 and FR-10).
 *
 * What is checked:
 *   - what is allowed: names, ".", "..", links and link chains that stay
 *     inside, a link to a folder inside, creating a file, through a
 *     dangling link too;
 *   - every way out, refused with -EXDEV and leaving no trace: "..",
 *     "../..", "a/../../x", absolute paths, a link to "/", an absolute
 *     link (even to a file inside), a relative link out, a chain whose
 *     last link leads out, a mount point (as the target, on the way, and
 *     through a link); and -ELOOP for a link loop;
 *   - races, made to happen at the worst moment with the test hook
 *     (vfs_beneath_set_test_hook): a folder on the path renamed out of the
 *     base, a folder swapped for a link out, the base itself renamed away
 *     and something else put in its place, a file system mounted on the
 *     path - none lets the lookup reach outside;
 *   - the same race for real, on every CPU: one thread swaps a folder for
 *     a link out of the base over and over while another opens through
 *     it; every open that succeeds reads the file inside, never the one
 *     outside;
 *   - the permission checks still apply (a closed folder inside).
 *
 * Each test mounts a ramfs of its own (/tmp/ktbn): the base is its
 * folder "box", next to the file "outside" that must never be reached.
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define V   "/tmp/ktbn"
#define BOX V "/box"

static int put(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

/* The volume with its tree; the base opened in *base. */
static int setup(struct vfs_file **base)
{
    int err = vfs_mkdir(V);
    struct filesystem *fs = err == 0 ? ramfs_create(UID_ROOT, GID_ROOT, 0755) : NULL;
    if (err == 0 && fs == NULL)
        err = -ENOMEM;
    if (err == 0 && (err = vfs_mount(V, fs)) < 0) {
        fs->ops->unmount(fs);
        kfree(fs);
    }
    /* Open folders may be renamed here (as on ext4 and Unix): the race
     * tests rename the base itself while it is open. */
    if (err == 0)
        ramfs_unlink_open(fs);
    static const char *const dirs[] = { BOX, BOX "/sub", BOX "/mnt", V "/decoy" };
    for (size_t i = 0; err == 0 && i < sizeof dirs / sizeof dirs[0]; i++)
        err = vfs_mkdir(dirs[i]);
    if (err == 0)
        err = put(V "/outside", "secret");
    if (err == 0)
        err = put(V "/decoy/deep", "DECOY");
    if (err == 0)
        err = put(BOX "/file", "inside");
    if (err == 0)
        err = put(BOX "/sub/deep", "deep");
    static const char *const links[][2] = {
        { "..", BOX "/up" },                    /* out: the volume       */
        { "../outside", BOX "/up2" },           /* out: a file           */
        { "sub/deep", BOX "/in" },              /* inside                */
        { "sub", BOX "/insub" },                /* a folder inside       */
        { "../file", BOX "/sub/back" },         /* up, but still inside  */
        { "../../outside", BOX "/sub/escape" }, /* out, from deeper      */
        { "/", BOX "/root" },                   /* absolute: out         */
        { BOX "/file", BOX "/abs_in" },         /* absolute, even inside */
        { "chain2", BOX "/chain1" },
        { "chain3", BOX "/chain2" },
        { "file", BOX "/chain3" },
        { "chainout2", BOX "/chainout1" },
        { "../outside", BOX "/chainout2" },
        { "loop", BOX "/loop" },
        { "mnt", BOX "/tomnt" },
        { "newfile", BOX "/dangling" },
    };
    for (size_t i = 0; err == 0 && i < sizeof links / sizeof links[0]; i++)
        err = vfs_symlink(links[i][0], links[i][1]);
    /* A file system mounted inside the base. */
    struct filesystem *inner = err == 0 ? ramfs_create(UID_ROOT, GID_ROOT, 0755) : NULL;
    if (err == 0 && inner == NULL)
        err = -ENOMEM;
    if (err == 0 && (err = vfs_mount(BOX "/mnt", inner)) < 0) {
        inner->ops->unmount(inner);
        kfree(inner);
    }
    if (err == 0)
        err = put(BOX "/mnt/x", "mounted");
    if (err == 0)
        err = vfs_open(BOX, FILE_READ | FILE_DIRECTORY, base);
    return err;
}

/* Everything under V, then V itself. Nothing may be left for the next
 * test, whatever failed. */
static void remove_tree(const char *path)
{
    struct file_info info;
    if (vfs_lstat(path, &info) < 0)
        return;
    if (info.type != FILE_TYPE_DIR) {
        vfs_unlink(path);
        return;
    }
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return;
    struct file_entry e;
    char child[FILE_PATH_MAX];
    /* Each pass removes what it read; read again from the start until a
     * pass finds nothing left to remove (a few passes at most). */
    for (int pass = 0, again = 1; again && pass < 8; pass++) {
        again = 0;
        vfs_seek(dir, 0, SEEK_SET);
        while (vfs_readdir(dir, &e) == 1) {
            ksnprintf(child, sizeof child, "%s/%s", path, e.name);
            if (vfs_mounted_at(child) != NULL)
                continue;
            remove_tree(child);
            again = 1;
        }
    }
    vfs_close(dir);
    vfs_rmdir(path);
}

static void teardown(struct vfs_file *base)
{
    vfs_beneath_set_test_hook(NULL, NULL);
    if (base != NULL)
        vfs_close(base);
    vfs_unmount(BOX "/mnt");
    remove_tree(BOX);
    vfs_unlink(V "/outside");
    remove_tree(V "/decoy");
    remove_tree(V "/moved");
    remove_tree(V "/box_away");
    vfs_unmount(V);
    vfs_rmdir(V);
}

/* Open `path` beneath `base` and read it: 0 and its text in `out`, or the
 * error. */
static int read_beneath(struct vfs_file *base, const char *path, char *out, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open_beneath(base, path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_read(f, out, size - 1);
    vfs_close(f);
    if (n < 0)
        return (int)n;
    out[n] = '\0';
    return 0;
}

#define READS(path, text) do {                                               \
        char got_[32];                                                       \
        KCHECK_EQ(read_beneath(base, (path), got_, sizeof got_), 0);         \
        KCHECK_EQ(strcmp(got_, (text)), 0);                                  \
    } while (0)

/* Refused both ways, opening and stat. */
#define REFUSED(path, error) do {                                            \
        struct vfs_file *f_;                                                 \
        struct file_info i_;                                                 \
        KCHECK_EQ(vfs_open_beneath(base, (path), FILE_READ, &f_), (error));  \
        KCHECK_EQ(vfs_stat_beneath(base, (path), true, &i_), (error));       \
    } while (0)

KTEST(beneath_allows_what_stays_inside)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    READS("file", "inside");
    READS("./file", "inside");
    READS("sub/../file", "inside");
    READS("sub/./deep", "deep");
    READS("sub//deep", "deep");
    READS("in", "deep");                    /* a link inside */
    READS("insub/deep", "deep");            /* through a link to a folder */
    READS("sub/back", "inside");            /* "../file" from sub */
    READS("chain1", "inside");              /* three links */

    /* The base itself, and a folder, open as folders. */
    struct vfs_file *d;
    KCHECK_EQ(vfs_open_beneath(base, ".", FILE_READ | FILE_DIRECTORY, &d), 0);
    vfs_close(d);
    KCHECK_EQ(vfs_open_beneath(base, "sub/", FILE_READ | FILE_DIRECTORY, &d), 0);
    vfs_close(d);
    KCHECK_EQ(vfs_open_beneath(base, "file", FILE_READ | FILE_DIRECTORY, &d), -ENOTDIR);
    KCHECK_EQ(vfs_open_beneath(base, "nothing", FILE_READ, &d), -ENOENT);
    KCHECK_EQ(vfs_open_beneath(base, "", FILE_READ, &d), -ENOENT);

    /* stat follows a link unless told not to. */
    struct file_info info;
    KCHECK_EQ(vfs_stat_beneath(base, "in", true, &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_FILE);
    KCHECK_EQ(info.size, 4);
    KCHECK_EQ(vfs_stat_beneath(base, "in", false, &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    /* Not following the last part looks at the link itself - also one
     * that leads out, which is only a name inside. */
    KCHECK_EQ(vfs_stat_beneath(base, "root", false, &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    KCHECK_EQ(vfs_open_beneath(base, "in", FILE_READ | FILE_NOFOLLOW, &d), -ELOOP);

    /* The details: the same, with the times to the nanosecond (what a
     * copy compares a file by, and what EXPECT checks). */
    struct file_details details;
    struct file_times set = { .modified = 1700000000, .modified_ns = 123456789,
                              .accessed_ns = FILE_TIME_OMIT };
    KCHECK_EQ(vfs_set_times(BOX "/sub/deep", true, &set), 0);
    KCHECK_EQ(vfs_details_beneath(base, "in", true, &details), 0);
    KCHECK_EQ(details.info.type, FILE_TYPE_FILE);
    KCHECK_EQ(details.info.size, 4);
    KCHECK_EQ(details.times.modified, 1700000000);
    KCHECK_EQ(details.times.modified_ns, 123456789);
    KCHECK_EQ(vfs_details_beneath(base, "in", false, &details), 0);
    KCHECK_EQ(details.info.type, FILE_TYPE_LINK);
    KCHECK_EQ(vfs_details_beneath(base, "../x", false, &details), -EXDEV);
    KCHECK_EQ(vfs_details_beneath(base, "nothing", false, &details), -ENOENT);

    /* Creating: a new name, and through a dangling link (its target). */
    KCHECK_EQ(vfs_open_beneath(base, "sub/made", FILE_WRITE | FILE_CREATE, &d), 0);
    vfs_close(d);
    KCHECK_EQ(vfs_stat(BOX "/sub/made", &info), 0);
    KCHECK_EQ(vfs_open_beneath(base, "dangling", FILE_WRITE | FILE_CREATE, &d), 0);
    vfs_close(d);
    KCHECK_EQ(vfs_stat(BOX "/newfile", &info), 0);
    /* The open file knows where it is. */
    KCHECK_EQ(vfs_open_beneath(base, "insub/deep", FILE_READ, &d), 0);
    if (d != NULL) {
        KCHECK_EQ(strcmp(d->path, BOX "/sub/deep"), 0);
        vfs_close(d);
    }
    teardown(base);
}

/* A base opened FILE_NO_LINKS (a copy's, a tree delete's) never follows
 * a link: on the way, at the end when it would be followed, inside the
 * base or not; names without links work as before. */
KTEST(beneath_with_no_links_never_follows_a_link)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct vfs_file *strict = NULL;
    KCHECK_EQ(vfs_open(BOX, FILE_READ | FILE_DIRECTORY | FILE_NO_LINKS, &strict), 0);
    if (strict == NULL) {
        teardown(base);
        return;
    }
    struct vfs_file *f = NULL;
    struct file_info info;
    /* Plain names: as before. */
    KCHECK_EQ(vfs_open_beneath(strict, "sub/deep", FILE_READ, &f), 0);
    if (f != NULL)
        vfs_close(f);
    KCHECK_EQ(vfs_stat_beneath(strict, "file", true, &info), 0);
    /* A link to a folder inside, on the way: refused. */
    KCHECK_EQ(vfs_open_beneath(strict, "insub/deep", FILE_READ, &f), -ELOOP);
    KCHECK_EQ(vfs_stat_beneath(strict, "insub/deep", false, &info), -ELOOP);
    KCHECK_EQ(vfs_unlink_beneath(strict, "insub/deep"), -ELOOP);
    KCHECK_EQ(vfs_rename_beneath(strict, "insub/deep", "x", false, NULL), -ELOOP);
    KCHECK_EQ(vfs_rename_beneath(strict, "file", "insub/x", false, NULL), -ELOOP);
    /* At the end, when it would be followed: refused; looked at itself: fine. */
    KCHECK_EQ(vfs_open_beneath(strict, "in", FILE_READ, &f), -ELOOP);
    KCHECK_EQ(vfs_stat_beneath(strict, "in", true, &info), -ELOOP);
    KCHECK_EQ(vfs_stat_beneath(strict, "in", false, &info), 0);
    KCHECK_EQ(info.type, FILE_TYPE_LINK);
    /* The file is still there (nothing was done through the link). */
    KCHECK_EQ(vfs_stat(BOX "/sub/deep", &info), 0);
    /* Only on a folder opened to read, nothing that writes. */
    KCHECK_EQ(vfs_open(BOX "/file", FILE_READ | FILE_NO_LINKS, &f), -EINVAL);
    KCHECK_EQ(vfs_open(BOX, FILE_READ | FILE_WRITE | FILE_DIRECTORY | FILE_NO_LINKS, &f),
              -EINVAL);
    vfs_close(strict);
    teardown(base);
}

KTEST(beneath_refuses_every_way_out)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    /* "..": on its own, twice, after a name, at the end. */
    REFUSED("..", -EXDEV);
    REFUSED("../..", -EXDEV);
    REFUSED("../outside", -EXDEV);
    REFUSED("./../outside", -EXDEV);
    REFUSED("sub/../../outside", -EXDEV);
    REFUSED("sub/../..", -EXDEV);
    REFUSED("sub/deep/../../../outside", -EXDEV);
    /* Absolute paths, even to the base itself. */
    REFUSED("/tmp/ktbn/outside", -EXDEV);
    REFUSED(BOX "/file", -EXDEV);
    REFUSED("/", -EXDEV);
    /* Links out: "..", relative, from deeper, absolute, a chain whose
     * last link leads out, and on the way to more. */
    REFUSED("up", -EXDEV);
    REFUSED("up/outside", -EXDEV);
    REFUSED("up2", -EXDEV);
    REFUSED("sub/escape", -EXDEV);
    REFUSED("root", -EXDEV);
    REFUSED("root/tmp/ktbn/outside", -EXDEV);
    REFUSED("abs_in", -EXDEV);
    REFUSED("chainout1", -EXDEV);
    REFUSED("insub/escape", -EXDEV);
    REFUSED("loop", -ELOOP);
    /* Another file system mounted inside: as the target, on the way,
     * spelled another way, and through a link. */
    REFUSED("mnt", -EXDEV);
    REFUSED("mnt/x", -EXDEV);
    REFUSED("sub/../mnt/x", -EXDEV);
    REFUSED("tomnt/x", -EXDEV);

    /* Creating out of the base: refused, and nothing made. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open_beneath(base, "../evil", FILE_WRITE | FILE_CREATE, &f), -EXDEV);
    KCHECK_EQ(vfs_open_beneath(base, "up/evil", FILE_WRITE | FILE_CREATE, &f), -EXDEV);
    KCHECK_EQ(vfs_open_beneath(base, "up2", FILE_WRITE | FILE_TRUNCATE, &f), -EXDEV);
    struct file_info info;
    KCHECK_EQ(vfs_stat(V "/evil", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    KCHECK_EQ(info.size, 6);                    /* not emptied */

    /* A base that is not a folder, bad arguments. */
    struct vfs_file *file;
    KCHECK_EQ(vfs_open(BOX "/file", FILE_READ, &file), 0);
    KCHECK_EQ(vfs_open_beneath(file, "x", FILE_READ, &f), -ENOTDIR);
    vfs_close(file);
    KCHECK_EQ(vfs_open_beneath(base, "file", 0x100u, &f), -EINVAL);
    KCHECK_EQ(vfs_open_beneath(base, NULL, FILE_READ, &f), -EINVAL);
    char longer[FILE_PATH_MAX + 8];
    memset(longer, 'a', sizeof longer - 1);
    longer[sizeof longer - 1] = '\0';
    KCHECK_EQ(vfs_open_beneath(base, longer, FILE_READ, &f), -ENAMETOOLONG);
    teardown(base);
}

/* --------------------------------------------------------------- races -- */

/* What the hook does, once, in the middle of a lookup. */
enum race { RACE_MOVE_OUT, RACE_SWAP_FOR_LINK, RACE_REPLACE_BASE, RACE_MOUNT };

struct race_state {
    enum race what;
    int done;
    int err;                                    /* of the hook's own work */
    struct filesystem *mounted;
};

static void race_hook(void *arg)
{
    struct race_state *r = arg;
    if (r->done++)
        return;
    switch (r->what) {
    case RACE_MOVE_OUT:                         /* sub goes out of the base */
        r->err = vfs_rename(BOX "/sub", V "/moved");
        break;
    case RACE_SWAP_FOR_LINK:                    /* sub becomes a link out */
        r->err = vfs_rename(BOX "/sub", BOX "/sub_real");
        if (r->err == 0)
            r->err = vfs_symlink("../decoy", BOX "/sub");
        break;
    case RACE_REPLACE_BASE:                     /* another folder at its path */
        r->err = vfs_rename(BOX, V "/box_away");
        if (r->err == 0)
            r->err = vfs_mkdir(BOX);
        if (r->err == 0)
            r->err = put(BOX "/file", "impostor");
        break;
    case RACE_MOUNT:                            /* a file system on the path */
        r->mounted = ramfs_create(UID_ROOT, GID_ROOT, 0755);
        r->err = r->mounted == NULL ? -ENOMEM : vfs_mount(BOX "/sub", r->mounted);
        if (r->err == 0)
            r->err = put(BOX "/sub/deep", "mounted");
        break;
    }
}

KTEST(beneath_races_never_escape)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    char got[32];
    struct file_info info;

    /* A folder on the path renamed out of the base: the lookup finds
     * nothing (the file is still there, outside). The hook's state is
     * static: a failed check returns at once, and a hook left installed
     * must not point at a stack frame that is gone. */
    static struct race_state r;
    r = (struct race_state){ .what = RACE_MOVE_OUT };
    vfs_beneath_set_test_hook(race_hook, &r);
    KCHECK_EQ(read_beneath(base, "sub/deep", got, sizeof got), -ENOENT);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(r.err, 0);
    KCHECK_EQ(vfs_stat(V "/moved/deep", &info), 0);
    KCHECK_EQ(vfs_rename(V "/moved", BOX "/sub"), 0);

    /* A folder swapped for a link out: never followed (stat too). */
    r = (struct race_state){ .what = RACE_SWAP_FOR_LINK };
    vfs_beneath_set_test_hook(race_hook, &r);
    KCHECK_EQ(read_beneath(base, "sub/deep", got, sizeof got), -ENOTDIR);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(r.err, 0);
    /* (Swapped already, no hook: now the walk itself sees the link out.) */
    KCHECK_EQ(vfs_stat_beneath(base, "sub/deep", true, &info), -EXDEV);
    KCHECK_EQ(vfs_unlink(BOX "/sub"), 0);
    KCHECK_EQ(vfs_rename(BOX "/sub_real", BOX "/sub"), 0);
    r = (struct race_state){ .what = RACE_SWAP_FOR_LINK };
    vfs_beneath_set_test_hook(race_hook, &r);
    KCHECK_EQ(vfs_stat_beneath(base, "sub/deep", true, &info), -ENOTDIR);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(vfs_unlink(BOX "/sub"), 0);
    KCHECK_EQ(vfs_rename(BOX "/sub_real", BOX "/sub"), 0);

    /* The base renamed away and another folder put at its path: the
     * handle's folder is not that one (-ESTALE), for open and stat. */
    vfs_unmount(BOX "/mnt");                    /* (a mount point can't move) */
    r = (struct race_state){ .what = RACE_REPLACE_BASE };
    vfs_beneath_set_test_hook(race_hook, &r);
    KCHECK_EQ(read_beneath(base, "file", got, sizeof got), -ESTALE);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(r.err, 0);
    KCHECK_EQ(vfs_stat_beneath(base, "file", true, &info), -ESTALE);
    remove_tree(BOX);
    KCHECK_EQ(vfs_rename(V "/box_away", BOX), 0);
    READS("file", "inside");                    /* back where it was: fine again */

    /* A file system mounted on the path meanwhile: not crossed. */
    r = (struct race_state){ .what = RACE_MOUNT };
    vfs_beneath_set_test_hook(race_hook, &r);
    KCHECK_EQ(read_beneath(base, "sub/deep", got, sizeof got), -EXDEV);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(r.err, 0);
    KCHECK_EQ(vfs_unlink(BOX "/sub/deep"), 0);
    KCHECK_EQ(vfs_unmount(BOX "/sub"), 0);
    READS("sub/deep", "deep");
    teardown(base);
}

/* --------------------------------------------- the race for real (SMP) -- */

#define SWAPS 300

struct swapper {
    volatile bool stop;
    int errors;
};

/* K3 (docs/TRANSFERS.md section 11): folders made, renames and replaces
 * with both names beneath the base - what the transfer engine does at a
 * destination - and every way out refused, leaving no trace. */
/* The links and modes the transfer engine needs (K3's SYMLINK, READLINK,
 * CHMOD): inside yes, never out, never through a link at the last part. */
KTEST(beneath_makes_links_and_sets_modes_only_inside)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    char text[FILE_PATH_MAX];
    struct file_info info;
    /* A link, its target kept as text (even one pointing out: it is only
     * text until someone follows it, and the engine never does). */
    KCHECK_EQ(vfs_symlink_beneath(base, "ln", "../outside"), 0);
    KCHECK_EQ(vfs_readlink_beneath(base, "ln", text), 10);
    KCHECK(strcmp(text, "../outside") == 0);
    KCHECK_EQ(vfs_symlink_beneath(base, "ln", "x"), -EEXIST);
    KCHECK_EQ(vfs_symlink_beneath(base, "sub/ln2", "deep"), 0);
    KCHECK_EQ(vfs_readlink_beneath(base, "sub/ln2", text), 4);
    /* Never out: by "..", an absolute path, or a link on the way. */
    KCHECK_EQ(vfs_symlink_beneath(base, "../escaped", "x"), -EXDEV);
    KCHECK_EQ(vfs_symlink_beneath(base, V "/escaped", "x"), -EXDEV);
    KCHECK_EQ(vfs_symlink_beneath(base, "up/escaped", "x"), -EXDEV);
    KCHECK_EQ(vfs_stat(V "/escaped", &info), -ENOENT);
    KCHECK_EQ(vfs_readlink_beneath(base, "up/decoy", text), -EXDEV);
    /* readlink of a file is -EINVAL, as readlink. */
    KCHECK_EQ(vfs_readlink_beneath(base, "file", text), -EINVAL);
    KCHECK_EQ(vfs_symlink_beneath(base, "ln3", ""), -EINVAL);
    /* Modes: a file inside, yes; a link at the last part is not followed
     * (the file outside keeps its mode); out: no. */
    KCHECK_EQ(vfs_chmod_beneath(base, "file", 0600), 0);
    KCHECK_EQ(vfs_stat(BOX "/file", &info), 0);
    KCHECK_EQ(info.mode & 0777, 0600u);
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    uint32_t outside_mode = info.mode;
    KCHECK_EQ(vfs_chmod_beneath(base, "up2", 0777), -ELOOP);
    KCHECK_EQ(vfs_chmod_beneath(base, "../outside", 0777), -EXDEV);
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    KCHECK_EQ(info.mode, outside_mode);
    KCHECK_EQ(vfs_chmod_beneath(base, "file", 0x10000), -EINVAL);
    /* Owners (audit 14, lchown / fchownat AT_SYMLINK_NOFOLLOW): a file
     * inside, yes; a link at the last part is not followed (the file
     * outside keeps its owner); out: no; root only; known accounts. */
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    uint32_t outside_uid = info.uid;
    KCHECK_EQ(vfs_chown_beneath(base, "file", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_stat(BOX "/file", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(info.gid, GID_USERS);
    KCHECK_EQ(vfs_chown_beneath(base, "up2", UID_USER, GID_USERS), -ELOOP);
    KCHECK_EQ(vfs_chown_beneath(base, "../outside", UID_USER, GID_USERS), -EXDEV);
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    KCHECK_EQ(info.uid, outside_uid);
    KCHECK_EQ(vfs_chown_beneath(base, "file", 4000000000u, GID_USERS), -EINVAL);
    struct cred was = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_chown_beneath(base, "file", 0, 0), -EPERM);
    cred_set_current(was);
    KCHECK_EQ(vfs_chown_beneath(base, "file", 0, 0), 0);
    KCHECK_EQ(vfs_unlink_beneath(base, "ln"), 0);
    KCHECK_EQ(vfs_unlink_beneath(base, "sub/ln2"), 0);
    teardown(base);
}

KTEST(beneath_makes_folders_and_renames_only_inside)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct file_info info;
    /* Folders: inside yes; out, through a link out, on a link: no. */
    KCHECK_EQ(vfs_mkdir_beneath(base, "made", 0), 0);
    KCHECK_EQ(vfs_mkdir_beneath(base, "made/deeper", 0), 0);
    KCHECK_EQ(vfs_mkdir_beneath(base, "made", 0), -EEXIST);
    KCHECK_EQ(vfs_mkdir_beneath(base, "../made", 0), -EXDEV);
    KCHECK_EQ(vfs_mkdir_beneath(base, "up/made", 0), -EXDEV);
    KCHECK_EQ(vfs_mkdir_beneath(base, V "/made", 0), -EXDEV);
    KCHECK_EQ(vfs_mkdir_beneath(base, "dangling", 0), -EEXIST);    /* a link: not followed */
    /* K1459: FILE_PRIVATE makes it 0700 in the same step (under the
     * volume's lock: no moment at the default); other flags: -EINVAL. */
    KCHECK_EQ(vfs_mkdir_beneath(base, "made/private", FILE_PRIVATE), 0);
    KCHECK_EQ(vfs_stat(BOX "/made/private", &info), 0);
    KCHECK_EQ(info.mode & 0777u, 0700u);
    KCHECK_EQ(vfs_stat(BOX "/made/deeper", &info), 0);
    KCHECK((info.mode & 0077u) != 0);                           /* the default: wider */
    KCHECK_EQ(vfs_mkdir_beneath(base, "made/odd", FILE_CREATE), -EINVAL);
    KCHECK_EQ(vfs_mkdir_flags(BOX "/made/private2", FILE_PRIVATE), 0);
    KCHECK_EQ(vfs_stat(BOX "/made/private2", &info), 0);
    KCHECK_EQ(info.mode & 0777u, 0700u);
    KCHECK_EQ(vfs_mkdir_flags(BOX "/made/odd", FILE_PRIVATE | FILE_WRITE), -EINVAL);
    KCHECK_EQ(vfs_stat(BOX "/made/odd", &info), -ENOENT);
    KCHECK_EQ(vfs_rmdir(BOX "/made/private"), 0);
    KCHECK_EQ(vfs_rmdir(BOX "/made/private2"), 0);
    KCHECK_EQ(vfs_stat(BOX "/newfile", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(V "/made", &info), -ENOENT);

    /* Rename inside, never replacing. */
    KCHECK_EQ(put(BOX "/made/a.kpart", "copied"), 0);
    KCHECK_EQ(vfs_rename_beneath(base, "made/a.kpart", "made/a", false, NULL), 0);
    READS("made/a", "copied");
    KCHECK_EQ(put(BOX "/made/b.kpart", "second"), 0);
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "made/a", false, NULL), -EEXIST);
    /* Out of the base, either name: refused, both files where they were. */
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "../stolen", false, NULL), -EXDEV);
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "up/stolen", false, NULL), -EXDEV);
    KCHECK_EQ(vfs_rename_beneath(base, "up2", "made/x", false, NULL), 0);   /* the link itself */
    KCHECK_EQ(vfs_rename_beneath(base, "made/x", "up2", false, NULL), 0);
    KCHECK_EQ(vfs_rename_beneath(base, "../outside", "made/x", false, NULL), -EXDEV);
    KCHECK_EQ(vfs_stat(V "/stolen", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    /* Across the mount inside: another volume. */
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "mnt/b", false, NULL), -EXDEV);
    /* The base itself is open: it can't be moved, nor be the target. */
    KCHECK_EQ(vfs_rename_beneath(base, ".", "made/box", false, NULL), -EBUSY);
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", ".", true, NULL), -EBUSY);

    /* Replace: a link as the target is refused, never written through -
     * the file outside keeps its text. */
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "up2", true, NULL), -ELOOP);
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "abs_in", true, NULL), -ELOOP);
    READS("file", "inside");
    KCHECK_EQ(vfs_stat(V "/outside", &info), 0);
    KCHECK_EQ(info.size, 6u);                                   /* "secret" */
    /* As decided on, or not. */
    KCHECK_EQ(vfs_stat_beneath(base, "made/a", false, &info), 0);
    struct file_times t;
    KCHECK_EQ(vfs_get_times(BOX "/made/a", false, &t), 0);
    struct file_replace_expect wrong = { info.size + 1, t.modified, t.modified_ns, 0 };
    struct file_replace_expect right = { info.size, t.modified, t.modified_ns, 0 };
    /* Onto itself: checked all the same (it was 0 unchecked). */
    KCHECK_EQ(vfs_rename_beneath(base, "made/a", "made/a", true, &wrong), -ESTALE);
    KCHECK_EQ(vfs_rename_beneath(base, "made/gone", "made/gone", true, NULL), -ENOENT);
    KCHECK_EQ(vfs_rename_beneath(base, "made/a", "made/a", true, &right), 0);
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "made/a", true, &wrong), -ESTALE);
    READS("made/a", "copied");
    KCHECK_EQ(vfs_rename_beneath(base, "made/b.kpart", "made/a", true, &right), 0);
    READS("made/a", "second");
    KCHECK_EQ(vfs_rename_beneath(base, "made/a", "made/c", false, &right), -EINVAL);

    /* A folder on the way swapped for a link out between the walk and the
     * rename: refused (the place is checked again under the lock). */
    KCHECK_EQ(put(BOX "/sub/new.kpart", "x"), 0);
    static struct race_state r;
    r = (struct race_state){ .what = RACE_SWAP_FOR_LINK };
    vfs_beneath_set_test_hook(race_hook, &r);
    int err = vfs_rename_beneath(base, "sub/new.kpart", "sub/new", false, NULL);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK(err == -ENOTDIR || err == -EXDEV || err == -ENOENT);
    KCHECK_EQ(r.err, 0);
    KCHECK_EQ(vfs_stat(V "/decoy/new", &info), -ENOENT);
    KCHECK_EQ(vfs_stat(V "/decoy/new.kpart", &info), -ENOENT);
    KCHECK_EQ(vfs_unlink(BOX "/sub"), 0);
    KCHECK_EQ(vfs_rename(BOX "/sub_real", BOX "/sub"), 0);
    teardown(base);
}

/* Set only `path`'s modified time (SET takes nothing else but the
 * access time, left as it is). */
static int set_modified(const char *path, int64_t seconds, uint32_t ns)
{
    struct file_times t = { 0 };
    t.accessed_ns = FILE_TIME_OMIT;
    t.modified = seconds;
    t.modified_ns = ns;
    return vfs_set_times(path, false, &t);
}

/* K820: between the walk and the act, the file is written again (the
 * same size; a time of its own each time, never one the test expects:
 * RAM file system times may repeat within a clock tick), as a program
 * would between an undo's check and its removal. */
static int rewrites;

static void rewrite_hook(void *arg)
{
    int *state = arg;
    if (state[0]++ != 0)
        return;
    state[1] = put(BOX "/made/k", "CHANGE");
    if (state[1] == 0)
        state[1] = set_modified(BOX "/made/k", 1500000000 + ++rewrites * 1000, 0);
}

/* K1453: made/l (a link) swapped for a file between the walk and the act,
 * as someone who writes the folder could between a copy's look and its
 * removal of a link it replaces. */
static void swap_link_hook(void *arg)
{
    int *state = arg;
    if (state[0]++ != 0)
        return;
    state[1] = vfs_unlink(BOX "/made/l");
    if (state[1] == 0)
        state[1] = put(BOX "/made/l", "swap!!!!!");     /* 9: as the link's size */
}

KTEST(beneath_removes_a_link_only_while_it_is_the_link)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct file_info info;
    KCHECK_EQ(vfs_mkdir_beneath(base, "made", 0), 0);
    KCHECK_EQ(vfs_symlink("elsewhere", BOX "/made/l"), 0);       /* target: 9 bytes */
    KCHECK_EQ(put(BOX "/made/f", "ninebytes"), 0);
    struct file_replace_expect link = { 9, 0, 0, 0 };
    struct file_replace_expect other = { 8, 0, 0, 0 };
    struct file_replace_expect bad = { 9, 0, 0, 1 };
    /* Not a link (a file of that size), another size, gone, malformed:
     * refused, nothing changes. */
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/f", &link), -ESTALE);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/l", &other), -ESTALE);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/none", &link), -ESTALE);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/l", &bad), -EINVAL);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/l", NULL), -EINVAL);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "../outside", &link), -EXDEV);
    KCHECK_EQ(vfs_lstat(BOX "/made/l", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_LINK);
    KCHECK_EQ(vfs_stat(BOX "/made/f", &info), 0);
    /* Swapped for a file between the walk and the act: the file stays. */
    static int state[2];
    state[0] = state[1] = 0;
    vfs_beneath_set_test_hook(swap_link_hook, state);
    int err = vfs_unlink_beneath_link(base, "made/l", &link);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(state[1], 0);
    KCHECK_EQ(err, -ESTALE);
    READS("made/l", "swap!!!!!");
    /* The link as looked at: removed. */
    KCHECK_EQ(vfs_unlink(BOX "/made/l"), 0);
    KCHECK_EQ(vfs_symlink("elsewhere", BOX "/made/l"), 0);
    KCHECK_EQ(vfs_unlink_beneath_link(base, "made/l", &link), 0);
    KCHECK_EQ(vfs_lstat(BOX "/made/l", &info), -ENOENT);
    KCHECK_EQ(vfs_unlink(BOX "/made/f"), 0);
    KCHECK_EQ(vfs_rmdir_beneath(base, "made"), 0);
    teardown(base);
}

KTEST(beneath_known_removes_and_renames_only_the_file_checked)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct file_info info;
    struct file_times t;
    KCHECK_EQ(vfs_mkdir_beneath(base, "made", 0), 0);
    KCHECK_EQ(put(BOX "/made/k", "copied"), 0);
    KCHECK_EQ(vfs_get_times(BOX "/made/k", false, &t), 0);
    struct file_replace_expect right = { 6, t.modified, t.modified_ns, 0 };
    struct file_replace_expect wrong = { 7, t.modified, t.modified_ns, 0 };
    struct file_replace_expect bad = { 6, t.modified, 1000000000u, 0 };
    /* Not as described, a link, a folder, nothing there, a malformed
     * expectation: refused, nothing changes. */
    KCHECK_EQ(vfs_unlink_beneath_known(base, "made/k", &wrong), -ESTALE);
    KCHECK_EQ(vfs_rename_beneath_known(base, "made/k", "made/k2", &wrong), -ESTALE);
    KCHECK_EQ(vfs_unlink_beneath_known(base, "made/k", &bad), -EINVAL);
    KCHECK_EQ(vfs_rename_beneath_known(base, "made/k", "made/k2", NULL), -EINVAL);
    KCHECK_EQ(vfs_unlink_beneath_known(base, "up2", &right), -ELOOP);
    KCHECK_EQ(vfs_unlink_beneath_known(base, "made", &right), -EISDIR);
    KCHECK_EQ(vfs_unlink_beneath_known(base, "made/none", &right), -ESTALE);
    KCHECK_EQ(vfs_stat(BOX "/made/k", &info), 0);
    KCHECK_EQ(vfs_stat(BOX "/made/k2", &info), -ENOENT);
    /* Changed between the walk and the act (the race the check closes):
     * kept, for the removal and for the rename. */
    static int state[2];
    state[0] = state[1] = 0;
    vfs_beneath_set_test_hook(rewrite_hook, state);
    int err = vfs_unlink_beneath_known(base, "made/k", &right);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(state[1], 0);
    KCHECK_EQ(err, -ESTALE);
    READS("made/k", "CHANGE");
    KCHECK_EQ(vfs_get_times(BOX "/made/k", false, &t), 0);
    right = (struct file_replace_expect){ 6, t.modified, t.modified_ns, 0 };
    KCHECK_EQ(put(BOX "/made/k", "copied"), 0);         /* back to the first text */
    KCHECK_EQ(set_modified(BOX "/made/k", t.modified, t.modified_ns), 0);
    state[0] = state[1] = 0;
    vfs_beneath_set_test_hook(rewrite_hook, state);
    err = vfs_rename_beneath_known(base, "made/k", "made/k2", &right);
    vfs_beneath_set_test_hook(NULL, NULL);
    KCHECK_EQ(state[1], 0);
    KCHECK_EQ(err, -ESTALE);
    KCHECK_EQ(vfs_stat(BOX "/made/k2", &info), -ENOENT);
    /* As described: renamed, then removed. */
    KCHECK_EQ(vfs_get_times(BOX "/made/k", false, &t), 0);
    right = (struct file_replace_expect){ 6, t.modified, t.modified_ns, 0 };
    KCHECK_EQ(vfs_rename_beneath_known(base, "made/k", "made/k2", &right), 0);
    READS("made/k2", "CHANGE");
    KCHECK_EQ(vfs_rename_beneath_known(base, "made/k2", "up2", &right), -EEXIST);
    KCHECK_EQ(vfs_unlink_beneath_known(base, "made/k2", &right), 0);
    KCHECK_EQ(vfs_stat(BOX "/made/k2", &info), -ENOENT);
    KCHECK_EQ(vfs_rmdir_beneath(base, "made"), 0);
    teardown(base);
}

/* Swap sub for a link out of the base and back, over and over. */
static int swapper_main(void *argument)
{
    struct swapper *s = argument;
    for (int i = 0; i < SWAPS && !s->stop; i++) {
        s->errors += vfs_rename(BOX "/sub", BOX "/sub_real") != 0;
        s->errors += vfs_symlink("../decoy", BOX "/sub") != 0;
        thread_yield();
        s->errors += vfs_unlink(BOX "/sub") != 0;
        s->errors += vfs_rename(BOX "/sub_real", BOX "/sub") != 0;
        thread_yield();
    }
    return 0;
}

KTEST(beneath_concurrent_swaps_never_reach_outside)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct swapper s = { 0 };
    struct thread *t = thread_create("beneath swapper", swapper_main, &s);
    KCHECK(t != NULL);
    unsigned inside = 0, refused = 0, decoy = 0, other = 0;
    for (int i = 0; t != NULL && !thread_finished(t) && i < 100000; i++) {
        char got[32];
        int err = read_beneath(base, "sub/deep", got, sizeof got);
        if (err == 0 && strcmp(got, "deep") == 0)
            inside++;
        else if (err == 0)
            decoy++;                            /* read something else: out */
        else if (err == -ENOENT || err == -ENOTDIR || err == -EXDEV || err == -ELOOP)
            refused++;
        else
            other++;
        struct file_info info;
        err = vfs_stat_beneath(base, "sub/deep", true, &info);
        if (err == 0 && info.size != 4)
            decoy++;
    }
    if (t != NULL) {
        s.stop = true;
        KCHECK_EQ(thread_join(t), 0);
    }
    KCHECK_EQ(s.errors, 0);
    KCHECK_EQ(decoy, 0);
    KCHECK_EQ(other, 0);
    KCHECK(inside > 0);
    (void)refused;
    teardown(base);
}

/* The usual permission checks hold through a confined lookup: a closed
 * folder inside the base is closed to someone else. */
static void as_other(struct ktest_context *ktest_ctx, struct vfs_file *base)
{
    char got[32];
    KCHECK_EQ(read_beneath(base, "sub/deep", got, sizeof got), -EACCES);
    KCHECK_EQ(read_beneath(base, "file", got, sizeof got), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open_beneath(base, "mine", FILE_WRITE | FILE_CREATE, &f), -EACCES);
}

KTEST(beneath_keeps_the_permission_checks)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    KCHECK_EQ(vfs_chmod(BOX "/sub", 0700), 0);
    struct cred old = cred_set_current((struct cred){ 1234, 1234, 0 });
    as_other(ktest_ctx, base);
    cred_set_current(old);
    teardown(base);
}

/*
 * FILE_BENEATH_RIGHTS and vfs_file_set_rights (fresh review of audit 14,
 * F1): a saver running as root settles its still-open temporary. Here the
 * attack is played out exactly, with no timing: the volume lets an open
 * file's name go (ramfs_unlink_open, as /dev/shm), so the temporary's
 * name is removed while it is held and a hard link to another account's
 * file is put there - as someone who writes the folder could do in the
 * moment after a close. Root's rights change must refuse (-ESTALE) and
 * leave that file's owner and mode alone; on the real temporary it works.
 */
KTEST(rights_go_only_to_the_file_the_saver_holds)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct file_info info;
    /* The victim: another account's file in the folder (here: inside). */
    KCHECK_EQ(put(BOX "/victim", "theirs"), 0);
    KCHECK_EQ(vfs_chown(BOX "/victim", 0, 0), 0);
    KCHECK_EQ(vfs_chmod(BOX "/victim", 0600), 0);
    struct vfs_file *temp = NULL;
    KCHECK_EQ(vfs_open(BOX "/t.new", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_PRIVATE,
                       &temp), 0);
    if (temp == NULL) {
        teardown(base);
        return;
    }
    /* The real temporary: owner and mode set, KEEP leaves a part. */
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, 0640, UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_stat(BOX "/t.new", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(info.gid, GID_USERS);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, 0640u);
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP, 0), 0);
    KCHECK_EQ(vfs_stat(BOX "/t.new", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(info.gid, 0u);
    KCHECK_EQ(vfs_file_set_rights(temp, 0644, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP), 0);
    KCHECK_EQ(vfs_stat(BOX "/t.new", &info), 0);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, 0644u);
    /* Refused before anything: nothing to change, bad mode, unknown account. */
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP,
                                 FILE_RIGHTS_KEEP), -EINVAL);
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, 070000, FILE_RIGHTS_KEEP,
                                 FILE_RIGHTS_KEEP), -EINVAL);
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, FILE_RIGHTS_KEEP, 4000000000u,
                                 FILE_RIGHTS_KEEP), -EINVAL);
    /* Another file of the folder is not the held one. */
    KCHECK_EQ(vfs_rights_beneath(base, "file", temp, 0600, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP),
              -ESTALE);
    /* A symbolic link at the name: never followed. */
    KCHECK_EQ(vfs_rights_beneath(base, "up2", temp, 0600, UID_USER, GID_USERS), -ELOOP);

    /* The swap: the temporary's name removed while open, a hard link to
     * the victim put in its place. Root's change must not reach it. */
    KCHECK_EQ(vfs_unlink(BOX "/t.new"), 0);
    KCHECK_EQ(vfs_link(BOX "/victim", BOX "/t.new"), 0);
    KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, 0666, UID_USER, GID_USERS), -ESTALE);
    KCHECK_EQ(vfs_file_set_rights(temp, 0666, UID_USER, GID_USERS), -ESTALE);
    KCHECK_EQ(vfs_file_set_rights(temp, 0666, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP), -ESTALE);
    KCHECK_EQ(vfs_stat(BOX "/victim", &info), 0);
    KCHECK_EQ(info.uid, 0u);
    KCHECK_EQ(info.gid, 0u);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, 0600u);

    /* An account that isn't root: the owner part is refused, the mode
     * part of its own file is allowed (as chown and chmod). */
    vfs_close(temp);
    temp = NULL;
    KCHECK_EQ(vfs_unlink(BOX "/t.new"), 0);
    KCHECK_EQ(vfs_open(BOX "/t.new", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &temp), 0);
    KCHECK_EQ(vfs_chown(BOX "/t.new", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_chmod(BOX, 0777), 0);
    struct cred was = cred_set_current(CRED_USER);
    if (temp != NULL) {
        KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, FILE_RIGHTS_KEEP, 0, 0), -EPERM);
        KCHECK_EQ(vfs_rights_beneath(base, "t.new", temp, 0604, FILE_RIGHTS_KEEP,
                                     FILE_RIGHTS_KEEP), 0);
    }
    cred_set_current(was);
    KCHECK_EQ(vfs_stat(BOX "/t.new", &info), 0);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, 0604u);
    KCHECK_EQ(info.uid, UID_USER);
    if (temp != NULL)
        vfs_close(temp);
    teardown(base);
}

/* The kernel's own saver (vfs_save_whole -> vfs_temp_settle) gives a
 * replaced file's owner and mode to the new one, through the open
 * temporary (F1); a first save gets VFS_NEW_FILE_MODE. */
KTEST(kernel_saves_keep_the_owner_and_mode_through_the_open_temporary)
{
    struct vfs_file *base = NULL;
    KCHECK_EQ(setup(&base), 0);
    if (base == NULL) {
        teardown(base);
        return;
    }
    struct file_info old, info;
    KCHECK_EQ(put(BOX "/saved", "before"), 0);
    KCHECK_EQ(vfs_chown(BOX "/saved", UID_USER, GID_USERS), 0);
    KCHECK_EQ(vfs_chmod(BOX "/saved", 0640), 0);
    KCHECK_EQ(vfs_lstat(BOX "/saved", &old), 0);
    KCHECK_EQ(vfs_save_whole(BOX "/saved", "after", 5, &old), 0);
    KCHECK_EQ(vfs_stat(BOX "/saved", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(info.gid, GID_USERS);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, 0640u);
    KCHECK_EQ(info.size, 5u);
    READS("saved", "after");
    KCHECK_EQ(vfs_save_whole(BOX "/fresh", "x", 1, NULL), 0);
    KCHECK_EQ(vfs_stat(BOX "/fresh", &info), 0);
    KCHECK_EQ(info.mode & FILE_MODE_BITS, VFS_NEW_FILE_MODE);
    teardown(base);
}
