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
 * WHERE IT IS ASKED (K50, done in v0.2): by the VFS (fs/vfs.c) before
 * opening for writing or creating, before deleting and the other name
 * operations that change something, on both names of a rename, and for
 * mounts over the store - so it stops root's programs too. (This comment
 * said "not wired yet" until the outside review of src/security, 1
 * January 2027, found it stale.)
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
static uint64_t store_generation;              /* +1 at every attach and detach */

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

uint64_t security_store_generation(void)
{
    uint64_t flags = spin_lock_irqsave(&store_lock);
    uint64_t g = store_generation;
    spin_unlock_irqrestore(&store_lock, flags);
    return g;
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
static int injected_end_fault(const char *path);

/* (*from_old, if asked: the end was read from the newest old copy.) */
static bool chain_end_from_locked(const char *path, struct log_chain_end *end, bool *from_old)
{
    char *tail = kmalloc(LOG_CHAIN_TAIL);
    memset(end, 0, sizeof *end);
    if (from_old != NULL)
        *from_old = false;
    if (tail == NULL)
        return false;
    bool whole = true;
    long n = injected_end_fault(path);
    if (n == 0)
        n = read_tail_locked(path, tail, &whole);
    if (n > 0) {
        log_chain_scan_tail(tail, (size_t)n, whole, end);
    } else if (n == 0) {
        char old[FILE_PATH_MAX];
        if (old_copy(path, 1, old) && (n = read_tail_locked(old, tail, &whole)) > 0) {
            log_chain_scan_tail(tail, (size_t)n, whole, end);
            end->ends_cut = false;      /* the cut line stays in the old copy */
            if (from_old != NULL)
                *from_old = end->chain.known;
        }
    }
    kfree(tail);
    return n >= 0;                      /* false: a read failed (the end unknown) */
}

static bool chain_end_locked(const char *path, struct log_chain_end *end)
{
    return chain_end_from_locked(path, end, NULL);
}

/*
 * WHICH STRAY BYTES ARE ATTESTED (K440). Bytes after a log's last linked
 * line are attested as an interrupted write only when one can have been
 * cut there:
 *   - the computer did not stop cleanly last time (power cut, crash,
 *     reset), and this log has not been written since this store was
 *     attached - the first write after such a stop finds its remains; or
 *   - a write to this log failed or was cut in this boot (the disk said
 *     no, securityk died or failed in the middle of one) and none has
 *     succeeded since.
 * Otherwise they are left unattested, so `security verify` reports lines
 * added at the end by hand as breaking the chain instead of as a cut.
 * "Stopped cleanly" is a file, LOGS_CLOSED_FILE: written by the shutdown
 * (security_store_close_logs) once no more lines can come and no log
 * waits for its remains to be attested; taken away (and its removal
 * synced) when the store is attached, before any log is written. Whoever
 * can write the disk in another computer can remove it too - as they can
 * recompute the chain (lib/log_chain.h); it tightens what an honest log
 * shows, it is no seal.
 *
 * The logs are known by their file names (TRUST_LOGS of them; past that
 * a log is judged as if it had not been written yet, and a failure of
 * one makes every such log's remains attestable: never a false break).
 */
#define LOGS_CLOSED_FILE "logs-closed"
#define TRUST_LOGS       64
static struct spinlock trust_lock = SPINLOCK_INIT("security store logs");
static uint64_t trust_next_write = 1;   /* the next write's token (never 0) */
static struct {
    char name[64];
    bool written;                       /* written whole since the attach   */
    bool suspect;                       /* a write failed or was cut since  */
    /* The anchor (K439, below). */
    bool start_taken;                   /* `start` read before the first write */
    bool start_old;                     /* `start` read from the newest old copy */
    bool lost;                          /* a read of its end failed          */
    bool changed;                       /* its end moved between two writes  */
    uint64_t in_flight;                 /* the write begun, not ended (0: none) */
    struct log_chain start, end;
    uint64_t size;                      /* the log's size after the last write */
    uint64_t writes;
    uint32_t rotations;
} trust[TRUST_LOGS];                    /* under trust_lock                 */
static size_t trust_count;
static bool trust_untracked_suspect;
static bool trust_untracked_written;    /* a log past TRUST_LOGS was written */
static bool last_stop_clean;            /* LOGS_CLOSED_FILE was there       */
static bool logs_closed;                /* the shutdown closed them         */
static char trust_store[FILE_PATH_MAX]; /* the store all this is about      */
static uint64_t trust_mount_serial;     /* its file system's mount serial   */
static uint32_t trust_volume;           /* its volume serial (0: none)      */

/* trust_lock held: `name`'s entry (made if `make` and there is room). */
static size_t trust_find_locked(const char *name, bool make)
{
    for (size_t i = 0; i < trust_count; i++)
        if (strcmp(trust[i].name, name) == 0)
            return i;
    if (!make || trust_count == TRUST_LOGS || strlen(name) >= sizeof trust[0].name)
        return SIZE_MAX;
    size_t i = trust_count++;
    memset(&trust[i], 0, sizeof trust[i]);
    strlcpy(trust[i].name, name, sizeof trust[i].name);
    return i;
}

bool security_store_log_may_attest(const char *name)
{
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    size_t i = trust_find_locked(name, false);
    bool may = i != SIZE_MAX ? trust[i].suspect || (!last_stop_clean && !trust[i].written)
                             : trust_untracked_suspect || !last_stop_clean;
    spin_unlock_irqrestore(&trust_lock, flags);
    return may;
}

void security_store_log_written(const char *name, int err)
{
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    size_t i = trust_find_locked(name, true);
    if (i == SIZE_MAX) {
        if (err != 0)
            trust_untracked_suspect = true;
    } else if (err == 0) {
        trust[i].written = true;
        trust[i].suspect = false;
    } else {
        trust[i].suspect = true;
    }
    spin_unlock_irqrestore(&trust_lock, flags);
}

bool security_store_logs_open(void)
{
    return !__atomic_load_n(&logs_closed, __ATOMIC_ACQUIRE);
}

/* The attach (writer_mutex not held): a store other than the last one
 * (or the first) starts over; then "stopped cleanly" is read and taken
 * away, so a crash from now on is seen at the next start. Attaching the
 * same store again (a disk's guard taken off and put back) keeps what
 * this boot knows.
 *
 * "The same store" is the same path on the same volume: the same mount
 * (its serial), or a volume that carries a serial of its own (FAT, exFAT)
 * mounted again. A different disk mounted where the store was is not
 * judged against the old disk's records - before, the path alone decided,
 * so a new volume at the same place inherited them and its logs read as
 * "changed" (found by the full test run: the log tests' RAM disks at one
 * path, 22 December 2026). A volume without a serial of its own (ext4,
 * the RAM file system) mounted again starts over too: the kernel can't
 * tell it from another (PLAN.md K439). */
static void trust_attach(const char *store, struct filesystem *fs)
{
    mutex_lock(&fs->lock);
    uint64_t mount_serial = fs->serial;
    mutex_unlock(&fs->lock);
    uint32_t volume = fs->volume_serial;
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    bool same_volume = trust_mount_serial == mount_serial ||
                       (volume != 0 && volume == trust_volume);
    bool same = strcmp(trust_store, store) == 0 && same_volume;
    bool moved = !same && trust_store[0] != '\0' && strcmp(trust_store, store) == 0;
    trust_mount_serial = mount_serial;
    trust_volume = volume;
    if (!same) {
        strlcpy(trust_store, store, sizeof trust_store);
        trust_count = 0;
        trust_untracked_suspect = false;
        trust_untracked_written = false;
        last_stop_clean = false;
    }
    spin_unlock_irqrestore(&trust_lock, flags);
    if (moved)
        klog_info("Security: the store %s is on another volume than before: the kernel's "
                  "record of its logs starts again", store);
    char path[FILE_PATH_MAX];
    if (path_join(path, sizeof path, "%s/%s", store, LOGS_CLOSED_FILE) < 0)
        return;
    struct file_info info;
    struct cred saved = cred_begin_system_work();
    bool closed = vfs_stat(path, &info) == 0 && info.type == FILE_TYPE_FILE;
    cred_end_system_work(saved);
    if (!closed)
        return;
    if (!same) {
        flags = spin_lock_irqsave(&trust_lock);
        last_stop_clean = true;
        spin_unlock_irqrestore(&trust_lock, flags);
    }
    int err = security_store_write_kernel(SECURITY_REQUEST_REMOVE_MARK, LOGS_CLOSED_FILE, NULL, 0);
    if (err < 0)
        klog_fail("Security: can't take away %s (%s): a crash in this start would look like "
                  "a clean stop, and its cut log lines would be reported as breaks", path,
                  error_name(err));
}

/*
 * THE KERNEL'S ANCHOR (K439). The chain (lib/log_chain.h) shows that a
 * log is one unbroken sequence, but not that it is all there: lines cut
 * off the end, an oldest copy deleted, or every link recomputed from an
 * edit on leave a chain that checks. So the kernel keeps, for this boot,
 * per log (by its file name, in the trust table above):
 *   start  where its chain ended before this boot's first write to it
 *          (read from the disk then; "known" false: no chain yet);
 *   end    where it ended after the last write (read back from the disk
 *          after each one, whoever wrote it - the kernel or securityk);
 *   writes and rotations (the log's size fell: a new file was begun);
 *   changed: before a write its end was not where the last one left it
 *          (the next write would read the changed end back and hide it).
 * `security verify` (SECURITY_LOG_ANCHORS, root) compares: the newest
 * linked line must be `end`, and `start` must still be in the chain
 * unless enough rotations could have dropped it (SECURITY_LOG_KEEP; one
 * fewer when `start` came from the newest old copy because the log
 * itself was missing or empty: start_old) - no chain at the start: the
 * chain must begin in the oldest copy. Anything done to the files in
 * this boot after a write is then seen, whoever could write the disk.
 * What it can't see: what happened before this boot's first write (the
 * anchor starts from the disk as found; a key sealed in a TPM across
 * boots is the next step), and a log whose end could not be read, before
 * a write or after one (`lost`: said so, never a false "intact" or
 * "match").
 *
 * EACH WRITE IS BEGUN AND ENDED (anchor_before / anchor_after, both
 * under writer_mutex): the before hands out a token and marks the log
 * `in_flight` with it; only the after with that token reads the end
 * back. While a write is in flight the record says so (BUSY), so
 * `security verify` checks again rather than call lines it finds past
 * `end` a cut. securityk's writes are begun when the kernel hands it the
 * request and ended when it answers - or when it dies, from
 * security_service_ended, after the kernel's own writer may already have
 * been woken. So whichever comes first ends a write in flight: a before
 * that finds one takes the end on the disk as what it left (as its after
 * would have, without the "changed" check: a foreign write's end is not
 * known until read), and the late after, whose token is no longer the
 * log's, does nothing - never a false "changed" because a dead writer's
 * end was read after the next writer had begun (K439 review).
 */
static const char *log_name_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

/* writer_mutex held, as root: the log's size (0 when it isn't there). */
static bool log_size_locked(const char *path, uint64_t *size)
{
    struct file_info info;
    int err = vfs_stat(path, &info);
    *size = err == 0 ? info.size : 0;
    return err == 0 || err == -ENOENT;
}

static bool same_link(const struct log_chain *a, const struct log_chain *b)
{
    return a->known == b->known &&
           (!a->known || memcmp(a->head, b->head, LOG_CHAIN_HASH) == 0);
}

/* trust_lock held: what a write to log i left - its end and size read
 * from the disk (ok: they could be read) - into the record. */
static void anchor_took_end_locked(size_t i, const struct log_chain_end *end, uint64_t size,
                                   bool ok)
{
    if (ok && size < trust[i].size)
        trust[i].rotations++;
    trust[i].end = end->chain;
    trust[i].size = size;
    trust[i].lost = trust[i].lost || !ok;
    trust[i].writes++;
    trust[i].in_flight = 0;
}

/* writer_mutex held, as root: before a write to `path`; its token for
 * anchor_after (0: a log past the table, not tracked). This boot's
 * first: where its chain ends now is the start. Every later one: the end
 * must still be where the last write left it - else lines were cut off
 * or the links recomputed in between, and the next write would hide it
 * (its end is read back from the disk): `changed`, for the boot. An end
 * that can't be read here leaves that unchecked: `lost`, for the boot
 * (else a change in between would later be reported as a match). A write
 * still in flight (securityk died in it, or its answer is not in yet):
 * what is on the disk is what it left. */
static uint64_t anchor_before_locked(const char *path)
{
    const char *name = log_name_of(path);
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    size_t i = trust_find_locked(name, true);
    bool untracked = i == SIZE_MAX;
    spin_unlock_irqrestore(&trust_lock, flags);
    if (untracked)
        return 0;
    struct log_chain_end end;
    uint64_t size = 0;
    bool from_old = false;
    bool ok = chain_end_from_locked(path, &end, &from_old) && log_size_locked(path, &size);
    bool changed = false, unread = false;
    uint64_t token = 0;
    flags = spin_lock_irqsave(&trust_lock);
    i = trust_find_locked(name, false);
    if (i != SIZE_MAX && !trust[i].start_taken) {
        trust[i].start_taken = true;
        trust[i].start = end.chain;
        trust[i].start_old = from_old;
        trust[i].end = end.chain;
        trust[i].size = size;
        trust[i].lost = trust[i].lost || !ok;
    } else if (i != SIZE_MAX && trust[i].in_flight != 0) {
        anchor_took_end_locked(i, &end, size, ok);      /* the foreign write's end */
    } else if (i != SIZE_MAX && !ok) {
        unread = !trust[i].lost;
        trust[i].lost = true;
    } else if (i != SIZE_MAX && !trust[i].lost && !trust[i].changed &&
               !same_link(&end.chain, &trust[i].end)) {
        trust[i].changed = changed = true;
    }
    if (i != SIZE_MAX) {
        token = trust_next_write++;
        trust[i].in_flight = token;
    }
    spin_unlock_irqrestore(&trust_lock, flags);
    if (changed)
        klog_fail("Security: the log %s was changed between two writes (its last link is "
                  "not the one written): lines cut off, or the links recomputed", path);
    if (unread)
        klog_fail("Security: can't read where the log %s ends before a write: what happened "
                  "to it since the last one can't be checked in this start", path);
    return token;
}

/* writer_mutex held, as root: after the write `token` to `path` (whether
 * it worked or not: what is on the disk now is what counts). Nothing if
 * the write was ended already (by the next one's before). */
static void anchor_after_locked(const char *path, uint64_t token)
{
    const char *name = log_name_of(path);
    struct log_chain_end end;
    uint64_t size = 0;
    bool ok = chain_end_locked(path, &end) && log_size_locked(path, &size);
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    size_t i = trust_find_locked(name, token == 0);
    if (i == SIZE_MAX) {
        if (token == 0)
            trust_untracked_written = true;
    } else if (token != 0 && trust[i].in_flight == token) {
        anchor_took_end_locked(i, &end, size, ok);
    }
    spin_unlock_irqrestore(&trust_lock, flags);
}

struct anchor_call {
    const char *path;
    uint64_t token;
};

static int anchor_before_now(void *arg)
{
    struct anchor_call *call = arg;
    call->token = anchor_before_locked(call->path);
    return 0;
}

static int anchor_after_now(void *arg)
{
    struct anchor_call *call = arg;
    anchor_after_locked(call->path, call->token);
    return 0;
}

static int as_writer(int (*fn)(void *arg), void *arg);

uint64_t security_store_log_anchor_before(const char *path)
{
    struct anchor_call call = { path, 0 };
    as_writer(anchor_before_now, &call);
    return call.token;
}

void security_store_log_anchor_after(const char *path, uint64_t token)
{
    struct anchor_call call = { path, token };
    as_writer(anchor_after_now, &call);
}

size_t security_store_log_anchors(struct security_log_anchor *out, size_t max)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    for (size_t i = 0; i < trust_count && n < max; i++) {
        if (trust[i].writes == 0 && trust[i].in_flight == 0)
            continue;                   /* not written this boot */
        struct security_log_anchor *a = &out[n++];
        memset(a, 0, sizeof *a);
        strlcpy(a->name, trust[i].name, sizeof a->name);
        memcpy(a->start, trust[i].start.head, sizeof a->start);
        memcpy(a->end, trust[i].end.head, sizeof a->end);
        a->flags = (trust[i].start.known ? SECURITY_ANCHOR_START_KNOWN : 0) |
                   (trust[i].end.known ? SECURITY_ANCHOR_END_KNOWN : 0) |
                   (trust[i].lost ? SECURITY_ANCHOR_LOST : 0) |
                   (trust[i].changed ? SECURITY_ANCHOR_CHANGED : 0) |
                   (trust[i].in_flight != 0 ? SECURITY_ANCHOR_BUSY : 0) |
                   (trust[i].start_old ? SECURITY_ANCHOR_START_OLD : 0);
        a->rotations = trust[i].rotations;
        a->writes = trust[i].writes;
    }
    if (trust_untracked_written && n < max) {
        memset(&out[n], 0, sizeof out[n]);
        out[n++].flags = SECURITY_ANCHOR_OVERFLOW;
    }
    spin_unlock_irqrestore(&trust_lock, flags);
    return n;
}

/* writer_mutex held, as root: add `data` to the end of `path`, after
 * rotating a file that has grown too big: SECURITY_LOG_KEEP old copies,
 * each step one rename (a power cut loses no line). Each line gets its
 * link in the log's chain on the way (G8c, lib/log_chain.h); the same as
 * securityk does. */
static int append_raw_locked(const char *path, bool attest, const void *data, size_t size);

static int append_locked(const char *path, bool attest, const void *data, size_t size)
{
    if (!security_store_logs_open())
        return -ECANCELED;              /* the shutdown closed the logs */
    uint64_t token = anchor_before_locked(path);
    int err = append_raw_locked(path, attest, data, size);
    anchor_after_locked(path, token);   /* (K439) */
    return err;
}

static int append_raw_locked(const char *path, bool attest, const void *data, size_t size)
{
    struct log_chain_end end;
    chain_end_locked(path, &end);
    if (!attest)
        end.attestable = false;         /* no write can have been cut there (K440) */
    struct file_info info;
    if (vfs_stat(path, &info) == 0 && info.size >= SECURITY_LOG_ROTATE) {
        /* Each step synced before the next (K430): a file system writes
         * its folder's changes back in its own order, so unsynced renames
         * could land out of order - a power cut then left an old copy's
         * name on lines one step newer (FAT32: a broken chain; found by
         * agent_log_rotation_survives_power_cuts). */
        char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
        if (old_copy(path, SECURITY_LOG_KEEP, to)) {
            if (vfs_unlink(to) == 0)
                vfs_sync_path(to);
            for (unsigned n = SECURITY_LOG_KEEP; n > 1; n--)
                if (old_copy(path, n - 1, from) && old_copy(path, n, to) &&
                    vfs_rename(from, to) == 0)  /* -ENOENT: not that many yet */
                    vfs_sync_path(to);
            if (old_copy(path, 1, to) && vfs_rename(path, to) == 0) {
                vfs_sync_path(to);
                end.ends_cut = false;   /* a new file: its cut line stays behind */
            }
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
    bool attest;                        /* APPEND: strays may be a cut's   */
};

/* REMOVE_MARK: `path` taken away and the folder synced (-ENOENT: it was
 * not there, which is as good). */
static int remove_locked(const char *path)
{
    int err = vfs_unlink(path);
    if (err == -ENOENT)
        return 0;
    if (err < 0)
        return err;
    char folder[FILE_PATH_MAX];
    strlcpy(folder, path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash != NULL && slash != folder)
        *slash = '\0';
    return vfs_sync_path(folder);
}

static int write_now(void *arg)
{
    const struct write_order *w = arg;
    if (w->kind == SECURITY_REQUEST_APPEND)
        return append_locked(w->path, w->attest, w->data, w->size);
    if (w->kind == SECURITY_REQUEST_REMOVE_MARK)
        return remove_locked(w->path);
    return write_atomic_locked(w->path, w->data, w->size);
}

/* Do one store write as the kernel itself. */
static int kernel_write(uint32_t kind, const char *path, const void *data, size_t size,
                        bool attest)
{
    struct write_order w = { kind, path, data, size, attest };
    return as_writer(write_now, &w);
}

/* The kernel's own write of a store file by name (service.c's fallback
 * for the log). An APPEND is judged and counted as K440 says (above). */
int security_store_write_kernel(uint32_t kind, const char *name, const void *data, size_t size)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    if (kind != SECURITY_REQUEST_APPEND)
        return kernel_write(kind, path, data, size, false);
    int err = kernel_write(kind, path, data, size, security_store_log_may_attest(name));
    if (err != -ECANCELED)
        security_store_log_written(name, err);
    return err;
}

/* The shutdown (K440): no log line is written after this (appends are
 * -ECANCELED), and LOGS_CLOSED_FILE says the stop was clean - unless
 * `busy` (the service may still be writing one) or a log waits for its
 * cut remains to be attested: then it is not written, and the next start
 * attests as after a crash. */
static int close_now(void *arg)
{
    const bool *busy = arg;
    __atomic_store_n(&logs_closed, true, __ATOMIC_RELEASE);
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    bool suspect = trust_untracked_suspect;
    for (size_t i = 0; i < trust_count; i++)
        suspect = suspect || trust[i].suspect;
    spin_unlock_irqrestore(&trust_lock, flags);
    if (*busy || suspect)
        return -EBUSY;
    char folder[FILE_PATH_MAX], path[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return -ENOENT;
    if (path_join(path, sizeof path, "%s/%s", folder, LOGS_CLOSED_FILE) < 0)
        return -ENAMETOOLONG;
    static const char text[] = "The logs were closed by a clean shutdown (K440).\n";
    return write_atomic_locked(path, text, sizeof text - 1);
}

int security_store_close_logs(bool busy)
{
    int err = as_writer(close_now, &busy);
    if (err == -EBUSY)
        klog_info("Security: the logs are closed, but a write to one may have been cut: the "
                  "next start checks them as after a crash");
    else if (err < 0 && err != -ENOENT)
        klog_warn("Security: can't mark the logs closed (%s): the next start checks them as "
                  "after a crash", error_name(err));
    return err;
}

void security_store_test_restart(bool clean)
{
    uint64_t flags = spin_lock_irqsave(&trust_lock);
    trust_store[0] = '\0';             /* the next attach is a new start's */
    trust_count = 0;
    trust_untracked_suspect = false;
    trust_untracked_written = false;
    last_stop_clean = clean;
    spin_unlock_irqrestore(&trust_lock, flags);
    __atomic_store_n(&logs_closed, false, __ATOMIC_RELEASE);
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
    err = kernel_write(SECURITY_REQUEST_REPLACE, path, data, size, false);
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

/* For tests (security_store_test_fail_end_reads): the next `count`
 * reads of the end of the log `name` (by its file name; its old copies
 * are other names) fail with -EIO - a disk that can't be read there. */
static char     end_fault_name[64];
static uint32_t end_fault_count;

void security_store_test_fail_end_reads(const char *name, uint32_t count)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    strlcpy(end_fault_name, name != NULL ? name : "", sizeof end_fault_name);
    end_fault_count = name != NULL ? count : 0;
    spin_unlock_irqrestore(&fault_lock, flags);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool security_store_test_fail_reads_disarm(void)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    bool was = fault_count > 0 || end_fault_count > 0;
    fault_count = 0;
    end_fault_count = 0;
    fault_name[0] = '\0';
    end_fault_name[0] = '\0';
    spin_unlock_irqrestore(&fault_lock, flags);
    return was;
}

static int injected_end_fault(const char *path)
{
    uint64_t flags = spin_lock_irqsave(&fault_lock);
    int err = 0;
    if (end_fault_count > 0 && strcmp(end_fault_name, log_name_of(path)) == 0) {
        end_fault_count--;
        err = -EIO;
    }
    spin_unlock_irqrestore(&fault_lock, flags);
    return err;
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
    bool as_damaged;                    /* short: NAME.damaged-N (K498)   */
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
        if (o->as_damaged ? !aside_name(to, o->path, n) : !unfinished_name(to, o->path, n))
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

static int settle_path(const char *path, const char *name, bool whole, bool as_damaged,
                       unsigned *number_out)
{
    struct settle_order o = { path, whole, as_damaged, 0, false };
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
        if (as_damaged)
            klog_warn("Security: %s.new, left by a first save a power cut or crash stopped, "
                      "is not whole: kept aside as %s.damaged-%u - damaged, as its reader "
                      "asked (K498)", path, name, o.number);
        else
            klog_warn("Security: %s.new, left by a first save a power cut or crash stopped, "
                      "is not whole: kept aside as %s.unfinished-%u, never read; %s stays as "
                      "it was before that save (none)", path, name, o.number, name);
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
    return settle_path(path, name, whole, false, number_out);
}

int security_store_settle_damaged(const char *name, bool whole, unsigned *number_out)
{
    if (number_out != NULL)
        *number_out = 0;
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return 0;
    if (path_join(path, sizeof path, "%s/%s", folder, name) < 0)
        return -ENAMETOOLONG;
    return settle_path(path, name, whole, true, number_out);
}

int security_store_test_settle(const char *path, bool whole, unsigned *number_out)
{
    if (number_out != NULL)
        *number_out = 0;
    const char *name = strrchr(path, '/');
    return settle_path(path, name != NULL ? name + 1 : path, whole, false, number_out);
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
    return kernel_write(SECURITY_REQUEST_REPLACE, path, data, size, false);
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
    store_generation++;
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
    char store[FILE_PATH_MAX];
    if (security_store_path(store))
        trust_attach(store, fs);        /* before any log is written (K440) */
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
    store_generation++;
    store_mount[0] = store_folder[0] = '\0';
    spin_unlock_irqrestore(&store_lock, flags);
    if (had)
        klog_info("Security: no security store any more (the disk went away)");
}
