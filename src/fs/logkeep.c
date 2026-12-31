/*
 * logkeep.c - the kernel's log on the system disk. See logkeep.h.
 */
#include "fs/logkeep.h"
#include "fs/vfs.h"
#include "shell/power_record.h"
#include "abi/file.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/string.h"

#define FLUSH_MS  2000
#define LOG_MAX   (4u * 1024u * 1024u)  /* one boot's file at most         */
#define CHUNK     4096

static struct mutex keeper_lock = MUTEX_INIT(keeper_lock, "log keeper");
/* Under keeper_lock. */
static char     mount_path[FILE_PATH_MAX];  /* "" : no system disk        */
static bool     fresh;                  /* attached, not yet moved along  */
static char     moved_path[FILE_PATH_MAX];  /* where this boot's log went
                                         * (moved along there already)    */
static uint64_t position;               /* in klog's stream               */
static uint64_t file_size;              /* of this boot's file            */
static bool     full, failed;
static char    *chunk;

static struct semaphore wake = SEMAPHORE_INIT(wake, 0, "log keeper");
static bool started;

static int path_of(char *out, size_t size, const char *name)
{
    int n = ksnprintf(out, size, "%s/" LOGKEEP_FOLDER "%s%s", mount_path, name[0] ? "/" : "",
                      name);
    return n > 0 && (size_t)n < size ? 0 : -ENAMETOOLONG;
}

static void make_folder(void)
{
    /* Only what is missing: "Kovalen" itself is guarded by the security
     * store (security/store.c), and asking to make it when it is there
     * already is refused - and logged as a refusal on every boot. */
    char path[FILE_PATH_MAX];
    struct file_info info;
    if (ksnprintf(path, sizeof path, "%s/Kovalen", mount_path) < (int)sizeof path &&
        vfs_stat(path, &info) != 0)
        vfs_mkdir(path);
    if (path_of(path, sizeof path, "") == 0 && vfs_stat(path, &info) != 0)
        vfs_mkdir(path);
}

/* The boots before move along: kernel.log -> .1 -> .2 (keeper_lock). */
static void move_along(void)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    make_folder();
    if (path_of(to, sizeof to, "kernel.2.log") == 0)
        vfs_unlink(to);
    if (path_of(from, sizeof from, LOGKEEP_PREVIOUS) == 0)
        vfs_rename(from, to);
    if (path_of(to, sizeof to, LOGKEEP_PREVIOUS) == 0 &&
        path_of(from, sizeof from, LOGKEEP_CURRENT) == 0)
        vfs_rename(from, to);
    file_size = 0;
    full = false;
    failed = false;
    position = 0;                       /* all the boot still in the stream */
}

static long put(struct vfs_file *f, const char *text, size_t n)
{
    long w = vfs_write(f, text, n);
    if (w > 0)
        file_size += (uint64_t)w;
    return w;
}

/* keeper_lock held. */
static void flush_locked(void)
{
    if (mount_path[0] == '\0' || chunk == NULL)
        return;
    if (fresh) {
        fresh = false;
        move_along();
        strlcpy(moved_path, mount_path, sizeof moved_path);
        /* How the last shutdown ended, read now that its volume is here
         * (and said in this start's log), and RUNNING written for the
         * next start (K1105, shell/power_record.h). Once per start. */
        power_record_boot(mount_path);
    }
    if (full || failed)
        return;
    if (klog_stream_position() == position)
        return;                         /* nothing new */
    char path[FILE_PATH_MAX];
    if (path_of(path, sizeof path, LOGKEEP_CURRENT) < 0)
        return;
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND, &f);
    if (err < 0) {
        failed = true;                  /* said once; tried again at the next disk */
        klog_warn("Log: can't keep the log on the disk (%s: %s)", path, error_name(err));
        return;
    }
    uint64_t lost = 0;
    size_t n;
    while ((n = klog_stream_read(&position, chunk, CHUNK, &lost)) > 0 || lost > 0) {
        if (lost > 0) {
            char note[96];
            int m = ksnprintf(note, sizeof note,
                              "[log keeper] %lu bytes of messages were lost here\n",
                              (unsigned long)lost);
            put(f, note, (size_t)m);
            lost = 0;
        }
        if (file_size + n > LOG_MAX) {
            static const char note[] = "[log keeper] the log is full for this boot\n";
            put(f, note, sizeof note - 1);
            full = true;
            break;
        }
        if (n > 0 && put(f, chunk, n) != (long)n) {
            failed = true;
            break;
        }
    }
    vfs_close(f);
    vfs_sync_path(mount_path);          /* on the stick, not in a cache */
}

void logkeep_flush(void)
{
    mutex_lock(&keeper_lock);
    if (started)
        flush_locked();
    mutex_unlock(&keeper_lock);
}

static int keeper_thread(void *unused)
{
    (void)unused;
    cred_set_current(CRED_ROOT);        /* Kovalen/Logs is root's */
    for (;;) {
        semaphore_down_timeout(&wake, FLUSH_MS);
        logkeep_flush();
    }
    return 0;
}

void logkeep_start(void)
{
    mutex_lock(&keeper_lock);
    if (chunk == NULL)
        chunk = kmalloc(CHUNK);
    bool ok = chunk != NULL && !started;
    if (ok)
        started = true;
    mutex_unlock(&keeper_lock);
    if (!ok)
        return;
    struct thread *t = thread_create("log keeper", keeper_thread, NULL);
    if (t == NULL) {
        klog_warn("Log: no thread to keep the log on the disk");
        return;
    }
    thread_detach(t);
    semaphore_up(&wake);                /* the boot so far, at once */
}

void logkeep_attach(const char *mount)
{
    mutex_lock(&keeper_lock);
    if (strcmp(mount_path, mount) != 0) {
        strlcpy(mount_path, mount, sizeof mount_path);
        /* Back after a detach in this boot (the encrypted homes, locked
         * at a logout, open again): this boot's file goes on - not moved
         * along once more, which would push the boot before out. */
        fresh = strcmp(moved_path, mount) != 0;
        failed = false;
    }
    mutex_unlock(&keeper_lock);
    semaphore_up(&wake);
}

void logkeep_detach(void)
{
    mutex_lock(&keeper_lock);           /* waits for a flush in progress */
    if (started && mount_path[0] != '\0')
        flush_locked();                 /* the last lines before it goes */
    mount_path[0] = '\0';
    fresh = false;
    mutex_unlock(&keeper_lock);
}

bool logkeep_mount_path(char *out, size_t size)
{
    mutex_lock(&keeper_lock);
    bool ok = started && mount_path[0] != '\0' && strlcpy(out, mount_path, size) < size;
    mutex_unlock(&keeper_lock);
    return ok;
}

bool logkeep_previous_path(char *out, size_t size)
{
    mutex_lock(&keeper_lock);
    bool ok = mount_path[0] != '\0' && path_of(out, size, LOGKEEP_PREVIOUS) == 0;
    mutex_unlock(&keeper_lock);
    return ok;
}
