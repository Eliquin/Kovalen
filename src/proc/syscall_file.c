/*
 * syscall_file.c - the file system calls: user programs using the VFS.
 *
 * Same rules as syscall.c: every pointer is only touched through
 * copy_from_user / copy_to_user, paths are copied into the kernel before
 * they are used, and every error comes back as a negative number.
 *
 * Data is moved through a kernel BOUNCE BUFFER, a chunk at a time: the
 * filesystem never touches user memory itself. (It holds its lock while it
 * works; a page fault on a user address at that moment would be a mess.)
 * A transfer that fails half-way reports the bytes done so far, like a
 * short read or write on any other system.
 */
#include "proc/syscall_file.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "fs/vfs.h"
#include "fs/lock.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "mm/reclaim.h"
#include "mm/pmm.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "sync/spinlock.h"
#include "proc/pipe.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "arch/x86_64/percpu.h"         /* this_cpu_current */
#include "sched/thread.h"
#include "security/agents.h"

#define BOUNCE_SIZE  (16u * 1024)          /* bytes moved per step             */
#define IO_MAX       (64u << 20)           /* largest single read/write        */

#define UNUSED3(a, b, c) ((void)(a), (void)(b), (void)(c))

/*
 * BOUNCE BUFFERS, FAST
 * A 16 KiB buffer is a "large" kernel heap block: every kmalloc/kfree of
 * one maps and unmaps pages (and flushes TLB entries). Paying that on
 * every read() and write() made file I/O syscall-bound. So:
 *  - small transfers (a getchar, a short line) use a buffer on the
 *    kernel stack - no allocation at all;
 *  - large ones reuse buffers from a small pool, which fills itself the
 *    first time several are in use at once and then stays (64 KiB at
 *    most). Only beyond that does a transfer fall back to kmalloc.
 * The pool is given back when RAM runs short and before each leak
 * test's count (mm/reclaim.h, POOLS; K741): pool_give_back.
 */
#define SMALL_IO      256
#define POOL_BUFFERS  4

static struct spinlock pool_lock = SPINLOCK_INIT("bounce pool");
static void           *pool[POOL_BUFFERS];
static unsigned        pool_count;

/* For the tests (K649): does a pooled buffer start with `size` bytes
 * whose FNV-1a hash is `want`? (Random bytes read through it must not.) */
bool syscall_file_pool_holds(uint64_t want, size_t size)
{
    if (size > BOUNCE_SIZE)
        return false;
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    for (unsigned i = 0; i < pool_count && !found; i++) {
        const uint8_t *b = pool[i];
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t j = 0; j < size; j++)
            h = (h ^ b[j]) * 0x100000001b3ull;
        found = h == want;
    }
    spin_unlock_irqrestore(&pool_lock, flags);
    return found;
}

/* Free every pooled buffer (reclaim.h, POOLS). A buffer in use now
 * comes back through bounce_put and may be kept again. Bounce buffers
 * may have held a reader's random bytes, but those are wiped after each
 * chunk (forget_secret), so freeing them as they are is safe. */
static size_t pool_give_back(void)
{
    void *taken[POOL_BUFFERS];
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned count = pool_count;
    for (unsigned i = 0; i < count; i++)
        taken[i] = pool[i];
    pool_count = 0;
    spin_unlock_irqrestore(&pool_lock, flags);
    for (unsigned i = 0; i < count; i++)
        kfree(taken[i]);
    return count * (BOUNCE_SIZE / PAGE_SIZE);
}

static uint8_t *bounce_get(void)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    void *buffer = pool_count > 0 ? pool[--pool_count] : NULL;
    spin_unlock_irqrestore(&pool_lock, flags);
    if (buffer != NULL)
        return buffer;
    /* The first buffer made: the pool is known to reclaim from now on
     * (a no-op after the first time). Two pools exist in the whole
     * kernel against RECLAIM_POOLS_MAX: a failure is a build mistake. */
    static bool added;
    if (!__atomic_load_n(&added, __ATOMIC_ACQUIRE)) {
        int err = reclaim_add_pool(pool_give_back);
        KASSERT(err == 0);
        __atomic_store_n(&added, true, __ATOMIC_RELEASE);
    }
    return kmalloc(BOUNCE_SIZE);
}

static void bounce_put(uint8_t *buffer)
{
    if (buffer == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    bool kept = pool_count < POOL_BUFFERS;
    if (kept)
        pool[pool_count++] = buffer;
    spin_unlock_irqrestore(&pool_lock, flags);
    if (!kept)
        kfree(buffer);
}

/* After a read's chunk has been copied out (or failed to be): random
 * bytes are the reader's secret, so none stay behind in a pooled buffer
 * or on the stack (as sys_random clears its own; K649). */
static void forget_secret(const struct vfs_file *file, uint8_t *bounce, long n)
{
    if (file->secret_reads && n > 0)
        secure_zero(bounce, (size_t)n);
}

/* Between chunks of a read of secret bytes (up to IO_MAX of them): a
 * signal or a kill ends it with what is done so far, as Linux's
 * /dev/urandom does. Other files keep their whole reads. */
static bool reader_stopped(const struct vfs_file *file)
{
    struct thread *me = this_cpu_current();
    return file->secret_reads && (me->signal_pending || me->stop_requested);
}

static struct process *self(void)
{
    return process_current();
}

/* Copy a path from the program and make it absolute (from the working
 * directory) and canonical. */
static int user_path(uint64_t user_pointer, char *out)
{
    char *raw = kmalloc(2 * FILE_PATH_MAX);     /* the path, then the cwd */
    if (raw == NULL)
        return -ENOMEM;
    char *cwd = raw + FILE_PATH_MAX;
    long length = copy_string_from_user(raw, (const char *)user_pointer, FILE_PATH_MAX);
    int err = (int)length;
    if (length >= 0) {
        process_get_cwd(self(), cwd);
        err = vfs_join(cwd, raw, out);
    }
    kfree(raw);
    return err;
}

/* A path for a confined lookup, copied as it is: relative to the folder
 * handle, never joined to the working directory (an absolute path is
 * then refused by the lookup itself, -EXDEV). */
static int user_path_raw(uint64_t user_pointer, char *out)
{
    long length = copy_string_from_user(out, (const char *)user_pointer, FILE_PATH_MAX);
    return length < 0 ? (int)length : 0;
}

/* The open file behind a handle, with a new reference (vfs_close it). */
static int get_file(uint64_t handle, uint32_t rights, struct vfs_file **out)
{
    struct kobject *object;
    int err = handle_get(&self()->handles, handle_from_user(handle), KOBJECT_FILE, rights, &object, NULL);
    if (err == 0)
        *out = vfs_file_from_object(object);
    return err;
}

/* The tests' way into FILE_OPEN's window between an agent's open and its
 * handle's install (agents_test.c): NULL in normal running. */
static void (*agent_open_hook)(void);

/* An open file into `me`'s table (FILE_OPEN, FILE_BENEATH_OPEN). For an
 * agent's program (`agent`), under agent_map_lock and only if no grant
 * was taken back since `revocations` (read before the open), or the
 * grants left still cover the file (security/agents.h,
 * agent_open_recheck). The handle, or the error. */
static int install_opened(struct process *me, struct vfs_file *file, unsigned flags,
                          uint32_t rights, uint32_t agent, uint64_t revocations)
{
    if (agent == 0)
        return handle_install(&me->handles, &file->object, rights);
    void (*hook)(void) = __atomic_load_n(&agent_open_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL)
        hook();
    mutex_lock(&me->agent_map_lock);
    int handle = agent_open_recheck(agent, revocations, file,
                                    (flags & (FILE_WRITE | FILE_APPEND | FILE_TRUNCATE)) != 0);
    if (handle == 0)
        handle = handle_install(&me->handles, &file->object, rights);
    mutex_unlock(&me->agent_map_lock);
    return handle;
}

FILE_SYSCALL(sys_file_open)
{
    UNUSED3(a3, a4, a5);
    unsigned flags = (unsigned)a2;
    if (a2 > UINT32_MAX || (flags & ~FILE_OPEN_FLAGS_ALL))
        return -EINVAL;
    if (!(flags & (FILE_READ | FILE_WRITE)))
        return -EINVAL;                     /* open it for something */
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    if (err < 0)
        return err;
    /* An agent's program (K889): a grant taken back between the open's
     * check and the handle's install must not leave it the handle - the
     * revocation's closing (security/agents.c, close_in) scans the table
     * under agent_map_lock, so the install happens under it too, and a
     * revocation that came in between is seen and looked at again. */
    struct process *me = self();
    uint32_t agent = process_cred(me).agent;
    uint64_t revocations = agent != 0 ? agent_revocations(agent) : 0;
    struct vfs_file *file = NULL;
    err = vfs_open(path, flags, &file);
    if (err < 0)
        return err;
    uint32_t rights = RIGHT_TRANSFER | ((flags & FILE_READ) ? RIGHT_READ : 0) |
                      ((flags & FILE_WRITE) ? RIGHT_WRITE : 0);
    int handle = install_opened(me, file, flags, rights, agent, revocations);
    vfs_close(file);                        /* the handle has its own reference */
    return handle;
}

void file_test_agent_open_hook(void (*hook)(void))
{
    __atomic_store_n(&agent_open_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool file_test_agent_open_hook_disarm(void)
{
    return __atomic_exchange_n(&agent_open_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

FILE_SYSCALL(sys_file_read)
{
    UNUSED3(a4, a5, 0);
    size_t size = a3 > IO_MAX ? IO_MAX : (size_t)a3;
    int64_t piped;
    if (pipe_handle_io(a1, a2, size, false, &piped))
        return piped;                       /* a pipe end (proc/pipe.h) */
    if (size > 0 && !user_range_ok(a2, size))
        return -EFAULT;
    struct vfs_file *file = NULL;
    int err = get_file(a1, RIGHT_READ, &file);
    if (err < 0)
        return err;
    uint8_t small[SMALL_IO];
    uint8_t *bounce = size == 0 ? NULL : size <= SMALL_IO ? small : bounce_get();
    int64_t done = 0;
    if (size > 0 && bounce == NULL)
        done = -ENOMEM;
    while (done >= 0 && (size_t)done < size) {
        size_t chunk = size - (size_t)done < BOUNCE_SIZE ? size - (size_t)done : BOUNCE_SIZE;
        long n = vfs_read(file, bounce, chunk);
        if (n < 0) {
            done = done ? done : n;
            break;
        }
        bool copied = n == 0 || copy_to_user((uint8_t *)a2 + done, bounce, (size_t)n) == 0;
        forget_secret(file, bounce, n);
        if (!copied) {
            /* The data was consumed but can't be delivered: put the
             * position back so it isn't silently lost. */
            vfs_seek(file, -n, SEEK_CUR);
            done = done ? done : -EFAULT;
            break;
        }
        done += n;
        if ((size_t)n < chunk)
            break;                          /* end of file */
        if (reader_stopped(file))
            break;
    }
    if (bounce != small)
        bounce_put(bounce);
    vfs_close(file);
    process_count_io(PROCESS_IO_FILE_READ, done);
    return done;
}

FILE_SYSCALL(sys_file_write)
{
    UNUSED3(a4, a5, 0);
    size_t size = a3 > IO_MAX ? IO_MAX : (size_t)a3;
    int64_t piped;
    if (pipe_handle_io(a1, a2, size, true, &piped))
        return piped;                       /* a pipe end (proc/pipe.h) */
    if (size > 0 && !user_range_ok(a2, size))
        return -EFAULT;
    struct vfs_file *file = NULL;
    int err = get_file(a1, RIGHT_WRITE, &file);
    if (err < 0)
        return err;
    uint8_t small[SMALL_IO];
    uint8_t *bounce = size == 0 ? NULL : size <= SMALL_IO ? small : bounce_get();
    int64_t done = 0;
    if (size > 0 && bounce == NULL)
        done = -ENOMEM;
    if (size == 0)
        done = vfs_write(file, NULL, 0);    /* still checks it's writable */
    while (done >= 0 && (size_t)done < size) {
        size_t chunk = size - (size_t)done < BOUNCE_SIZE ? size - (size_t)done : BOUNCE_SIZE;
        if (copy_from_user(bounce, (const uint8_t *)a2 + done, chunk) < 0) {
            done = done ? done : -EFAULT;
            break;
        }
        long n = vfs_write(file, bounce, chunk);
        if (n < 0) {
            done = done ? done : n;
            break;
        }
        done += n;
        if ((size_t)n < chunk)
            break;                          /* the disk is full */
    }
    if (bounce != small)
        bounce_put(bounce);
    vfs_close(file);
    process_count_io(PROCESS_IO_FILE_WRITTEN, done);
    return done;
}

FILE_SYSCALL(sys_file_seek)
{
    UNUSED3(a4, a5, 0);
    if (a3 > SEEK_END)
        return -EINVAL;
    struct vfs_file *file = NULL;
    int err = get_file(a1, 0, &file);
    if (err == -EBADF) {
        /* A pipe is a stream: it has no position. */
        struct kobject *object;
        if (handle_get(&self()->handles, handle_from_user(a1), KOBJECT_PIPE, 0, &object,
                       NULL) == 0) {
            kobject_put(object);
            return -ESPIPE;
        }
    }
    if (err < 0)
        return err;
    int64_t result = vfs_seek(file, (int64_t)a2, (int)a3);
    vfs_close(file);
    return result;
}

FILE_SYSCALL(sys_file_truncate)
{
    UNUSED3(a3, a4, a5);
    struct vfs_file *file = NULL;
    int err = get_file(a1, RIGHT_WRITE, &file);
    if (err < 0)
        return err;
    err = vfs_truncate(file, a2);
    vfs_close(file);
    return err;
}

FILE_SYSCALL(sys_file_fstat)
{
    UNUSED3(a3, a4, a5);
    struct vfs_file *file = NULL;
    int err = get_file(a1, 0, &file);
    if (err < 0)
        return err;
    struct file_info info;
    err = vfs_fstat(file, &info);
    vfs_close(file);
    if (err == 0 && copy_to_user((void *)a2, &info, sizeof info) < 0)
        err = -EFAULT;
    return err;
}

FILE_SYSCALL(sys_dir_read)
{
    UNUSED3(a3, a4, a5);
    struct vfs_file *file = NULL;
    int err = get_file(a1, RIGHT_READ, &file);
    if (err < 0)
        return err;
    /* Zeroed: the whole structure is copied out, and padding or the unused
     * tail of the name would otherwise carry old kernel heap contents
     * (pointers included) to the program. */
    struct file_entry *entry = kzalloc(sizeof *entry);
    int result = entry ? vfs_readdir(file, entry) : -ENOMEM;
    vfs_close(file);
    if (result > 0 && copy_to_user((void *)a2, entry, sizeof *entry) < 0)
        result = -EFAULT;
    kfree(entry);
    return result;
}

FILE_SYSCALL(sys_file_stat)
{
    UNUSED3(a3, a4, a5);
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    struct file_info info;
    if (err == 0)
        err = vfs_stat(path, &info);
    if (err == 0 && copy_to_user((void *)a2, &info, sizeof info) < 0)
        err = -EFAULT;
    return err;
}

/* The calls that take one path and return 0 or an error. */
static int64_t path_call(uint64_t user_pointer, int (*fn)(const char *path))
{
    char path[FILE_PATH_MAX];
    int err = user_path(user_pointer, path);
    return err < 0 ? err : fn(path);
}

/* SYS_DIR_CREATE (path, flags): flags 0 or FILE_PRIVATE (K1459: made
 * 0700 from the first moment). Every caller passed 0 there before. */
FILE_SYSCALL(sys_dir_create)
{
    UNUSED3(a3, a4, a5);
    if (a2 & ~(uint64_t)FILE_PRIVATE)
        return -EINVAL;
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    return err < 0 ? err : vfs_mkdir_flags(path, (unsigned)a2);
}

FILE_SYSCALL(sys_file_delete)
{
    UNUSED3(a2, a3, a4); (void)a5;
    return path_call(a1, vfs_unlink);
}

FILE_SYSCALL(sys_dir_delete)
{
    UNUSED3(a2, a3, a4); (void)a5;
    return path_call(a1, vfs_rmdir);
}

FILE_SYSCALL(sys_rename)
{
    UNUSED3(a3, a4, a5);
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    int err = user_path(a1, from);
    if (err == 0)
        err = user_path(a2, to);
    return err < 0 ? err : vfs_rename(from, to);
}

/* SYS_FILE_REPLACE: a file over another, atomically (fs/vfs.h); a3 the
 * FILE_REPLACE_* flags, a4 the struct file_replace_expect with EXPECT. */
FILE_SYSCALL(sys_file_replace)
{
    (void)a5;
    if (a3 > UINT32_MAX || (a3 & ~(uint64_t)FILE_REPLACE_KNOWN) != 0 ||
        ((a3 & FILE_REPLACE_EXPECT) != 0) != (a4 != 0))
        return -EINVAL;
    struct file_replace_expect expect;
    if (a4 != 0 && copy_from_user(&expect, (const void *)a4, sizeof expect) < 0)
        return -EFAULT;
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    int err = user_path(a1, from);
    if (err == 0)
        err = user_path(a2, to);
    return err < 0 ? err : vfs_replace_ex(from, to, (uint32_t)a3, a4 != 0 ? &expect : NULL);
}

/* SYS_FILE_BENEATH (K3; abi/file.h BENEATH): a1 op, a2 the folder handle,
 * a3 the path below it, a4/a5 per op. */
FILE_SYSCALL(sys_file_beneath)
{
    if (a1 < FILE_BENEATH_OPEN || a1 > FILE_BENEATH_RIGHTS)
        return -EINVAL;
    uint32_t op = (uint32_t)a1;
    /* What each op takes; the rest must be 0. */
    bool takes_a = op == FILE_BENEATH_OPEN || op == FILE_BENEATH_STAT ||
                   op == FILE_BENEATH_DETAILS ||
                   op == FILE_BENEATH_RENAME || op == FILE_BENEATH_REPLACE ||
                   op == FILE_BENEATH_SYMLINK || op == FILE_BENEATH_READLINK ||
                   op == FILE_BENEATH_CHMOD || op == FILE_BENEATH_CHOWN ||
                   op == FILE_BENEATH_RIGHTS || op == FILE_BENEATH_MKDIR ||
                   op == FILE_BENEATH_UNLINK;
    bool same_as = op == FILE_BENEATH_OPEN && (a4 & FILE_SAME_AS) != 0;
    bool takes_b = op == FILE_BENEATH_STAT || op == FILE_BENEATH_DETAILS ||
                   op == FILE_BENEATH_REPLACE || op == FILE_BENEATH_UNLINK ||
                   op == FILE_BENEATH_RENAME ||
                   op == FILE_BENEATH_READLINK || op == FILE_BENEATH_CHOWN ||
                   op == FILE_BENEATH_RIGHTS || same_as;
    if ((!takes_a && a4 != 0) || (!takes_b && a5 != 0))
        return -EINVAL;
    if (op == FILE_BENEATH_OPEN &&
        (a4 > UINT32_MAX ||
         (a4 & ~(uint64_t)((FILE_OPEN_FLAGS_ALL & ~FILE_UNNAMED) | FILE_SAME_AS)) ||
         !(a4 & (FILE_READ | FILE_WRITE))))
        return -EINVAL;
    /* FILE_SAME_AS only opens what is there: nothing made or emptied on
     * the way to an -ESTALE (the fresh review). */
    if (same_as && (a4 & (FILE_CREATE | FILE_TRUNCATE | FILE_EXCLUSIVE)))
        return -EINVAL;
    if ((op == FILE_BENEATH_STAT || op == FILE_BENEATH_DETAILS) && a5 > 1)
        return -EINVAL;
    if ((op == FILE_BENEATH_SYMLINK && a4 == 0) || (op == FILE_BENEATH_READLINK && (a4 == 0 || a5 == 0)) ||
        (op == FILE_BENEATH_CHMOD && (a4 & ~(uint64_t)FILE_MODE_BITS)) ||
        (op == FILE_BENEATH_MKDIR && (a4 & ~(uint64_t)FILE_PRIVATE)) ||
        (op == FILE_BENEATH_UNLINK && a4 != 0 && (a4 != FILE_UNLINK_LINK || a5 == 0)) ||
        (op == FILE_BENEATH_CHOWN && (a4 > UINT32_MAX || a5 > UINT32_MAX)) ||
        (op == FILE_BENEATH_RIGHTS && a4 == 0))
        return -EINVAL;
    /* RIGHTS (F1): the request, copied once; its checks are vfs's. */
    struct file_rights rights;
    if (op == FILE_BENEATH_RIGHTS) {
        if (copy_from_user(&rights, (const void *)a4, sizeof rights) < 0)
            return -EFAULT;
        if (rights.reserved != 0)
            return -EINVAL;
    }
    struct file_replace_expect expect;
    /* REPLACE: what `to` must be; UNLINK and RENAME (K820): what `path`
     * must be. (vfs checks reserved and the nanoseconds.) */
    if ((op == FILE_BENEATH_REPLACE || op == FILE_BENEATH_UNLINK || op == FILE_BENEATH_RENAME) &&
        a5 != 0 && copy_from_user(&expect, (const void *)a5, sizeof expect) < 0)
        return -EFAULT;

    char *path = kmalloc(FILE_PATH_MAX), *to = kmalloc(FILE_PATH_MAX);
    int err = path == NULL || to == NULL ? -ENOMEM : user_path_raw(a3, path);
    if (err == 0 && (op == FILE_BENEATH_RENAME || op == FILE_BENEATH_REPLACE))
        err = user_path_raw(a4, to);
    /* A link's target is kept as text, exactly (as LINK_SYMLINK). */
    if (err == 0 && op == FILE_BENEATH_SYMLINK) {
        long length = copy_string_from_user(to, (const char *)a4, FILE_PATH_MAX);
        err = length < 0 ? (int)length : length == 0 ? -EINVAL : 0;
    }
    struct vfs_file *base = NULL;
    struct kobject *object = NULL;
    if (err == 0)
        err = handle_get(&self()->handles, handle_from_user(a2), KOBJECT_FILE, RIGHT_READ,
                         &object, NULL);
    if (err == 0)
        base = vfs_file_from_object(object);
    int64_t result = err;
    if (err == 0) {
        switch (op) {
        case FILE_BENEATH_OPEN: {
            struct vfs_file *file = NULL;
            unsigned flags = (unsigned)a4 & ~FILE_SAME_AS;
            uint32_t agent = process_cred(self()).agent;     /* K889, as FILE_OPEN */
            uint64_t revocations = agent != 0 ? agent_revocations(agent) : 0;
            result = vfs_open_beneath(base, path, flags, &file);
            if (result == 0 && same_as) {
                /* K811: the file reached must be the one the caller holds
                 * (any rights: only its identity is compared), the way
                 * file locks name a file (fs/lock.h). */
                struct kobject *held_object = NULL;
                result = handle_get(&self()->handles, handle_from_user(a5), KOBJECT_FILE, 0,
                                    &held_object, NULL);
                if (result == 0) {
                    const struct vfs_file *held = vfs_file_from_object(held_object);
                    if (held->fs != file->fs ||
                        vfs_file_identity(held) != vfs_file_identity(file))
                        result = -ESTALE;
                    kobject_put(held_object);
                }
                if (result < 0)
                    vfs_close(file);
            }
            if (result == 0) {
                uint32_t rights = RIGHT_TRANSFER | ((flags & FILE_READ) ? RIGHT_READ : 0) |
                                  ((flags & FILE_WRITE) ? RIGHT_WRITE : 0);
                result = install_opened(self(), file, flags, rights, agent, revocations);
                vfs_close(file);
            }
            break;
        }
        case FILE_BENEATH_STAT: {
            struct file_info info;
            result = vfs_stat_beneath(base, path, a5 == 1, &info);
            if (result == 0 && copy_to_user((void *)a4, &info, sizeof info) < 0)
                result = -EFAULT;
            break;
        }
        case FILE_BENEATH_DETAILS: {
            struct file_details details;
            result = vfs_details_beneath(base, path, a5 == 1, &details);
            if (result == 0 && copy_to_user((void *)a4, &details, sizeof details) < 0)
                result = -EFAULT;
            break;
        }
        case FILE_BENEATH_MKDIR:   result = vfs_mkdir_beneath(base, path, (unsigned)a4); break;
        case FILE_BENEATH_UNLINK:
            result = a4 == FILE_UNLINK_LINK ? vfs_unlink_beneath_link(base, path, &expect)
                     : a5 != 0              ? vfs_unlink_beneath_known(base, path, &expect)
                                            : vfs_unlink_beneath(base, path);
            break;
        case FILE_BENEATH_RMDIR:   result = vfs_rmdir_beneath(base, path); break;
        case FILE_BENEATH_RENAME:
            result = a5 != 0 ? vfs_rename_beneath_known(base, path, to, &expect)
                             : vfs_rename_beneath(base, path, to, false, NULL);
            break;
        case FILE_BENEATH_REPLACE:
            result = vfs_rename_beneath(base, path, to, true, a5 != 0 ? &expect : NULL);
            break;
        case FILE_BENEATH_SYMLINK: result = vfs_symlink_beneath(base, path, to); break;
        case FILE_BENEATH_READLINK:
            result = vfs_readlink_beneath(base, path, to);
            if (result >= 0 && (uint64_t)result + 1 > a5)
                result = -ERANGE;
            if (result >= 0 && copy_to_user((void *)a4, to, (size_t)result + 1) < 0)
                result = -EFAULT;
            break;
        case FILE_BENEATH_CHMOD:   result = vfs_chmod_beneath(base, path, (uint32_t)a4); break;
        case FILE_BENEATH_CHOWN:
            result = vfs_chown_beneath(base, path, (uint32_t)a4, (uint32_t)a5);
            break;
        case FILE_BENEATH_RIGHTS: {
            /* The held file: any handle to it (only its identity is
             * compared, as FILE_SAME_AS); it stays held for the call. */
            struct kobject *held_object = NULL;
            result = handle_get(&self()->handles, handle_from_user(a5), KOBJECT_FILE, 0,
                                &held_object, NULL);
            if (result == 0) {
                result = vfs_rights_beneath(base, path, vfs_file_from_object(held_object),
                                            rights.mode, rights.uid, rights.gid);
                kobject_put(held_object);
            }
            break;
        }
        }
        kobject_put(object);
    }
    kfree(to);
    kfree(path);
    return result;
}

/* a1 = NULL: every filesystem; else only the one that path is on. */
FILE_SYSCALL(sys_fs_sync)
{
    UNUSED3(a2, a3, a4); (void)a5;
    if (a1 == 0)
        return vfs_sync_all();
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    return err < 0 ? err : vfs_sync_path(path);
}

/* fsync (SYS_FILE_SYNC): any handle to an open file or folder. */
FILE_SYSCALL(sys_file_sync)
{
    UNUSED3(a2, a3, a4); (void)a5;
    struct vfs_file *file = NULL;
    int err = get_file(a1, 0, &file);
    if (err < 0)
        return err;
    err = vfs_file_sync(file);
    vfs_close(file);
    return err;
}

FILE_SYSCALL(sys_fs_info)
{
    UNUSED3(a3, a4, a5);
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    struct fs_info info;
    if (err == 0)
        err = vfs_statfs(path, &info);
    if (err == 0 && copy_to_user((void *)a2, &info, sizeof info) < 0)
        err = -EFAULT;
    return err;
}

FILE_SYSCALL(sys_chdir)
{
    UNUSED3(a2, a3, a4); (void)a5;
    char typed[FILE_PATH_MAX], path[FILE_PATH_MAX];
    int err = user_path(a1, typed);
    /* Kept with its links resolved, like `pwd -P`; x on a directory: may
     * it be the working one (abi/file.h). The same checks as a terminal's
     * and a new program's folder (vfs_work_folder, K1217). */
    struct cred cred = cred_current();
    if (err == 0)
        err = vfs_work_folder(&cred, typed, path);
    if (err == 0)
        process_set_cwd(self(), path);
    return err;
}

FILE_SYSCALL(sys_chmod)
{
    UNUSED3(a3, a4, a5);
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    if (err == 0 && a2 > UINT32_MAX)
        err = -EINVAL;
    return err < 0 ? err : vfs_chmod(path, (uint32_t)a2);
}

FILE_SYSCALL(sys_chown)
{
    UNUSED3(a4, a5, 0);
    char path[FILE_PATH_MAX];
    int err = user_path(a1, path);
    if (err == 0 && (a2 > UINT32_MAX || a3 > UINT32_MAX))
        err = -EINVAL;
    return err < 0 ? err : vfs_chown(path, (uint32_t)a2, (uint32_t)a3);
}

FILE_SYSCALL(sys_getcwd)
{
    UNUSED3(a3, a4, a5);
    char cwd[FILE_PATH_MAX];
    process_get_cwd(self(), cwd);
    size_t length = strlen(cwd);
    if (a2 < length + 1)
        return -ERANGE;
    if (copy_to_user((void *)a1, cwd, length + 1) < 0)
        return -EFAULT;
    return (int64_t)length;
}

/*
 * SYS_LINK (abi/syscall.h, LINK_*): symbolic and hard links. The checks -
 * w on the folder a new name goes in, following links only where allowed,
 * hard links only of files one owns or may read and write - are the
 * VFS's (fs/vfs.c), as for every other file call.
 */
FILE_SYSCALL(sys_link)
{
    char *paths = kmalloc(2 * FILE_PATH_MAX);
    if (paths == NULL)
        return -ENOMEM;
    char *first = paths, *second = paths + FILE_PATH_MAX;
    int64_t err;
    switch (a1) {
    case LINK_SYMLINK: {
        if (a4 != 0 || a5 != 0) {
            err = -EINVAL;
            break;
        }
        /* The target is kept as text, exactly: not made absolute. */
        long length = copy_string_from_user(first, (const char *)a2, FILE_PATH_MAX);
        err = length < 0 ? length : length == 0 ? -EINVAL : 0;
        if (err == 0)
            err = user_path(a3, second);
        if (err == 0)
            err = vfs_symlink(first, second);
        break;
    }
    case LINK_READ: {
        if (a5 != 0 || a4 == 0) {
            err = -EINVAL;
            break;
        }
        err = user_path(a2, first);
        if (err == 0)
            err = vfs_readlink(first, second);
        if (err >= 0 && (uint64_t)err + 1 > a4)
            err = -ERANGE;
        if (err >= 0 && copy_to_user((void *)a3, second, (size_t)err + 1) < 0)
            err = -EFAULT;
        break;
    }
    case LINK_HARD:
        if (a4 != 0 || a5 != 0) {
            err = -EINVAL;
            break;
        }
        err = user_path(a2, first);
        if (err == 0)
            err = user_path(a3, second);
        if (err == 0)
            err = vfs_link(first, second);
        break;
    case LINK_LSTAT: {
        if (a4 != 0 || a5 != 0) {
            err = -EINVAL;
            break;
        }
        struct file_info info;
        err = user_path(a2, first);
        if (err == 0)
            err = vfs_lstat(first, &info);
        if (err == 0 && copy_to_user((void *)a3, &info, sizeof info) < 0)
            err = -EFAULT;
        break;
    }
    default:
        err = -EINVAL;
        break;
    }
    kfree(paths);
    return err;
}

/* SYS_FILE_PREAD / SYS_FILE_PWRITE: at an offset, the position untouched
 * (fs/vfs.h, vfs_pread / vfs_pwrite). Files only. */
static int64_t positional_io(uint64_t handle, uint64_t buffer, uint64_t size_asked,
                             uint64_t offset, bool write)
{
    size_t size = size_asked > IO_MAX ? IO_MAX : (size_t)size_asked;
    if (offset > (uint64_t)INT64_MAX)
        return -EINVAL;
    if (size > 0 && !user_range_ok(buffer, size))
        return -EFAULT;
    struct vfs_file *file = NULL;
    int err = get_file(handle, write ? RIGHT_WRITE : RIGHT_READ, &file);
    if (err < 0)
        return err;
    uint8_t small[SMALL_IO];
    uint8_t *bounce = size == 0 ? NULL : size <= SMALL_IO ? small : bounce_get();
    int64_t done = 0;
    if (size > 0 && bounce == NULL)
        done = -ENOMEM;
    if (size == 0)
        done = write ? vfs_pwrite(file, offset, NULL, 0) : vfs_pread(file, offset, NULL, 0);
    while (done >= 0 && (size_t)done < size) {
        size_t chunk = size - (size_t)done < BOUNCE_SIZE ? size - (size_t)done : BOUNCE_SIZE;
        long n;
        if (write) {
            if (copy_from_user(bounce, (const uint8_t *)buffer + done, chunk) < 0) {
                done = done ? done : -EFAULT;
                break;
            }
            n = vfs_pwrite(file, offset + (uint64_t)done, bounce, chunk);
        } else {
            n = vfs_pread(file, offset + (uint64_t)done, bounce, chunk);
            bool copied = n <= 0 || copy_to_user((uint8_t *)buffer + done, bounce, (size_t)n) == 0;
            forget_secret(file, bounce, n);
            if (!copied) {
                done = done ? done : -EFAULT;
                break;
            }
        }
        if (n < 0) {
            done = done ? done : n;
            break;
        }
        done += n;
        if ((size_t)n < chunk)
            break;                          /* end of file, or a short write */
        if (!write && reader_stopped(file))
            break;
    }
    if (bounce != small)
        bounce_put(bounce);
    vfs_close(file);
    process_count_io(write ? PROCESS_IO_FILE_WRITTEN : PROCESS_IO_FILE_READ, done);
    return done;
}

FILE_SYSCALL(sys_file_pread)
{
    UNUSED3(a5, 0, 0);
    return positional_io(a1, a2, a3, a4, false);
}

FILE_SYSCALL(sys_file_pwrite)
{
    UNUSED3(a5, 0, 0);
    return positional_io(a1, a2, a3, a4, true);
}

/* SYS_FILE_TIMES (K236; abi/file.h, FILE TIMES): op, the path or handle,
 * the times to read into or set from, flags; a5 must be 0 (kept for
 * later). FSET needs a handle that may write: in Kovalen a handle is a
 * grant, and one given to read (the file chooser's, say) must not
 * change the file's times (K236 review). */
FILE_SYSCALL(sys_file_times)
{
    if (a1 > FILE_TIMES_FSTAT || a4 > UINT32_MAX || a5 != 0)
        return -EINVAL;
    uint32_t op = (uint32_t)a1, flags = (uint32_t)a4;
    bool by_handle = op == FILE_TIMES_FGET || op == FILE_TIMES_FSET || op == FILE_TIMES_FSTAT;
    if ((flags & ~FILE_TIMES_NOFOLLOW) != 0 || (by_handle && flags != 0))
        return -EINVAL;
    bool follow = !(flags & FILE_TIMES_NOFOLLOW);
    if (op == FILE_TIMES_STAT || op == FILE_TIMES_FSTAT) {
        struct file_details details;
        int err;
        if (by_handle) {
            struct vfs_file *file = NULL;
            err = get_file(a2, 0, &file);
            if (err < 0)
                return err;
            err = vfs_fstat_details(file, &details);
            vfs_close(file);
        } else {
            char path[FILE_PATH_MAX];
            err = user_path(a2, path);
            if (err == 0)
                err = vfs_stat_details(path, follow, &details);
        }
        if (err == 0 && copy_to_user((void *)a3, &details, sizeof details) < 0)
            err = -EFAULT;
        return err;
    }
    struct file_times times;
    bool set = op == FILE_TIMES_SET || op == FILE_TIMES_FSET;
    if (set && copy_from_user(&times, (const void *)a3, sizeof times) < 0)
        return -EFAULT;
    int err;
    if (by_handle) {
        struct vfs_file *file = NULL;
        err = get_file(a2, set ? RIGHT_WRITE : 0, &file);
        if (err < 0)
            return err;
        err = set ? vfs_fset_times(file, &times) : vfs_fget_times(file, &times);
        vfs_close(file);
    } else {
        char path[FILE_PATH_MAX];
        err = user_path(a2, path);
        if (err == 0)
            err = set ? vfs_set_times(path, follow, &times) : vfs_get_times(path, follow, &times);
    }
    if (err == 0 && !set && copy_to_user((void *)a3, &times, sizeof times) < 0)
        err = -EFAULT;
    return err;
}
