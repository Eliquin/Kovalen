/*
 * devfs.c - /dev: device files every program can count on.
 *
 *     /dev/null   reads say "end of file"; writes take everything and
 *                 keep nothing
 *     /dev/zero   reads give zero bytes, as many as asked; writes as null
 *     /dev/shm    a folder: the RAM file system mounted there (vfs_init,
 *                 mode 1777 like /tmp) holds shared memory by name -
 *                 musl's shm_open is open("/dev/shm/NAME"), and its files
 *                 are mapped MEMORY_SHARED through the page cache like any
 *                 file's (abi/memory.h). Unlike elsewhere, a name there
 *                 can go while the file is open or mapped (Unix's rule,
 *                 ramfs_unlink_open): shm_unlink right after shm_open,
 *                 and memfd_create, depend on it
 *     /dev/random, /dev/urandom
 *                 the kernel's random generator (lib/random.h), the same
 *                 for both, as on Linux since 5.18 - with Kovalen's rule
 *                 for programs: never a byte from an unseeded generator.
 *                 A read waits until the generator is READY, as musl's
 *                 getrandom does (K466), however long that takes; the
 *                 wait ends with -EINTR on a signal or a kill. It waits
 *                 outside devfs's lock (fs_ops.read_wait), so /dev/null
 *                 and the rest never wait with it. Linux's /dev/urandom
 *                 gives unseeded bytes instead, and its /dev/random with
 *                 O_NONBLOCK says EAGAIN; Kovalen's files have no
 *                 non-blocking mode, so both always wait (on the Legion
 *                 RDSEED makes the generator ready at boot). The wait
 *                 also comes before the open file's own lock (vfs_read),
 *                 so another user of the same open file is never stuck
 *                 behind it. Reads take no devfs lock at all (its
 *                 devices keep no state: fs_ops.read_without_lock), and
 *                 the system call clears its buffers after copying the
 *                 bytes out and ends a long read early at a signal or a
 *                 kill (vfs_file.secret_reads). Once ready,
 *                 a read gives every byte asked for, up to
 *                 DEV_RANDOM_READ_MAX at a time, made RANDOM_PIECE bytes
 *                 per hold of the generator's lock (interrupts are off
 *                 while it makes them). Nothing can be written to them,
 *                 not even by root (mode 0444; an open for writing is
 *                 -EACCES, or -EPERM for root): Linux mixes such writes
 *                 into its pool, but the generator takes its seed only
 *                 from the sources it can vouch for (K649)
 *
 * Why a file system and not a special case in the system calls: a device
 * file is then a real open file (a vfs_file, a handle) everywhere a file
 * is - SYS_FILE_OPEN, a spawned program's standard handles (posix_spawn
 * with an "open /dev/null" action, Rust's Stdio::null), the shell's
 * redirections, stat - and permissions are the VFS's, as for any file.
 *
 * The devices are FILE_TYPE_DEVICE (abi/file.h): never in a page cache,
 * never mapped, never executed, size 0. Nothing in /dev can be created,
 * removed or renamed (-EPERM); null and zero are rw for everybody (0666),
 * random and urandom r for everybody (0444), all owned by root, and the
 * folders r-x (0755).
 *
 * A device file's `node` is its number (DEV_NULL, DEV_ZERO, DEV_RANDOM,
 * DEV_URANDOM); a folder's is NODE_ROOT or NODE_SHM.
 */
#include "fs/vfs.h"
#include "proc/cred.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "lib/random.h"

enum { NODE_ROOT = 1, NODE_SHM, DEV_NULL, DEV_ZERO, DEV_RANDOM, DEV_URANDOM };

static const struct {
    const char *name;
    uintptr_t   node;
} entries[] = {
    { "null", DEV_NULL },
    { "zero", DEV_ZERO },
    { "shm",  NODE_SHM },
    { "random",  DEV_RANDOM },
    { "urandom", DEV_URANDOM },
};
#define ENTRY_COUNT (sizeof entries / sizeof entries[0])

/* One read or write moves at most this much (the return is a long). */
#define DEV_IO_MAX ((size_t)1 << 40)

/* One read of a random device gives at most this much (a system call's
 * read comes in 16 KiB steps, so it is never cut short by this), made
 * RANDOM_PIECE bytes per call into the generator. */
#define DEV_RANDOM_READ_MAX ((size_t)1 << 20)
#define RANDOM_PIECE        4096u

#define MODE_DEVICE 0666u
#define MODE_RANDOM 0444u
#define MODE_DIR    0755u

static uintptr_t find(const char *path)
{
    if (path[0] == '\0')
        return NODE_ROOT;
    for (size_t i = 0; i < ENTRY_COUNT; i++)
        if (strcmp(path, entries[i].name) == 0)
            return entries[i].node;
    return 0;
}

static bool is_dir_node(uintptr_t node)
{
    return node == NODE_ROOT || node == NODE_SHM;
}

static bool is_random_node(uintptr_t node)
{
    return node == DEV_RANDOM || node == DEV_URANDOM;
}

/* Why `path` names nothing: -ENOTDIR when a part before its last names a
 * device ("null/x": a device is no folder, as on Unix), else -ENOENT. */
static int missing(const char *path)
{
    const char *slash = strchr(path, '/');
    if (slash != NULL) {
        char first[FILE_NAME_MAX];
        size_t n = (size_t)(slash - path);
        if (n < sizeof first) {
            memcpy(first, path, n);
            first[n] = '\0';
            uintptr_t node = find(first);
            if (node != 0 && !is_dir_node(node))
                return -ENOTDIR;
        }
    }
    return -ENOENT;
}

static void info_of(uintptr_t node, struct file_info *out)
{
    bool dir = is_dir_node(node);
    *out = (struct file_info){ .type = dir ? FILE_TYPE_DIR : FILE_TYPE_DEVICE,
                               .mode = dir ? MODE_DIR
                                           : is_random_node(node) ? MODE_RANDOM : MODE_DEVICE,
                               .uid = UID_ROOT, .gid = GID_ROOT, .links = 1 };
}

static uintptr_t node_of(const struct vfs_file *file)
{
    return (uintptr_t)file->node;
}

static int devfs_open(struct filesystem *fs, const char *path, unsigned flags,
                      struct vfs_file *file)
{
    (void)fs;
    uintptr_t node = find(path);
    if (node == 0)
        return missing(path) == -ENOTDIR ? -ENOTDIR : (flags & FILE_CREATE) ? -EPERM : -ENOENT;
    if ((flags & FILE_EXCLUSIVE) && (flags & FILE_CREATE))
        return -EEXIST;
    if (is_dir_node(node) && (flags & (FILE_WRITE | FILE_TRUNCATE | FILE_APPEND)))
        return -EISDIR;
    /* Root passes the mode's check (vfs.c): refused here too. */
    if (is_random_node(node) && (flags & (FILE_WRITE | FILE_TRUNCATE | FILE_APPEND)))
        return -EPERM;
    file->node = (void *)node;
    file->type = is_dir_node(node) ? FILE_TYPE_DIR : FILE_TYPE_DEVICE;
    file->secret_reads = is_random_node(node);
    return 0;
}

static void devfs_close(struct vfs_file *file)
{
    file->node = NULL;
}

/* Before a read, without devfs's lock (vfs.h): a random device waits
 * for the generator's seed here. */
static int devfs_read_wait(struct vfs_file *file)
{
    return is_random_node(node_of(file)) ? random_wait_ready() : 0;
}

static long random_read(void *buffer, size_t size)
{
    if (size > DEV_RANDOM_READ_MAX)
        size = DEV_RANDOM_READ_MAX;
    uint8_t *p = buffer;
    size_t done = 0;
    while (done < size) {
        size_t n = size - done < RANDOM_PIECE ? size - done : RANDOM_PIECE;
        /* READY since devfs_read_wait (it never goes back outside the
         * tests' random_test_unready): no wait, and never unseeded bytes
         * whatever happens - -EAGAIN instead. */
        int err = random_bytes_secure(p + done, n, 0);
        if (err < 0)
            return done > 0 ? (long)done : err;
        done += n;
    }
    return (long)done;
}

static long devfs_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    (void)offset;
    switch (node_of(file)) {
    case DEV_RANDOM:
    case DEV_URANDOM:
        return random_read(buffer, size);
    case DEV_NULL:
        return 0;
    case DEV_ZERO:
        if (size > DEV_IO_MAX)
            size = DEV_IO_MAX;
        memset(buffer, 0, size);
        return (long)size;
    default:
        return -EISDIR;
    }
}

static long devfs_write(struct vfs_file *file, uint64_t offset, const void *buffer,
                        size_t size)
{
    (void)offset; (void)buffer;
    if (is_dir_node(node_of(file)))
        return -EISDIR;
    if (is_random_node(node_of(file)))
        return -EPERM;                  /* (never opened for writing) */
    if (size > DEV_IO_MAX)
        size = DEV_IO_MAX;
    return (long)size;
}

static int devfs_truncate(struct vfs_file *file, uint64_t size)
{
    (void)size;
    if (is_random_node(node_of(file)))
        return -EPERM;                  /* (never opened for writing) */
    return is_dir_node(node_of(file)) ? -EISDIR : 0;   /* O_TRUNC of /dev/null */
}

static int devfs_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    if (node_of(file) == NODE_SHM)
        return 0;                       /* (what is mounted there shows instead) */
    if (node_of(file) != NODE_ROOT)
        return -ENOTDIR;
    if (*cookie >= ENTRY_COUNT)
        return 0;
    struct file_info info;
    info_of(entries[*cookie].node, &info);
    memset(out, 0, sizeof *out);
    strlcpy(out->name, entries[*cookie].name, sizeof out->name);
    out->type = info.type;
    out->mode = info.mode;
    (*cookie)++;
    return 1;
}

static int devfs_fstat(struct vfs_file *file, struct file_info *out)
{
    info_of(node_of(file), out);
    return 0;
}

static int devfs_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    (void)fs;
    uintptr_t node = find(path);
    if (node == 0)
        return missing(path);
    info_of(node, out);
    return 0;
}

static int devfs_name_op(struct filesystem *fs, const char *path)
{
    (void)fs; (void)path;
    return -EPERM;
}

static int devfs_rename(struct filesystem *fs, const char *from, const char *to)
{
    (void)fs; (void)from; (void)to;
    return -EPERM;
}

static int devfs_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;
}

static int devfs_statfs(struct filesystem *fs, struct fs_info *out)
{
    (void)fs;
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "devfs", sizeof out->type);
    out->block_size = 1;
    return 0;
}

static void devfs_unmount(struct filesystem *fs)
{
    (void)fs;
}

static const struct fs_ops devfs_ops = {
    .open = devfs_open, .close = devfs_close, .read = devfs_read,
    .read_wait = devfs_read_wait, .read_without_lock = true,
    .write = devfs_write, .truncate = devfs_truncate, .readdir = devfs_readdir,
    .fstat = devfs_fstat, .stat = devfs_stat, .mkdir = devfs_name_op,
    .unlink = devfs_name_op, .rmdir = devfs_name_op, .rename = devfs_rename,
    .sync = devfs_sync, .statfs = devfs_statfs, .unmount = devfs_unmount,
};

struct filesystem *devfs_create(void)
{
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL)
        return NULL;
    vfs_filesystem_init(fs, &devfs_ops, "devfs", NULL);
    fs->one_name = true;                /* one name per entry (vfs.h) */
    return fs;
}
