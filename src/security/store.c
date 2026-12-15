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
#include "fs/vfs.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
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

bool security_store_path(char *out)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    bool have = store_fs != NULL;
    if (have)
        ksnprintf(out, FILE_PATH_MAX, "%s/%s", store_mount, store_folder);
    spin_unlock_irqrestore(&store_lock, flags);
    return have;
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

/* writer_mutex held, as root: `data` to `path` whole and atomically. */
static int write_atomic_locked(const char *path, const void *data, size_t size)
{
    char temporary[FILE_PATH_MAX];
    if ((size_t)ksnprintf(temporary, sizeof temporary, "%s.new", path) >= sizeof temporary)
        return -ENAMETOOLONG;
    struct vfs_file *file;
    int err = vfs_open(temporary, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
    if (err < 0)
        return err;
    long n = vfs_write(file, data, size);
    vfs_close(file);
    err = n < 0 ? (int)n : (size_t)n != size ? -ENOSPC : 0;
    if (err == 0) {
        /* FAT can't rename over a file: remove the old one first. A crash
         * right here leaves "NAME.new", which readers take instead. */
        int gone = vfs_unlink(path);
        if (gone < 0 && gone != -ENOENT)
            err = gone;
    }
    if (err == 0)
        err = vfs_rename(temporary, path);
    if (err < 0)
        vfs_unlink(temporary);
    /* Only now is it saved - or not: a disk that lost the writes makes
     * the change fail, rather than one that is gone at the next boot. */
    int synced = vfs_sync_path(path);
    return err < 0 ? err : synced;
}

/* Old copy `n` of log `path`: 1 is PATH.old, n > 1 PATH.old.N (abi/
 * security.h, APPEND; securityk does the same). */
static bool old_copy(const char *path, unsigned n, char *out)
{
    size_t len = n == 1 ? (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.old", path)
                        : (size_t)ksnprintf(out, FILE_PATH_MAX, "%s.old.%u", path, n);
    return len < FILE_PATH_MAX;
}

/* writer_mutex held, as root: add `data` to the end of `path`, after
 * rotating a file that has grown too big: SECURITY_LOG_KEEP old copies,
 * each step one rename (a power cut loses no line). */
static int append_locked(const char *path, const void *data, size_t size)
{
    struct file_info info;
    if (vfs_stat(path, &info) == 0 && info.size >= SECURITY_LOG_ROTATE) {
        char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
        if (old_copy(path, SECURITY_LOG_KEEP, to)) {
            vfs_unlink(to);
            for (unsigned n = SECURITY_LOG_KEEP; n > 1; n--)
                if (old_copy(path, n - 1, from) && old_copy(path, n, to))
                    vfs_rename(from, to);       /* -ENOENT: not that many yet */
            if (old_copy(path, 1, to))
                vfs_rename(path, to);
        }
    }
    struct vfs_file *file;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND, &file);
    if (err < 0)
        return err;
    long n = vfs_write(file, data, size);
    vfs_close(file);
    int synced = vfs_sync_path(path);
    return n < 0 ? (int)n : (size_t)n != size ? -ENOSPC : synced;
}

/* Do one store write as the kernel itself. */
static int kernel_write(uint32_t kind, const char *path, const void *data, size_t size)
{
    mutex_lock(&writer_mutex);
    __atomic_store_n(&kernel_writer, thread_current(), __ATOMIC_RELEASE);
    struct cred saved = cred_begin_system_work();
    int err = kind == SECURITY_REQUEST_APPEND ? append_locked(path, data, size)
                                              : write_atomic_locked(path, data, size);
    cred_end_system_work(saved);
    __atomic_store_n(&kernel_writer, NULL, __ATOMIC_RELEASE);
    mutex_unlock(&writer_mutex);
    return err;
}

/* The kernel's own write of a store file by name (service.c's fallback
 * for the log). */
int security_store_write_kernel(uint32_t kind, const char *name, const void *data, size_t size)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if ((size_t)ksnprintf(path, sizeof path, "%s/%s", folder, name) >= sizeof path)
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
    if ((size_t)ksnprintf(path, sizeof path, "%s/%s", folder, name) >= sizeof path)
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

int security_store_read(const char *name, size_t max, void **data_out, size_t *size_out)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if ((size_t)ksnprintf(path, sizeof path, "%s/%s", folder, name) >= sizeof path)
        return -ENAMETOOLONG;
    struct cred saved = cred_begin_system_work();
    int err = vfs_read_whole(path, max, data_out, size_out);
    if (err == -ENOENT) {
        /* A crash between writing NAME.new and renaming it: take that. */
        char temporary[FILE_PATH_MAX];
        if ((size_t)ksnprintf(temporary, sizeof temporary, "%s.new", path) < sizeof temporary)
            err = vfs_read_whole(temporary, max, data_out, size_out);
    }
    cred_end_system_work(saved);
    return err;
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
    uint64_t flags = spin_lock_irqsave(&store_lock);
    store_fs = fs;
    strlcpy(store_mount, mount, sizeof store_mount);
    strlcpy(store_folder, folder, sizeof store_folder);
    spin_unlock_irqrestore(&store_lock, flags);

    /* The marker, the first time (it is what makes the guard see the
     * folder; see the top). */
    char path[FILE_PATH_MAX];
    struct file_info info;
    ksnprintf(path, sizeof path, "%s/%s/%s", mount, folder, SECURITY_STORE_MARKER);
    struct cred saved = cred_begin_system_work();
    bool have = vfs_stat(path, &info) == 0;
    cred_end_system_work(saved);
    if (!have) {
        int err = security_store_write_kernel(SECURITY_REQUEST_REPLACE, SECURITY_STORE_MARKER,
                                              marker_text, sizeof marker_text - 1);
        if (err < 0)
            klog_fail("Security: can't mark %s/%s as the security store (%s): it is not "
                      "protected from root's programs", mount, folder, error_name(err));
    }
    klog_ok("Security: the security store is %s/%s", mount, folder);
    exec_policy_load_store();
    apps_load_store();                  /* the installed apps (apps.c) */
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
