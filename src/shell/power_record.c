/*
 * power_record.c - the record of the last shutdown on the system disk
 * (K1105). See power_record.h; lib/shutdown_record.h has the bytes.
 *
 * TWO PARTS
 * The boot's part runs once, in the log keeper's thread, when the system
 * disk is first there: read, keep, log, write RUNNING. The save's part is
 * one writer thread per save (power_record_start): power.c posts the
 * newest record as the save goes on, and the thread writes them in order.
 * A post replaces one not written yet - only the newest matters, and the
 * save never queues up writes behind a slow disk. Both parts write the
 * same file, one at a time (file_lock).
 */
#include "shell/power_record.h"
#include "shell/power.h"
#include "fs/logkeep.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "abi/syscall.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/string.h"

_Static_assert(SHUTDOWN_RECORD_PHASES == POWER_PHASE_COUNT, "the record's phases are power.h's");
_Static_assert(SHUTDOWN_RECORD_FLAG_URGENT == HWINFO_SHUTDOWN_URGENT &&
               SHUTDOWN_RECORD_FLAG_UNWRITTEN == HWINFO_SHUTDOWN_UNWRITTEN &&
               SHUTDOWN_RECORD_FLAG_IN_USE == HWINFO_SHUTDOWN_IN_USE,
               "the record's flags are the ABI's");
_Static_assert(SHUTDOWN_RECORD_TEXT == HWINFO_SHUTDOWN_TEXT &&
               SHUTDOWN_RECORD_UNWRITTEN <= HWINFO_SHUTDOWN_TEXT, "the texts fit");

static struct mutex file_lock = MUTEX_INIT(file_lock, "shutdown record");

/* ---- what the boot found ---------------------------------------------------------- */

static struct spinlock last_lock = SPINLOCK_INIT("shutdown record: last");
static uint32_t last_kind = HWINFO_LAST_SHUTDOWN_NOT_READ;      /* last_lock */
static struct shutdown_record last;                             /* last_lock */
static bool boot_done;                                          /* file_lock */

void power_record_last(struct hwinfo_shutdown *out)
{
    uint64_t flags = spin_lock_irqsave(&last_lock);
    out->last = last_kind;
    bool shown = last_kind == HWINFO_LAST_SHUTDOWN_STOPPED ||
                 last_kind == HWINFO_LAST_SHUTDOWN_SAVING ||
                 last_kind == HWINFO_LAST_SHUTDOWN_CUT || last_kind == HWINFO_LAST_SHUTDOWN_DONE;
    out->last_action = shown ? last.action : 0;
    out->last_phase = shown ? last.phase : 0;
    out->last_flags = shown ? last.flags : 0;
    out->last_busy = shown ? last.busy : 0;
    out->last_reserved = 0;
    out->last_uptime_ms = shown ? last.uptime_ms : 0;
    out->last_save_ms = shown ? last.save_ms : 0;
    strlcpy(out->last_asked_by, shown ? last.asked_by : "", sizeof out->last_asked_by);
    strlcpy(out->last_waiting_for, shown ? last.waiting_for : "", sizeof out->last_waiting_for);
    strlcpy(out->last_unwritten, shown ? last.unwritten : "", sizeof out->last_unwritten);
    spin_unlock_irqrestore(&last_lock, flags);
}

static void keep_last(uint32_t kind, const struct shutdown_record *r)
{
    uint64_t flags = spin_lock_irqsave(&last_lock);
    last_kind = kind;
    if (r != NULL)
        last = *r;
    else
        memset(&last, 0, sizeof last);
    spin_unlock_irqrestore(&last_lock, flags);
}

void power_record_test_reset(void)
{
    mutex_lock(&file_lock);
    boot_done = false;
    mutex_unlock(&file_lock);
    keep_last(HWINFO_LAST_SHUTDOWN_NOT_READ, NULL);
}

static const char *what_word(uint32_t action)
{
    return action == POWER_RESTART ? "restart" : "switch-off";
}

/* The boot log's line for the record found. */
static void say_last(uint32_t kind, const struct shutdown_record *r, const char *why)
{
    switch (kind) {
    case HWINFO_LAST_SHUTDOWN_NONE:
        klog_info("Last shutdown: no record on the system disk (the first start that keeps "
                  "one)");
        return;
    case HWINFO_LAST_SHUTDOWN_DAMAGED:
        klog_warn("Last shutdown: its record could not be read (%s); how it ended is not known",
                  why);
        return;
    case HWINFO_LAST_SHUTDOWN_STOPPED:
        klog_warn("Last start: it ended without a shutdown after %lu s (the power went, a crash, "
                  "a reset or the power button held); volumes may need a check",
                  (unsigned long)(r->uptime_ms / 1000));
        return;
    case HWINFO_LAST_SHUTDOWN_SAVING:
        klog_warn("Last shutdown: the %s asked for by %s did not finish - the computer stopped "
                  "while %s%s%s, %lu s into the save (the power went, a reset, or its deadline); "
                  "not everything may have been written", what_word(r->action), r->asked_by,
                  power_phase_name((enum power_phase)r->phase), r->waiting_for[0] ? ": " : "",
                  r->waiting_for, (unsigned long)(r->save_ms / 1000));
        return;
    case HWINFO_LAST_SHUTDOWN_CUT:
        klog_warn("Last shutdown: the %s asked for by %s was cut by its deadline after %lu s, "
                  "stuck %s%s%s; not everything may have been written", what_word(r->action),
                  r->asked_by, (unsigned long)(r->save_ms / 1000),
                  power_phase_name((enum power_phase)r->phase), r->waiting_for[0] ? ": " : "",
                  r->waiting_for);
        return;
    case HWINFO_LAST_SHUTDOWN_DONE:
        if (r->flags & SHUTDOWN_RECORD_FLAG_UNWRITTEN)
            klog_warn("Last shutdown: the %s asked for by %s finished, but not everything could "
                      "be written (%s refused writes)%s", what_word(r->action), r->asked_by,
                      r->unwritten[0] ? r->unwritten : "a disk",
                      (r->flags & SHUTDOWN_RECORD_FLAG_URGENT) ? "; it was urgent" : "");
        else
            klog_info("Last shutdown: clean - the %s%s asked for by %s, everything written in "
                      "%lu ms%s", (r->flags & SHUTDOWN_RECORD_FLAG_URGENT) ? "urgent " : "",
                      what_word(r->action), r->asked_by, (unsigned long)r->save_ms,
                      (r->flags & SHUTDOWN_RECORD_FLAG_IN_USE)
                          ? " (a volume stayed in use; its data was written)" : "");
        return;
    default:
        return;
    }
}

/* Write `r` into folder/shutdown.rec, safely. 0 or the error. */
static int write_at(const char *folder, const struct shutdown_record *r)
{
    char path[FILE_PATH_MAX];
    int n = ksnprintf(path, sizeof path, "%s/" SHUTDOWN_RECORD_NAME, folder);
    if (n <= 0 || (size_t)n >= sizeof path)
        return -ENAMETOOLONG;
    uint8_t bytes[SHUTDOWN_RECORD_SIZE];
    shutdown_record_encode(r, bytes);
    /* Kovalen/Logs is root's: the kernel's own bookkeeping (a power
     * thread may have been started by a program's request). */
    struct cred saved = cred_begin_system_work();
    mutex_lock(&file_lock);
    int err = vfs_save_atomic(path, bytes, sizeof bytes, 0600);
    mutex_unlock(&file_lock);
    cred_end_system_work(saved);
    return err;
}

void power_record_boot_at(const char *folder)
{
    char path[FILE_PATH_MAX];
    int n = ksnprintf(path, sizeof path, "%s/" SHUTDOWN_RECORD_NAME, folder);
    if (n <= 0 || (size_t)n >= sizeof path)
        return;
    struct cred saved = cred_begin_system_work();
    void *data = NULL;
    size_t size = 0;
    mutex_lock(&file_lock);
    /* One byte more than a record: a bigger file is refused by its size. */
    int err = vfs_read_whole(path, SHUTDOWN_RECORD_SIZE + 1, &data, &size);
    mutex_unlock(&file_lock);
    cred_end_system_work(saved);

    struct shutdown_record r;
    memset(&r, 0, sizeof r);
    uint32_t kind = HWINFO_LAST_SHUTDOWN_DAMAGED;
    char why[64] = "";
    if (err == -ENOENT) {
        kind = HWINFO_LAST_SHUTDOWN_NONE;
    } else if (err < 0) {
        ksnprintf(why, sizeof why, "%s", err == -EFBIG ? "too big" : error_name(err));
    } else {
        enum shutdown_record_parse p = shutdown_record_parse(data, size, &r);
        if (p != SHUTDOWN_RECORD_PARSED)
            strlcpy(why, shutdown_record_parse_name(p), sizeof why);
        else
            kind = r.state == SHUTDOWN_RECORD_RUNNING ? HWINFO_LAST_SHUTDOWN_STOPPED
                 : r.state == SHUTDOWN_RECORD_SAVING  ? HWINFO_LAST_SHUTDOWN_SAVING
                 : r.state == SHUTDOWN_RECORD_CUT     ? HWINFO_LAST_SHUTDOWN_CUT
                                                      : HWINFO_LAST_SHUTDOWN_DONE;
    }
    kfree(data);
    keep_last(kind, kind == HWINFO_LAST_SHUTDOWN_NONE || kind == HWINFO_LAST_SHUTDOWN_DAMAGED
                        ? NULL : &r);
    say_last(kind, &r, why);

    /* This start is running: what the next one finds if no shutdown
     * comes. A volume that won't take it (read-only, full) keeps no
     * record - said once; the next start then reads the old one, which
     * this line in this start's log explains. */
    struct shutdown_record running;
    memset(&running, 0, sizeof running);
    running.state = SHUTDOWN_RECORD_RUNNING;
    running.uptime_ms = timer_uptime_ms();
    err = write_at(folder, &running);
    if (err < 0)
        klog_warn("Power: can't keep the shutdown record on the system disk (%s: %s)", path,
                  error_name(err));
}

void power_record_boot(const char *mount)
{
    mutex_lock(&file_lock);
    bool first = !boot_done;
    boot_done = true;
    mutex_unlock(&file_lock);
    if (!first)
        return;
    char folder[FILE_PATH_MAX];
    int n = ksnprintf(folder, sizeof folder, "%s/" LOGKEEP_FOLDER, mount);
    if (n > 0 && (size_t)n < sizeof folder)
        power_record_boot_at(folder);
}

/* ---- the save's writer ------------------------------------------------------------ */

static struct spinlock post_lock = SPINLOCK_INIT("shutdown record: posts");
static struct wait_queue post_changed = WAIT_QUEUE_INIT(post_changed, "shutdown record");
/* All under post_lock. */
static struct shutdown_record posted;
static uint64_t posted_gen, written_gen;
static bool     final_posted, writer_running, use_folder;
static char     writer_folder[FILE_PATH_MAX];
static int      last_error;

/* Where to write now: the given folder, or the kept log's. */
static bool folder_now(char *out, size_t size)
{
    uint64_t flags = spin_lock_irqsave(&post_lock);
    bool given = use_folder;
    if (given)
        strlcpy(out, writer_folder, size);
    spin_unlock_irqrestore(&post_lock, flags);
    if (given)
        return true;
    char mount[FILE_PATH_MAX];
    if (!logkeep_mount_path(mount, sizeof mount))
        return false;
    int n = ksnprintf(out, size, "%s/" LOGKEEP_FOLDER, mount);
    return n > 0 && (size_t)n < size;
}

static int writer_main(void *argument)
{
    (void)argument;
    uint64_t flags = spin_lock_irqsave(&post_lock);
    for (;;) {
        if (posted_gen == written_gen) {
            if (final_posted)
                break;                  /* the last one is written */
            wait_queue_wait_idle(&post_changed, &post_lock, WAIT_FOREVER);
            continue;
        }
        struct shutdown_record r = posted;
        uint64_t gen = posted_gen;
        spin_unlock_irqrestore(&post_lock, flags);
        char folder[FILE_PATH_MAX];
        int err = folder_now(folder, sizeof folder) ? write_at(folder, &r) : -ENOENT;
        if (err < 0 && err != -ENOENT)
            klog_warn("Power: the shutdown record could not be written (%s)", error_name(err));
        flags = spin_lock_irqsave(&post_lock);
        last_error = err;
        written_gen = gen;
        wait_queue_wake_all(&post_changed);
    }
    writer_running = false;
    wait_queue_wake_all(&post_changed);
    spin_unlock_irqrestore(&post_lock, flags);
    return 0;
}

bool power_record_start(const char *folder)
{
    uint64_t flags = spin_lock_irqsave(&post_lock);
    bool busy = writer_running;
    if (!busy) {
        writer_running = true;
        posted_gen = written_gen = 0;
        final_posted = false;
        last_error = 0;
        use_folder = folder != NULL;
        strlcpy(writer_folder, folder != NULL ? folder : "", sizeof writer_folder);
    }
    spin_unlock_irqrestore(&post_lock, flags);
    if (busy)
        return true;                    /* (one save per start: the tests' reset waits) */
    struct thread *t = thread_create("shutdown record", writer_main, NULL);
    if (t == NULL) {
        flags = spin_lock_irqsave(&post_lock);
        writer_running = false;
        final_posted = true;            /* posts are dropped */
        spin_unlock_irqrestore(&post_lock, flags);
        klog_warn("Power: no memory for the shutdown record's thread; no record of this "
                  "shutdown is kept");
        return false;
    }
    thread_detach(t);
    return true;
}

void power_record_post(const struct shutdown_record *r, bool final)
{
    uint64_t flags = spin_lock_irqsave(&post_lock);
    if (writer_running && !final_posted) {
        posted = *r;
        posted_gen++;
        final_posted = final;
        wait_queue_wake_all(&post_changed);
    }
    spin_unlock_irqrestore(&post_lock, flags);
}

bool power_record_wait(uint32_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    uint64_t flags = spin_lock_irqsave(&post_lock);
    while (writer_running && written_gen != posted_gen && timer_ticks() < deadline)
        wait_queue_wait_idle(&post_changed, &post_lock, deadline);
    bool done = !writer_running || written_gen == posted_gen;
    spin_unlock_irqrestore(&post_lock, flags);
    return done;
}

bool power_record_idle(void)
{
    uint64_t flags = spin_lock_irqsave(&post_lock);
    bool idle = !writer_running;
    spin_unlock_irqrestore(&post_lock, flags);
    return idle;
}

int power_record_last_error(void)
{
    uint64_t flags = spin_lock_irqsave(&post_lock);
    int err = last_error;
    spin_unlock_irqrestore(&post_lock, flags);
    return err;
}
