/*
 * vfs.c - mount table, path handling, and open files. See vfs.h.
 *
 * KEEPING FILESYSTEMS ALIVE
 * Every operation first RESOLVES its path: finds the filesystem and takes
 * a "user" reference on it (fs_users), under the mount lock. An open file
 * keeps its reference until it is closed. Unmounting is only allowed when
 * a filesystem has no users, so no operation can ever find its filesystem
 * freed under its feet.
 */
#include "fs/vfs.h"
#include "fs/lock.h"
#include "mm/page_cache.h"
#include "mm/memory.h"
#include "block/block.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "proc/programs.h"
#include "security/security.h"
#include "security/agents.h"
#include "security/agent_private.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/time.h"
#include "sched/clock.h"
#include "drivers/timer.h"

/* Mounts and binds together. A laptop's disk with three partitions, the
 * same disk again over USB and two sticks already take ten /diskN, next
 * to /, /bin, /res, /tmp, /disk and the binds (/config, /home). */
#define MAX_MOUNTS 32

/*
 * A mount: `path` shows the filesystem `fs` - its root, or with a BIND
 * mount, the folder `root` inside it (relative to the filesystem's root,
 * like the paths drivers get). A bind is a second view of a filesystem
 * that is already mounted normally: /config shows /disk's Kovalen/Config.
 * It owns nothing - removing it never unmounts the filesystem - and the
 * filesystem can't be unmounted while a bind shows part of it.
 */
struct mount {
    char               path[FILE_PATH_MAX];
    struct filesystem *fs;
    char               root[FILE_PATH_MAX]; /* "" unless bind              */
    bool               bind;
    /* The folder it covers: where `path` lies in the file system it was
     * found on when mounting (NULL for "/"). Under that file system's
     * lock it can't be removed or renamed (holds_mount_point_dir), also
     * when spelled through a bind, and no second mount takes it. */
    struct filesystem *under_fs;
    char               under[FILE_PATH_MAX];
};

static struct mutex  mount_lock = MUTEX_INIT(mount_lock, "mounts");
static struct mount  mounts[MAX_MOUNTS];        /* [0] is "/" once set up   */
static size_t        mount_count;

/* --------------------------------------------------------------- paths -- */

int vfs_normalize(const char *path, char *out)
{
    if (path == NULL || path[0] != '/')
        return -EINVAL;
    size_t length = 0;
    out[length++] = '/';
    const char *p = path;
    while (*p) {
        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        size_t n = (size_t)(p - start);
        if (n >= FILE_NAME_MAX)
            return -ENAMETOOLONG;
        if (n == 1 && start[0] == '.')
            continue;
        if (n == 2 && start[0] == '.' && start[1] == '.') {
            /* Back up one component (never above the root). */
            while (length > 1 && out[length - 1] != '/')
                length--;
            if (length > 1)
                length--;
            continue;
        }
        if (length > 1)
            out[length++] = '/';
        if (length + n >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        memcpy(out + length, start, n);
        length += n;
    }
    out[length] = '\0';
    return 0;
}

int vfs_join(const char *cwd, const char *path, char *out)
{
    if (path == NULL || path[0] == '\0')
        return -EINVAL;
    if (path[0] == '/')
        return vfs_normalize(path, out);
    /* cwd + "/" + path, then let vfs_normalize resolve "." and "..". */
    size_t a = strlen(cwd), b = strlen(path);
    if (a + 1 + b + 1 > 2 * FILE_PATH_MAX)
        return -ENAMETOOLONG;
    char *joined = kmalloc(a + b + 2);
    if (joined == NULL)
        return -ENOMEM;
    memcpy(joined, cwd, a);
    joined[a] = '/';
    memcpy(joined + a + 1, path, b + 1);
    int err = vfs_normalize(joined, out);
    kfree(joined);
    return err;
}

/* Is `path` the mount path `m`, or below it? Returns the remainder. */
static const char *below(const char *path, const char *m)
{
    if (strcmp(m, "/") == 0)
        return path + 1;
    size_t n = strlen(m);
    if (strncmp(path, m, n) != 0)
        return NULL;
    if (path[n] == '\0')
        return path + n;
    if (path[n] == '/')
        return path + n + 1;
    return NULL;
}

/*
 * Find the filesystem for normalised `path` (a FILE_PATH_MAX buffer) and
 * count us as a user. *relative is the path inside that filesystem. For a
 * bind mount it is the bind's folder plus the rest, written over `path`
 * itself (the caller has no further use for the original). Returns 0,
 * -ENOENT (no root filesystem yet) or -ENAMETOOLONG (the path inside the
 * filesystem would be too long).
 */
static int resolve(char *path, struct filesystem **fs_out, const char **relative)
{
    mutex_lock(&mount_lock);
    struct mount *best = NULL;
    size_t best_length = 0;
    const char *rest = NULL;
    for (size_t i = 0; i < mount_count; i++) {
        const char *r = below(path, mounts[i].path);
        size_t length = strlen(mounts[i].path);
        if (r != NULL && (best == NULL || length > best_length)) {
            best = &mounts[i];
            best_length = length;
            rest = r;
        }
    }
    if (best == NULL) {
        mutex_unlock(&mount_lock);
        return -ENOENT;
    }
    if (best->root[0] != '\0') {
        char inside[FILE_PATH_MAX];
        size_t n = *rest ? (size_t)ksnprintf(inside, sizeof inside, "%s/%s", best->root, rest)
                         : strlcpy(inside, best->root, sizeof inside);
        if (n >= sizeof inside) {
            mutex_unlock(&mount_lock);
            return -ENAMETOOLONG;
        }
        strlcpy(path, inside, FILE_PATH_MAX);
        rest = path;
    }
    best->fs->users++;
    *fs_out = best->fs;
    *relative = rest;
    mutex_unlock(&mount_lock);
    return 0;
}

/*
 * Is `relative` (inside fs) the folder a bind mount shows, or a folder
 * that holds it? Then it can't be removed or renamed: the bind would point
 * at nothing - like a mount point (holds_mount_point).
 */
static char fold_ascii(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* Do the first n bytes of a and b name the same thing in `fs`? Exactly,
 * or ignoring ASCII case where the file system does (fs->ignore_case:
 * FAT; on FAT "kovalen/config" IS Kovalen/Config, so the check must not
 * let it be removed - K156). */
static bool same_names(const struct filesystem *fs, const char *a, const char *b, size_t n)
{
    if (!fs->ignore_case)
        return strncmp(a, b, n) == 0;
    for (size_t i = 0; i < n; i++) {
        if (fold_ascii(a[i]) != fold_ascii(b[i]))
            return false;
        if (a[i] == '\0')
            return true;
    }
    return true;
}

static bool holds_bind_root(const struct filesystem *fs, const char *relative)
{
    mutex_lock(&mount_lock);
    bool found = false;
    for (size_t i = 0; i < mount_count && !found; i++) {
        if (!mounts[i].bind || mounts[i].fs != fs)
            continue;
        const char *root = mounts[i].root;
        size_t n = strlen(relative);
        found = same_names(fs, root, relative, n) && (root[n] == '\0' || root[n] == '/');
    }
    mutex_unlock(&mount_lock);
    return found;
}

/* Is `relative` (inside fs) the folder a mount covers, or a folder that
 * holds one? Then it can't be removed or renamed (fs->lock held: a mount
 * is only added with the lock of the file system it covers held, so the
 * answer can't change before the caller's operation is done). */
static bool holds_mount_point_dir(const struct filesystem *fs, const char *relative)
{
    mutex_lock(&mount_lock);
    bool found = false;
    size_t n = strlen(relative);
    for (size_t i = 0; i < mount_count && !found; i++) {
        if (mounts[i].under_fs != fs)
            continue;
        const char *under = mounts[i].under;
        found = n == 0 || (same_names(fs, under, relative, n) &&
                           (under[n] == '\0' || under[n] == '/'));
    }
    mutex_unlock(&mount_lock);
    return found;
}

static void release(struct filesystem *fs)
{
    mutex_lock(&mount_lock);
    KASSERT(fs->users > 0);
    fs->users--;
    mutex_unlock(&mount_lock);
}

/* Is `path` a mount point, or a directory with one somewhere inside it?
 * Renaming such a directory would leave the mount behind at a path that
 * no longer exists in the parent filesystem (or move it under a name the
 * mount table doesn't know). */
static bool holds_mount_point(const char *path)
{
    mutex_lock(&mount_lock);
    bool found = false;
    for (size_t i = 0; i < mount_count && !found; i++)
        found = below(mounts[i].path, path) != NULL;
    mutex_unlock(&mount_lock);
    return found;
}

/* Paths inside one filesystem ("a/b", no leading '/'): is `path` the
 * directory `dir` itself (*same) or somewhere inside it? */
static bool relative_within(const char *path, const char *dir, bool *same)
{
    size_t n = strlen(dir);
    *same = strcmp(path, dir) == 0;
    return *same || (strncmp(path, dir, n) == 0 && path[n] == '/');
}

/* Normalise and resolve links (the last part only if `follow`), then
 * find the filesystem. On success the caller must release(*fs). */
static int lookup(const char *path, bool follow, char *normal, struct filesystem **fs,
                  const char **relative)
{
    int err = vfs_realpath(path, follow, normal);
    if (err < 0)
        return err;
    return resolve(normal, fs, relative);
}

static bool writes(unsigned flags)
{
    return flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_APPEND);
}

/* ------------------------------------------------------------ permissions -- */

/*
 * The permission checks (abi/file.h has the rules, proc/cred.h the
 * accounts). They run with the filesystem's lock held, right before the
 * operation they guard, so nothing can change in between. They ask the
 * driver for the file's mode with its stat operation; for root they are
 * skipped altogether (root may do all of it), so the kernel's own work
 * costs nothing extra.
 */

/* The directory that holds `relative` ("a/b" -> "a", "b" -> ""). */
static void parent_of(const char *relative, char *out)
{
    const char *slash = strrchr(relative, '/');
    size_t n = slash != NULL ? (size_t)(slash - relative) : 0;
    memcpy(out, relative, n);
    out[n] = '\0';
}

/*
 * Lock held. May `c` get to `relative` at all: x ("search") on every
 * directory above it, from the filesystem's root down - as on Unix. A
 * folder of mode 0700 keeps everything inside it private, however open
 * the files in it are, and whichever way the path is spelled. (A missing
 * directory is not an error here: the operation itself reports it.)
 */
/*
 * Lock held. Is `relative` an entry of fs's private folder (or inside
 * one) that isn't c's? Then for c it isn't there (struct filesystem,
 * private_dir). Root sees everything.
 */
static bool hidden_private(struct filesystem *fs, const char *relative, const struct cred *c)
{
    const char *dir = fs->private_dir;
    if (dir == NULL || cred_is_root(c))
        return false;
    size_t n = strlen(dir);
    if (strncmp(relative, dir, n) != 0 || relative[n] != '/' || relative[n + 1] == '\0')
        return false;
    const char *end = strchr(relative + n + 1, '/');
    size_t length = end != NULL ? (size_t)(end - relative) : strlen(relative);
    char entry[FILE_PATH_MAX];
    if (length >= sizeof entry)
        return true;
    memcpy(entry, relative, length);
    entry[length] = '\0';
    struct file_info info;
    int err = fs->ops->stat(fs, entry, &info);
    if (err == -ENOENT || err == -ENOTDIR)
        return false;                   /* not there: the operation says so */
    /* Any other failure (memory, the disk) can't tell whose it is: hidden,
     * failing closed (audit 9, K1005). */
    return err < 0 || info.uid != c->uid;
}

/*
 * Lock held. AGENTS (security/agents.h, docs/AGENTS.md): a thread acting
 * for an agent may reach only what its grants cover - checked here, on
 * the place itself (this file system, this path inside it: links
 * followed, ".." taken, bind mounts seen through), so no spelling of a
 * path can lead out. One compare when there is no agent.
 */
static int agent_check(struct filesystem *fs, const char *relative, const struct cred *c,
                       bool write)
{
    return c->agent == 0 ? 0 : agent_file_check(c, fs, relative, write);
}

/* Lock held: the driver is about to make, remove or move a name on fs.
 * Counted (fs->names), so the private-name cache below forgets what it
 * knew of this volume. Returns fs, to be written in the driver call's
 * place: fs->ops->mkdir(touched(fs), ...). */
static struct filesystem *touched(struct filesystem *fs)
{
    fs->names++;
    return fs;
}

/*
 * THE PRIVATE-NAME CACHE (audit 17 review M-2, K1702). Which private
 * names (security/agent_private.h, bit k for name k) a folder holds, for
 * a few folders, valid while the volume's mount (serial) and its names
 * (fs->names, counted by touched()) stay what they were. A folder known
 * to hold none costs vfs_private_alias_locked no driver call. Only an
 * answer the driver gave is kept (no error), and an entry is only ever
 * used for the same volume, mount and count: a name made, removed or
 * moved anywhere on the volume makes every entry for it stale.
 */
#define PRIVATE_CACHE_SLOTS 16
struct private_cache_entry {
    const struct filesystem *fs;
    uint64_t serial;
    uint64_t names;
    uint32_t mask;                      /* the private names present */
    uint32_t length;                    /* of dir                    */
    char     dir[FILE_PATH_MAX];
};
static struct private_cache_entry private_cache[PRIVATE_CACHE_SLOTS];
static uint32_t private_cache_next;
static struct spinlock private_cache_lock = SPINLOCK_INIT("private names");

/* fs->lock held. The mask known for dir[0..length), or -1. */
static int private_cache_get(const struct filesystem *fs, const char *dir, size_t length)
{
    int mask = -1;
    uint64_t flags = spin_lock_irqsave(&private_cache_lock);
    for (uint32_t i = 0; i < PRIVATE_CACHE_SLOTS && mask < 0; i++) {
        const struct private_cache_entry *e = &private_cache[i];
        if (e->fs == fs && e->serial == fs->serial && e->names == fs->names &&
            e->length == length && memcmp(e->dir, dir, length) == 0)
            mask = (int)e->mask;
    }
    spin_unlock_irqrestore(&private_cache_lock, flags);
    return mask;
}

static void private_cache_put(const struct filesystem *fs, const char *dir, size_t length,
                              uint32_t mask)
{
    uint64_t flags = spin_lock_irqsave(&private_cache_lock);
    struct private_cache_entry *e = &private_cache[private_cache_next];
    private_cache_next = (private_cache_next + 1) % PRIVATE_CACHE_SLOTS;
    e->fs = fs;
    e->serial = fs->serial;
    e->names = fs->names;
    e->mask = mask;
    e->length = (uint32_t)length;
    memcpy(e->dir, dir, length);
    spin_unlock_irqrestore(&private_cache_lock, flags);
}

/*
 * Lock held. Is the entry at `a` the entry at `b` (both exist)? The
 * driver's own opens compared by identity, as the confined lookups do
 * (beneath_check_locked): FAT's node, NTFS's record number. 1 same, 0
 * not, or -ENOMEM / -EIO. The kernel's own look: no permission check,
 * not counted as an open.
 */
static int same_entry_locked(struct filesystem *fs, const char *a, const char *b)
{
    struct vfs_file *probe = kzalloc(2 * sizeof *probe);
    if (probe == NULL)
        return -ENOMEM;
    for (int i = 0; i < 2; i++) {
        probe[i].fs = fs;
        probe[i].flags = FILE_READ;
        mutex_init(&probe[i].lock, "alias check");
    }
    int result = fs->ops->open(fs, a, FILE_READ, &probe[0]);
    if (result == 0) {
        result = fs->ops->open(fs, b, FILE_READ, &probe[1]);
        if (result == 0) {
            /* Both open at once: a node freed by the first close can't
             * come back at the same address as the second. */
            result = probe[0].type == probe[1].type &&
                     vfs_file_identity(&probe[0]) == vfs_file_identity(&probe[1]);
            fs->ops->close(&probe[1]);
        }
        fs->ops->close(&probe[0]);
    }
    kfree(probe);
    if (result == -ENOENT || result == -ENOTDIR)
        result = 0;                     /* gone between the stat and here */
    return result;
}

/*
 * Lock held (audit 17 review M-1, K1691). The agents' rule on private
 * folders compares a path's SPELLING (security/agent_private.h). But a
 * name is not the folder: FAT answers to ".search" and to its 8.3 alias
 * "SEARCH~1" alike (fat.c, entry_named), NTFS to a DOS name, so the
 * spelled rule alone lets "~/SEARCH~1/index" through a grant on the home.
 * Here the rule holds for what the spelling REACHES, on every file
 * system: for each part of the path, if its folder holds an entry of a
 * private name, and the part is spelled otherwise, the two are opened and
 * their identities compared.
 *
 * The cost (audit 17 review M-2, K1702): per part, whether its folder
 * holds a private name - from the cache above, or else a driver stat of
 * the name beside it, which walks from the volume's root (about depth^2/2
 * folder lookups for a path `depth` parts deep, paid again only after a
 * name on the volume changes); where a private folder exists, two stats
 * and two opens besides, every time (FAT's identity is a node pointer,
 * not kept over a close). Paid only by an agent, only when a grant would
 * allow the operation (agent_file_check asks the grants first), and never
 * on a file system with one name per entry (fs->one_name: ext4, ramfs,
 * devfs, bootfs). The measured figures are in PLAN.md's K1702.
 *
 * Limits (review L1, L2, N2; K1703): the probes are the driver's real
 * opens, so a damaged private folder (a FAT chain its open rejects)
 * refuses the agent beside it, and a probe's last close may settle a kept
 * size to the disk. Two FAT entries cross-linked to one cluster are two
 * nodes, so not "the same": Search keeps its index in the home on the
 * system disk, where a hostile volume is outside the threat model.
 */
int vfs_private_alias_locked(struct filesystem *fs, const char *relative)
{
    if (fs->one_name)
        return 0;                       /* a name reaches only itself */
    size_t count;
    const char *const *names = agent_private_names(&count);
    size_t length = strlen(relative);
    if (length >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    if (count > 31)
        return -EINVAL;                 /* the cache's mask holds 31: refused */
    char *beside = kmalloc(2 * FILE_PATH_MAX);  /* the private name's path */
    if (beside == NULL)
        return -ENOMEM;
    char *part = beside + FILE_PATH_MAX;        /* the path up to this part */
    int result = 0;
    size_t i = 0;
    while (result == 0 && i < length) {
        while (i < length && relative[i] == '/')
            i++;
        size_t start = i;
        while (i < length && relative[i] != '/')
            i++;
        if (i == start)
            break;
        /* Spelled as a private name: the spelled rule's (it refuses). */
        if (agent_private_name(relative + start, i - start, true))
            continue;
        memcpy(part, relative, i);
        part[i] = '\0';
        size_t parent = start;
        while (parent > 0 && relative[parent - 1] == '/')
            parent--;
        /* Which private names the folder holds: known, or asked of the
         * driver (one stat per name) and kept. */
        int mask = private_cache_get(fs, relative, parent);
        if (mask < 0) {
            uint32_t found = 0;
            for (size_t k = 0; k < count && result == 0; k++) {
                size_t name_length = strlen(names[k]);
                if (parent + 1 + name_length >= FILE_PATH_MAX)
                    continue;           /* no such path can exist */
                memcpy(beside, relative, parent);
                size_t n = parent;
                if (n > 0)
                    beside[n++] = '/';
                memcpy(beside + n, names[k], name_length + 1);
                struct file_info info;
                int err = fs->ops->stat(fs, beside, &info);
                if (err == 0)
                    found |= 1u << k;
                else if (err != -ENOENT && err != -ENOTDIR)
                    result = err;       /* can't tell: the caller refuses */
            }
            if (result < 0)
                break;
            mask = (int)found;
            private_cache_put(fs, relative, parent, found);
        }
        for (size_t k = 0; k < count && result == 0 && mask != 0; k++) {
            if (!(mask & (1 << k)))
                continue;               /* no private folder of this name here */
            size_t name_length = strlen(names[k]);
            memcpy(beside, relative, parent);
            size_t n = parent;
            if (n > 0)
                beside[n++] = '/';
            memcpy(beside + n, names[k], name_length + 1);
            struct file_info info;
            int err = fs->ops->stat(fs, beside, &info);
            if (err == -ENOENT || err == -ENOTDIR)
                continue;
            if (err < 0) {
                result = err;
                break;
            }
            struct file_info mine;
            err = fs->ops->stat(fs, part, &mine);
            if (err == -ENOENT || err == -ENOTDIR) {
                i = length;             /* a new name: nothing below it */
                break;
            }
            if (err < 0) {
                result = err;
                break;
            }
            if (mine.type != info.type || mine.type == FILE_TYPE_LINK)
                continue;               /* a link's target was judged */
            result = same_entry_locked(fs, beside, part);
        }
    }
    kfree(beside);
    return result;
}

static int check_traverse(struct filesystem *fs, const char *relative, const struct cred *c)
{
    int refused = agent_check(fs, relative, c, false);
    if (refused < 0)
        return refused;
    if (hidden_private(fs, relative, c))
        return -ENOENT;
    char prefix[FILE_PATH_MAX];
    size_t n = 0;                       /* the directory: relative[0..n) */
    for (;;) {
        memcpy(prefix, relative, n);
        prefix[n] = '\0';
        struct file_info info;
        int err = fs->ops->stat(fs, prefix, &info);
        if (err == -ENOENT || err == -ENOTDIR)
            return 0;                   /* missing: the operation says so */
        if (err < 0)
            return err;                 /* can't check: refused (K1005) */
        if (info.type == FILE_TYPE_DIR && cred_check(c, &info, ACCESS_EXEC) < 0)
            return -EACCES;
        const char *slash = strchr(relative + (n > 0 ? n + 1 : 0), '/');
        if (slash == NULL)
            return 0;
        n = (size_t)(slash - relative);
    }
}

/* Lock held. May `c` do `want` to relative (which must exist)? */
static int check_path(struct filesystem *fs, const char *relative, const struct cred *c,
                      unsigned want)
{
    struct file_info info;
    int err = check_traverse(fs, relative, c);
    if (err == 0)
        err = fs->ops->stat(fs, relative, &info);
    return err < 0 ? err : cred_check(c, &info, want);
}

/* Lock held. May `c` add an entry to the directory holding `relative`? */
static int check_create(struct filesystem *fs, const char *relative, const struct cred *c)
{
    char parent[FILE_PATH_MAX];
    parent_of(relative, parent);
    int err = agent_check(fs, relative, c, true);
    if (err == 0)
        err = check_traverse(fs, relative, c);
    return err < 0 ? err : check_path(fs, parent, c, ACCESS_WRITE);
}

/* Lock held. May `c` delete or rename `relative`: w on its directory,
 * and the sticky rule. */
static int check_remove(struct filesystem *fs, const char *relative, const struct cred *c)
{
    char parent[FILE_PATH_MAX];
    parent_of(relative, parent);
    struct file_info dir, entry;
    int err = agent_check(fs, relative, c, true);
    if (err == 0)
        err = check_traverse(fs, relative, c);
    if (err == 0)
        err = fs->ops->stat(fs, parent, &dir);
    if (err == 0)
        err = cred_check(c, &dir, ACCESS_WRITE);
    if (err == 0)
        err = fs->ops->stat(fs, relative, &entry);
    if (err == 0)
        err = cred_check_sticky(c, &dir, &entry);
    return err;
}

/* Lock held. The checks of vfs_open: r and/or w on an existing file (or
 * r on a directory to list it), w on the directory to create one. A
 * missing file without FILE_CREATE, and other errors, are left to the
 * driver to report as it always did. */
static int check_open(struct filesystem *fs, const char *relative, unsigned flags,
                      const struct cred *c)
{
    struct file_info info;
    int err = writes(flags) ? agent_check(fs, relative, c, true) : 0;
    if (err == 0)
        err = check_traverse(fs, relative, c);
    if (err < 0)
        return err;
    err = fs->ops->stat(fs, relative, &info);
    if (err == -ENOENT)
        return (flags & FILE_CREATE) ? check_create(fs, relative, c) : 0;
    if (err == -ENOTDIR)
        return 0;                       /* the driver says so */
    if (err < 0)
        return err;                     /* the rights can't be read: refused, never
                                         * waved through (audit 9, K1005) */
    if ((flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE))
        return 0;                       /* the driver says -EEXIST */
    unsigned want = ((flags & FILE_READ) ? ACCESS_READ : 0) |
                    ((flags & (FILE_WRITE | FILE_TRUNCATE | FILE_APPEND)) ? ACCESS_WRITE : 0);
    return want ? cred_check(c, &info, want) : 0;
}

/*
 * Lock held. "Protected regular files" (Linux's fs.protected_regular=1;
 * audit 9, K1014): an open that may create (FILE_CREATE without
 * FILE_EXCLUSIVE) finds the file there already, in a sticky folder anyone
 * may write (/tmp, /dev/shm), owned by another account than the caller
 * and than the folder: someone planted it under a name the caller meant
 * to make. Refused (-EACCES), root included - root's careless "create
 * /tmp/x" is exactly what a planted file aims at.
 */
static int check_planted(struct filesystem *fs, const char *relative,
                         const struct file_info *file, const struct cred *c)
{
    if (file->type != FILE_TYPE_FILE || file->uid == c->uid)
        return 0;
    char parent[FILE_PATH_MAX];
    parent_of(relative, parent);
    struct file_info dir;
    if (fs->ops->stat(fs, parent, &dir) < 0)
        return 0;                       /* the open says what is wrong */
    bool open_sticky = (dir.mode & 01000) && (dir.mode & 0002);
    return open_sticky && file->uid != dir.uid ? -EACCES : 0;
}

/* Lock held. May `c` make a FILE_UNNAMED file in the folder `relative`?
 * The agent rule for writing there, search on the way, and write and
 * search on the folder itself (what a new name in it would need). */
static int check_unnamed(struct filesystem *fs, const char *relative, const struct cred *c)
{
    int err = agent_check(fs, relative, c, true);
    return err < 0 ? err : check_path(fs, relative, c, ACCESS_WRITE | ACCESS_EXEC);
}

/* --------------------------------------------------------------- links -- */

/*
 * Linux's "protected symlinks": in a sticky folder anyone may write (like
 * /tmp), a link is followed only by its owner, or if it is the folder
 * owner's. Otherwise anyone could leave a link there under a name another
 * account - root above all - is about to use, and send it anywhere. Root
 * is held to it too: that is the point.
 */
static bool may_follow(const struct cred *c, const struct file_info *dir,
                       const struct file_info *link)
{
    if (!(dir->mode & FILE_MODE_STICKY) || !(dir->mode & FILE_MODE_OTHER_W))
        return true;
    return link->uid == c->uid || link->uid == dir->uid;
}

/*
 * Is the normalised `path` (no link in it but maybe its last part) a
 * symbolic link? Then its target goes into `target` (FILE_PATH_MAX) and
 * the answer is 1. 0: not a link - or nothing there, or nothing that can
 * be looked at: the operation itself will say so. -EACCES: the caller may
 * not get to it (x on the folders above, as for any file) or not follow
 * it (may_follow).
 */
static int link_at(const char *path, const struct cred *c, char *target)
{
    char normal[FILE_PATH_MAX];
    strlcpy(normal, path, sizeof normal);
    struct filesystem *fs;
    const char *relative;
    if (resolve(normal, &fs, &relative) < 0)
        return 0;
    int result = 0;
    /* A file system without links has none to look for: nothing to ask
     * it (so FAT paths cost no extra disk reads). A filesystem's root
     * (a mount point) is never a link. */
    if (fs->ops->readlink != NULL && *relative != '\0') {
        mutex_lock(&fs->lock);
        struct file_info info, dir;
        if (fs->ops->stat(fs, relative, &info) == 0 && info.type == FILE_TYPE_LINK) {
            char parent[FILE_PATH_MAX];
            parent_of(relative, parent);
            result = cred_is_root(c) ? 0 : check_traverse(fs, relative, c);
            if (result == 0)
                result = fs->ops->stat(fs, parent, &dir);
            if (result == 0 && !may_follow(c, &dir, &info))
                result = -EACCES;
            if (result == 0) {
                int n = fs->ops->readlink(fs, relative, target, FILE_PATH_MAX);
                result = n < 0 ? n : n == 0 ? -ENOENT : 1;
            }
        }
        mutex_unlock(&fs->lock);
    }
    release(fs);
    return result;
}

int vfs_realpath(const char *path, bool follow_last, char *out)
{
    int err = vfs_normalize(path, out);
    if (err < 0)
        return err;
    char *work = kmalloc(4 * FILE_PATH_MAX);
    if (work == NULL)
        return -ENOMEM;
    char *prefix = work, *target = work + FILE_PATH_MAX, *joined = work + 2 * FILE_PATH_MAX;
    struct cred cred = cred_current();
    unsigned followed = 0;
    /* out[0..end) is known to hold no link; out[end] is '/' or the end. */
    size_t end = 0;
    while (out[end] != '\0' && out[end + 1] != '\0') {
        size_t next = end + 1;
        while (out[next] != '\0' && out[next] != '/')
            next++;
        if (out[next] == '\0' && !follow_last)
            break;
        memcpy(prefix, out, next);
        prefix[next] = '\0';
        int found = link_at(prefix, &cred, target);
        if (found < 0) {
            err = found;
            break;
        }
        if (found == 0) {
            end = next;
            continue;
        }
        if (++followed > LINK_FOLLOW_MAX) {
            err = -ELOOP;
            break;
        }
        /* The target in place of the link: absolute from "/", relative
         * from the link's folder (out[0..end)), then the rest. Its ".."
         * parts are taken on the text - right, since that folder holds no
         * link. Then the new path is walked again from the start. */
        size_t n;
        if (target[0] == '/') {
            n = (size_t)ksnprintf(joined, 2 * FILE_PATH_MAX, "%s%s", target, out + next);
        } else {
            out[end] = '\0';
            n = (size_t)ksnprintf(joined, 2 * FILE_PATH_MAX, "%s/%s%s", out, target,
                                  out + next);
        }
        err = n >= 2 * FILE_PATH_MAX ? -ENAMETOOLONG : vfs_normalize(joined, out);
        if (err < 0)
            break;
        end = 0;
    }
    kfree(work);
    return err;
}

/* ------------------------------------------------------------ mounting -- */

void vfs_filesystem_init(struct filesystem *fs, const struct fs_ops *ops,
                         const char *type, void *data)
{
    fs->ops = ops;
    fs->type = type;
    fs->data = data;
    fs->device = NULL;
    fs->read_only = false;
    fs->unnamed_files = false;
    fs->ignore_case = false;
    fs->one_name = false;               /* the driver says so, if it can */
    fs->names = 0;
    fs->volume_serial = 0;
    fs->open_files = 0;
    fs->users = 0;
    fs->sync_users = 0;
    fs->serial = 0;
    fs->private_dir = NULL;
    mutex_init(&fs->lock, "filesystem");
}

/* Mount serials (struct filesystem's serial), never 0, never reused. */
static uint64_t next_serial(void)
{
    static uint64_t last;
    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

static int stat_locked(struct filesystem *fs, const char *relative, const struct cred *c,
                       struct file_info *out);

/*
 * Add a mount (or bind) at the normalised `path`, covering the folder
 * `under` of file system `under_fs` (NULL for "/"): under_fs->lock held,
 * the folder checked to be there. Refused (-EBUSY) if something is
 * mounted at that path already, or on that very folder by another
 * spelling (a bind shows it elsewhere too), or `fs` is mounted already;
 * -ENOSPC when the table is full. Takes mount_lock.
 */
static int add_mount(const char *path, struct filesystem *fs, const char *root, bool bind,
                     struct filesystem *under_fs, const char *under)
{
    int err = 0;
    mutex_lock(&mount_lock);
    if (mount_count == MAX_MOUNTS)
        err = -ENOSPC;
    for (size_t i = 0; i < mount_count && err == 0; i++) {
        size_t n = under != NULL ? strlen(under) + 1 : 0;
        if (strcmp(mounts[i].path, path) == 0 || (!bind && !mounts[i].bind && mounts[i].fs == fs) ||
            (under_fs != NULL && mounts[i].under_fs == under_fs &&
             same_names(under_fs, mounts[i].under, under, n)))
            err = -EBUSY;
    }
    if (err == 0) {
        struct mount *m = &mounts[mount_count++];
        strlcpy(m->path, path, sizeof m->path);
        m->fs = fs;
        strlcpy(m->root, root, sizeof m->root);
        m->bind = bind;
        m->under_fs = under_fs;
        strlcpy(m->under, under != NULL ? under : "", sizeof m->under);
        /* Nobody reaches a new fs before this: no fs->lock needed. */
        if (!bind)
            fs->serial = next_serial();
    }
    mutex_unlock(&mount_lock);
    return err;
}

/*
 * Mount (or bind) at the normalised `normal`, which must be an existing
 * folder: found, checked and added with the lock of the file system it
 * lies on held - so a rmdir or rename of it (which take that lock and
 * then look at the mount table) either finishes before, and the folder
 * is not there, or comes after and finds it covered (G5).
 */
static int mount_on_folder(const char *normal, struct filesystem *fs, const char *root,
                           bool bind)
{
    char place[FILE_PATH_MAX];
    strlcpy(place, normal, sizeof place);
    struct filesystem *under_fs;
    const char *under;
    int err = resolve(place, &under_fs, &under);
    if (err < 0)
        return err;
    struct cred cred = cred_current();
    struct file_info info;
    mutex_lock(&under_fs->lock);
    err = stat_locked(under_fs, under, &cred, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    /* Never over the security store, a folder in it, or one that holds
     * it (G8): a mount there would hide the real store behind another
     * file system's folder, where the guard's marker isn't - and root's
     * programs could write "the accounts" there. The guard knows the
     * store by its marker, however the path is spelled. */
    if (err == 0)
        err = security_store_guard(under_fs, under);
    if (err == 0)
        err = add_mount(normal, fs, root, bind, under_fs, under);
    mutex_unlock(&under_fs->lock);
    release(under_fs);
    return err;
}

int vfs_mount(const char *path, struct filesystem *fs)
{
    if (path == NULL || fs == NULL)
        return -EINVAL;
    char normal[FILE_PATH_MAX];
    int err = vfs_realpath(path, true, normal);
    if (err < 0)
        return err;

    /* Except for the very first ("/"), the mount point must be an
     * existing directory. */
    mutex_lock(&mount_lock);
    bool first = mount_count == 0;
    mutex_unlock(&mount_lock);
    if (first)
        err = strcmp(normal, "/") == 0 ? add_mount(normal, fs, "", false, NULL, NULL) : -EINVAL;
    else
        err = mount_on_folder(normal, fs, "", false);
    if (err == 0)
        block_changed();                /* the Disks app shows mount points */
    return err;
}

/* fs->lock held: is `relative` an existing folder? */
static int folder_there(struct filesystem *fs, const char *relative)
{
    struct cred cred = cred_current();
    struct file_info info;
    int err = stat_locked(fs, relative, &cred, &info);
    return err < 0 ? err : info.type != FILE_TYPE_DIR ? -ENOTDIR : 0;
}

/* Remove the mount at `path` again (a bind whose folder went meanwhile). */
static void remove_mount_at(const char *path);

int vfs_bind(const char *path, const char *target)
{
    if (path == NULL || target == NULL)
        return -EINVAL;
    char normal[FILE_PATH_MAX], inside[FILE_PATH_MAX];
    int err = vfs_realpath(path, true, normal);
    if (err == 0)
        err = vfs_realpath(target, true, inside);
    if (err < 0)
        return err;
    if (strcmp(normal, "/") == 0 || below(inside, normal) != NULL)
        return -EINVAL;                 /* not the root; not into itself */

    struct filesystem *fs;
    const char *relative;
    err = resolve(inside, &fs, &relative);     /* rewrites `inside`... */
    if (err < 0)
        return err;
    char root[FILE_PATH_MAX];
    strlcpy(root, relative, sizeof root);      /* ...so keep a copy */
    mutex_lock(&fs->lock);
    err = folder_there(fs, root);
    mutex_unlock(&fs->lock);

    /* The place it is shown at: checked and added as for a mount. */
    if (err == 0)
        err = mount_on_folder(normal, fs, root, true);
    /* The folder it shows, once more, now that it is in the table: a
     * rmdir or rename of it before that went unseen (holds_bind_root),
     * one after it can't happen. Gone meanwhile: undone. (Never both
     * file systems' locks at once: no order between them.) */
    if (err == 0) {
        mutex_lock(&fs->lock);
        err = folder_there(fs, root);
        mutex_unlock(&fs->lock);
        if (err < 0)
            remove_mount_at(normal);
    }
    release(fs);
    /* A folder shown elsewhere is a mount point too: the Disks app, and
     * the firewall's thread, which keeps its rules in /home - /home
     * moving onto a disk is a bind (K425). */
    if (err == 0)
        block_changed();
    return err;
}

/* Bumped whenever an entry leaves the mount table (the ones after it move
 * down): a walk by index that let mount_lock go starts again (K1016). */
static uint64_t mounts_removed;

/* Remove mount i (mount_lock held, no users). Returns the filesystem. */
static struct filesystem *remove_mount(size_t i)
{
    struct filesystem *fs = mounts[i].fs;
    for (size_t j = i; j + 1 < mount_count; j++)
        mounts[j] = mounts[j + 1];
    mount_count--;
    mounts_removed++;
    return fs;
}

static void remove_mount_at(const char *path)
{
    mutex_lock(&mount_lock);
    for (size_t i = 0; i < mount_count; i++) {
        if (strcmp(mounts[i].path, path) == 0) {
            remove_mount(i);
            break;
        }
    }
    mutex_unlock(&mount_lock);
}

static int unmount(const char *path, const char *discard_reason)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_realpath(path, true, normal);
    if (err < 0)
        return err;
    if (strcmp(normal, "/") == 0)
        return -EBUSY;

    /* Its idle page caches (mm/page_cache.h) each keep a file open there:
     * they go first, their pages cleared - an encrypted volume being
     * locked, a USB stick pulled out leave nothing of their files in RAM,
     * and a volume mounted again later starts with no pages. */
    mutex_lock(&mount_lock);
    struct filesystem *cached = NULL;
    for (size_t i = 0; i < mount_count; i++)
        if (!mounts[i].bind && strcmp(mounts[i].path, normal) == 0)
            cached = mounts[i].fs;
    mutex_unlock(&mount_lock);
    if (cached != NULL) {
        page_cache_drop_idle(cached, NULL, NULL);      /* (only compared) */
        /* Forced: changes kept because they could not be written (K372)
         * go too - lost, and the log says which. */
        if (discard_reason != NULL)
            page_cache_discard_kept(cached, discard_reason);
    }

    /*
     * A filesystem in use can't be unmounted (-EBUSY) - but a reference
     * held only by the background flusher's vfs_sync_all is not "in use":
     * it ends within moments, so wait for it instead of failing an
     * `umount` that merely collided with the 5-second sync. Bounded, so a
     * sync stuck on a dead disk still yields -EBUSY eventually.
     */
    struct filesystem *fs = NULL;
    for (unsigned waits = 0;; waits++) {
        mutex_lock(&mount_lock);
        bool syncing = false;
        for (size_t i = 0; i < mount_count; i++)
            if (strcmp(mounts[i].path, normal) == 0)
                syncing = mounts[i].fs->users > 0 &&
                          mounts[i].fs->users == mounts[i].fs->sync_users;
        if (!syncing || waits >= 3000)
            break;                      /* mount_lock stays held */
        mutex_unlock(&mount_lock);
        thread_sleep_ms(1);
    }
    err = -EINVAL;                      /* nothing mounted there */
    for (size_t i = 0; i < mount_count; i++) {
        if (strcmp(mounts[i].path, normal) != 0)
            continue;
        if (mounts[i].bind) {
            /*
             * Only a view goes away: files opened through it hold the
             * filesystem itself, which stays mounted where it is. Unless
             * something is mounted inside the view.
             */
            err = 0;
            for (size_t j = 0; j < mount_count && err == 0; j++)
                if (j != i && below(mounts[j].path, normal) != NULL)
                    err = -EBUSY;
            if (err == 0)
                remove_mount(i);
            mutex_unlock(&mount_lock);
            if (err == 0)
                block_changed();        /* (as vfs_bind: K425) */
            return err;
        }
        err = mounts[i].fs->users > 0 ? -EBUSY : 0;
        /* A bind mount still shows part of it? */
        for (size_t j = 0; j < mount_count && err == 0; j++)
            if (j != i && mounts[j].bind && mounts[j].fs == mounts[i].fs)
                err = -EBUSY;
        /* Something mounted inside it? */
        for (size_t j = 0; j < mount_count && err == 0; j++)
            if (j != i && below(mounts[j].path, normal) != NULL)
                err = -EBUSY;
        if (err == 0)
            fs = remove_mount(i);
        break;
    }
    mutex_unlock(&mount_lock);
    if (fs == NULL) {
        /* Busy because of changes that can't be written (K372)? Say so:
         * the person decides (retry the disk, or let them go). */
        size_t kept = err == -EBUSY && cached != NULL ? page_cache_kept_pages(cached) : 0;
        if (kept > 0)
            klog_warn("vfs: %s stays mounted: %lu KiB of changes made through mappings could "
                      "not be written and are kept in memory (every sync tries them again)",
                      normal, (unsigned long)(kept * (PAGE_SIZE / 1024)));
        return err;
    }

    /* No open files, so no file locks: each is held by an open. */
    KASSERT(vfs_lock_count(fs) == 0);
    mutex_lock(&fs->lock);
    fs->ops->unmount(fs);
    mutex_unlock(&fs->lock);
    kfree(fs);
    block_changed();
    return 0;
}

int vfs_unmount(const char *path)
{
    return unmount(path, NULL);
}

size_t vfs_discard_kept_changes(const char *path, const char *reason)
{
    struct filesystem *fs = vfs_mounted_at(path);
    /* (Only compared and passed on: page_cache_discard_kept touches
     * caches of it, each holding opens that keep it mounted.) */
    return fs != NULL ? page_cache_discard_kept(fs, reason != NULL ? reason : "by force") : 0;
}

struct filesystem *vfs_mounted_at(const char *path)
{
    char normal[FILE_PATH_MAX];
    if (vfs_realpath(path, true, normal) < 0)
        return NULL;
    mutex_lock(&mount_lock);
    struct filesystem *fs = NULL;
    for (size_t i = 0; i < mount_count && fs == NULL; i++)
        if (strcmp(mounts[i].path, normal) == 0)
            fs = mounts[i].fs;
    mutex_unlock(&mount_lock);
    return fs;
}

bool vfs_mount_at_index(size_t n, char *path_out, struct filesystem **fs_out)
{
    mutex_lock(&mount_lock);
    bool ok = false;
    for (size_t i = 0; i < mount_count; i++) {
        if (mounts[i].bind || n-- != 0)
            continue;
        strlcpy(path_out, mounts[i].path, FILE_PATH_MAX);
        *fs_out = mounts[i].fs;
        ok = true;
        break;
    }
    mutex_unlock(&mount_lock);
    return ok;
}

/* Where the filesystem `fs` is mounted normally (mount_lock held). */
static const char *mount_path_of(const struct filesystem *fs)
{
    for (size_t i = 0; i < mount_count; i++)
        if (!mounts[i].bind && mounts[i].fs == fs)
            return mounts[i].path;
    return NULL;
}

bool vfs_bind_at_index(size_t n, char *path_out, char *target_out)
{
    mutex_lock(&mount_lock);
    bool ok = false;
    for (size_t i = 0; i < mount_count; i++) {
        if (!mounts[i].bind || n-- != 0)
            continue;
        strlcpy(path_out, mounts[i].path, FILE_PATH_MAX);
        const char *base = mount_path_of(mounts[i].fs);
        if (base == NULL)
            base = "?";
        ksnprintf(target_out, FILE_PATH_MAX, "%s%s%s", strcmp(base, "/") == 0 ? "" : base,
                  "/", mounts[i].root);
        ok = true;
        break;
    }
    mutex_unlock(&mount_lock);
    return ok;
}

/* vfs_unmount_all and vfs_unmount_all_but: every volume but the root (and
 * `keep`, if not NULL: left mounted and not counted). */
static int unmount_all(const char *keep)
{
    int failures = 0;                   /* tries that failed */
    /* Deepest first: later mounts can be inside earlier ones. */
    for (;;) {
        char path[FILE_PATH_MAX];
        size_t at = 0;
        mutex_lock(&mount_lock);
        for (size_t i = mount_count; i-- > 1 && at == 0;)
            if (keep == NULL || strcmp(mounts[i].path, keep) != 0)
                at = i;
        if (at != 0)
            strlcpy(path, mounts[at].path, sizeof path);
        mutex_unlock(&mount_lock);
        if (at == 0)
            break;
        /* Power-off: changes that still can't be written are lost now
         * anyway - said, and the volume unmounted cleanly (K372). */
        if (unmount(path, "Kovalen is shutting down") < 0) {
            /* In use: at least write its data; leave it mounted. */
            failures++;
            mutex_lock(&mount_lock);
            /* Move it to the front of the non-root mounts so the loop
             * moves on to the others (it is found again by its path: the
             * list may have changed while the lock was not held). */
            for (size_t i = mount_count; i-- > 1;) {
                if (strcmp(mounts[i].path, path) != 0)
                    continue;
                for (; i > 1; i--) {
                    struct mount t = mounts[i];
                    mounts[i] = mounts[i - 1];
                    mounts[i - 1] = t;
                }
                break;
            }
            mutex_unlock(&mount_lock);
            if ((size_t)failures >= MAX_MOUNTS)
                break;
        }
    }
    /* K1104: the result counts - "its data is written" only if it was. */
    bool synced = vfs_sync_all() == 0;
    /* What stays mounted. A read-only volume in use is no loss - it has
     * nothing to write - and is normal: the programs still running (at
     * least process 1, at shutdown) are mapped from their files on the
     * boot image (debt K90). A writable one is reported. */
    int busy = 0;
    mutex_lock(&mount_lock);
    for (size_t i = 1; i < mount_count; i++) {
        if (keep != NULL && strcmp(mounts[i].path, keep) == 0)
            continue;
        if (!mounts[i].fs->read_only) {
            kprintf("vfs: %s is still in use; %s, it stays mounted\n", mounts[i].path,
                    synced ? "its data is written" : "writing the volumes' data failed");
            busy++;
        }
    }
    mutex_unlock(&mount_lock);
    return busy;
}

int vfs_unmount_all(void)
{
    return unmount_all(NULL);
}

int vfs_unmount_all_but(const char *keep)
{
    return unmount_all(keep);
}

/* ------------------------------------------------- write access (K90) -- */

/*
 * One entry per file that is open for writing or is a running program's
 * image: count > 0 is the number of opens that write it, count < 0 the
 * number of programs running from it. Files are told apart like the page
 * cache does (fs, node: every open of a FAT, exFAT, ramfs or bootfs file
 * has the same node; NTFS is read-only and never listed).
 *
 * Entries are made as needed and hashed by (fs, node) (audit 9, K1004).
 * Until then a fixed table of 256 served the whole machine: one account
 * holding 256 files open for writing (two programs' handles) made every
 * other open for writing - other people's saves, the security store, the
 * logs - and every start of an installed app fail. Now there is no shared
 * limit to fill: each entry stands for at least one open handle or one
 * running program, so what an account can take is bounded by its own
 * process and handle limits (proc: 128 processes of 128 handles), and an
 * entry is a few dozen bytes. Only a real shortage of memory refuses.
 */
#define WRITE_ACCESS_BUCKETS 256

struct write_access {
    struct write_access *next;
    struct filesystem   *fs;
    void                *node;
    int32_t              count;
};
static struct write_access *write_access_table[WRITE_ACCESS_BUCKETS];
static uint64_t write_access_entries;       /* for the tests */
static struct spinlock write_access_lock = SPINLOCK_INIT("write access");

static struct write_access **write_access_bucket(struct filesystem *fs, void *node)
{
    uint64_t h = ((uintptr_t)fs >> 4) * 0x9E3779B97F4A7C15ull ^ (uintptr_t)node >> 4;
    h *= 0xC2B2AE3D27D4EB4Full;
    return &write_access_table[(h >> 32) % WRITE_ACCESS_BUCKETS];
}

/* The entry for (fs, node), or NULL. Lock held. */
static struct write_access *write_access_find(struct filesystem *fs, void *node)
{
    for (struct write_access *w = *write_access_bucket(fs, node); w != NULL; w = w->next)
        if (w->fs == fs && w->node == node)
            return w;
    return NULL;
}

/* +1 (an open that writes) or -1 (a running program); -ETXTBSY if the
 * other kind holds the file, -ENOMEM if there is no memory for an entry. */
static int write_access_add(struct vfs_file *file, int delta)
{
    if (file->fs->read_only || file->type != FILE_TYPE_FILE)
        return 0;
    struct write_access *fresh = NULL;
    for (;;) {
        spin_lock(&write_access_lock);
        struct write_access *w = write_access_find(file->fs, file->node);
        if (w == NULL && fresh != NULL) {
            /* Made outside the lock (no allocation under a spinlock). */
            struct write_access **bucket = write_access_bucket(file->fs, file->node);
            fresh->fs = file->fs;
            fresh->node = file->node;
            fresh->count = 0;
            fresh->next = *bucket;
            *bucket = fresh;
            write_access_entries++;
            w = fresh;
            fresh = NULL;
        }
        if (w != NULL) {
            int err = 0;
            if ((delta > 0 && w->count < 0) || (delta < 0 && w->count > 0))
                err = -ETXTBSY;
            else
                w->count += delta;
            /* A refused first use leaves no empty entry behind. */
            bool drop = w->count == 0;
            if (drop) {
                struct write_access **at = write_access_bucket(file->fs, file->node);
                while (*at != w)
                    at = &(*at)->next;
                *at = w->next;
                write_access_entries--;
            }
            spin_unlock(&write_access_lock);
            kfree(fresh);                   /* someone else made it first */
            if (drop)
                kfree(w);
            return err;
        }
        spin_unlock(&write_access_lock);
        fresh = kmalloc(sizeof *fresh);
        if (fresh == NULL)
            return -ENOMEM;
    }
}

static void write_access_drop(struct vfs_file *file, int delta)
{
    if (file->fs->read_only || file->type != FILE_TYPE_FILE)
        return;
    spin_lock(&write_access_lock);
    struct write_access *w = write_access_find(file->fs, file->node);
    KASSERT(w != NULL && (delta > 0 ? w->count > 0 : w->count < 0));
    bool drop = false;
    if (w != NULL) {
        w->count -= delta;
        drop = w->count == 0;
        if (drop) {
            struct write_access **at = write_access_bucket(file->fs, file->node);
            while (*at != w)
                at = &(*at)->next;
            *at = w->next;
            write_access_entries--;
        }
    }
    spin_unlock(&write_access_lock);
    if (drop)
        kfree(w);
}

uint64_t vfs_write_access_entries(void)
{
    spin_lock(&write_access_lock);
    uint64_t n = write_access_entries;
    spin_unlock(&write_access_lock);
    return n;
}

int vfs_deny_write(struct vfs_file *file)
{
    return write_access_add(file, -1);
}

void vfs_allow_write(struct vfs_file *file)
{
    write_access_drop(file, -1);
}

/* Count `file` (an open that writes) in the table: -ETXTBSY while the
 * file runs. Dropped again when the open goes (file_destroy). */
static int vfs_take_write_access(struct vfs_file *file)
{
    if (file->write_access)
        return 0;
    int err = write_access_add(file, +1);
    if (err == 0)
        file->write_access = true;
    return err;
}

/* ----------------------------------------------------------- open files -- */

static struct page_cache *lock_cache_and_fs(struct vfs_file *file);

static void file_destroy(struct kobject *object)
{
    struct vfs_file *file = vfs_file_from_object(object);
    struct filesystem *fs = file->fs;
    /* Its file locks go with the open (fs/lock.h), waking their waiters. */
    vfs_lock_release_file(file);
    if (file->write_access)
        write_access_drop(file, +1);
    /* The last handle to this open is gone: what shared mappings of the
     * file changed is written now (mm/page_cache.h), before the lock. A
     * close can't answer an error: if they can't be written, the cache
     * keeps them (K372) and the log says so - a later file sync or
     * MEMORY_SYNC of the file answers -EIO while it lasts. */
    if (file->type == FILE_TYPE_FILE) {
        struct page_cache *pc = page_cache_find(file);
        if (pc != NULL) {
            /* (flush: a failure owed to the file's next sync stays owed -
             * this close can't answer it, K1711) */
            int err = page_cache_flush(pc);
            if (err < 0 && (file->flags & FILE_WRITE))
                klog_warn("vfs: closing %s: changes made to it through a mapping could not "
                          "be written (%s); they are kept in memory and tried again at every "
                          "sync", file->path != NULL ? file->path : "a file", error_name(err));
            page_cache_put(pc);
        }
    }
    mutex_lock(&fs->lock);
    fs->ops->close(file);
    fs->open_files--;
    mutex_unlock(&fs->lock);
    release(fs);
    kfree(file->path);
    kfree(file);
}

/* A program closed one of its handles to this open: POSIX locks (K237)
 * are the program's, and go with ANY of its handles to the file. */
static void file_handle_closed_by(struct kobject *object, int64_t pid)
{
    vfs_lock_release_process((struct vfs_file *)object, pid);
}

static const struct kobject_ops file_ops = {
    .destroy = file_destroy,
    .handle_closed_by = file_handle_closed_by,
};

struct vfs_file *vfs_file_from_object(struct kobject *object)
{
    KASSERT(object->type == KOBJECT_FILE);
    return (struct vfs_file *)object;
}

/* Confined lookups (below): what open_at checks for one, under the lock. */
struct beneath;
static int beneath_check_locked(struct filesystem *fs, const char *relative,
                                const struct beneath *b);

/* vfs_open; with `b`, the open of a confined lookup (vfs_open_beneath):
 * `path` is then taken as it is - links already resolved, never followed
 * again - and must still lie beneath b's folder when the lock is held. */
static int open_at(const char *path, unsigned flags, const struct beneath *b,
                   struct vfs_file **out)
{
    if (flags & ~FILE_OPEN_FLAGS_ALL)
        return -EINVAL;
    if ((flags & (FILE_TRUNCATE | FILE_APPEND)) && !(flags & FILE_WRITE))
        return -EINVAL;
    if ((flags & FILE_PRIVATE) && !(flags & FILE_CREATE))
        return -EINVAL;
    if ((flags & FILE_EXCLUSIVE) && !(flags & FILE_CREATE))
        return -EINVAL;
    /* FILE_UNNAMED (K246): a new file in the folder `path`, opened for
     * writing (and maybe reading), nothing else. */
    if ((flags & FILE_UNNAMED) &&
        (!(flags & FILE_WRITE) || (flags & ~(FILE_UNNAMED | FILE_READ | FILE_WRITE))))
        return -EINVAL;
    /* FILE_NO_LINKS: a folder, read only (it is a base, not a file). */
    if ((flags & FILE_NO_LINKS) &&
        ((flags & (FILE_READ | FILE_DIRECTORY)) != (FILE_READ | FILE_DIRECTORY) ||
         (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_APPEND | FILE_EXCLUSIVE |
                   FILE_UNNAMED | FILE_FROM_MEDIA))))
        return -EINVAL;
    /* FILE_FROM_MEDIA (K4): for reading only. */
    if ((flags & FILE_FROM_MEDIA) &&
        (!(flags & FILE_READ) || (flags & ~(FILE_FROM_MEDIA | FILE_READ | FILE_NOFOLLOW))))
        return -EINVAL;

    char normal[FILE_PATH_MAX];
    struct filesystem *fs;
    const char *relative;
    /* The last part is followed, but not with FILE_NOFOLLOW (then the
     * driver says -ELOOP for a link) nor when creating a new file only
     * (then a link there is a name already taken: -EEXIST). */
    bool follow = !(flags & FILE_NOFOLLOW) &&
                  !((flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE));
    int err = b != NULL ? vfs_normalize(path, normal) : vfs_realpath(path, follow, normal);
    if (err < 0)
        return err;
    /* The real path, kept: the execution policy judges it, and vfs_readdir
     * needs it (resolve() rewrites `normal` for a bind mount). */
    size_t path_size = strlen(normal) + 1;
    char *real = kmalloc(path_size);
    if (real == NULL)
        return -ENOMEM;
    memcpy(real, normal, path_size);
    err = resolve(normal, &fs, &relative);
    if (err < 0) {
        kfree(real);
        return err;
    }
    if (fs->read_only && writes(flags)) {
        release(fs);
        kfree(real);
        return -EROFS;
    }
    if ((flags & FILE_FROM_MEDIA) && fs->device != NULL && !fs->ops->reads_from_media) {
        release(fs);
        kfree(real);
        return -ENOSYS;
    }

    struct vfs_file *file = kzalloc(sizeof *file);
    if (file == NULL) {
        release(fs);
        kfree(real);
        return -ENOMEM;
    }
    file->path = real;
    kobject_init(&file->object, KOBJECT_FILE, &file_ops);
    file->fs = fs;
    file->flags = flags;
    mutex_init(&file->lock, "open file");

    /*
     * FILE_TRUNCATE is not the driver's: it opens the file as it is (told
     * VFS_OPEN_EMPTYING, so FAT and exFAT skip the check of the cluster
     * chain a file about to be emptied doesn't need - K20: that is how a
     * damaged file gets replaced), and the emptying is a truncate to 0
     * afterwards, below, as vfs_truncate does it: the page cache's lock,
     * then the file system's, and the cache forgets its pages before
     * either is let go - so no sync can write a mapping's old changes
     * back between the file being emptied and the cache knowing it.
     */
    bool empty = (flags & FILE_TRUNCATE) != 0;
    unsigned driver_flags = empty ? (flags & ~FILE_TRUNCATE) | VFS_OPEN_EMPTYING : flags;
    struct cred cred = cred_current();
    mutex_lock(&fs->lock);
    file->private_listing = fs->private_dir != NULL && strcmp(relative, fs->private_dir) == 0;
    err = b != NULL ? beneath_check_locked(fs, relative, b) : 0;
    if (err == 0 && (flags & FILE_UNNAMED)) {
        /* Only a driver that makes such files (struct filesystem); the
         * rest would open the folder itself. Adding a file to the folder
         * needs what adding a name does: write and search on it. */
        if (!fs->unnamed_files)
            err = -EINVAL;      /* (Kovalen has no EOPNOTSUPP) */
        else if (!cred_is_root(&cred))
            err = check_unnamed(fs, relative, &cred);
    } else if (err == 0 && !cred_is_root(&cred)) {
        err = check_open(fs, relative, flags, &cred);
    }
    if (err == 0 && (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE)))
        err = security_store_guard(fs, relative);   /* root included (S4) */
    /* Will this open make the file? (For FILE_PRIVATE and the planted-file
     * rule; under the lock, so the answer holds until the open.) */
    bool creating = false;
    if (err == 0 && (flags & FILE_CREATE) && !(flags & FILE_UNNAMED)) {
        struct file_info there;
        int s = fs->ops->stat(fs, relative, &there);
        creating = s == -ENOENT;
        if (s == 0 && !(flags & FILE_EXCLUSIVE))
            err = check_planted(fs, relative, &there, &cred);
    }
    if (err == 0)
        err = fs->ops->open((driver_flags & FILE_CREATE) ? touched(fs) : fs, relative,
                            driver_flags, file);
    if (err == 0 && creating && (flags & FILE_PRIVATE) && fs->ops->chmod != NULL &&
        file->type == FILE_TYPE_FILE) {
        /* Still under the lock that made it: nobody else has opened it.
         * If its mode can't be set it goes again - never left wider than
         * asked (K1013). FAT and exFAT keep no rights per file: their
         * chmod takes only the read-only bit, which 0600 leaves off. */
        int m = fs->ops->chmod(fs, relative, 0600);
        if (m < 0 && m != -ENOSYS) {
            fs->ops->close(file);
            if (fs->ops->unlink != NULL)
                fs->ops->unlink(touched(fs), relative);
            err = m;
        }
    }
    if (err == 0) {
        fs->open_files++;
        bool is_dir = file->type == FILE_TYPE_DIR;
        if ((flags & FILE_DIRECTORY) && !is_dir)
            err = -ENOTDIR;
        else if (is_dir && (flags & (FILE_WRITE | FILE_TRUNCATE)))
            err = -EISDIR;
        /* Not a running program's file (K90): checked before anything
         * is emptied. */
        else if (!is_dir && writes(flags))
            err = vfs_take_write_access(file);
        if (err < 0) {
            fs->ops->close(file);
            fs->open_files--;
        }
    }
    mutex_unlock(&fs->lock);
    if (err < 0 && file->write_access)
        write_access_drop(file, +1);
    if (err < 0) {
        kfree(file->path);
        kfree(file);
        release(fs);
        return err;
    }
    if (empty && file->type != FILE_TYPE_DIR) {
        /* (Every driver's truncate of a file that is empty already is
         * cheap and writes nothing: a new file made by this open costs no
         * disk write more.) */
        struct page_cache *pc = lock_cache_and_fs(file);
        err = fs->ops->truncate(file, 0);
        mutex_unlock(&fs->lock);
        if (pc != NULL) {
            if (err == 0)
                page_cache_truncated_locked(pc, 0);
            page_cache_unlock(pc);
            page_cache_put(pc);
        }
        if (err < 0) {
            /* No half-open file: the whole open undone (what the driver
             * emptied before it failed stays emptied, as for any failed
             * truncate). */
            vfs_close(file);
            return err;
        }
    }
    *out = file;            /* the user reference now belongs to the file */
    return 0;
}

int vfs_open(const char *path, unsigned flags, struct vfs_file **out)
{
    return open_at(path, flags, NULL, out);
}

void vfs_close(struct vfs_file *file)
{
    kobject_put(&file->object);
}

int vfs_open_for_cache(struct vfs_file *file, bool write, struct vfs_file **out,
                       char **relative_out)
{
    if (file->type != FILE_TYPE_FILE || file->path == NULL)
        return -EINVAL;
    if (write && file->fs->read_only)
        return -EROFS;
    char normal[FILE_PATH_MAX];
    if (strlcpy(normal, file->path, sizeof normal) >= sizeof normal)
        return -ENAMETOOLONG;
    size_t path_size = strlen(normal) + 1;
    struct vfs_file *reader = kzalloc(sizeof *reader);
    char *real = kmalloc(path_size);
    if (reader == NULL || real == NULL) {
        kfree(reader);
        kfree(real);
        return -ENOMEM;
    }
    memcpy(real, normal, path_size);
    struct filesystem *fs;
    const char *relative;
    int err = resolve(normal, &fs, &relative);
    if (err < 0) {
        kfree(reader);
        kfree(real);
        return err;
    }
    char *inside = NULL;
    if (fs != file->fs) {
        err = -ESTALE;                  /* (mounted over since) */
    } else if (relative_out != NULL) {
        size_t n = strlen(relative) + 1;
        inside = kmalloc(n);
        if (inside == NULL)
            err = -ENOMEM;
        else
            memcpy(inside, relative, n);
    }
    reader->path = real;
    kobject_init(&reader->object, KOBJECT_FILE, &file_ops);
    reader->fs = fs;
    reader->flags = write ? FILE_WRITE : FILE_READ;
    mutex_init(&reader->lock, "open file");
    if (err == 0) {
        /* The kernel's own open: no permission check (the caller's open
         * passed it). It must be the same file - where a driver lets an
         * open file be renamed or deleted, the name may say another one
         * now. One for writing counts in the write-access table, as any
         * open that writes (it takes over from a program's: K372). */
        mutex_lock(&fs->lock);
        err = fs->ops->open((reader->flags & FILE_CREATE) ? touched(fs) : fs, relative,
                            reader->flags, reader);
        if (err == 0) {
            fs->open_files++;
            if (reader->type != FILE_TYPE_FILE ||
                vfs_file_identity(reader) != vfs_file_identity(file))
                err = -ESTALE;
            else if (write)
                err = vfs_take_write_access(reader);
            if (err < 0) {
                fs->ops->close(reader);
                fs->open_files--;
            }
        }
        mutex_unlock(&fs->lock);
    }
    if (err < 0) {
        kfree(inside);
        kfree(real);
        kfree(reader);
        release(fs);
        return err;
    }
    *out = reader;
    if (relative_out != NULL)
        *relative_out = inside;
    return 0;
}

static uint64_t file_system_reads;

uint64_t vfs_file_system_reads(void)
{
    return __atomic_load_n(&file_system_reads, __ATOMIC_RELAXED);
}

long vfs_pread_direct(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    if (!(file->flags & FILE_READ))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    if (size == 0)
        return 0;
    if (file->fs->ops->read_wait != NULL) {
        int err = file->fs->ops->read_wait(file);   /* no lock held (vfs.h) */
        if (err < 0)
            return err;
    }
    __atomic_add_fetch(&file_system_reads, 1, __ATOMIC_RELAXED);
    if (file->fs->ops->read_without_lock)
        return file->fs->ops->read(file, offset, buffer, size);   /* (vfs.h) */
    mutex_lock(&file->fs->lock);
    long n = file->fs->ops->read(file, offset, buffer, size);
    mutex_unlock(&file->fs->lock);
    return n;
}

long vfs_pwrite_direct(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    if (!(file->flags & FILE_WRITE))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    struct filesystem *fs = file->fs;
    if (fs->read_only)
        return -EROFS;      /* (it could not have been opened for writing) */
    if (size == 0)
        return 0;
    mutex_lock(&fs->lock);
    long n = fs->ops->write(file, offset, buffer, size);
    mutex_unlock(&fs->lock);
    return n;
}

long vfs_pread(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    if (!(file->flags & FILE_READ))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    if (size == 0)
        return 0;
    /* Through the file's page cache (mm/page_cache.h): a read sees what
     * mappings wrote, and a file on a disk gets one at its first read, kept
     * after the last close, so reading it again needs no file system (debt
     * K91). Files in RAM (ramfs, bootfs) are in memory already. */
    /* FILE_FROM_MEDIA (K4): from the disk itself - no page cache, and the
     * file system's DATA reads (block_read_file_data) go to the driver
     * while it reads; its metadata still goes through the block cache. */
    if (file->flags & FILE_FROM_MEDIA) {
        struct thread *self = thread_current();
        KASSERT(self != NULL);
        self->reads_from_media++;
        long n = vfs_pread_direct(file, offset, buffer, size);
        self->reads_from_media--;
        return n;
    }
    struct page_cache *pc = page_cache_find(file);
    if (pc == NULL && file->fs->device != NULL && page_cache_get(file, &pc) < 0)
        pc = NULL;
    if (pc != NULL) {
        long n = page_cache_read(pc, offset, buffer, size);
        page_cache_put(pc);
        /* At the end (or a file whose data a driver can't give - NTFS's
         * compressed system files say -ENOSYS, at any size): the driver
         * says so itself, as before. */
        if (n != 0)
            return n;
    }
    return vfs_pread_direct(file, offset, buffer, size);
}

long vfs_read(struct vfs_file *file, void *buffer, size_t size)
{
    /* A device's wait comes before the open file's lock (vfs.h: read_wait):
     * held meanwhile, another reader or a seek of the same open file would
     * wait for it in a mutex nobody can interrupt. (vfs_pread_direct asks
     * again under it: at once, once the device is ready.) */
    if (size > 0 && (file->flags & FILE_READ) && file->type != FILE_TYPE_DIR &&
        file->fs->ops->read_wait != NULL) {
        int err = file->fs->ops->read_wait(file);
        if (err < 0)
            return err;
    }
    mutex_lock(&file->lock);
    long n = vfs_pread(file, file->position, buffer, size);
    if (n > 0)
        file->position += (uint64_t)n;
    mutex_unlock(&file->lock);
    return n;
}

/*
 * Before a write or truncate: lock the file's page cache, if it has one,
 * then the file system - and be sure there is no cache if none is
 * returned. A cache made while this waited for the lock is found under
 * the file system's lock, and any made after that reads the file only
 * once the change is done (its fills need the same lock), so it can't
 * keep the old bytes. Returns the cache (a reference, locked) or NULL.
 */
static struct page_cache *lock_cache_and_fs(struct vfs_file *file)
{
    struct page_cache *pc = page_cache_find(file);
    for (;;) {
        if (pc != NULL)
            page_cache_lock(pc);
        mutex_lock(&file->fs->lock);
        if (pc != NULL)
            return pc;
        pc = page_cache_find(file);
        if (pc == NULL)
            return NULL;
        mutex_unlock(&file->fs->lock);  /* made meanwhile: its lock first */
    }
}

/* A write at `offset` (FILE_APPEND: at the end, as Linux does even for
 * pwrite); `move`: the position follows (file->lock held). */
static long write_at(struct vfs_file *file, uint64_t offset, bool move, const void *buffer,
                     size_t size)
{
    struct filesystem *fs = file->fs;
    /* If the file has a page cache, it must get the same bytes, with no
     * fill of the old ones slipping in between (mm/page_cache.h). */
    struct page_cache *pc = lock_cache_and_fs(file);
    long n = 0;
    if (file->flags & FILE_APPEND) {
        struct file_info info;
        n = fs->ops->fstat(file, &info);
        if (n == 0)
            offset = info.size;
    }
    if (n == 0 && size > 0)
        n = fs->ops->write(file, offset, buffer, size);
    mutex_unlock(&fs->lock);
    if (pc != NULL) {
        if (n > 0)
            page_cache_wrote_locked(pc, offset, buffer, (size_t)n);
        page_cache_unlock(pc);
        page_cache_put(pc);
    }
    if (move && (n > 0 || (file->flags & FILE_APPEND)))
        file->position = offset + (uint64_t)(n > 0 ? n : 0);
    return n;
}

long vfs_write(struct vfs_file *file, const void *buffer, size_t size)
{
    if (!(file->flags & FILE_WRITE))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    mutex_lock(&file->lock);
    long n = write_at(file, file->position, true, buffer, size);
    mutex_unlock(&file->lock);
    return n;
}

long vfs_pwrite(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    if (!(file->flags & FILE_WRITE))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    mutex_lock(&file->lock);
    long n = write_at(file, offset, false, buffer, size);
    mutex_unlock(&file->lock);
    return n;
}

int64_t vfs_seek(struct vfs_file *file, int64_t offset, int whence)
{
    mutex_lock(&file->lock);
    int64_t base;
    int err = 0;
    /* Where a seek starts must be a position the answer (an int64_t) can
     * say: a file size beyond INT64_MAX - which a hostile ext4 inode can
     * claim - or a position a read moved there is -EINVAL, as a result
     * out of range is, never a cast to a negative number (G5). */
    if (file->type == FILE_TYPE_DIR) {
        /* Directories: only "back to the start". */
        err = (whence == SEEK_SET && offset == 0) ? 0 : -ESPIPE;
        base = 0;
    } else if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        err = file->position > (uint64_t)INT64_MAX ? -EINVAL : 0;
        base = err == 0 ? (int64_t)file->position : 0;
    } else if (whence == SEEK_END) {
        struct file_info info;
        mutex_lock(&file->fs->lock);
        err = file->fs->ops->fstat(file, &info);
        mutex_unlock(&file->fs->lock);
        if (err == 0 && info.size > (uint64_t)INT64_MAX)
            err = -EINVAL;
        base = err == 0 ? (int64_t)info.size : 0;
    } else {
        err = -EINVAL;
        base = 0;
    }
    int64_t result = err;
    if (err == 0) {
        if ((offset > 0 && base > INT64_MAX - offset) || base + offset < 0)
            result = -EINVAL;
        else
            result = (int64_t)(file->position = (uint64_t)(base + offset));
    }
    mutex_unlock(&file->lock);
    return result;
}

int vfs_truncate(struct vfs_file *file, uint64_t size)
{
    if (!(file->flags & FILE_WRITE))
        return -EBADF;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    struct page_cache *pc = lock_cache_and_fs(file);
    int err = file->fs->ops->truncate(file, size);
    mutex_unlock(&file->fs->lock);
    if (pc != NULL) {
        if (err == 0)
            page_cache_truncated_locked(pc, size);
        page_cache_unlock(pc);
        page_cache_put(pc);
    }
    return err;
}

/*
 * A directory entry that is a mount point (/tmp, /disk, /config) is shown
 * as what is mounted there - the owner and mode of THAT file system's
 * root, as `stat` gives - not the empty folder underneath, which nobody
 * can reach. (Unix does the same.) Called with no locks held: the stat
 * takes the mounted file system's lock, which must never be taken while
 * holding the parent's.
 */
static void show_mounted(const char *dir, struct file_entry *e)
{
    char path[FILE_PATH_MAX];
    if ((size_t)ksnprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir,
                          e->name) >= sizeof path)
        return;
    mutex_lock(&mount_lock);
    bool mounted = false;
    for (size_t i = 0; i < mount_count && !mounted; i++)
        mounted = strcmp(mounts[i].path, path) == 0;
    mutex_unlock(&mount_lock);
    struct file_info info;
    if (mounted && vfs_stat(path, &info) == 0) {
        e->type = info.type;
        e->mode = info.mode;
        e->uid = info.uid;
        e->gid = info.gid;
    }
}

int vfs_readdir(struct vfs_file *file, struct file_entry *out)
{
    if (file->type != FILE_TYPE_DIR)
        return -ENOTDIR;
    mutex_lock(&file->lock);
    mutex_lock(&file->fs->lock);
    int result = file->fs->ops->readdir(file, &file->position, out);
    if (file->private_listing) {
        /* Someone else's entry in a private folder: not shown. */
        struct cred me = cred_current();
        while (result == 1 && !cred_is_root(&me) && out->uid != me.uid) {
            memset(out, 0, sizeof *out);    /* nothing of the hidden one stays */
            result = file->fs->ops->readdir(file, &file->position, out);
        }
    }
    mutex_unlock(&file->fs->lock);
    mutex_unlock(&file->lock);
    if (result == 1)
        show_mounted(file->path, out);
    return result;
}

bool vfs_listing_keeps_place(const struct vfs_file *dir)
{
    return dir->type == FILE_TYPE_DIR && dir->fs->ops->listing_keeps_place;
}

int vfs_fstat(struct vfs_file *file, struct file_info *out)
{
    mutex_lock(&file->fs->lock);
    int err = file->fs->ops->fstat(file, out);
    mutex_unlock(&file->fs->lock);
    if (err == 0 && out->links == 0)
        out->links = 1;
    return err;
}

int vfs_file_sync(struct vfs_file *file)
{
    int result = 0;
    /* What shared mappings changed first: those pages become ordinary
     * writes of the file, which the driver's fsync then makes durable. */
    if (file->type == FILE_TYPE_FILE) {
        struct page_cache *pc = page_cache_find(file);
        if (pc != NULL) {
            if (page_cache_sync(pc) < 0)
                result = -EIO;
            page_cache_put(pc);
        }
    }
    struct filesystem *fs = file->fs;
    if (fs->read_only)
        return result;
    mutex_lock(&fs->lock);
    int err = fs->ops->fsync != NULL ? fs->ops->fsync(file)
            : fs->ops->sync != NULL  ? fs->ops->sync(fs) : 0;
    mutex_unlock(&fs->lock);
    return err < 0 ? -EIO : result;
}

int vfs_file_stamp(struct vfs_file *file, struct vfs_stamp *out)
{
    struct filesystem *fs = file->fs;
    if (fs->ops->stamp == NULL)
        return -ENOSYS;
    mutex_lock(&fs->lock);
    out->serial = fs->serial;
    int err = fs->ops->stamp(file, &out->identity, &out->changes);
    mutex_unlock(&fs->lock);
    return err;
}

bool vfs_file_has_writers(struct vfs_file *file)
{
    if (file->fs->read_only || file->type != FILE_TYPE_FILE)
        return false;
    spin_lock(&write_access_lock);
    struct write_access *w = write_access_find(file->fs, file->node);
    bool writers = w != NULL && w->count > 0;
    spin_unlock(&write_access_lock);
    return writers;
}

/* --------------------------------------------------------------- names -- */

/* Run one name operation: resolve (following a link as the last part
 * only with FOLLOW), refuse writes to read-only filesystems, call the
 * driver under its lock. */
#define FOLLOW   true
#define NOFOLLOW false
#define NAME_OP(path, follow, is_write, call)                                \
    ({                                                                       \
        char normal_[FILE_PATH_MAX];                                         \
        struct filesystem *fs;                                               \
        const char *relative;                                                \
        int err_ = lookup((path), (follow), normal_, &fs, &relative);        \
        if (err_ == 0) {                                                     \
            if ((is_write) && fs->read_only) {                               \
                err_ = -EROFS;                                               \
            } else {                                                         \
                mutex_lock(&fs->lock);                                       \
                /* Root skips the permission checks, but not this one:    \
                 * only the security service changes its store (S4). */ \
                err_ = (is_write) ? security_store_guard(fs, relative) : 0;  \
                if (err_ == 0)                                               \
                    err_ = (call);                                           \
                mutex_unlock(&fs->lock);                                     \
            }                                                                \
            release(fs);                                                     \
        }                                                                    \
        err_;                                                                \
    })

/* The caller's credentials, for the checks in NAME_OP calls. */
#define CALLER_MAY(check) (cred_is_root(&cred) ? 0 : (check))

/* Lock held: stat's check and the driver call. A file system without
 * hard links says nothing of them: one name. */
static int stat_locked(struct filesystem *fs, const char *relative, const struct cred *c,
                       struct file_info *out)
{
    int err = cred_is_root(c) ? 0 : check_traverse(fs, relative, c);
    if (err == 0)
        err = fs->ops->stat(fs, relative, out);
    if (err == 0 && out->links == 0)
        out->links = 1;
    return err;
}

int vfs_stat(const char *path, struct file_info *out)
{
    struct cred cred = cred_current();
    return NAME_OP(path, FOLLOW, false, stat_locked(fs, relative, &cred, out));
}

int vfs_stat_as(const struct cred *cred, const char *path, struct file_info *out)
{
    struct cred c = *cred;
    return NAME_OP(path, FOLLOW, false, stat_locked(fs, relative, &c, out));
}

int vfs_work_folder(const struct cred *cred, const char *path, char *out)
{
    struct file_info info;
    /* As given first: the way there is checked for `cred` too, also where
     * a link along it leads elsewhere (the resolving below goes as the
     * calling thread, which may be root starting a program as someone). */
    int err = vfs_stat_as(cred, path, &info);
    if (err == 0)
        err = vfs_realpath(path, true, out);
    if (err == 0)
        err = vfs_stat_as(cred, out, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0)
        err = cred_check(cred, &info, ACCESS_EXEC);
    return err;
}

int vfs_lstat(const char *path, struct file_info *out)
{
    struct cred cred = cred_current();
    return NAME_OP(path, NOFOLLOW, false, stat_locked(fs, relative, &cred, out));
}

/* Lock held, a folder just made at `relative`: the driver's mkdir, then
 * for FILE_PRIVATE (K1459) mode 0700 before the lock is let go - nobody
 * can open or list it before then, so it is never wider than asked for
 * an instant (a chmod afterwards left it at the default, 0755, between
 * the two calls: a program that opened it then could list the names put
 * in it later). If the mode can't be set it goes again. A volume that
 * keeps no modes (FAT, exFAT: -ENOSYS, or no chmod) makes it as always. */
static int mkdir_locked(struct filesystem *fs, const char *relative, unsigned flags)
{
    int err = fs->ops->mkdir(touched(fs), relative);
    if (err < 0 || !(flags & FILE_PRIVATE) || fs->ops->chmod == NULL)
        return err;
    int m = fs->ops->chmod(fs, relative, 0700);
    if (m < 0 && m != -ENOSYS) {
        if (fs->ops->rmdir != NULL)
            fs->ops->rmdir(touched(fs), relative);
        return m;
    }
    return 0;
}

int vfs_mkdir(const char *path)
{
    return vfs_mkdir_flags(path, 0);
}

int vfs_mkdir_flags(const char *path, unsigned flags)
{
    if (flags & ~FILE_PRIVATE)
        return -EINVAL;
    struct cred cred = cred_current();
    int err;
    return NAME_OP(path, NOFOLLOW, true,
                   *relative == '\0'                                      ? -EEXIST
                   : (err = CALLER_MAY(check_create(fs, relative, &cred))) < 0 ? err
                   : mkdir_locked(fs, relative, flags));
}

/*
 * Page caches kept after use (mm/page_cache.h, debt K91) each keep their
 * file open. Before a file is deleted or renamed, the idle ones of it go
 * (of everything inside it, for a folder): their pages must not outlive
 * the name, and an open file is busy for FAT, exFAT and the RAM file
 * system. Should the driver still find something busy - the same file by
 * another name, a name spelled in another case - every idle cache of the
 * volume goes, and the operation is tried once more.
 */
struct cached_place {
    struct filesystem *fs;
    const char        *relative;
    bool               tree;
};

static bool in_cached_place(const char *relative, void *arg)
{
    const struct cached_place *place = arg;
    size_t n = strlen(place->relative);
    return strlen(relative) >= n && same_names(place->fs, relative, place->relative, n) &&
           (relative[n] == '\0' || (place->tree && relative[n] == '/'));
}

static void drop_cached(const char *path, bool tree)
{
    char normal[FILE_PATH_MAX];
    struct filesystem *fs;
    const char *relative;
    if (lookup(path, NOFOLLOW, normal, &fs, &relative) < 0)
        return;                         /* (the operation will say why) */
    struct cached_place place = { fs, relative, tree };
    page_cache_drop_idle(fs, in_cached_place, &place);
    release(fs);
}

/* True if any went (then try again). */
static bool drop_cached_volume(const char *path)
{
    char normal[FILE_PATH_MAX];
    struct filesystem *fs;
    const char *relative;
    if (lookup(path, NOFOLLOW, normal, &fs, &relative) < 0)
        return false;
    size_t dropped = page_cache_drop_idle(fs, NULL, NULL);
    release(fs);
    return dropped > 0;
}

static int unlink_once(const char *path)
{
    struct cred cred = cred_current();
    int err;
    return NAME_OP(path, NOFOLLOW, true,
                   *relative == '\0'                                      ? -EISDIR
                   : (err = CALLER_MAY(check_remove(fs, relative, &cred))) < 0 ? err
                   : fs->ops->unlink(touched(fs), relative));
}

int vfs_unlink(const char *path)
{
    drop_cached(path, false);
    int err = unlink_once(path);
    if (err == -EBUSY && drop_cached_volume(path))
        err = unlink_once(path);
    return err;
}

static int rmdir_once(const char *path)
{
    /* A mount point (or a filesystem's root) can't be removed. */
    struct cred cred = cred_current();
    int err;
    /* (A mount point found under the lock: one added while this looked
     * the path up is seen - holds_mount_point_dir.) */
    return NAME_OP(path, NOFOLLOW, true,
                   *relative == '\0' || holds_bind_root(fs, relative) ||
                   holds_mount_point_dir(fs, relative)                     ? -EBUSY
                   : (err = CALLER_MAY(check_remove(fs, relative, &cred))) < 0 ? err
                   : fs->ops->rmdir(touched(fs), relative));
}

int vfs_rmdir(const char *path)
{
    drop_cached(path, true);
    int err = rmdir_once(path);
    if (err == -EBUSY && drop_cached_volume(path))
        err = rmdir_once(path);
    return err;
}

/* Lock held: chmod's checks and the driver call. */
static int chmod_locked(struct filesystem *fs, const char *relative, uint32_t mode,
                        const struct cred *c)
{
    struct file_info info;
    int err = agent_check(fs, relative, c, true);
    if (err == 0 && !cred_is_root(c))
        err = check_traverse(fs, relative, c);
    if (err == 0)
        err = fs->ops->stat(fs, relative, &info);
    if (err < 0)
        return err;
    if (info.type == FILE_TYPE_LINK)
        return -ELOOP;      /* a link put there since it was resolved */
    if (!cred_is_root(c) && c->uid != info.uid)
        return -EPERM;                  /* only the owner (or root) */
    if (fs->ops->chmod == NULL)
        return -ENOSYS;
    return fs->ops->chmod(fs, relative, mode);
}

int vfs_chmod(const char *path, uint32_t mode)
{
    if (mode & ~FILE_MODE_BITS)
        return -EINVAL;
    struct cred cred = cred_current();
    return NAME_OP(path, FOLLOW, true, chmod_locked(fs, relative, mode, &cred));
}

/* ---------------------------------------------------------- file times -- */

/* The times when the driver keeps none of its own: from stat. */
static void times_from_info(const struct file_info *info, struct file_times *out)
{
    memset(out, 0, sizeof *out);
    out->accessed = out->modified = out->changed = info->modified;
    out->created = info->created;
    out->kept = FILE_TIME_MODIFIED | (info->created != 0 ? FILE_TIME_CREATED : 0);
}

/* Lock held: the times of `relative` (or of `file`). */
static int times_locked(struct filesystem *fs, const char *relative, struct vfs_file *file,
                        struct file_times *out)
{
    if (fs->ops->times != NULL) {
        int err = fs->ops->times(fs, relative, file, out);
        if (err == 0)
            out->reserved = 0;
        return err;
    }
    struct file_info info;
    int err = relative != NULL ? fs->ops->stat(fs, relative, &info) : fs->ops->fstat(file, &info);
    if (err == 0)
        times_from_info(&info, out);
    return err;
}

int vfs_get_times(const char *path, bool follow, struct file_times *out)
{
    struct cred cred = cred_current();
    int err;
    return NAME_OP(path, follow, false,
                   (err = CALLER_MAY(check_traverse(fs, relative, &cred))) < 0 ? err
                   : times_locked(fs, relative, NULL, out));
}

int vfs_fget_times(struct vfs_file *file, struct file_times *out)
{
    mutex_lock(&file->fs->lock);
    int err = times_locked(file->fs, NULL, file, out);
    mutex_unlock(&file->fs->lock);
    return err;
}

/* Lock held: the times after a stat that worked; a driver that keeps
 * none of its own gets them from that stat, not from a second one. */
static int details_times_locked(struct filesystem *fs, const char *relative,
                                struct vfs_file *file, struct file_details *out)
{
    if (fs->ops->times == NULL) {
        times_from_info(&out->info, &out->times);
        return 0;
    }
    return times_locked(fs, relative, file, &out->times);
}

int vfs_stat_details(const char *path, bool follow, struct file_details *out)
{
    struct cred cred = cred_current();
    int err;
    return NAME_OP(path, follow, false,
                   (err = stat_locked(fs, relative, &cred, &out->info)) < 0 ? err
                   : details_times_locked(fs, relative, NULL, out));
}

int vfs_fstat_details(struct vfs_file *file, struct file_details *out)
{
    mutex_lock(&file->fs->lock);
    int err = file->fs->ops->fstat(file, &out->info);
    if (err == 0 && out->info.links == 0)
        out->info.links = 1;
    if (err == 0)
        err = details_times_locked(file->fs, NULL, file, out);
    mutex_unlock(&file->fs->lock);
    return err;
}

/* One requested time: -1 bad, 0 explicit, 1 now, 2 omit. */
static int time_kind(int64_t seconds, uint32_t ns)
{
    (void)seconds;
    if (ns == FILE_TIME_NOW)
        return 1;
    if (ns == FILE_TIME_OMIT)
        return 2;
    return ns < 1000000000u ? 0 : -1;
}

/* The request checked and made concrete: NOW replaced by the clock's
 * time, `changed` set to it. *nothing: both left as they are. */
static int times_prepare(const struct file_times *in, struct file_times *out, bool *explicit_,
                         bool *nothing)
{
    if (in->changed != 0 || in->created != 0 || in->changed_ns != 0 || in->created_ns != 0 ||
        in->kept != 0 || in->reserved != 0)
        return -EINVAL;
    int a = time_kind(in->accessed, in->accessed_ns);
    int m = time_kind(in->modified, in->modified_ns);
    if (a < 0 || m < 0)
        return -EINVAL;
    *explicit_ = a == 0 || m == 0;
    *nothing = a == 2 && m == 2;
    uint64_t now_ns;
    int64_t seconds;
    if (!clock_realtime_ns(&now_ns)) {
        if (!time_now(&seconds))
            return -EIO;                /* the date is unknown */
        now_ns = (uint64_t)seconds * 1000000000ull;
    }
    *out = *in;
    int64_t now = (int64_t)(now_ns / 1000000000ull);
    uint32_t now_frac = (uint32_t)(now_ns % 1000000000ull);
    if (a == 1) {
        out->accessed = now;
        out->accessed_ns = now_frac;
    }
    if (m == 1) {
        out->modified = now;
        out->modified_ns = now_frac;
    }
    out->changed = now;
    out->changed_ns = now_frac;
    /* For the driver (vfs.h set_times): which times the caller chose. */
    out->kept = (a == 0 ? FILE_TIME_ACCESSED : 0) | (m == 0 ? FILE_TIME_MODIFIED : 0);
    return 0;
}

/* Lock held: may `c` set these times on the file `info` describes? */
static int times_allowed(struct filesystem *fs, const char *relative, const struct file_info *info,
                         const struct cred *c, bool explicit_)
{
    int err = agent_check(fs, relative, c, true);
    if (err < 0 || cred_is_root(c) || c->uid == info->uid)
        return err;
    if (explicit_)
        return -EPERM;                  /* a time of one's choosing: the owner's */
    return cred_check(c, info, ACCESS_WRITE);
}

/* Lock held: SET on `relative` (path) or `file` (handle). */
static int set_times_locked(struct filesystem *fs, const char *relative, struct vfs_file *file,
                            const struct file_times *wanted, const struct cred *c)
{
    struct file_times in;
    bool explicit_, nothing;
    int err = times_prepare(wanted, &in, &explicit_, &nothing);
    if (err < 0)
        return err;
    if (relative != NULL && !cred_is_root(c))
        err = check_traverse(fs, relative, c);
    struct file_info info;
    if (err == 0)
        err = relative != NULL ? fs->ops->stat(fs, relative, &info) : fs->ops->fstat(file, &info);
    if (err < 0)
        return err;
    if (info.type == FILE_TYPE_LINK)
        return -ELOOP;                  /* a link keeps no times of its own here */
    if (relative != NULL)
        err = times_allowed(fs, relative, &info, c, explicit_);
    else if (!cred_is_root(c) && c->uid != info.uid)
        err = explicit_ ? -EPERM : cred_check(c, &info, ACCESS_WRITE);
    if (err < 0 || nothing)
        return err;
    if (fs->ops->set_times == NULL)
        return -ENOSYS;
    return fs->ops->set_times(fs, relative, file, &in);
}

int vfs_set_times(const char *path, bool follow, const struct file_times *in)
{
    struct cred cred = cred_current();
    return NAME_OP(path, follow, true, set_times_locked(fs, relative, NULL, in, &cred));
}

int vfs_fset_times(struct vfs_file *file, const struct file_times *in)
{
    struct filesystem *fs = file->fs;
    if (fs->read_only)
        return -EROFS;
    /* Only through a handle opened to write (abi/file.h): the handle is
     * the grant, as for a write through it. */
    if (!(file->flags & FILE_WRITE))
        return -EBADF;
    struct cred cred = cred_current();
    /* The guard and an agent's grants go by place: the name it was
     * opened by, if it still leads to the same file system (links
     * resolved when it was opened); a file whose name is gone is in no
     * protected place any more. A file moved since is judged by that old
     * name - Kovalen keeps no way from an open file to its names now. That
     * only ever refuses more than the place now would (the guard on a
     * file moved out of the store, or another file now at the name), or
     * lets through what the handle could do anyway: it was opened to
     * write there, and writes through it are not judged again either
     * (K236 review). */
    char normal[FILE_PATH_MAX];
    struct filesystem *at = NULL;
    const char *relative = NULL;
    int err = 0;
    bool placed = file->path != NULL && lookup(file->path, NOFOLLOW, normal, &at, &relative) == 0;
    mutex_lock(&fs->lock);
    if (placed && at == fs) {
        err = security_store_guard(fs, relative);
        if (err == 0)
            err = agent_check(fs, relative, &cred, true);
    } else if (cred.agent != 0) {
        err = -EACCES;                  /* an agent's grants name places */
    }
    if (err == 0)
        err = set_times_locked(fs, NULL, file, in, &cred);
    mutex_unlock(&fs->lock);
    if (placed)
        release(at);
    return err;
}

/* Lock held: the driver call, never on a link (abi/file.h: a link's own
 * owner is whoever made it). */
static int chown_locked(struct filesystem *fs, const char *relative, uint32_t uid,
                        uint32_t gid)
{
    struct file_info info;
    int err = fs->ops->stat(fs, relative, &info);
    if (err == 0 && info.type == FILE_TYPE_LINK)
        err = -ELOOP;
    if (err == 0)
        err = fs->ops->chown == NULL ? -ENOSYS : fs->ops->chown(fs, relative, uid, gid);
    return err;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid)
{
    struct cred cred = cred_current();
    if (!cred_is_root(&cred))
        return -EPERM;                  /* giving files away: root only */
    struct account_entry account;
    if (!account_by_uid(uid, &account) || !account_group_exists(gid))
        return -EINVAL;
    return NAME_OP(path, FOLLOW, true, chown_locked(fs, relative, uid, gid));
}

/* The driver's answer, plus the name of the disk the volume is on. */
static int statfs_with_device(struct filesystem *fs, struct fs_info *out)
{
    int err = fs->ops->statfs(fs, out);
    if (err == 0) {
        memset(out->device, 0, sizeof out->device);
        if (fs->device != NULL)
            strlcpy(out->device, fs->device->name, sizeof out->device);
    }
    return err;
}

/* Lock held. An agent sees a volume's size and free space only through
 * a place its grants cover (K430): a volume it has no grant on is none
 * of its business, as its files are not. */
static int statfs_checked(struct filesystem *fs, const char *relative, struct fs_info *out)
{
    struct cred cred = cred_current();
    int err = agent_check(fs, relative, &cred, false);
    return err == 0 ? statfs_with_device(fs, out) : err;
}

int vfs_statfs(const char *path, struct fs_info *out)
{
    return NAME_OP(path, FOLLOW, false, statfs_checked(fs, relative, out));
}

/* A volume's serial and plug number name the device: an agent learns
 * them only for a place its grants cover, as for statfs (audit 9, K1010). */
static int serial_of(struct filesystem *fs, const char *relative, uint32_t *out)
{
    struct cred cred = cred_current();
    int err = agent_check(fs, relative, &cred, false);
    if (err < 0)
        return err;
    *out = fs->volume_serial;
    return 0;
}

int vfs_volume_serial(const char *path, uint32_t *out)
{
    return NAME_OP(path, FOLLOW, false, serial_of(fs, relative, out));
}

static int plug_of(struct filesystem *fs, const char *relative, uint64_t *out)
{
    struct cred cred = cred_current();
    int err = agent_check(fs, relative, &cred, false);
    if (err < 0)
        return err;
    *out = fs->device != NULL ? fs->device->plug : 0;
    return 0;
}

int vfs_volume_plug(const char *path, uint64_t *out)
{
    return NAME_OP(path, FOLLOW, false, plug_of(fs, relative, out));
}

/* What a replace asks beyond a rename (NULL: a rename). */
struct replace_opts {
    uint32_t flags;
    const struct file_replace_expect *expect;
};
static int rename_once(const char *from, const char *to, const struct replace_opts *replace);
static int rename_in(struct filesystem *fa, const char *rel_a, const char *rel_b,
                     const struct replace_opts *replace, const struct beneath *ba,
                     const struct beneath *bb, const struct file_replace_expect *from_expect);

int vfs_rename(const char *from, const char *to)
{
    /* The file's (or folder's) cached pages go, and those of a file it
     * replaces. */
    drop_cached(from, true);
    drop_cached(to, true);
    int err = rename_once(from, to, NULL);
    if (err == -EBUSY && drop_cached_volume(from))
        err = rename_once(from, to, NULL);
    return err;
}

int vfs_replace(const char *from, const char *to)
{
    return vfs_replace_ex(from, to, 0, NULL);
}

int vfs_replace_ex(const char *from, const char *to, uint32_t flags,
                   const struct file_replace_expect *expect)
{
    if ((flags & ~FILE_REPLACE_KNOWN) != 0 ||
        ((flags & FILE_REPLACE_EXPECT) != 0) != (expect != NULL) ||
        (expect != NULL && (expect->reserved != 0 || expect->modified_ns >= 1000000000u)))
        return -EINVAL;
    struct replace_opts opts = { flags, expect };
    bool follow = (flags & FILE_REPLACE_NOFOLLOW) == 0;
    /* As rename: the idle cached pages of both files go. `to` is the
     * file a link there names (rename_once follows it too), unless
     * NOFOLLOW. */
    char target[FILE_PATH_MAX];
    if (vfs_realpath(to, follow, target) == 0)
        drop_cached(target, false);
    drop_cached(from, false);
    int err = rename_once(from, to, &opts);
    if (err == -EBUSY && drop_cached_volume(from))
        err = rename_once(from, to, &opts);
    return err;
}

/* Lock held: what replace adds to rename's checks, then the driver. The
 * source must be a file; the target a file, or not there (then it is a
 * rename). */
/* Lock held: is `path` (stat gave `info`) the file EXPECT describes -
 * its size and modified time to the nanosecond? 0, -ESTALE or an error. */
static int expect_matches(struct filesystem *fs, const char *path, const struct file_info *info,
                          const struct file_replace_expect *expect)
{
    struct file_times t;
    int err = times_locked(fs, path, NULL, &t);
    if (err < 0)
        return err;
    return info->size == expect->size && t.modified == expect->modified &&
           t.modified_ns == expect->modified_ns ? 0 : -ESTALE;
}

/* Lock held: a name renamed onto itself. Nothing changes, but the answer
 * is the rename's: the name must be there, and a replace's NOFOLLOW and
 * EXPECT apply as in replace_locked - a confined replace of a name onto
 * itself was 0 without any of that (review of K3). */
static int same_name_locked(struct filesystem *fs, const char *path,
                            const struct replace_opts *opts)
{
    struct file_info info;
    int err = fs->ops->stat(fs, path, &info);
    if (err < 0 || opts == NULL)
        return err;
    if (info.type == FILE_TYPE_LINK && (opts->flags & FILE_REPLACE_NOFOLLOW))
        return -ELOOP;
    if (info.type != FILE_TYPE_FILE)
        return info.type == FILE_TYPE_DIR ? -EISDIR : -EINVAL;
    return (opts->flags & FILE_REPLACE_EXPECT) ? expect_matches(fs, path, &info, opts->expect) : 0;
}

/* Lock held: K820 - is `path` still the file `expect` describes (a file,
 * never followed, with its size and modified time to the nanosecond)?
 * An undo checks a file, then removes or moves it back; with this check
 * under the same lock as the change, a file changed in between is never
 * acted on. 0, -ESTALE (changed or gone), -ELOOP (a link), -EISDIR. */
static int still_expected_locked(struct filesystem *fs, const char *path,
                                 const struct file_replace_expect *expect)
{
    struct file_info info;
    int err = fs->ops->stat(fs, path, &info);
    if (err == -ENOENT)
        return -ESTALE;
    if (err < 0)
        return err;
    if (info.type == FILE_TYPE_LINK)
        return -ELOOP;
    if (info.type != FILE_TYPE_FILE)
        return info.type == FILE_TYPE_DIR ? -EISDIR : -EINVAL;
    return expect_matches(fs, path, &info, expect);
}

/* Lock held: K1453 - is `path` still a symbolic link (never followed)
 * whose target is `expect->size` bytes long? Replacing a link at a copy's
 * destination removes it, then renames the new file into its place
 * (never replacing: a name taken meanwhile is -EEXIST); with this check
 * under the same lock as the removal, a file someone swapped in after the
 * caller's look is never removed. Only the size is compared: a link's own
 * times are not what a person decides on, and removing another link put
 * there removes only a link. 0, or -ESTALE (anything else now, or gone). */
static int still_a_link_locked(struct filesystem *fs, const char *path,
                               const struct file_replace_expect *expect)
{
    struct file_info info;
    int err = fs->ops->stat(fs, path, &info);
    if (err == -ENOENT)
        return -ESTALE;
    if (err < 0)
        return err;
    return info.type == FILE_TYPE_LINK && info.size == expect->size ? 0 : -ESTALE;
}

/* An expectation a program passed: reserved 0, nanoseconds in range. */
static bool expect_valid(const struct file_replace_expect *expect)
{
    return expect == NULL || (expect->reserved == 0 && expect->modified_ns < 1000000000u);
}

static int replace_locked(struct filesystem *fs, const char *from, const char *to,
                          const struct cred *c, const struct replace_opts *opts)
{
    struct file_info source, target;
    int err = fs->ops->stat(fs, from, &source);
    if (err < 0)
        return err;
    if (source.type != FILE_TYPE_FILE)
        return source.type == FILE_TYPE_DIR ? -EISDIR : -EINVAL;
    err = fs->ops->stat(fs, to, &target);
    /* EXPECT: the file the caller decided on must still be there, as it
     * was - checked here, under the volume's lock, so nothing can come in
     * between the check and the replace (K2, I5). */
    if (err == -ENOENT)
        return (opts->flags & FILE_REPLACE_EXPECT) ? -ESTALE : fs->ops->rename(touched(fs), from, to);
    if (err < 0)
        return err;
    /* NOFOLLOW: `to` was not followed, so a link is seen as itself. */
    if (target.type == FILE_TYPE_LINK && (opts->flags & FILE_REPLACE_NOFOLLOW))
        return -ELOOP;
    if (target.type != FILE_TYPE_FILE)
        return target.type == FILE_TYPE_DIR ? -EISDIR : -EINVAL;
    if (opts->flags & FILE_REPLACE_EXPECT) {
        err = expect_matches(fs, to, &target, opts->expect);
        if (err < 0)
            return err;
    }
    /* Replacing deletes the old file: the sticky rule applies to it. */
    if (!cred_is_root(c)) {
        err = check_remove(fs, to, c);
        if (err < 0)
            return err;
    }
    return fs->ops->replace != NULL ? fs->ops->replace(touched(fs), from, to) : -ENOSYS;
}

static int rename_once(const char *from, const char *to, const struct replace_opts *replace)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    int err = vfs_realpath(from, false, a);
    /* A saver replaces the file a link names, not the link (unless it
     * asked NOFOLLOW: then the link is seen, and refused). */
    if (err == 0)
        err = vfs_realpath(to, replace != NULL && !(replace->flags & FILE_REPLACE_NOFOLLOW), b);
    if (err < 0)
        return err;
    /* The same name onto itself goes on to rename_in, which answers as
     * the rename would (the name there, a replace's checks) and changes
     * nothing. */
    bool same = strcmp(a, b) == 0;
    /* A directory can't move into itself. */
    if (!same && below(b, a) != NULL)
        return -EINVAL;
    if (!same && (holds_mount_point(a) || holds_mount_point(b)))
        return -EBUSY;

    const char *rel_a, *rel_b;
    struct filesystem *fa, *fb;
    err = resolve(a, &fa, &rel_a);
    if (err < 0)
        return err;
    err = resolve(b, &fb, &rel_b);
    if (err < 0) {
        release(fa);
        return err;
    }
    err = fa != fb ? -EXDEV : rename_in(fa, rel_a, rel_b, replace, NULL, NULL, NULL);
    release(fb);
    release(fa);
    return err;
}

/* Both names on `fa`, resolved: the checks and the driver call of a
 * rename or replace. With `ba` and `bb` (a confined rename,
 * vfs_rename_beneath), each name must still be where its walk meant,
 * checked under the lock. */
/*
 * Lock held. A FOLDER moved to another parent has its ".." rewritten, so
 * POSIX asks for write permission on the folder itself too (audit 9,
 * K1015): otherwise someone else's folder in a folder you may write (not
 * sticky) could be moved under one of yours. Renamed in place: nothing
 * more to ask.
 */
static int check_folder_move(struct filesystem *fs, const char *from, const char *to,
                             const struct cred *c)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    parent_of(from, a);
    parent_of(to, b);
    if (strcmp(a, b) == 0)
        return 0;
    struct file_info info;
    int err = fs->ops->stat(fs, from, &info);
    if (err < 0 || info.type != FILE_TYPE_DIR)
        return 0;                       /* the rename says what is wrong */
    return cred_check(c, &info, ACCESS_WRITE);
}

static int rename_in(struct filesystem *fa, const char *rel_a, const char *rel_b,
                     const struct replace_opts *replace, const struct beneath *ba,
                     const struct beneath *bb, const struct file_replace_expect *from_expect)
{
    int err = 0;
    bool same = false;
    if (fa->read_only)
        err = -EROFS;
    else if (*rel_a == '\0' || *rel_b == '\0' || holds_bind_root(fa, rel_a))
        err = -EBUSY;
    /* "Not into itself" once more, inside the filesystem: through a bind
     * mount two different paths name the same place (/config/x is
     * /disk/Kovalen/Config/x), and the check on the paths above can't see
     * that. A directory moved into itself would be cut off from the tree
     * (in ramfs, a loop of nodes nothing can reach or free). */
    else if (relative_within(rel_b, rel_a, &same) && !same)
        err = -EINVAL;
    else {
        struct cred cred = cred_current();
        mutex_lock(&fa->lock);
        if (ba != NULL)
            err = beneath_check_locked(fa, rel_a, ba);
        if (err == 0 && bb != NULL)
            err = beneath_check_locked(fa, rel_b, bb);
        /* The text check above can't see a mount added since, nor one
         * reached through a bind: this one, under the lock, can. */
        if (err == 0 && (holds_mount_point_dir(fa, rel_a) || holds_mount_point_dir(fa, rel_b)))
            err = -EBUSY;
        if (err == 0 && !cred_is_root(&cred)) {
            err = check_remove(fa, rel_a, &cred);           /* taken from here */
            if (err == 0)
                err = check_create(fa, rel_b, &cred);       /* put there       */
            if (err == 0)
                err = check_folder_move(fa, rel_a, rel_b, &cred);
        }
        if (err == 0)                       /* neither side in the store (S4) */
            err = security_store_guard(fa, rel_a);
        if (err == 0)
            err = security_store_guard(fa, rel_b);
        /* K820: the file being moved must still be the one the caller
         * checked, judged under this lock with the rename. */
        if (err == 0 && from_expect != NULL)
            err = still_expected_locked(fa, rel_a, from_expect);
        if (err == 0)
            err = same               ? same_name_locked(fa, rel_a, replace)
                : replace != NULL    ? replace_locked(fa, rel_a, rel_b, &cred, replace)
                                     : fa->ops->rename(touched(fa), rel_a, rel_b);
        mutex_unlock(&fa->lock);
    }
    return err;
}

/* ---------------------------------------------------------- making links -- */

int vfs_symlink(const char *target, const char *path)
{
    if (target == NULL || target[0] == '\0' || strnlen(target, FILE_PATH_MAX) >= FILE_PATH_MAX)
        return -EINVAL;
    struct cred cred = cred_current();
    int err;
    /* The new name is not followed: a link already there is -EEXIST. */
    return NAME_OP(path, NOFOLLOW, true,
                   *relative == '\0'                                      ? -EEXIST
                   : fs->ops->symlink == NULL                             ? -EPERM
                   : (err = CALLER_MAY(check_create(fs, relative, &cred))) < 0 ? err
                   : fs->ops->symlink(touched(fs), relative, target));
}

/* Lock held: readlink's checks and the driver call. */
static int readlink_locked(struct filesystem *fs, const char *relative, const struct cred *c,
                           char *out)
{
    struct file_info info;
    int err = cred_is_root(c) ? 0 : check_traverse(fs, relative, c);
    if (err == 0)
        err = fs->ops->stat(fs, relative, &info);
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_LINK || fs->ops->readlink == NULL)
        return -EINVAL;                 /* there, but not a link */
    return fs->ops->readlink(fs, relative, out, FILE_PATH_MAX);
}

int vfs_readlink(const char *path, char *out)
{
    struct cred cred = cred_current();
    return NAME_OP(path, NOFOLLOW, false, readlink_locked(fs, relative, &cred, out));
}

/*
 * Lock held. May `c` give the file at `existing` another name? It must be
 * a file (not a folder: a folder with two parents would make loops in the
 * tree) and - Linux's "protected hardlinks" - the caller's own, or one it
 * may read and write. Otherwise anyone could pin someone else's file in a
 * place of their choosing: a name in /tmp for a file root later removes
 * or replaces, kept alive and maybe used as the old one.
 */
static int check_link(struct filesystem *fs, const char *existing, const char *path,
                      const struct cred *c)
{
    struct file_info info;
    int err = cred_is_root(c) ? 0 : check_traverse(fs, existing, c);
    /* An agent: a second name is a way to write the file (open it there),
     * so it needs a WRITE grant on the file itself, not only where the
     * new name goes (audit 6: read ~/Documents plus write ~/Scratch let it
     * link a document into Scratch and change it). */
    if (err == 0)
        err = agent_check(fs, existing, c, true);
    if (err == 0)
        err = fs->ops->stat(fs, existing, &info);
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_FILE)
        return -EPERM;                  /* a folder, or a link put there since */
    if (!cred_is_root(c) && info.uid != c->uid &&
        cred_check(c, &info, ACCESS_READ | ACCESS_WRITE) < 0)
        return -EPERM;
    return cred_is_root(c) ? 0 : check_create(fs, path, c);
}

int vfs_link(const char *existing, const char *path)
{
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    int err = vfs_realpath(existing, true, a);  /* a link: its file gets the name */
    if (err == 0)
        err = vfs_realpath(path, false, b);
    if (err < 0)
        return err;
    const char *rel_a, *rel_b;
    struct filesystem *fa, *fb;
    err = resolve(a, &fa, &rel_a);
    if (err < 0)
        return err;
    err = resolve(b, &fb, &rel_b);
    if (err < 0) {
        release(fa);
        return err;
    }
    if (fa != fb)
        err = -EXDEV;                   /* one file system's file, its names */
    else if (fa->read_only)
        err = -EROFS;
    else if (fa->ops->link == NULL)
        err = -EPERM;
    else if (*rel_a == '\0')
        err = -EPERM;                   /* a file system's root folder */
    else if (*rel_b == '\0')
        err = -EEXIST;
    else {
        struct cred cred = cred_current();
        mutex_lock(&fa->lock);
        err = check_link(fa, rel_a, rel_b, &cred);
        /* Neither name in the security store (S4): a second name outside
         * it would let anyone with w there change the store's files. */
        if (err == 0)
            err = security_store_guard(fa, rel_a);
        if (err == 0)
            err = security_store_guard(fa, rel_b);
        /* No second name for a file in an agents' private folder, for
         * anyone (audit 17 review r2 I1, K1706): `ln ~/.search/index
         * ~/Docs/idx` would put Search's index under a grant on Docs -
         * the folder rule holds for the folder's files wherever they'd
         * be named. Its own spelling or another name for it (FAT's
         * alias); a check that can't tell refuses. */
        if (err == 0 && agent_private_path(rel_a, true))
            err = -EPERM;
        if (err == 0) {
            int alias = vfs_private_alias_locked(fa, rel_a);
            err = alias < 0 ? alias : alias > 0 ? -EPERM : 0;
        }
        if (err == 0)
            err = fa->ops->link(touched(fa), rel_a, rel_b);
        mutex_unlock(&fa->lock);
    }
    release(fb);
    release(fa);
    return err;
}

/* A filesystem on a disk that is away for a moment (vfs_sync_background). */
static bool on_waiting_disk(const struct filesystem *fs)
{
    return fs->device != NULL && block_waiting(fs->device);
}

/* vfs_sync_all, or with `background` vfs_sync_background. */
static int sync_mounted(bool background)
{
    /* First what mapped files changed in their page caches: those pages
     * become ordinary file writes, which the loop below then flushes. */
    int result = page_cache_sync_except(background ? on_waiting_disk : NULL);
    /* By index, mount_lock let go between volumes: an unmount meanwhile
     * moves the entries after it down, and the one after it would be
     * skipped - a sync saying "done" with a volume not synced (audit 9
     * review 3, K1016). So a removal starts the walk again (a volume
     * synced twice costs little: nothing is left to write); at most a few
     * times, so endless unmounting can't keep a sync going. */
    uint64_t seen = 0;
    unsigned restarts = 0;
    for (size_t i = 0;; i++) {
        mutex_lock(&mount_lock);
        if (i == 0)
            seen = mounts_removed;
        else if (mounts_removed != seen && restarts < 8) {
            restarts++;
            seen = mounts_removed;
            i = 0;
        }
        if (i >= mount_count) {
            mutex_unlock(&mount_lock);
            break;
        }
        if (mounts[i].bind) {           /* the same filesystem as its mount */
            mutex_unlock(&mount_lock);
            continue;
        }
        struct filesystem *fs = mounts[i].fs;
        if (background && on_waiting_disk(fs)) {
            mutex_unlock(&mount_lock);
            continue;                   /* synced when its disk is back */
        }
        fs->users++;
        fs->sync_users++;           /* unmount waits for these (see there) */
        mutex_unlock(&mount_lock);
        mutex_lock(&fs->lock);
        if (fs->ops->sync != NULL && fs->ops->sync(fs) < 0)
            result = -EIO;
        mutex_unlock(&fs->lock);
        mutex_lock(&mount_lock);
        fs->sync_users--;
        mutex_unlock(&mount_lock);
        release(fs);
    }
    return result;
}

int vfs_sync_all(void)
{
    return sync_mounted(false);
}

int vfs_sync_background(void)
{
    return sync_mounted(true);
}

static int sync_one(struct filesystem *fs)
{
    return fs->ops->sync != NULL && fs->ops->sync(fs) < 0 ? -EIO : 0;
}

int vfs_sync_path(const char *path)
{
    int result = page_cache_sync_all();
    int err = NAME_OP(path, FOLLOW, false, sync_one(fs));
    return err < 0 ? err : result;
}

int vfs_with_filesystem(const char *mount_path, int (*fn)(struct filesystem *fs, void *arg),
                        void *arg)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(mount_path, normal);
    if (err < 0)
        return err;
    mutex_lock(&mount_lock);
    struct filesystem *fs = NULL;
    for (size_t i = 0; i < mount_count && fs == NULL; i++)
        if (strcmp(mounts[i].path, normal) == 0)
            fs = mounts[i].fs;
    if (fs != NULL)
        fs->users++;
    mutex_unlock(&mount_lock);
    if (fs == NULL)
        return -EINVAL;
    /* A check or repair must not find files open that nobody uses: the
     * idle page caches' (mm/page_cache.h) go first. */
    page_cache_drop_idle(fs, NULL, NULL);
    mutex_lock(&fs->lock);
    /* A check or repair may change the volume behind its driver's change
     * counts: every stamp taken before is void (struct vfs_stamp). */
    fs->serial = next_serial();
    err = fn(fs, arg);
    mutex_unlock(&fs->lock);
    release(fs);
    return err;
}

int vfs_save_atomic(const char *path, const void *data, size_t size, uint32_t mode)
{
    if (path == NULL || (data == NULL && size != 0) || (mode & ~FILE_MODE_BITS))
        return -EINVAL;
    size_t length = strnlen(path, FILE_PATH_MAX);
    if (length == 0 || path[0] != '/')
        return -EINVAL;
    char fresh[FILE_PATH_MAX];
    if (length + sizeof ".new" > sizeof fresh)
        return -ENAMETOOLONG;
    /* A path to a folder (or "/x/" spelled with its slash) would make a
     * file in it called ".new": refused before anything is made. */
    if (path[length - 1] == '/')
        return -EISDIR;
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        return -EISDIR;
    if (err < 0 && err != -ENOENT)
        return err;
    memcpy(fresh, path, length);
    memcpy(fresh + length, ".new", sizeof ".new");
    struct vfs_file *file;
    /* Never through a link at path + ".new" (review r3, finding 9): -ELOOP
     * and nothing written. A plain file there is a leftover of this very
     * save's protocol (the kernel's own folders: the security store's
     * readers settle it, docs/SAFE_SAVING.md, K426) and is overwritten;
     * a save into a folder other accounts write uses vfs_save_whole. */
    err = vfs_open(fresh, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_NOFOLLOW, &file);
    if (err < 0)
        return err;
    const uint8_t *p = data;
    size_t done = 0;
    while (err == 0 && done < size) {
        long n = vfs_write(file, p + done, size - done);
        err = n < 0 ? (int)n : n == 0 ? -ENOSPC : 0;
        done += n > 0 ? (size_t)n : 0;
    }
    /* The new bytes on the disk before the name is theirs. */
    if (err == 0)
        err = vfs_file_sync(file);
    /* The mode on the open file, not by name (F1, as vfs_temp_settle). */
    if (err == 0 && mode != 0) {
        int chmod_err = vfs_file_set_rights(file, mode, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP);
        err = chmod_err == -ENOSYS ? 0 : chmod_err;
    }
    vfs_close(file);
    if (err == 0)
        err = vfs_replace(fresh, path);
    if (err < 0)
        vfs_unlink(fresh);
    return err;
}

/*
 * SAVING BESIDE A FILE IN ANYONE'S FOLDER (review r3, findings 7-9). The
 * console's cp and its whole-file writes (shell_write_file) save into
 * folders other accounts may write. A fixed temporary name (PATH.new)
 * would truncate whatever file of that name is there, and follow a link
 * planted there; a temporary made with the default mode would be readable
 * by others while the data goes in, before its mode is set. So: a fresh
 * name no one uses, made exclusive (never a link followed, never an
 * existing file reused) and private (0600, mode set in the same step as
 * the create, FILE_PRIVATE); the final mode and owner set only after the
 * data is on the disk; then vfs_replace.
 */
int vfs_temp_beside(const char *path, const char *tag, char *temp_out, struct vfs_file **out)
{
    static uint64_t made;               /* names differ within one tick too */
    const char *slash = strrchr(path, '/');
    if (path[0] != '/' || slash == NULL || slash[1] == '\0')
        return -EINVAL;
    size_t folder = (size_t)(slash - path);
    int err = -EEXIST;
    for (int tries = 0; tries < 8 && err == -EEXIST; tries++) {
        uint64_t n = __atomic_add_fetch(&made, 1, __ATOMIC_RELAXED);
        if (ksnprintf(temp_out, FILE_PATH_MAX, "%.*s/.%s-%lx-%lx", (int)folder, path, tag,
                      (unsigned long)timer_ticks(), (unsigned long)n) >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        err = vfs_open(temp_out, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_PRIVATE, out);
    }
    return err;
}

int vfs_temp_settle(struct vfs_file *file, const char *temp, const char *path, uint32_t mode,
                    bool set_owner, uint32_t uid, uint32_t gid)
{
    int err = 0;
    if (mode & ~FILE_MODE_BITS)
        err = -EINVAL;
    /* On the open temporary itself (F1): its name can't be made to lead
     * to another file between the check and the change. The owner only
     * when it differs (a save by its own owner needs no root). */
    if (err == 0) {
        struct file_info now;
        err = vfs_fstat(file, &now);
        bool owner = err == 0 && set_owner && (now.uid != uid || now.gid != gid);
        if (err == 0)
            err = vfs_file_set_rights(file, mode, owner ? uid : FILE_RIGHTS_KEEP,
                                      owner ? gid : FILE_RIGHTS_KEEP);
        if (err == -ENOSYS)
            err = 0;                    /* FAT, exFAT: the place decides */
    }
    vfs_close(file);
    if (err == 0)
        err = vfs_replace(temp, path);
    if (err < 0)
        vfs_unlink(temp);               /* `path` is as it was */
    return err;
}

int vfs_save_whole(const char *path, const void *data, size_t size,
                   const struct file_info *like)
{
    if (path == NULL || (data == NULL && size != 0))
        return -EINVAL;
    size_t length = strnlen(path, FILE_PATH_MAX);
    if (length == 0 || length >= FILE_PATH_MAX || path[0] != '/')
        return -EINVAL;
    if (path[length - 1] == '/')
        return -EISDIR;
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        return -EISDIR;
    if (err < 0 && err != -ENOENT)
        return err;
    char *temp = kmalloc(FILE_PATH_MAX);
    if (temp == NULL)
        return -ENOMEM;
    struct vfs_file *file;
    err = vfs_temp_beside(path, "saving", temp, &file);
    if (err < 0) {
        kfree(temp);
        return err;
    }
    const uint8_t *p = data;
    size_t done = 0;
    while (err == 0 && done < size) {
        long n = vfs_write(file, p + done, size - done);
        err = n < 0 ? (int)n : n == 0 ? -ENOSPC : 0;
        done += n > 0 ? (size_t)n : 0;
    }
    if (err == 0)
        err = vfs_file_sync(file);      /* on the disk before it takes the name */
    if (err == 0) {
        err = vfs_temp_settle(file, temp, path,
                              like != NULL ? like->mode & FILE_MODE_BITS : VFS_NEW_FILE_MODE,
                              like != NULL, like != NULL ? like->uid : 0,
                              like != NULL ? like->gid : 0);
    } else {
        vfs_close(file);
        vfs_unlink(temp);
    }
    kfree(temp);
    return err;
}

/* For the tests: called between vfs_read_whole's size and its reads. */
static void (*read_whole_hook)(struct vfs_file *file);

void vfs_set_read_whole_hook_for_tests(void (*hook)(struct vfs_file *file))
{
    read_whole_hook = hook;
}

int vfs_read_whole(const char *path, size_t max_size, void **data_out, size_t *size_out)
{
    if (path == NULL || data_out == NULL || size_out == NULL)
        return -EINVAL;
    struct vfs_file *file;
    int err = vfs_open(path, FILE_READ, &file);
    if (err < 0)
        return err;
    struct file_info info;
    err = vfs_fstat(file, &info);
    if (err == 0 && read_whole_hook != NULL)
        read_whole_hook(file);
    if (err == 0 && info.type != FILE_TYPE_FILE)
        err = -EISDIR;
    if (err == 0 && info.size > max_size)
        err = -EFBIG;
    uint8_t *data = NULL;
    if (err == 0) {
        data = kmalloc(info.size ? info.size : 1);
        if (data == NULL)
            err = -ENOMEM;
    }
    size_t done = 0;
    while (err == 0 && done < info.size) {
        long n = vfs_read(file, data + done, info.size - done);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            break;                          /* shorter than it said */
        else
            done += (size_t)n;
    }
    vfs_close(file);
    if (err < 0) {
        kfree(data);
        return err;
    }
    *data_out = data;
    *size_out = done;
    return 0;
}

/* ----------------------------------------------- confined lookups (G5) -- */

/*
 * CONFINED ("BENEATH") LOOKUPS - for giving a program one folder and
 * nothing else (docs/AI.md, FR-05 and FR-10: an agent's folder). A path
 * is resolved RELATIVE to an open directory, the BASE, and anything that
 * would leave the base is refused with -EXDEV, as Linux's openat2(2) does
 * with RESOLVE_BENEATH | RESOLVE_NO_XDEV (the model):
 *
 *   - an absolute path, or an absolute link target;
 *   - ".." that would climb above the base. A ".." that stays inside
 *     ("a/../b") is allowed, and taken on the text, the way vfs_normalize
 *     takes every ".." in Kovalen (not Linux's walk up the real parent);
 *   - a relative link whose target, put in the link's place, leaves the
 *     base (Linux's RESOLVE_BENEATH too). Links inside are followed as
 *     usual (LINK_FOLLOW_MAX, protected links) - unless the base was
 *     opened FILE_NO_LINKS: then any link met is -ELOOP
 *     (RESOLVE_NO_SYMLINKS). Not RESOLVE_IN_ROOT,
 *     which would read "/" in a link as the base: a link meant for the
 *     whole system would quietly name some other file inside the folder;
 *     refused, it is plain to see;
 *   - a mount point on the way, or as the target: the folder given is one
 *     file system's, never what someone mounts inside it (RESOLVE_NO_XDEV,
 *     always on). Hard links are another story: a hard link made inside
 *     the folder to a file elsewhere IS a file of the folder (as on Linux).
 *
 * RACES. Kovalen's VFS works on path TEXT (no dentry tree): a lookup
 * finds the file system by the mount table, then the driver walks the
 * text from that file system's root, and a driver never follows a link
 * (on the way: -ENOTDIR; at the end: -ELOOP). The walk below decides the
 * whole text first - every link replaced, every ".." taken - and the
 * operation then runs on exactly that text, under the file system's
 * lock, after checking under the SAME lock (beneath_check_locked) that
 *   (1) the text still leads to the base's file system, to the place
 *       below the base it was meant for (nothing mounted there since),
 *   (2) the base's own path still names the base directory (its
 *       identity, vfs_file_identity): not renamed away, nothing else put
 *       in its place.
 * Renames take the same lock, so nothing can move between that check and
 * the driver's walk. A directory renamed out of the base during a lookup
 * thus makes it fail (-ENOENT: the text leads nowhere) and never escape;
 * a directory swapped for a link makes it fail (-ENOTDIR / -ELOOP); the
 * base renamed, -ESTALE. Linux needs a sequence counter (rename_lock)
 * because its walk follows ".." through the real tree; ours never walks
 * up, so the check at the end is enough. The handle names its folder by
 * the path it was opened at: once the folder is renamed, confined lookups
 * through it fail with -ESTALE rather than reach what has that name now.
 *
 * Kernel-internal for now. G8 gives programs a directory handle with
 * confined rights (docs/AI.md, section 6.2).
 */
struct beneath {
    struct vfs_file   *base;
    struct filesystem *fs;                      /* the base's file system  */
    char base_inside[FILE_PATH_MAX];            /* the base, inside fs     */
    char inside[FILE_PATH_MAX];                 /* the target, inside fs   */
};

/* For the tests: called between the walk and the operation, no locks
 * held - where a rename racing the lookup would land. */
static void (*beneath_hook)(void *arg);
static void *beneath_hook_arg;

void vfs_beneath_set_test_hook(void (*fn)(void *arg), void *arg)
{
    beneath_hook_arg = arg;
    beneath_hook = fn;
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool vfs_beneath_test_hook_disarm(void)
{
    bool was = beneath_hook != NULL;
    beneath_hook = NULL;
    beneath_hook_arg = NULL;
    return was;
}

/* Lexical normalisation of a RELATIVE path, below the base: "." goes, a
 * name and a ".." after it cancel, a ".." with no name before it would
 * leave the base: -EXDEV. `out` (FILE_PATH_MAX): "" for the base itself,
 * or "a/b" (no '/' at either end). */
static int beneath_normalize(const char *in, char *out)
{
    size_t length = 0;
    const char *p = in;
    while (*p) {
        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        size_t n = (size_t)(p - start);
        if (n >= FILE_NAME_MAX)
            return -ENAMETOOLONG;
        if (n == 1 && start[0] == '.')
            continue;
        if (n == 2 && start[0] == '.' && start[1] == '.') {
            if (length == 0)
                return -EXDEV;                  /* above the base */
            while (length > 0 && out[length - 1] != '/')
                length--;
            if (length > 0)
                length--;
            continue;
        }
        if (length > 0)
            out[length++] = '/';
        if (length + n >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        memcpy(out + length, start, n);
        length += n;
    }
    out[length] = '\0';
    return 0;
}

/* `dir` and then `rel` ("" = dir itself), with a '/' between when both
 * have something: a path below an absolute `dir` ("/" alone ends in '/'
 * already), or below a path inside a file system ("" is its root). */
static int beneath_join(const char *dir, const char *rel, char *out)
{
    size_t a = strlen(dir), b = strlen(rel);
    bool slash = a > 0 && b > 0 && dir[a - 1] != '/';
    if (a + slash + b >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    memcpy(out, dir, a);
    if (slash)
        out[a] = '/';
    memcpy(out + a + slash, rel, b + 1);
    return 0;
}

static bool mounted_exactly_at(const char *path)
{
    mutex_lock(&mount_lock);
    bool found = false;
    for (size_t i = 0; i < mount_count && !found; i++)
        found = strcmp(mounts[i].path, path) == 0;
    mutex_unlock(&mount_lock);
    return found;
}

/*
 * Lock of fs held, `relative` resolved from the confined lookup's text.
 * 0 if it is still the place the walk meant - beneath the base - and the
 * base is still where it was (RACES, above); else -EXDEV or -ESTALE.
 */
static int beneath_check_locked(struct filesystem *fs, const char *relative,
                                const struct beneath *b)
{
    if (fs != b->fs || strcmp(relative, b->inside) != 0)
        return -EXDEV;                          /* mounted over since */
    struct vfs_file *probe = kzalloc(sizeof *probe);
    if (probe == NULL)
        return -ENOMEM;
    probe->fs = fs;
    probe->flags = FILE_READ;
    mutex_init(&probe->lock, "confined lookup");
    /* The kernel's own look at the base: no permission check. */
    int err = fs->ops->open(fs, b->base_inside, FILE_READ, probe);
    if (err == 0) {
        bool same = probe->type == FILE_TYPE_DIR &&
                    vfs_file_identity(probe) == vfs_file_identity(b->base);
        fs->ops->close(probe);
        err = same ? 0 : -ESTALE;
    } else if (err != -ENOMEM && err != -EIO) {
        err = -ESTALE;                          /* gone, or not a folder now */
    }
    kfree(probe);
    return err;
}

/*
 * The walk: `path` below `base`, every link on the way (and at the end
 * with `follow_last`) replaced by its target, checked at each step.
 * Fills `b` and the absolute path to operate on (`global`, FILE_PATH_MAX).
 */
static int beneath_walk(struct vfs_file *base, const char *path, bool follow_last,
                        char *global, struct beneath *b)
{
    if (base == NULL || base->type != FILE_TYPE_DIR)
        return -ENOTDIR;
    if (base->path == NULL || path == NULL)
        return -EINVAL;
    if (path[0] == '\0')
        return -ENOENT;
    if (path[0] == '/')
        return -EXDEV;
    if (strnlen(path, FILE_PATH_MAX) >= FILE_PATH_MAX)
        return -ENAMETOOLONG;

    /* Where the base is inside its file system, now. */
    b->base = base;
    char normal[FILE_PATH_MAX];
    strlcpy(normal, base->path, sizeof normal);
    struct filesystem *fs;
    const char *relative;
    int err = resolve(normal, &fs, &relative);
    if (err < 0)
        return err;
    b->fs = fs;
    if (fs != base->fs)
        err = -ESTALE;                          /* mounted over since */
    else
        strlcpy(b->base_inside, relative, sizeof b->base_inside);
    release(fs);        /* the base's own open keeps fs alive meanwhile */
    if (err < 0)
        return err;

    char *work = kmalloc(5 * FILE_PATH_MAX);
    if (work == NULL)
        return -ENOMEM;
    char *rel = work, *prefix = work + FILE_PATH_MAX, *target = work + 2 * FILE_PATH_MAX,
         *joined = work + 3 * FILE_PATH_MAX;          /* 2 * FILE_PATH_MAX */
    struct cred cred = cred_current();
    unsigned followed = 0;
    /* A base opened FILE_NO_LINKS: every link met is refused, the last
     * part's too when it would be followed. (One swapped in after this
     * walk fails in the driver, which never follows a link.) */
    bool no_links = (base->flags & FILE_NO_LINKS) != 0;
    err = beneath_normalize(path, rel);
    /* rel[0..pos) is checked: no link, no mount point; pos starts a name. */
    size_t pos = 0;
    while (err == 0 && rel[pos] != '\0') {
        size_t next = pos;
        while (rel[next] != '\0' && rel[next] != '/')
            next++;
        bool last = rel[next] == '\0';
        memcpy(prefix, rel, next);
        prefix[next] = '\0';
        err = beneath_join(base->path, prefix, global);
        if (err < 0)
            break;
        if (mounted_exactly_at(global)) {
            err = -EXDEV;                       /* another file system */
            break;
        }
        int found = last && !follow_last ? 0 : link_at(global, &cred, target);
        if (found < 0) {
            err = found;
            break;
        }
        if (found == 0) {
            pos = last ? next : next + 1;
            continue;
        }
        if (no_links) {
            err = -ELOOP;
            break;
        }
        if (++followed > LINK_FOLLOW_MAX) {
            err = -ELOOP;
            break;
        }
        if (target[0] == '/') {
            err = -EXDEV;                       /* absolute: leaves the base */
            break;
        }
        /* The target in the link's place: rel[0..pos) (its folder, with
         * its '/'), the target, the rest; then walked again from the base. */
        size_t t = strlen(target), rest = strlen(rel + next);
        if (pos + t + rest >= 2 * FILE_PATH_MAX) {
            err = -ENAMETOOLONG;
            break;
        }
        memcpy(joined, rel, pos);
        memcpy(joined + pos, target, t);
        memcpy(joined + pos + t, rel + next, rest + 1);
        err = beneath_normalize(joined, rel);
        pos = 0;
    }
    if (err == 0)
        err = beneath_join(base->path, rel, global);
    if (err == 0)
        err = beneath_join(b->base_inside, rel, b->inside);
    kfree(work);
    if (err == 0 && beneath_hook != NULL)
        beneath_hook(beneath_hook_arg);
    return err;
}

int vfs_open_beneath(struct vfs_file *base, const char *path, unsigned flags,
                     struct vfs_file **out)
{
    /* (FILE_UNNAMED only by path: memfd_create has no folder handle.) */
    if (flags & ~(FILE_OPEN_FLAGS_ALL & ~FILE_UNNAMED))
        return -EINVAL;
    bool follow = !(flags & FILE_NOFOLLOW) &&
                  !((flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE));
    struct beneath *b = kmalloc(sizeof *b);
    char *global = kmalloc(FILE_PATH_MAX);
    int err = b == NULL || global == NULL ? -ENOMEM : beneath_walk(base, path, follow, global, b);
    if (err == 0)
        err = open_at(global, flags, b, out);
    kfree(global);
    kfree(b);
    return err;
}

/* One of `info` (the details alone) or `details` (with every time, to
 * the nanosecond, as FILE_TIMES_STAT) is filled in. */
static int stat_beneath(struct vfs_file *base, const char *path, bool follow,
                        struct file_info *info, struct file_details *details)
{
    struct beneath *b = kmalloc(sizeof *b);
    char *global = kmalloc(FILE_PATH_MAX);
    int err = b == NULL || global == NULL ? -ENOMEM : beneath_walk(base, path, follow, global, b);
    struct filesystem *fs;
    const char *relative;
    if (err == 0)
        err = resolve(global, &fs, &relative);
    if (err == 0) {
        struct cred cred = cred_current();
        mutex_lock(&fs->lock);
        err = beneath_check_locked(fs, relative, b);
        if (err == 0)
            err = stat_locked(fs, relative, &cred, details != NULL ? &details->info : info);
        if (err == 0 && details != NULL)
            err = details_times_locked(fs, relative, NULL, details);
        mutex_unlock(&fs->lock);
        release(fs);
    }
    kfree(global);
    kfree(b);
    return err;
}

int vfs_stat_beneath(struct vfs_file *base, const char *path, bool follow,
                     struct file_info *out)
{
    return stat_beneath(base, path, follow, out, NULL);
}

int vfs_details_beneath(struct vfs_file *base, const char *path, bool follow,
                        struct file_details *out)
{
    return stat_beneath(base, path, follow, NULL, out);
}

/*
 * A name below `base` removed (a file or link with `dir` false, an empty
 * folder with it): the confined walk decides the place, its last part
 * never followed - a link is removed as itself - and the removal runs on
 * exactly that place under the file system's lock, after the same check
 * as an open (beneath_check_locked). So a folder swapped for a link to
 * somewhere else meanwhile makes it fail instead of removing what the
 * link leads to (src/fs/tree.c deletes whole trees with these). The base
 * itself is never removed here (-EBUSY: it is open).
 */
static int remove_beneath_once(struct vfs_file *base, const char *path, bool dir,
                               const struct file_replace_expect *expect, bool link,
                               bool *busy_retry)
{
    struct beneath *b = kmalloc(sizeof *b);
    char *global = kmalloc(FILE_PATH_MAX);
    int err = b == NULL || global == NULL ? -ENOMEM : beneath_walk(base, path, false, global, b);
    if (err == 0 && strcmp(b->inside, b->base_inside) == 0)
        err = -EBUSY;                           /* the base: open */
    if (err == 0)
        drop_cached(global, dir);   /* (idle page caches only; see vfs_unlink) */
    struct filesystem *fs;
    const char *relative;
    if (err == 0)
        err = resolve(global, &fs, &relative);
    if (err == 0) {
        struct cred cred = cred_current();
        if (fs->read_only) {
            err = -EROFS;
        } else {
            mutex_lock(&fs->lock);
            err = beneath_check_locked(fs, relative, b);
            if (err == 0)
                err = security_store_guard(fs, relative);
            if (err == 0 && *relative == '\0')
                err = dir ? -EBUSY : -EISDIR;
            if (err == 0 && dir &&
                (holds_bind_root(fs, relative) || holds_mount_point_dir(fs, relative)))
                err = -EBUSY;
            if (err == 0)
                err = CALLER_MAY(check_remove(fs, relative, &cred));
            /* K820: only the file the caller checked, under this lock;
             * K1453: or only a link, as checked. */
            if (err == 0 && expect != NULL)
                err = link ? still_a_link_locked(fs, relative, expect)
                           : still_expected_locked(fs, relative, expect);
            if (err == 0)
                err = dir ? fs->ops->rmdir(touched(fs), relative)
                          : fs->ops->unlink(touched(fs), relative);
            mutex_unlock(&fs->lock);
        }
        release(fs);
        /* Busy: perhaps an idle cache of the same file by another name
         * (vfs_unlink's retry); the caller tries once more. */
        if (err == -EBUSY && busy_retry != NULL)
            *busy_retry = drop_cached_volume(global);
    }
    kfree(global);
    kfree(b);
    return err;
}

static int remove_beneath(struct vfs_file *base, const char *path, bool dir,
                          const struct file_replace_expect *expect, bool link)
{
    if (!expect_valid(expect) || (link && expect == NULL))
        return -EINVAL;
    bool again = false;
    int err = remove_beneath_once(base, path, dir, expect, link, &again);
    if (err == -EBUSY && again)
        err = remove_beneath_once(base, path, dir, expect, link, NULL);
    return err;
}

int vfs_unlink_beneath(struct vfs_file *base, const char *path)
{
    return remove_beneath(base, path, false, NULL, false);
}

int vfs_unlink_beneath_known(struct vfs_file *base, const char *path,
                             const struct file_replace_expect *expect)
{
    return remove_beneath(base, path, false, expect, false);
}

int vfs_unlink_beneath_link(struct vfs_file *base, const char *path,
                            const struct file_replace_expect *expect)
{
    return remove_beneath(base, path, false, expect, true);
}

int vfs_rmdir_beneath(struct vfs_file *base, const char *path)
{
    return remove_beneath(base, path, true, NULL, false);
}

int vfs_mkdir_beneath(struct vfs_file *base, const char *path, unsigned flags)
{
    if (flags & ~FILE_PRIVATE)
        return -EINVAL;
    struct beneath *b = kmalloc(sizeof *b);
    char *global = kmalloc(FILE_PATH_MAX);
    int err = b == NULL || global == NULL ? -ENOMEM : beneath_walk(base, path, false, global, b);
    struct filesystem *fs;
    const char *relative;
    if (err == 0)
        err = resolve(global, &fs, &relative);
    if (err == 0) {
        struct cred cred = cred_current();
        if (fs->read_only) {
            err = -EROFS;
        } else {
            mutex_lock(&fs->lock);
            err = beneath_check_locked(fs, relative, b);
            if (err == 0)
                err = security_store_guard(fs, relative);
            if (err == 0 && *relative == '\0')
                err = -EEXIST;
            if (err == 0)
                err = CALLER_MAY(check_create(fs, relative, &cred));
            if (err == 0)
                err = mkdir_locked(fs, relative, flags);
            mutex_unlock(&fs->lock);
        }
        release(fs);
    }
    kfree(global);
    kfree(b);
    return err;
}

/* The walk, lock and check every one-name beneath call shares: `path`
 * below `base` (never followed), then `fn` under the volume's lock with
 * the name checked again (beneath_check_locked) and, for a change, the
 * volume writable and the security store guarded. */
struct beneath_call {
    int (*fn)(struct filesystem *fs, const char *relative, const struct cred *c, void *arg);
    void *arg;
    bool writes;
};

static int beneath_name_call(struct vfs_file *base, const char *path,
                             const struct beneath_call *call)
{
    struct beneath *b = kmalloc(sizeof *b);
    char *global = kmalloc(FILE_PATH_MAX);
    int err = b == NULL || global == NULL ? -ENOMEM : beneath_walk(base, path, false, global, b);
    struct filesystem *fs;
    const char *relative;
    if (err == 0)
        err = resolve(global, &fs, &relative);
    if (err == 0) {
        struct cred cred = cred_current();
        if (call->writes && fs->read_only) {
            err = -EROFS;
        } else {
            mutex_lock(&fs->lock);
            err = beneath_check_locked(fs, relative, b);
            if (err == 0 && call->writes)
                err = security_store_guard(fs, relative);
            if (err == 0)
                err = call->fn(fs, relative, &cred, call->arg);
            mutex_unlock(&fs->lock);
        }
        release(fs);
    }
    kfree(global);
    kfree(b);
    return err;
}

static int symlink_beneath_fn(struct filesystem *fs, const char *relative, const struct cred *c,
                              void *target)
{
    if (*relative == '\0')
        return -EEXIST;
    if (fs->ops->symlink == NULL)
        return -EPERM;
    int err = cred_is_root(c) ? 0 : check_create(fs, relative, c);
    return err < 0 ? err : fs->ops->symlink(touched(fs), relative, target);
}

int vfs_symlink_beneath(struct vfs_file *base, const char *path, const char *target)
{
    if (target == NULL || target[0] == '\0' || strnlen(target, FILE_PATH_MAX) >= FILE_PATH_MAX)
        return -EINVAL;
    struct beneath_call call = { symlink_beneath_fn, (void *)target, true };
    return beneath_name_call(base, path, &call);
}

static int readlink_beneath_fn(struct filesystem *fs, const char *relative, const struct cred *c,
                               void *out)
{
    return readlink_locked(fs, relative, c, out);
}

int vfs_readlink_beneath(struct vfs_file *base, const char *path, char *out)
{
    struct beneath_call call = { readlink_beneath_fn, out, false };
    return beneath_name_call(base, path, &call);
}

static int chmod_beneath_fn(struct filesystem *fs, const char *relative, const struct cred *c,
                            void *mode)
{
    /* The last part is not followed: a link there is -ELOOP (chmod_locked). */
    return chmod_locked(fs, relative, *(const uint32_t *)mode, c);
}

int vfs_chmod_beneath(struct vfs_file *base, const char *path, uint32_t mode)
{
    if (mode & ~FILE_MODE_BITS)
        return -EINVAL;
    struct beneath_call call = { chmod_beneath_fn, &mode, true };
    return beneath_name_call(base, path, &call);
}

struct chown_ids {
    uint32_t uid, gid;
};

static int chown_beneath_fn(struct filesystem *fs, const char *relative, const struct cred *c,
                            void *ids)
{
    const struct chown_ids *i = ids;
    /* The last part is not followed: a link there is -ELOOP (chown_locked). */
    int err = agent_check(fs, relative, c, true);
    return err < 0 ? err : chown_locked(fs, relative, i->uid, i->gid);
}

int vfs_chown_beneath(struct vfs_file *base, const char *path, uint32_t uid, uint32_t gid)
{
    struct cred cred = cred_current();
    if (!cred_is_root(&cred))
        return -EPERM;                  /* giving files away: root only */
    struct account_entry account;
    if (!account_by_uid(uid, &account) || !account_group_exists(gid))
        return -EINVAL;
    struct chown_ids ids = { uid, gid };
    struct beneath_call call = { chown_beneath_fn, &ids, true };
    return beneath_name_call(base, path, &call);
}

/*
 * RIGHTS ON AN OPEN FILE (fresh review of audit 14, F1). A saver makes
 * its temporary private, writes it, then gives it the rights of the file
 * it replaces. Done by name after the close, another account that writes
 * the folder can delete the closed temporary and put a hard link to some
 * other file there (a link it may make: it can read and write that file)
 * - and root's chown then gives that file away. So the rights are set
 * while the temporary is still open, and only if the name still leads to
 * the very file the caller holds, judged under the volume's lock with the
 * change: nothing can be swapped in between. Kovalen's VFS works on path
 * text, so "this handle's file" is its name checked against its identity
 * (vfs_file_identity), as FILE_SAME_AS and beneath_check_locked do.
 */

/* Lock held: 0 if `relative` names the file `held` is an open of (never
 * through a link: a link there is -ELOOP); else -ESTALE. */
static int same_file_locked(struct filesystem *fs, const char *relative,
                            const struct vfs_file *held)
{
    if (fs != held->fs || *relative == '\0')
        return -ESTALE;
    struct file_info info;
    int err = fs->ops->stat(fs, relative, &info);
    if (err == 0 && info.type == FILE_TYPE_LINK)
        return -ELOOP;
    if (err < 0)
        return err == -ENOMEM || err == -EIO ? err : -ESTALE;
    struct vfs_file *probe = kzalloc(sizeof *probe);
    if (probe == NULL)
        return -ENOMEM;
    probe->fs = fs;
    probe->flags = FILE_READ;
    mutex_init(&probe->lock, "rights check");
    /* The kernel's own look: no permission check (the change below has
     * its own), and not counted as an open (beneath_check_locked). */
    err = fs->ops->open(fs, relative, FILE_READ, probe);
    if (err == 0) {
        bool same = probe->type == held->type &&
                    vfs_file_identity(probe) == vfs_file_identity(held);
        fs->ops->close(probe);
        err = same ? 0 : -ESTALE;
    } else if (err != -ENOMEM && err != -EIO) {
        err = -ESTALE;
    }
    kfree(probe);
    return err;
}

struct rights_change {
    const struct vfs_file *held;
    uint32_t mode, uid, gid;            /* FILE_RIGHTS_KEEP: as it is */
};

/* Lock held: the checks, then the owner and the mode. A part the driver
 * keeps nothing of is left out; -ENOSYS only when nothing could be set. */
static int rights_locked(struct filesystem *fs, const char *relative, const struct cred *c,
                         const struct rights_change *r)
{
    int err = same_file_locked(fs, relative, r->held);
    if (err < 0)
        return err;
    bool owner = r->uid != FILE_RIGHTS_KEEP || r->gid != FILE_RIGHTS_KEEP;
    bool set_any = false, skipped = false;
    if (owner) {
        if (!cred_is_root(c))
            return -EPERM;              /* giving files away: root only */
        err = agent_check(fs, relative, c, true);
        struct file_info now;
        if (err == 0)
            err = fs->ops->stat(fs, relative, &now);
        if (err < 0)
            return err;
        uint32_t uid = r->uid == FILE_RIGHTS_KEEP ? now.uid : r->uid;
        uint32_t gid = r->gid == FILE_RIGHTS_KEEP ? now.gid : r->gid;
        if (fs->ops->chown == NULL) {
            skipped = true;             /* FAT, exFAT: the place decides */
        } else if (uid != now.uid || gid != now.gid) {
            err = chown_locked(fs, relative, uid, gid);
            if (err < 0)
                return err;
            set_any = true;
        } else {
            set_any = true;             /* already so */
        }
    }
    if (r->mode != FILE_RIGHTS_KEEP) {
        err = chmod_locked(fs, relative, r->mode, c);
        if (err == -ENOSYS)
            skipped = true;
        else if (err < 0)
            return err;
        else
            set_any = true;
    }
    return skipped && !set_any ? -ENOSYS : 0;
}

/* The owner and group asked for must exist (as vfs_chown). */
static int rights_request_valid(uint32_t mode, uint32_t uid, uint32_t gid)
{
    if (mode != FILE_RIGHTS_KEEP && (mode & ~FILE_MODE_BITS))
        return -EINVAL;
    if (mode == FILE_RIGHTS_KEEP && uid == FILE_RIGHTS_KEEP && gid == FILE_RIGHTS_KEEP)
        return -EINVAL;                 /* nothing to change */
    if (uid != FILE_RIGHTS_KEEP || gid != FILE_RIGHTS_KEEP) {
        struct cred cred = cred_current();
        if (!cred_is_root(&cred))
            return -EPERM;
        struct account_entry account;
        if ((uid != FILE_RIGHTS_KEEP && !account_by_uid(uid, &account)) ||
            (gid != FILE_RIGHTS_KEEP && !account_group_exists(gid)))
            return -EINVAL;
    }
    return 0;
}

static int rights_beneath_fn(struct filesystem *fs, const char *relative, const struct cred *c,
                             void *change)
{
    return rights_locked(fs, relative, c, change);
}

int vfs_rights_beneath(struct vfs_file *base, const char *path, const struct vfs_file *held,
                       uint32_t mode, uint32_t uid, uint32_t gid)
{
    if (held == NULL)
        return -EBADF;
    int err = rights_request_valid(mode, uid, gid);
    if (err < 0)
        return err;
    struct rights_change change = { held, mode, uid, gid };
    struct beneath_call call = { rights_beneath_fn, &change, true };
    return beneath_name_call(base, path, &call);
}

int vfs_file_set_rights(struct vfs_file *file, uint32_t mode, uint32_t uid, uint32_t gid)
{
    if (file == NULL || file->path == NULL)
        return -EBADF;
    int err = rights_request_valid(mode, uid, gid);
    if (err < 0)
        return err;
    struct rights_change change = { file, mode, uid, gid };
    struct cred cred = cred_current();
    /* By the name it was opened at; the last part never followed, and
     * whatever leads there now must be this very file (same_file_locked). */
    return NAME_OP(file->path, NOFOLLOW, true, rights_locked(fs, relative, &cred, &change));
}

/* One try of vfs_rename_beneath; *busy_retry as remove_beneath_once. */
static int rename_beneath_once(struct vfs_file *base, const char *from, const char *to,
                               const struct replace_opts *replace,
                               const struct file_replace_expect *from_expect, bool *busy_retry)
{
    struct beneath *ba = kmalloc(sizeof *ba), *bb = kmalloc(sizeof *bb);
    char *ga = kmalloc(FILE_PATH_MAX), *gb = kmalloc(FILE_PATH_MAX);
    int err = ba == NULL || bb == NULL || ga == NULL || gb == NULL ? -ENOMEM
            : beneath_walk(base, from, false, ga, ba);
    if (err == 0)
        err = beneath_walk(base, to, false, gb, bb);
    /* The base itself is open (and can't move under its own handle). */
    if (err == 0 && (strcmp(ba->inside, ba->base_inside) == 0 ||
                     strcmp(bb->inside, bb->base_inside) == 0))
        err = -EBUSY;
    bool same_name = err == 0 && strcmp(ga, gb) == 0;
    if (err == 0 && !same_name) {
        if (below(gb, ga) != NULL)
            err = -EINVAL;                      /* a folder into itself */
        else if (holds_mount_point(ga) || holds_mount_point(gb))
            err = -EBUSY;
    }
    /* (The same name onto itself goes on too: rename_in answers as a
     * rename would, under the lock, and changes nothing.) */
    if (err == 0) {
        if (!same_name) {
            drop_cached(ga, replace == NULL);
            drop_cached(gb, replace == NULL);
        }
        const char *rel_a, *rel_b;
        struct filesystem *fa, *fb;
        err = resolve(ga, &fa, &rel_a);
        if (err == 0) {
            err = resolve(gb, &fb, &rel_b);
            if (err == 0) {
                err = fa != fb ? -EXDEV : rename_in(fa, rel_a, rel_b, replace, ba, bb, from_expect);
                release(fb);
            }
            release(fa);
        }
        if (err == -EBUSY && busy_retry != NULL)
            *busy_retry = drop_cached_volume(ga);
    }
    kfree(gb);
    kfree(ga);
    kfree(bb);
    kfree(ba);
    return err;
}

int vfs_rename_beneath(struct vfs_file *base, const char *from, const char *to,
                       bool replace, const struct file_replace_expect *expect)
{
    if ((expect != NULL && !replace) ||
        (expect != NULL && (expect->reserved != 0 || expect->modified_ns >= 1000000000u)))
        return -EINVAL;
    /* Neither name is followed: `to` a link is -ELOOP for a replace
     * (NOFOLLOW), -EEXIST for a rename (rename never replaces). */
    struct replace_opts opts = {
        FILE_REPLACE_NOFOLLOW | (expect != NULL ? FILE_REPLACE_EXPECT : 0u), expect
    };
    const struct replace_opts *r = replace ? &opts : NULL;
    bool again = false;
    int err = rename_beneath_once(base, from, to, r, NULL, &again);
    if (err == -EBUSY && again)
        err = rename_beneath_once(base, from, to, r, NULL, NULL);
    return err;
}

int vfs_rename_beneath_known(struct vfs_file *base, const char *from, const char *to,
                             const struct file_replace_expect *from_expect)
{
    if (from_expect == NULL || !expect_valid(from_expect))
        return -EINVAL;
    bool again = false;
    int err = rename_beneath_once(base, from, to, NULL, from_expect, &again);
    if (err == -EBUSY && again)
        err = rename_beneath_once(base, from, to, NULL, from_expect, NULL);
    return err;
}

/* --------------------------------------------------------------- setup -- */

/* ------------------------------------------------------------- places -- */

int vfs_place(const char *path, char *real_out, struct filesystem **fs_out,
              uint64_t *serial_out, char *relative_out, bool *ignore_case_out)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_realpath(path, true, normal);
    if (err < 0)
        return err;
    strlcpy(real_out, normal, FILE_PATH_MAX);
    struct filesystem *fs;
    const char *relative;
    err = resolve(normal, &fs, &relative);
    if (err < 0)
        return err;
    struct cred cred = cred_current();
    struct file_info info;
    mutex_lock(&fs->lock);
    err = cred_is_root(&cred) ? 0 : check_traverse(fs, relative, &cred);
    if (err == 0)
        err = fs->ops->stat(fs, relative, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0) {
        *fs_out = fs;
        *serial_out = fs->serial;
        *ignore_case_out = fs->ignore_case;
        strlcpy(relative_out, relative, FILE_PATH_MAX);
    }
    mutex_unlock(&fs->lock);
    release(fs);
    return err;
}

static int file_place(struct vfs_file *file, char *relative_out, uint64_t *serial_out,
                      int *alias_out)
{
    if (file->path == NULL)
        return -EINVAL;
    char normal[FILE_PATH_MAX];
    if (strlcpy(normal, file->path, sizeof normal) >= sizeof normal)
        return -ENAMETOOLONG;
    struct filesystem *fs;
    const char *relative;
    int err = resolve(normal, &fs, &relative);
    if (err < 0)
        return err;
    if (fs != file->fs) {
        err = -ESTALE;                  /* mounted over since */
    } else {
        mutex_lock(&fs->lock);
        *serial_out = fs->serial;
        /* For the agents' verdicts the path must still name THIS file
         * (audit 17 review r2 L1, K1705): file->path is where it was
         * opened, and a rename since (into .search, or another file now
         * at the old name) would have the verdict judge another place.
         * A volume mounted read-only can't rename; elsewhere a path that
         * names something else now, or nothing, is -ESTALE: refused. */
        if (alias_out != NULL) {
            int same = fs->read_only || *relative == '\0'
                     ? 0 : same_file_locked(fs, relative, file);
            *alias_out = same < 0 ? same : vfs_private_alias_locked(fs, relative);
        }
        mutex_unlock(&fs->lock);
        strlcpy(relative_out, relative, FILE_PATH_MAX);
    }
    release(fs);
    return err;
}

int vfs_file_place(struct vfs_file *file, char *relative_out, uint64_t *serial_out)
{
    return file_place(file, relative_out, serial_out, NULL);
}

int vfs_file_place_private(struct vfs_file *file, char *relative_out, uint64_t *serial_out,
                           int *alias_out)
{
    *alias_out = -EIO;                  /* no place, no verdict: refused */
    return file_place(file, relative_out, serial_out, alias_out);
}

void vfs_init(void)
{
    /* "/" belongs to root (0755); /tmp is for everybody, sticky (1777):
     * anyone may make files there, only their owner delete them. */
    struct filesystem *root = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    struct filesystem *tmp = ramfs_create(UID_ROOT, GID_ROOT, 01777);
    struct filesystem *bin = bootfs_create(BOOT_FOLDER_PROGRAMS);
    struct filesystem *res = bootfs_create(BOOT_FOLDER_RESOURCES);
    /* /dev (devfs.c) and, in it, /dev/shm: shared memory by name, for
     * everybody and sticky like /tmp. */
    struct filesystem *dev = devfs_create();
    struct filesystem *shm = ramfs_create(UID_ROOT, GID_ROOT, 01777);
    if (root == NULL || tmp == NULL || bin == NULL || res == NULL || dev == NULL || shm == NULL)
        panic("vfs_init: out of memory");
    ramfs_unlink_open(shm);
    /* Their sizes (audit 9, K1012; decided for the owner): each may hold
     * at most half the RAM in files (Linux's tmpfs default), one account
     * other than root a quarter of it (the same quarter its shared memory
     * gets), and half the inodes - so no account can take /tmp or
     * /dev/shm, or the RAM through them, from everybody else. */
    uint64_t ram = pmm_total_pages();
    struct ramfs_limits shared = {
        .max_pages = ram / 2, .max_inodes = 1u << 20, .max_entries = 1u << 20,
        .account_pages = ram / 4, .account_inodes = 1u << 19,
    };
    if (ramfs_set_limits(tmp, &shared) < 0 || ramfs_set_limits(shm, &shared) < 0)
        panic("vfs_init: can't set /tmp's limits");
    if (vfs_mount("/", root) < 0 || vfs_mkdir("/bin") < 0 || vfs_mkdir("/res") < 0 ||
        vfs_mkdir("/tmp") < 0 || vfs_mount("/bin", bin) < 0 || vfs_mount("/res", res) < 0 ||
        vfs_mount("/tmp", tmp) < 0 || vfs_mkdir("/dev") < 0 || vfs_mount("/dev", dev) < 0 ||
        vfs_mount("/dev/shm", shm) < 0)
        panic("vfs_init: can't set up the root directory");
}
