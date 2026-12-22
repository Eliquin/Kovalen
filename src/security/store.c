/*
 * store.c - the security store and its guard. See security.h.
 *
 * WHAT IS PROTECTED
 * The folder Kovalen/System on the system disk (session/homes.h): the
 * account store (`accounts`), the execution policy (`exec-policy`) and the
 * security log (`security.log`). File permissions already keep ordinary
 * accounts out (it belongs to the security service's own account,
 * securityk, mode 0700 - root's on a store made before K142). The guard is what keeps ROOT'S
 * ORDINARY PROGRAMS out too: only the security service, and the kernel
 * when it writes the store itself, may change anything there. A program
 * running as root that tries to write the accounts file, delete the log or
 * rename the folder gets -EPERM, and the try is logged.
 *
 * NOT WIRED YET (PLAN.md debt K50): the guard is asked by the VFS
 * (fs/vfs.c), which belongs to another part of the work; until the three
 * calls are added there - before opening for writing or creating, before
 * deleting and the other name operations, and on both names of a rename -
 * the guard is tested directly (security_test.c) but does not stop root.
 *
 * HOW THE GUARD KNOWS A PATH IS IN THE STORE
 * Not by its spelling. FAT32 is case-insensitive and every long name has
 * an 8.3 alias, so "Kovalen/System", "kovalen/SYSTEM" and "KOVALE~1/SYSTEM"
 * are all the same folder - a check on the text could be walked around.
 * Instead the store folder holds a MARKER file (SECURITY_STORE_MARKER),
 * and the guard asks the file system itself: "does the folder this path
 * leads to hold the marker?" However the path is spelled, the file system
 * resolves it to the same folder, and finds the same marker.
 *
 *   a path at least as deep as the store ("A/B/..." for "Kovalen/System"):
 *       is A/B (its first two parts) the marked folder?
 *   a shallower one ("A"): would A/System be the marked folder? (then A
 *       holds the store: renaming or deleting it would move the store)
 *
 * A marker only counts in a folder owned by root that nobody else may
 * write, and nobody but the writers above may create (or rename anything
 * to) a file of the marker's name anywhere on the disk: nobody can mark a
 * folder of theirs, or of anyone else's, to lock others out of it.
 *
 * READING is not guarded: root may read the store (the account file holds
 * only salted hashes). What the guard cannot stop is someone with the disk
 * in another computer, or root formatting the whole disk with the disk
 * tools (both in PLAN.md's debt register, K53).
 */
#include "security/security.h"
#include "security/apps.h"
#include "security/random_seed.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/log_chain.h"
#include "lib/klog.h"

static struct spinlock store_lock = SPINLOCK_INIT("security store");
static struct filesystem *store_fs;            /* NULL: no store          */
static char store_mount[FILE_PATH_MAX];        /* "/disk"                 */
static char store_folder[FILE_PATH_MAX];       /* "Kovalen/System"        */

/* The kernel writing the store itself: one write at a time, and the
 * thread doing it is let through by the guard. */
static struct mutex   writer_mutex = MUTEX_INIT(writer_mutex, "security store writer");
static struct thread *kernel_writer;

/* Refusals logged per second (a program looping on the store must not
 * flood the log). */
static uint64_t refusal_second;
static uint32_t refusal_count;
#define REFUSALS_LOGGED_PER_SECOND 5

/* path_join, never a cut path: a store whose path does not fit is no
 * store (false), so every reader fails closed - and the attach refuses
 * such a store at the start (security_store_attach). */
bool security_store_path(char *out)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    bool have = store_fs != NULL &&
                path_join(out, FILE_PATH_MAX, "%s/%s", store_mount, store_folder) == 0;
    spin_unlock_irqrestore(&store_lock, flags);
    return have;
}

bool security_store_writable(const void **volume_out)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    struct filesystem *fs = store_fs;
    bool writable = fs != NULL && !fs->read_only;
    spin_unlock_irqrestore(&store_lock, flags);
    if (volume_out != NULL)
        *volume_out = fs;
    return writable;
}

/* ------------------------------------------------------ the guard -- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* Does the last part of `relative` name the marker (any case)? */
static bool names_marker(const char *relative)
{
    const char *base = strrchr(relative, '/');
    base = base != NULL ? base + 1 : relative;
    const char *m = SECURITY_STORE_MARKER;
    for (; *base != '\0' && *m != '\0'; base++, m++)
        if (lower(*base) != lower(*m))
            return false;
    return *base == '\0' && *m == '\0';
}

static size_t parts_of(const char *path)
{
    if (*path == '\0')
        return 0;
    size_t n = 1;
    for (; *path; path++)
        n += *path == '/';
    return n;
}

/* Lock of `fs` held. Is `dir` (relative) a folder holding a valid marker? */
static bool marked(struct filesystem *fs, const char *dir)
{
    struct file_info info;
    if (fs->ops->stat(fs, dir, &info) < 0 || info.type != FILE_TYPE_DIR ||
        (info.uid != UID_ROOT && info.uid != SECURITY_SERVICE_UID) || (info.mode & 022) != 0)
        return false;
    char marker[FILE_PATH_MAX];
    if ((size_t)ksnprintf(marker, sizeof marker, "%s/%s", dir, SECURITY_STORE_MARKER) >=
        sizeof marker)
        return false;
    return fs->ops->stat(fs, marker, &info) == 0 && info.type == FILE_TYPE_FILE;
}

/* Lock of `fs` held. Is `relative` the store folder, inside it, or a
 * folder that holds it? (See the top: by the marker, not the spelling.) */
static bool in_store(struct filesystem *fs, const char *relative, const char *folder)
{
    size_t depth = parts_of(relative), store_depth = parts_of(folder);
    if (depth == 0 || store_depth == 0)
        return false;
    char dir[FILE_PATH_MAX];
    if (depth >= store_depth) {
        /* Its first store_depth parts. */
        size_t n = 0, seen = 0;
        while (relative[n] != '\0') {
            if (relative[n] == '/' && ++seen == store_depth)
                break;
            n++;
        }
        if (n >= sizeof dir)
            return false;
        memcpy(dir, relative, n);
        dir[n] = '\0';
    } else {
        /* It plus the rest of the store's path. */
        const char *rest = folder;
        for (size_t i = 0; i < depth; i++)
            rest = strchr(rest, '/') + 1;
        if ((size_t)ksnprintf(dir, sizeof dir, "%s/%s", relative, rest) >= sizeof dir)
            return false;
    }
    return marked(fs, dir);
}

/* May the calling thread change the store? */
static bool caller_is_writer(void)
{
    return security_service_is_current() ||
           __atomic_load_n(&kernel_writer, __ATOMIC_ACQUIRE) == thread_current();
}

int security_store_guard(struct filesystem *fs, const char *relative)
{
    char folder[FILE_PATH_MAX];
    uint64_t flags = spin_lock_irqsave(&store_lock);
    bool ours = store_fs != NULL && fs == store_fs;
    if (ours)
        strlcpy(folder, store_folder, sizeof folder);
    spin_unlock_irqrestore(&store_lock, flags);
    if (!ours || caller_is_writer())
        return 0;
    if (!names_marker(relative) && !in_store(fs, relative, folder))
        return 0;

    uint64_t second = timer_uptime_ms() / 1000;
    flags = spin_lock_irqsave(&store_lock);
    if (second != refusal_second) {
        refusal_second = second;
        refusal_count = 0;
    }
    bool log = refusal_count++ < REFUSALS_LOGGED_PER_SECOND;
    spin_unlock_irqrestore(&store_lock, flags);
    if (log) {
        struct process *me = process_current();
        struct cred who = cred_current();
        security_event(SECURITY_EVENT_STORE_REFUSED, who.uid, me != NULL ? process_pid(me) : 0,
                       me != NULL ? me->name : thread_current_name(),
                       "may not change %s (only the security service may)", relative);
    }
    return -EPERM;
}

/* ---------------------------------------------------- the kernel writes -- */

/* writer_mutex held, as root: `data` to `path` whole and atomically
 * (G8): path.new written and synced, then put in path's place in one
 * step (vfs_save_atomic, docs/SAFE_SAVING.md). A power cut at any moment
 * leaves the whole old file or the whole new one; what it may leave
 * besides is path.new, which store_tidy_locked deals with at the next
 * attach. (Until G8 the old file was deleted first and path.new renamed
 * after, unsynced: a cut between left no file, a cut after the rename
 * could leave a short one.) Returns once the file is on the disk. */
static int write_atomic_locked(const char *path, const void *data, size_t size)
{
    return vfs_save_atomic(path, data, size, 0);
}

/* Old copy `n` of log `path`: 1 is PATH.old, n > 1 PATH.old.N (abi/
 * security.h, APPEND; securityk does the same). */
static bool old_copy(const char *path, unsigned n, char *out)
{
    size_t len = n == 1 ? (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.old", path)
                        : (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.old.%u", path, n);
    return len < FILE_PATH_MAX;
}

/* writer_mutex held: the last LOG_CHAIN_TAIL bytes of `path` into
 * tail[]; their number, 0 for a missing or empty file, or the error. */
static long read_tail_locked(const char *path, char *tail, bool *whole)
{
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == -ENOENT)
        return 0;
    if (err < 0)
        return err;
    uint64_t from = info.size > LOG_CHAIN_TAIL ? info.size - LOG_CHAIN_TAIL : 0;
    *whole = from == 0;
    if (info.size == 0)
        return 0;
    struct vfs_file *file;
    err = vfs_open(path, FILE_READ, &file);
    if (err < 0)
        return err;
    long n = vfs_pread(file, from, tail, (size_t)(info.size - from));
    vfs_close(file);
    return n;
}

/*
 * writer_mutex held: where `path`'s chain ended (lib/log_chain.h) - its
 * own last link, or, when it is missing or empty, its newest old copy's
 * (a rotation just happened) - with any bytes an interrupted write left
 * after it. Nothing readable: the next line starts the chain again, which
 * `security verify` reports as a restart at that place.
 */
static void chain_end_locked(const char *path, struct log_chain_end *end)
{
    char *tail = kmalloc(LOG_CHAIN_TAIL);
    memset(end, 0, sizeof *end);
    if (tail == NULL)
        return;
    bool whole = true;
    long n = read_tail_locked(path, tail, &whole);
    if (n > 0) {
        log_chain_scan_tail(tail, (size_t)n, whole, end);
    } else if (n == 0) {
        char old[FILE_PATH_MAX];
        if (old_copy(path, 1, old) && (n = read_tail_locked(old, tail, &whole)) > 0) {
            log_chain_scan_tail(tail, (size_t)n, whole, end);
            end->ends_cut = false;      /* the cut line stays in the old copy */
        }
    }
    kfree(tail);
}

/* writer_mutex held, as root: add `data` to the end of `path`, after
 * rotating a file that has grown too big: SECURITY_LOG_KEEP old copies,
 * each step one rename (a power cut loses no line). Each line gets its
 * link in the log's chain on the way (G8c, lib/log_chain.h); the same as
 * securityk does. */
static int append_locked(const char *path, const void *data, size_t size)
{
    struct log_chain_end end;
    chain_end_locked(path, &end);
    struct file_info info;
    if (vfs_stat(path, &info) == 0 && info.size >= SECURITY_LOG_ROTATE) {
        char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
        if (old_copy(path, SECURITY_LOG_KEEP, to)) {
            vfs_unlink(to);
            for (unsigned n = SECURITY_LOG_KEEP; n > 1; n--)
                if (old_copy(path, n - 1, from) && old_copy(path, n, to))
                    vfs_rename(from, to);       /* -ENOENT: not that many yet */
            if (old_copy(path, 1, to) && vfs_rename(path, to) == 0)
                end.ends_cut = false;   /* a new file: its cut line stays behind */
        }
    }
    size_t sealed_size = log_chain_sealed_size(data, size, &end);
    char *sealed = kmalloc(sealed_size);
    if (sealed == NULL)
        return -ENOMEM;
    struct log_chain chain = end.chain;
    size_t n_sealed = log_chain_seal(&chain, &end, data, size, sealed, sealed_size);
    struct vfs_file *file;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND, &file);
    if (err < 0) {
        kfree(sealed);
        return err;
    }
    long n = vfs_write(file, sealed, n_sealed);
    vfs_close(file);
    kfree(sealed);
    int synced = vfs_sync_path(path);
    return n < 0 ? (int)n : (size_t)n != n_sealed ? -ENOSPC : synced;
}

/* Run fn(arg) as the kernel writing the store itself: one at a time
 * (writer_mutex), as root, and let through by the guard. */
static int as_writer(int (*fn)(void *arg), void *arg)
{
    mutex_lock(&writer_mutex);
    __atomic_store_n(&kernel_writer, thread_current(), __ATOMIC_RELEASE);
    struct cred saved = cred_begin_system_work();
    int err = fn(arg);
    cred_end_system_work(saved);
    __atomic_store_n(&kernel_writer, NULL, __ATOMIC_RELEASE);
    mutex_unlock(&writer_mutex);
    return err;
}

struct write_order {
    uint32_t kind;
    const char *path;
    const void *data;
    size_t size;
};

static int write_now(void *arg)
{
    const struct write_order *w = arg;
    return w->kind == SECURITY_REQUEST_APPEND ? append_locked(w->path, w->data, w->size)
                                              : write_atomic_locked(w->path, w->data, w->size);
}

/* Do one store write as the kernel itself. */
static int kernel_write(uint32_t kind, const char *path, const void *data, size_t size)
{
    struct write_order w = { kind, path, data, size };
    return as_writer(write_now, &w);
}

/* The kernel's own write of a store file by name (service.c's fallback
 * for the log). */
int security_store_write_kernel(uint32_t kind, const char *name, const void *data, size_t size)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    return kernel_write(kind, path, data, size);
}

int security_store_replace(const char *name, const void *data, size_t size)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (size > SECURITY_REQUEST_DATA_MAX)
        return -EFBIG;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    int err = security_service_request(SECURITY_REQUEST_REPLACE, path, data, size);
    if (err == 0)
        return 0;
    /* The service did its part and the disk said no: the kernel writing
     * the same file to the same disk would only fail again. */
    if (err == -EROFS || err == -EIO || err == -ENOSPC) {
        klog_fail("Security: can't write %s: %s", path, error_name(err));
        return err;
    }
    if (err != -ENOENT)
        klog_fail("Security: the security service could not write %s (%s); "
                  "the kernel writes it itself", path, error_name(err));
    err = kernel_write(SECURITY_REQUEST_REPLACE, path, data, size);
    if (err < 0)
        klog_fail("Security: can't write %s: %s", path, error_name(err));
    return err;
}

/* For tests (security_store_test_fail_reads): the next `count` reads of
 * `name` fail with `err` - a disk that can't be read, without one. */
static struct spinlock fault_lock = SPINLOCK_INIT("security store faults");
static char     fault_name[64];
static int      fault_err;
static uint32_t fault_count;

void security_store_test_fail_reads(const char *name, int err, uint32_t count)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    strlcpy(fault_name, name != NULL ? name : "", sizeof fault_name);
    fault_err = err;
    fault_count = name != NULL && err < 0 ? count : 0;
    spin_unlock_irqrestore(&fault_lock, flags);
}

static int injected_fault(const char *name)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    int err = 0;
    if (fault_count > 0 && strcmp(fault_name, name) == 0) {
        fault_count--;
        err = fault_err;
    }
    spin_unlock_irqrestore(&fault_lock, flags);
    return err;
}

int security_store_read(const char *name, size_t max, void **data_out, size_t *size_out)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    int fault = injected_fault(name);
    if (fault < 0)
        return fault;
    struct cred saved = cred_begin_system_work();
    int err = vfs_read_whole(path, max, data_out, size_out);
    if (err == -ENOENT) {
        /* NAME.new without NAME: the first save of a file cut before its
         * rename (it may be short), or what an older build's save could
         * leave (it deleted NAME before the rename). Read as it is; its
         * reader judges it and settles it (security_store_settle, K426):
         * the attach no longer makes it NAME unseen. */
        char temporary[FILE_PATH_MAX];
        if ((size_t)ksnprintf(temporary, sizeof temporary, "%s.new", path) < sizeof temporary)
            err = vfs_read_whole(temporary, max, data_out, size_out);
    }
    cred_end_system_work(saved);
    return err;
}

/* ------------------------------------------- files kept aside (G8) -- */

/* `path` + ".damaged-N" (FILE_PATH_MAX): false if it doesn't fit. */
static bool aside_name(char *out, const char *path, unsigned n)
{
    return (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.damaged-%u", path, n) < FILE_PATH_MAX;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

struct aside_order {
    const char *path;
    unsigned number;
};

static int set_aside_now(void *arg)
{
    struct aside_order *o = arg;
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    strlcpy(from, o->path, sizeof from);
    if (!exists(from)) {
        /* Only NAME.new: that is what the readers took. */
        if ((size_t)ksnprintf(from, sizeof from, "%s.new", o->path) >= sizeof from ||
            !exists(from))
            return -ENOENT;
    }
    for (unsigned n = 1; n <= SECURITY_STORE_ASIDE_MAX; n++) {
        if (!aside_name(to, o->path, n))
            return -ENAMETOOLONG;
        if (exists(to))
            continue;
        int err = vfs_rename(from, to);
        if (err == 0)
            err = vfs_sync_path(to);
        if (err == 0)
            o->number = n;
        return err;
    }
    return -ENOSPC;                     /* every place taken: left where it is */
}

int security_store_set_aside(const char *name, unsigned *number_out)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    struct aside_order o = { path, 0 };
    int err = as_writer(set_aside_now, &o);
    if (err == 0) {
        if (number_out != NULL)
            *number_out = o.number;
        klog_warn("Security: %s kept aside as %s.damaged-%u", path, name, o.number);
    } else {
        klog_fail("Security: can't keep %s aside (%s): it stays where it is, untouched",
                  path, error_name(err));
    }
    return err;
}

bool security_store_has_aside(const char *name)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX], aside[FILE_PATH_MAX];
    if (!security_store_path(folder) ||
        path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return false;
    struct cred saved = cred_begin_system_work();
    bool found = false;
    for (unsigned n = 1; n <= SECURITY_STORE_ASIDE_MAX && !found; n++)
        found = aside_name(aside, path, n) && exists(aside);
    cred_end_system_work(saved);
    return found;
}

/* K427: the newest damaged copy, NAME.damaged-N with the highest N -
 * the newest, because set_aside takes the first free N and nothing but
 * the kernel itself writes or removes in the store (the guard). Read as
 * the kernel, at most `max` bytes (-EFBIG past it), into a kmalloc'd
 * buffer the caller wipes and frees. -ENOENT: none kept aside. */
int security_store_read_aside(const char *name, size_t max, void **data_out, size_t *size_out,
                              unsigned *number_out)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX], aside[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    struct cred saved = cred_begin_system_work();
    int err = -ENOENT;
    for (unsigned n = SECURITY_STORE_ASIDE_MAX; n >= 1 && err == -ENOENT; n--) {
        if (!aside_name(aside, path, n))
            continue;
        struct file_info info;
        int found = vfs_stat(aside, &info);
        if (found == -ENOENT)
            continue;
        if (found == 0 && info.type != FILE_TYPE_FILE)
            found = -EISDIR;
        err = found < 0 ? found : vfs_read_whole(aside, max, data_out, size_out);
        if (err == 0 && number_out != NULL)
            *number_out = n;
    }
    cred_end_system_work(saved);
    return err;
}

/* ------------------------------ an unfinished first save (K426) -- */

/* `path` + ".unfinished-N" (FILE_PATH_MAX): false if it doesn't fit. */
static bool unfinished_name(char *out, const char *path, unsigned n)
{
    return (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.unfinished-%u", path, n) < FILE_PATH_MAX;
}

struct settle_order {
    const char *path;
    bool whole;
    unsigned number;
    bool lone;                          /* NAME.new without NAME was there */
};

static int settle_now(void *arg)
{
    struct settle_order *o = arg;
    char fresh[FILE_PATH_MAX], to[FILE_PATH_MAX];
    if ((size_t)ksnprintf(fresh, sizeof fresh, "%s.new", o->path) >= sizeof fresh)
        return 0;                       /* (no such name can exist) */
    struct file_info info;
    int err = vfs_stat(o->path, &info);
    if (err == 0)
        return 0;                       /* NAME is the file: nothing unfinished */
    if (err != -ENOENT)
        return err;
    err = vfs_stat(fresh, &info);
    if (err == -ENOENT)
        return 0;                       /* neither: nothing unfinished either */
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_FILE)
        return -EISDIR;
    o->lone = true;
    if (o->whole) {
        err = vfs_rename(fresh, o->path);
        return err == 0 ? vfs_sync_path(o->path) : err;
    }
    for (unsigned n = 1; n <= SECURITY_STORE_ASIDE_MAX; n++) {
        if (!unfinished_name(to, o->path, n))
            return -ENAMETOOLONG;
        if (exists(to))
            continue;
        err = vfs_rename(fresh, to);
        if (err == 0)
            err = vfs_sync_path(to);
        if (err == 0)
            o->number = n;
        return err;
    }
    return -ENOSPC;                     /* every place taken: left where it is */
}

static int settle_path(const char *path, const char *name, bool whole, unsigned *number_out)
{
    struct settle_order o = { path, whole, 0, false };
    int err = as_writer(settle_now, &o);
    if (err < 0) {
        klog_fail("Security: can't settle %s.new, left by an unfinished save (%s): it stays "
                  "where it is", path, error_name(err));
        return err;
    }
    if (!o.lone)
        return 0;
    if (whole) {
        klog_warn("Security: %s was missing; %s.new (left by a save a power cut or crash "
                  "stopped) was found whole by its reader and takes its place", path, name);
    } else {
        if (number_out != NULL)
            *number_out = o.number;
        klog_warn("Security: %s.new, left by a first save a power cut or crash stopped, is "
                  "not whole: kept aside as %s.unfinished-%u, never read; %s stays as it was "
                  "before that save (none)", path, name, o.number, name);
    }
    return 1;
}

int security_store_settle(const char *name, bool whole, unsigned *number_out)
{
    if (number_out != NULL)
        *number_out = 0;
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return 0;                       /* no store: nothing to settle */
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    return settle_path(path, name, whole, number_out);
}

int security_store_test_settle(const char *path, bool whole, unsigned *number_out)
{
    if (number_out != NULL)
        *number_out = 0;
    const char *name = strrchr(path, '/');
    return settle_path(path, name != NULL ? name + 1 : path, whole, number_out);
}

/* -------------------------------------- what a power cut left (G8) -- */

/*
 * At every attach: NAME.new files a save left behind (docs/SAFE_SAVING.md
 * section 1: a temporary file is the only thing a cut may leave).
 *   NAME there too: the save never reached its replace, and NAME is
 *     whole (old or new): NAME.new is deleted.
 *   NAME missing: NAME.new is all there is - a first save cut before its
 *     rename (then it may be short: a prefix of the new bytes, the power
 *     cut tests show), or what an older build's save left between
 *     deleting NAME and the rename (then it is whole). It is LEFT for its
 *     reader (K426): only the reader knows the file's format, and so
 *     whether it is whole. Until G8d it was made NAME here unseen, and a
 *     short accounts file then locked root out until a recovery. The
 *     reader reads it (security_store_read takes NAME.new when NAME is
 *     missing) and settles it (security_store_settle): whole, it becomes
 *     NAME; not whole, it is kept aside as NAME.unfinished-N - never read,
 *     never deleted - and the file is as it was before that save: none.
 *     Deleting a whole one would throw away the only copy of it.
 * On a volume that takes no writes nothing here succeeds, and nothing
 * needs to: the readers still take NAME.new when NAME is missing.
 */
#define TIDY_MAX 32

struct tidy_order {
    const char *folder;
    unsigned left, removed, failed;
};

static bool ends_with_new(const char *name, size_t *base_length)
{
    size_t n = strlen(name);
    if (n <= 4 || strcmp(name + n - 4, ".new") != 0)
        return false;
    *base_length = n - 4;
    return true;
}

static int tidy_now(void *arg)
{
    struct tidy_order *o = arg;
    struct vfs_file *dir;
    int err = vfs_open(o->folder, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0)
        return err;
    /* The names first, then the changes: never while listing. */
    static char names[TIDY_MAX][FILE_NAME_MAX + 1];
    size_t count = 0;
    struct file_entry e;
    while (count < TIDY_MAX && vfs_readdir(dir, &e) == 1) {
        size_t base = 0;
        if (e.type == FILE_TYPE_FILE && ends_with_new(e.name, &base))
            strlcpy(names[count++], e.name, sizeof names[0]);
    }
    vfs_close(dir);
    for (size_t i = 0; i < count; i++) {
        char fresh[FILE_PATH_MAX], target[FILE_PATH_MAX];
        size_t base = 0;
        if (!ends_with_new(names[i], &base))
            continue;                   /* (listed only if it does) */
        if ((size_t)ksnprintf(fresh, sizeof fresh, "%s/%s", o->folder, names[i]) >=
                sizeof fresh ||
            (size_t)ksnprintf(target, sizeof target, "%s/%.*s", o->folder, (int)base,
                              names[i]) >= sizeof target) {
            o->failed++;
            continue;
        }
        if (exists(target)) {
            if (vfs_unlink(fresh) == 0)
                o->removed++;
            else
                o->failed++;
        } else {
            o->left++;                  /* for its reader to settle (above) */
            klog_info("Security: %s is missing; %s (left by a first save a power cut or "
                      "crash stopped) waits for its reader to judge it", target, names[i]);
        }
    }
    memset(names, 0, sizeof names);
    return o->removed > 0 ? vfs_sync_path(o->folder) : 0;
}

static void store_tidy(void)
{
    char folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return;
    struct tidy_order o = { folder, 0, 0, 0 };
    int err = as_writer(tidy_now, &o);
    if (o.removed > 0)
        klog_info("Security: removed %u unfinished save(s) from %s", o.removed, folder);
    if (err < 0 || o.failed > 0)
        klog_warn("Security: can't tidy what a power cut left in %s (%s, %u not done): the "
                  "readers take it as it is", folder, error_name(err < 0 ? err : -EIO),
                  o.failed);
}

int security_store_test_tidy(const char *folder, unsigned *left, unsigned *removed)
{
    struct tidy_order o = { folder, 0, 0, 0 };
    int err = as_writer(tidy_now, &o);
    *left = o.left;
    *removed = o.removed;
    return err < 0 ? err : o.failed > 0 ? -EIO : 0;
}

int security_store_test_write(const char *path, const void *data, size_t size)
{
    return kernel_write(SECURITY_REQUEST_REPLACE, path, data, size);
}

/* ------------------------------------------------ attach and detach -- */

static const char marker_text[] =
    "This folder is Kovalen's security store: the accounts, the execution\n"
    "policy and the security log. While Kovalen runs, only its security\n"
    "service may change anything here - not even root's programs.\n";

void security_store_attach(struct filesystem *fs, const char *mount, const char *folder)
{
    if (fs == NULL) {
        security_store_detach();
        return;
    }
    /* The marker's path - the longest the attach builds - must fit, or
     * the store is not attached at all: a store path cut short would
     * name another folder (path_join). Without a store, the accounts and
     * the policy fail closed (security.h). */
    char path[FILE_PATH_MAX];
    int err = path_join(path, sizeof path, "%s/%s/%s", mount, folder, SECURITY_STORE_MARKER);
    if (err < 0) {
        klog_fail("Security: the security store %s/%s: %s; not attached", mount, folder,
                  error_name(err));
        security_store_detach();
        return;
    }
    uint64_t flags = spin_lock_irqsave(&store_lock);
    store_fs = fs;
    strlcpy(store_mount, mount, sizeof store_mount);
    strlcpy(store_folder, folder, sizeof store_folder);
    spin_unlock_irqrestore(&store_lock, flags);

    /* The marker, the first time (it is what makes the guard see the
     * folder; see the top). */
    struct file_info info;
    struct cred saved = cred_begin_system_work();
    bool have = vfs_stat(path, &info) == 0;
    cred_end_system_work(saved);
    if (!have) {
        err = security_store_write_kernel(SECURITY_REQUEST_REPLACE, SECURITY_STORE_MARKER,
                                          marker_text, sizeof marker_text - 1);
        if (err < 0)
            klog_fail("Security: can't mark %s/%s as the security store (%s): it is not "
                      "protected from root's programs", mount, folder, error_name(err));
    }
    store_tidy();
    klog_ok("Security: the security store is %s/%s", mount, folder);
    exec_policy_load_store();
    apps_load_store();                  /* the installed apps (apps.c) */
    random_seed_store_attached();       /* the saved seed (random_seed.h) */
}

bool security_store_test_get(struct filesystem **fs_out, char *mount, char *folder)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    *fs_out = store_fs;
    strlcpy(mount, store_mount, FILE_PATH_MAX);
    strlcpy(folder, store_folder, FILE_PATH_MAX);
    spin_unlock_irqrestore(&store_lock, flags);
    return *fs_out != NULL;
}

void security_store_detach(void)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    bool had = store_fs != NULL;
    store_fs = NULL;
    store_mount[0] = store_folder[0] = '\0';
    spin_unlock_irqrestore(&store_lock, flags);
    if (had)
        klog_info("Security: no security store any more (the disk went away)");
}
