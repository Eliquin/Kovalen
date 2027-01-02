/*
 * service.c - the protected security service (S4), and SYS_SECURITY.
 * See security.h; PLAN.md's S4 row says what "protected" promises.
 *
 * THE PARTS
 *   supervision   process 1 (initk) starts /bin/securityk (as root,
 *                 SPAWN_PROTECTED) and starts it again when it ends, by
 *                 res/services/securityk.conf - or gives up, loudly. The
 *                 kernel hears of each start and end (security_service_
 *                 started/_ended, from process.c).
 *   the log writer a kernel thread: while the service is not running, it
 *                 does the service's one job that needs a thread, writing
 *                 the log, itself.
 *   the slot      one request at a time from the kernel to the service
 *                 (a whole store file to write); the kernel waits for the
 *                 answer at most REQUEST_TIMEOUT_MS. A service that does
 *                 not answer is stopped (and restarted by initk) BEFORE
 *                 the kernel writes the file itself, so a late answer can
 *                 never put an older file back over a newer one.
 *   the log       events not yet in security.log are offered to the
 *                 service as an APPEND request whenever it asks for work.
 *
 * WHAT MOVED OUT OF THE KERNEL, AND WHAT DID NOT (honestly)
 * The service is now the only writer of the store while it runs; the
 * kernel's own guard (store.c) makes sure nobody else is. Checking
 * passwords, the wait after wrong ones and every account change are not
 * here nor in the kernel: they are accountk's (K51, done, Foundation 2
 * item 3; user/programs/accountk, docs/SERVICES.md) - the kernel asks it and
 * keeps only the directory and credentials, and without accountk nothing
 * is checked (-EHOSTDOWN; only a development build's rescue console
 * differs). (This comment still said they stayed in the kernel until the
 * outside review of src/security, 1 January 2027, found it stale.)
 *
 * PROTECTION
 * security_protect() marks the service's process when process.c creates
 * it, before its first instruction. From then on process_end() (a task
 * manager, `kill` as root) refuses it, whoever asks. There are no system
 * calls that read or write another process's memory or take its handles;
 * suspending and priorities (SYS_SCHED, K4) must ask
 * security_process_protected() - see PLAN.md. The kernel itself may still
 * stop it (shutdown; an unresponsive service), never a program.
 */
#include <stddef.h>
#include "security/security.h"
#include "session/session.h"
#include "security/apps.h"
#include "security/agents.h"
#include "proc/syscall_audio.h"         /* audio_may_change_volume: the person at the computer */
#include "lib/random.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/accounts.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"    /* boot_weakening_option */
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "abi/exceptions.h"

#define REQUEST_TIMEOUT_MS    5000
#define STOP_WAIT_MS          2000
#define LOG_RETRY_MS          5000
#define FALLBACK_POLL_MS      5000

static struct spinlock service_lock = SPINLOCK_INIT("security service");
/* The protected process (read without the lock too: atomics). */
static struct process *protected_process;
static int64_t         protected_pid;
static bool            running;             /* it is up and may be asked  */
static bool            gave_up;             /* not running: the kernel works */
static bool            stopped_by_us;       /* it did not answer          */
static uint32_t        starts;              /* under service_lock         */
static uint32_t        restarts;

/* The slot: one kernel request at a time (request_mutex), service_lock
 * for the fields. */
static struct mutex request_mutex = MUTEX_INIT(request_mutex, "security request");
static struct {
    bool     active, taken, completed;
    uint64_t id;
    uint32_t kind;
    char     path[FILE_PATH_MAX];
    uint8_t *data;
    size_t   size;
    int64_t  result;
} slot;
static uint64_t next_id = 1;

/* The log: an APPEND request in flight, and when to try again after one
 * failed (a full disk must not make the service spin). */
static bool     log_in_flight;
static uint64_t log_request_id;
static struct security_log_batch log_request_batch;
static char log_request_path[FILE_PATH_MAX];        /* its file (K439)        */
static uint64_t log_request_anchor;                 /* its anchor token (K439) */
static uint64_t log_retry_after;
static bool     logs_closing;           /* the shutdown: no more log lines */

static struct wait_queue work_queue = WAIT_QUEUE_INIT(work_queue, "security service work");
static struct wait_queue done_queue = WAIT_QUEUE_INIT(done_queue, "security service answers");

/* --------------------------------------------------------- protection -- */

int security_protect(struct process *p)
{
    /* Only a program from the boot image, by the one name. */
    if (!p->system_program || strcmp(p->path, "/bin/" SECURITY_SERVICE_PROGRAM) != 0)
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int err = __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) != NULL ? -EBUSY : 0;
    if (err == 0) {
        __atomic_store_n(&protected_pid, 0, __ATOMIC_RELEASE);   /* set at spawn's end */
        __atomic_store_n(&protected_process, p, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&service_lock, flags);
    return err;
}

void security_unprotect(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    if (__atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == p)
        __atomic_store_n(&protected_process, NULL, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&service_lock, flags);
}

bool security_process_protected(const struct process *p)
{
    /* securityk, and the account service (proc/accounts.h): the same
     * promises, so the same refusals everywhere. */
    return p != NULL && (__atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == p ||
                         p->account_service);
}

bool security_service_is_current(void)
{
    struct process *me = process_current();
    return me != NULL && __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == me;
}

bool security_service_running(int64_t *pid_out)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool up = running;
    if (pid_out != NULL)
        *pid_out = up ? protected_pid : 0;
    spin_unlock_irqrestore(&service_lock, flags);
    return up;
}

uint32_t security_service_restarts(void)
{
    return __atomic_load_n(&restarts, __ATOMIC_RELAXED);
}

bool security_service_failed(void)
{
    return __atomic_load_n(&gave_up, __ATOMIC_ACQUIRE);
}

void security_service_kick(void)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    wait_queue_wake_all(&work_queue);
    spin_unlock_irqrestore(&service_lock, flags);
}

/* ------------------------------------------------------------ requests -- */

int security_service_request(uint32_t kind, const char *path, const void *data, size_t size)
{
    if (size > SECURITY_REQUEST_DATA_MAX)
        return -EFBIG;
    /* The service itself never waits for itself. */
    if (security_service_is_current() || !security_service_running(NULL))
        return -ENOENT;
    uint8_t *copy = kmalloc(size > 0 ? size : 1);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, data, size);

    mutex_lock(&request_mutex);
    uint64_t deadline = timer_deadline_ms(REQUEST_TIMEOUT_MS);
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int64_t service_pid = protected_pid;
    int64_t result = -ENOENT;
    if (running) {
        slot.active = true;
        slot.taken = slot.completed = false;
        slot.id = next_id++;
        slot.kind = kind;
        strlcpy(slot.path, path, sizeof slot.path);
        slot.data = copy;
        slot.size = size;
        wait_queue_wake_all(&work_queue);
        while (!slot.completed && running && timer_ticks() < deadline)
            wait_queue_wait(&done_queue, &service_lock, deadline);
        result = slot.completed ? slot.result : running ? -ETIMEDOUT : -ENOENT;
        slot.active = false;
        slot.data = NULL;
    }
    bool stop = result == -ETIMEDOUT && running;
    if (stop)
        stopped_by_us = true;
    spin_unlock_irqrestore(&service_lock, flags);
    kfree(copy);

    if (stop) {
        /* It did not answer: stop it (initk starts it again), and
         * wait until it is really gone before the caller writes the file
         * itself - see the top. */
        klog_fail("Security: the security service did not answer in %d s; stopping it",
                  REQUEST_TIMEOUT_MS / 1000);
        security_event(SECURITY_EVENT_SERVICE, UID_ROOT, 0, SECURITY_SERVICE_PROGRAM,
                       "did not answer in %d s: stopped, to be started again",
                       REQUEST_TIMEOUT_MS / 1000);
        struct process *service = process_find(service_pid);   /* our own reference */
        if (service != NULL) {
            process_kill(service);
            process_put(service);
        }
        uint64_t until = timer_deadline_ms(STOP_WAIT_MS);
        flags = spin_lock_irqsave(&service_lock);
        while (running && timer_ticks() < until)
            wait_queue_wait(&done_queue, &service_lock, until);
        spin_unlock_irqrestore(&service_lock, flags);
    }
    mutex_unlock(&request_mutex);
    return (int)result;
}

/* Fill a log APPEND request in `out` (a kernel buffer), if events are
 * waiting and there is a store. True if it did. */
/* The most log bytes in one APPEND: as before K224 made the request's
 * data hold 64 KiB for the apps list - a log's lines are sealed and
 * written a piece at a time either way, and a smaller batch keeps each
 * request's copy small. */
#define LOG_BATCH_MAX 16384u
_Static_assert(LOG_BATCH_MAX <= SECURITY_REQUEST_DATA_MAX, "a log batch fits a request");

static bool make_log_request(struct security_request *out)
{
    char folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return false;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool busy = log_in_flight || logs_closing || timer_uptime_ms() < log_retry_after;
    spin_unlock_irqrestore(&service_lock, flags);
    if (busy || !security_store_logs_open())
        return false;
    /* The next lines of whichever log has some: the events, the
     * reports, an agent's records (security_logs_pending). */
    struct security_log_batch batch;
    size_t n = security_logs_pending((char *)out->data, LOG_BATCH_MAX, &batch);
    if (n == 0)
        return false;
    /* The file's path before anything is claimed: a store folder too
     * long for it (path_join: never a cut path, which would name another
     * file) leaves the lines waiting - nothing is lost - and tries again
     * after LOG_RETRY_MS, as after a failed write. */
    int err = path_join(out->path, sizeof out->path, "%s/%s", folder, batch.name);
    if (err < 0) {
        klog_fail("Security: the log %s in %s: %s; its lines wait", batch.name, folder,
                  error_name(err));
        flags = spin_lock_irqsave(&service_lock);
        log_retry_after = timer_uptime_ms() + LOG_RETRY_MS;
        spin_unlock_irqrestore(&service_lock, flags);
        return false;
    }
    /* K439: this boot's first write to it reads where its chain ends. */
    uint64_t anchor = security_store_log_anchor_before(out->path);
    flags = spin_lock_irqsave(&service_lock);
    out->id = next_id++;
    log_in_flight = true;
    log_request_id = out->id;
    log_request_batch = batch;
    strlcpy(log_request_path, out->path, sizeof log_request_path);
    log_request_anchor = anchor;
    spin_unlock_irqrestore(&service_lock, flags);
    /* K440: whether what follows the log's last link may be a cut write's. */
    out->kind = SECURITY_REQUEST_APPEND |
                (security_store_log_may_attest(batch.name) ? SECURITY_REQUEST_ATTEST : 0);
    out->size = (uint32_t)n;
    return true;
}

int64_t security_service_wait(struct security_request *user_out, uint64_t timeout_ms)
{
    if (!security_service_is_current())
        return -EPERM;
    if (!user_range_ok((uintptr_t)user_out, sizeof *user_out))
        return -EFAULT;
    struct security_request *req = kmalloc(sizeof *req);
    if (req == NULL)
        return -ENOMEM;
    uint64_t deadline = timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER
                                                       : timer_deadline_ms(timeout_ms);
    int64_t result = 0;
    for (;;) {
        /* Only the fields before the data are cleared, and only the
         * request's `size` bytes of data are filled and copied out
         * (K224: the data holds 64 KiB, most requests a few hundred
         * bytes); nothing else of the buffer leaves the kernel. */
        memset(req, 0, offsetof(struct security_request, data));
        uint64_t flags = spin_lock_irqsave(&service_lock);
        if (slot.active && !slot.taken) {
            slot.taken = true;
            req->id = slot.id;
            req->kind = slot.kind;
            req->size = (uint32_t)slot.size;
            strlcpy(req->path, slot.path, sizeof req->path);
            memcpy(req->data, slot.data, slot.size);
            spin_unlock_irqrestore(&service_lock, flags);
            result = 1;
            break;
        }
        spin_unlock_irqrestore(&service_lock, flags);
        if (make_log_request(req)) {
            result = 1;
            break;
        }
        flags = spin_lock_irqsave(&service_lock);
        int waited = 0;
        if (!(slot.active && !slot.taken)) {
            if (deadline != WAIT_FOREVER && timer_ticks() >= deadline)
                waited = -ETIMEDOUT;
            else
                waited = wait_queue_wait_interruptible(&work_queue, &service_lock,
                                                       deadline == WAIT_FOREVER
                                                           ? timer_deadline_ms(LOG_RETRY_MS)
                                                           : deadline);
        }
        spin_unlock_irqrestore(&service_lock, flags);
        if (waited == -EINTR) {
            result = -EINTR;
            break;
        }
        if (waited == -ETIMEDOUT && deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = 0;
            break;
        }
    }
    if (result == 1 &&
        copy_to_user(user_out, req, offsetof(struct security_request, data) + req->size) < 0) {
        /* (user_range_ok passed, so only an unmapped page gets here.) The
         * request goes back to wait for the next ask. */
        uint64_t flags = spin_lock_irqsave(&service_lock);
        char ended[FILE_PATH_MAX] = "";
        uint64_t anchor = 0;
        if (slot.active && slot.id == req->id)
            slot.taken = false;
        if (log_in_flight && log_request_id == req->id) {
            log_in_flight = false;
            strlcpy(ended, log_request_path, sizeof ended);
            anchor = log_request_anchor;
        }
        spin_unlock_irqrestore(&service_lock, flags);
        if (ended[0] != '\0')
            security_store_log_anchor_after(ended, anchor);  /* never written (K439) */
        result = -EFAULT;
    }
    kfree(req);
    return result;
}

bool security_service_result_valid(int64_t result)
{
    /* 0, or an error number as the kernel's are (-1..-4095): what the
     * waiting caller passes on as its own answer (security_service_request
     * returns it as an int, and its callers test `< 0`, compare with
     * -ENOENT...). A value outside - a huge negative cut to an int could
     * read as success - is the service misbehaving: refused (K889). */
    return result <= 0 && result >= -SECURITY_SERVICE_ERRNO_MAX;
}

int64_t security_service_done(uint64_t id, int64_t result)
{
    if (!security_service_is_current())
        return -EPERM;
    if (!security_service_result_valid(result))
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int64_t err = -EINVAL;
    struct security_log_batch written = { 0 };
    char log_name[sizeof log_request_batch.name] = "";
    char log_path[FILE_PATH_MAX] = "";
    uint64_t anchor = 0;
    if (slot.active && slot.taken && !slot.completed && slot.id == id) {
        slot.result = result;
        slot.completed = true;
        wait_queue_wake_all(&done_queue);
        err = 0;
    } else if (log_in_flight && log_request_id == id) {
        log_in_flight = false;
        strlcpy(log_name, log_request_batch.name, sizeof log_name);
        strlcpy(log_path, log_request_path, sizeof log_path);
        anchor = log_request_anchor;
        if (result == 0)
            written = log_request_batch;
        else
            log_retry_after = timer_uptime_ms() + LOG_RETRY_MS;
        wait_queue_wake_all(&done_queue);       /* the shutdown may wait for it */
        err = 0;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (log_name[0] != '\0') {
        security_store_log_written(log_name, (int)result);   /* K440 */
        security_store_log_anchor_after(log_path, anchor);   /* K439 */
    }
    if (written.source != 0)
        security_logs_written(&written);
    return err;
}

/* ------------------------------------------------- start and end -- */

/*
 * The service is supervised by process 1 (initk, res/services/
 * securityk.conf): it starts /bin/securityk with SPAWN_PROTECTED and
 * starts it again when it ends. The kernel only hears of each start and
 * each end, from process.c, and keeps the state the requests need.
 */
void security_service_started(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool ours = __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == p;
    bool again = false;
    if (ours) {
        again = starts++ > 0;
        protected_pid = process_pid(p);
        running = true;
        stopped_by_us = false;
        __atomic_store_n(&gave_up, false, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (!ours)
        return;
    if (again)
        __atomic_add_fetch(&restarts, 1, __ATOMIC_RELAXED);
    security_event(SECURITY_EVENT_SERVICE, UID_ROOT, process_pid(p), SECURITY_SERVICE_PROGRAM,
                   "%s (process %ld), protected", again ? "started again" : "started",
                   process_pid(p));
    security_service_kick();
}

void security_service_ended(struct process *p, int code)
{
    char died_writing[FILE_PATH_MAX] = "";
    uint64_t died_anchor = 0;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool ours = __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == p;
    bool stopped = stopped_by_us;
    if (ours) {
        running = false;
        /* K440: it may have died halfway through a line: the log's next
         * writer (the kernel's, woken below) attests what it left. */
        if (log_in_flight) {
            security_store_log_written(log_request_batch.name, -EPIPE);
            strlcpy(died_writing, log_request_path, sizeof died_writing);
            died_anchor = log_request_anchor;
        }
        log_in_flight = false;
        protected_pid = 0;
        stopped_by_us = false;
        __atomic_store_n(&protected_process, NULL, __ATOMIC_RELEASE);
        /* Until it is back, the kernel does its work (the log writer). */
        __atomic_store_n(&gave_up, true, __ATOMIC_RELEASE);
        wait_queue_wake_all(&done_queue);       /* a waiting request: no answer */
        wait_queue_wake_all(&work_queue);       /* the log writer takes over */
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (!ours)
        return;
    /* What it left (K439). The log writer, woken above, may get there
     * first: its write's before then ends this one (store.c, EACH WRITE
     * IS BEGUN AND ENDED), and this does nothing. */
    if (died_writing[0] != '\0')
        security_store_log_anchor_after(died_writing, died_anchor);
    char reason[64];
    if (EXIT_IS_CRASH(code))
        ksnprintf(reason, sizeof reason, "crashed: %s", exception_name_of(EXIT_CRASH_VECTOR(code)));
    else if (code == EXIT_KILLED && stopped)
        ksnprintf(reason, sizeof reason, "was stopped (it did not answer)");
    else if (code == EXIT_KILLED)
        ksnprintf(reason, sizeof reason, "was stopped");
    else
        ksnprintf(reason, sizeof reason, "ended with exit code %d", code);
    security_event(SECURITY_EVENT_SERVICE, UID_ROOT, process_pid(p), SECURITY_SERVICE_PROGRAM,
                   "%s", reason);
}

/* ---------------------------------------------------------- log writer -- */

/* While the service is not running (not started yet, being restarted,
 * given up by initk, or off for this boot), the kernel writes the log
 * itself, from this thread: events are recorded where file work is
 * impossible - inside the file system's own lock, for one. */
__attribute__((noreturn)) static int log_writer(void *argument)
{
    (void)argument;
    cred_set_current(CRED_ROOT);
    char *text = NULL;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&service_lock);
        wait_queue_wait(&work_queue, &service_lock, timer_deadline_ms(FALLBACK_POLL_MS));
        bool up = running;
        spin_unlock_irqrestore(&service_lock, flags);
        if (up)
            continue;                   /* the service appends them */
        if (text == NULL && (text = kmalloc(SECURITY_REQUEST_DATA_MAX)) == NULL)
            continue;
        char folder[FILE_PATH_MAX];
        if (!security_store_path(folder) || !security_store_logs_open())
            continue;
        /* Every log with lines waiting, one batch at a time. */
        struct security_log_batch batch;
        size_t n;
        while ((n = security_logs_pending(text, SECURITY_REQUEST_DATA_MAX, &batch)) > 0 &&
               security_store_write_kernel(SECURITY_REQUEST_APPEND, batch.name, text, n) == 0)
            security_logs_written(&batch);
    }
}

/* How long the shutdown waits for a log write the service is doing. */
#define CLOSE_WAIT_MS 2000

void security_logs_close(void)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    logs_closing = true;
    uint64_t until = timer_deadline_ms(CLOSE_WAIT_MS);
    while (log_in_flight && running && timer_ticks() < until)
        wait_queue_wait(&done_queue, &service_lock, until);
    bool busy = log_in_flight && running;
    spin_unlock_irqrestore(&service_lock, flags);
    security_store_close_logs(busy);
}

void security_service_init(void)
{
    static bool done;
    if (__atomic_exchange_n(&done, true, __ATOMIC_ACQ_REL))
        return;
    /* Not started until initk starts it: the kernel writes meanwhile. */
    __atomic_store_n(&gave_up, true, __ATOMIC_RELEASE);
    /* Never on a release kernel (boot_weakening_option): there initk is
     * not shown these options either (boot_options_in_effect). */
    if (boot_weakening_option("securityk=off") || boot_weakening_option("securityd=off") ||
        boot_weakening_option("service.securityk=off"))
        security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "boot",
                       "the security service is off for this boot");
    struct thread *t = thread_create("security-log", log_writer, NULL);
    if (t == NULL) {
        klog_fail("Security: can't start the log writer: out of memory. Events are written "
                  "while the security service runs.");
        return;
    }
    thread_detach(t);
}

/* ---------------------------------------------------------------- tests -- */

void security_service_test_restore(bool failed, uint32_t restart_count)
{
    __atomic_store_n(&gave_up, failed, __ATOMIC_RELEASE);
    __atomic_store_n(&restarts, restart_count, __ATOMIC_RELAXED);
}

/* --------------------------------------------------------- SYS_SECURITY -- */

static struct cred caller_cred(void)
{
    struct process *me = process_current();
    return me != NULL ? process_cred(me) : cred_current();
}

/* A path argument: absolute, from the caller's working directory. */
static int user_path(uint64_t address, char *out)
{
    char raw[FILE_PATH_MAX];
    long n = copy_string_from_user(raw, (const char *)address, sizeof raw);
    if (n < 0)
        return n == -ENAMETOOLONG ? -EINVAL : (int)n;
    if (raw[0] == '\0')
        return -EINVAL;
    struct process *me = process_current();
    return vfs_join(me != NULL ? me->cwd : "/", raw, out) < 0 ? -EINVAL : 0;
}

static int64_t status(uint64_t out)
{
    struct security_status s;
    memset(&s, 0, sizeof s);
    int64_t pid;
    if (security_service_running(&pid))
        s.flags |= SECURITY_STATUS_SERVICE_RUNNING;
    if (security_service_failed())
        s.flags |= SECURITY_STATUS_SERVICE_FAILED;
    if (exec_policy_open())
        s.flags |= SECURITY_STATUS_EXEC_OPEN;
    if (security_store_path(s.store))
        s.flags |= SECURITY_STATUS_STORE;
    /* That root still has the built-in password is the way to root: told
     * only to those who must act on it (K889; session.h). */
    struct process *me = process_current();
    struct cred caller = me != NULL ? process_cred(me) : cred_current();
    if (session_may_know_root_default(&caller, me != NULL ? process_pid(me) : 0) &&
        account_root_password_is_default())
        s.flags |= SECURITY_STATUS_DEFAULT_ROOT;
    s.service_pid = pid;
    s.places = (uint32_t)exec_policy_places(NULL, 0);
    s.service_restarts = security_service_restarts();
    s.exec_refused = exec_policy_refused();
    s.last_event = security_events_last();
    return copy_to_user((void *)out, &s, sizeof s) < 0 ? -EFAULT : 0;
}

/* SECURITY_APP_BEGIN .. _REMOVE, the caller root. */
static int64_t app_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c)
{
    char name[APPS_NAME_MAX + 2];
    char path[FILE_PATH_MAX], program[APPS_PROGRAM_MAX + 2];
    long n;
    int err;
    if (op == SECURITY_APP_ABORT) {
        if ((err = user_path(a, path)) < 0)
            return err;
        return apps_abort(path);
    }
    n = copy_string_from_user(name, (const char *)a, sizeof name);
    if (n < 0)
        return n == -ENAMETOOLONG ? -EINVAL : n;
    switch (op) {
    case SECURITY_APP_BEGIN:
        err = apps_begin(name, path);
        if (err == 0 && copy_to_user((void *)b, path, strlen(path) + 1) < 0)
            err = -EFAULT;
        return err;
    case SECURITY_APP_COMMIT:
        if ((err = user_path(b, path)) < 0)
            return err;
        n = copy_string_from_user(program, (const char *)c, sizeof program);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
        return apps_commit(name, path, program);
    default:
        return apps_remove(name);
    }
}

int64_t security_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    struct cred me = caller_cred();
    char path[FILE_PATH_MAX];
    int err;
    switch (op) {
    case SECURITY_STATUS:
        return status(a);
    case SECURITY_PLACES: {
        size_t max = b > SECURITY_PLACES_MAX ? SECURITY_PLACES_MAX : (size_t)b;
        /* Check the whole buffer the caller promised, even when there are
           fewer places to copy (often none): a bad pointer must fail the
           same way every time, not only once root has allowed a place. */
        if (max > 0 && !user_range_ok(a, max * sizeof(struct security_place)))
            return -EFAULT;
        struct security_place *list = kmalloc(sizeof *list * SECURITY_PLACES_MAX);
        if (list == NULL)
            return -ENOMEM;
        size_t total = exec_policy_places(list, SECURITY_PLACES_MAX);
        size_t n = total < max ? total : max;
        err = n > 0 && copy_to_user((void *)a, list, n * sizeof *list) < 0 ? -EFAULT : 0;
        kfree(list);
        return err < 0 ? err : (int64_t)total;
    }
    case SECURITY_ALLOW:
    case SECURITY_DISALLOW:
        if (!cred_is_root(&me))
            return -EPERM;
        if ((err = user_path(a, path)) < 0)
            return err;
        if (op == SECURITY_ALLOW)
            return b > UINT32_MAX ? -EINVAL     /* not cut to 32 bits (audit 6) */
                                  : exec_policy_allow(path, (uint32_t)b);
        return exec_policy_disallow(path);
    case SECURITY_CHECK_EXEC:
        if ((err = user_path(a, path)) < 0)
            return err;
        if ((err = security_check_budget(me.uid, SECURITY_BUDGET_CHECK_EXEC)) < 0)
            return err;                 /* (check_budget.c, G8) */
        return exec_policy_check(path);
    case SECURITY_EVENTS: {
        if (!cred_is_root(&me))
            return -EPERM;
        size_t max = b > 128 ? 128 : (size_t)b;
        if (max == 0)
            return 0;
        if (!user_range_ok(a, max * sizeof(struct security_event)))
            return -EFAULT;
        struct security_event *list = kmalloc(sizeof *list * max);
        if (list == NULL)
            return -ENOMEM;
        size_t n = security_events_copy(list, max, c);
        err = n > 0 && copy_to_user((void *)a, list, n * sizeof *list) < 0 ? -EFAULT : 0;
        kfree(list);
        return err < 0 ? err : (int64_t)n;
    }
    case SECURITY_REPORT: {
        char text[SECURITY_REPORT_MAX];
        long n = copy_string_from_user(text, (const char *)a, sizeof text);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
        if (n == 0)
            return -EINVAL;
        struct process *p = process_current();
        const char *program = p != NULL ? p->name : thread_current_name();
        /* An agent's report says so (the account alone would make it
         * the person's words). */
        char agent_name[AGENT_NAME_MAX], who[sizeof ((struct security_event *)0)->subject];
        if (me.agent != 0 && agent_name_of(me.agent, agent_name)) {
            ksnprintf(who, sizeof who, "agent %s", agent_name);
            program = who;
        }
        return security_events_report(me.uid, p != NULL ? process_pid(p) : 0, program, text);
    }
    case SECURITY_APP_BEGIN:
    case SECURITY_APP_COMMIT:
    case SECURITY_APP_ABORT:
    case SECURITY_APP_REMOVE:
        if (!cred_is_root(&me))
            return -EPERM;
        return app_syscall(op, a, b, c);
    case SECURITY_APP_LIST: {
        size_t max = b > APPS_MAX ? APPS_MAX : (size_t)b;
        if (max > 0 && !user_range_ok(a, max * sizeof(struct security_app)))
            return -EFAULT;
        struct security_app *list = kmalloc(sizeof *list * APPS_MAX);
        if (list == NULL)
            return -ENOMEM;
        long total = apps_list(list, max);
        size_t n = total > 0 ? ((size_t)total < max ? (size_t)total : max) : 0;
        err = n > 0 && copy_to_user((void *)a, list, n * sizeof *list) < 0 ? -EFAULT : 0;
        kfree(list);
        return err < 0 ? err : total;
    }
    case SECURITY_APP_CHECK: {
        /* Anyone: what it reads (names, sizes, hashes of root's
         * read-only files) anyone may read, and starting the app would
         * hash as much. */
        char name[APPS_NAME_MAX + 2];
        long n = copy_string_from_user(name, (const char *)a, sizeof name);
        if (n < 0)
            return n == -ENAMETOOLONG ? -EINVAL : n;
        size_t size = c > SECURITY_APP_CHECK_MAX ? SECURITY_APP_CHECK_MAX : (size_t)c;
        if (size > 0 && !user_range_ok(b, size))
            return -EFAULT;
        if ((err = security_check_budget(me.uid, SECURITY_BUDGET_APP_CHECK)) < 0)
            return err;                 /* (check_budget.c, G8) */
        char *text = kmalloc(size > 0 ? size : 1);
        if (text == NULL)
            return -ENOMEM;
        long lines = apps_check_files(name, text, size);
        if (lines >= 0 && size > 0 && copy_to_user((void *)b, text, strlen(text) + 1) < 0)
            lines = -EFAULT;
        kfree(text);
        return lines;
    }
    case SECURITY_SERVICE_WAIT:
        return security_service_wait((struct security_request *)a, b);
    case SECURITY_SERVICE_DONE:
        return security_service_done(a, (int64_t)b);
    case SECURITY_LOG_ANCHORS: {
        /* Root's (`security verify`): links of the store's logs, which
         * only root may read anyway. */
        if (!cred_is_root(&me) || me.agent != 0)
            return -EPERM;
        if (c != 0 || d != 0)
            return -EINVAL;
        size_t max = b > SECURITY_ANCHORS_MAX ? SECURITY_ANCHORS_MAX : (size_t)b;
        if (max == 0)
            return 0;
        if (!user_range_ok(a, max * sizeof(struct security_log_anchor)))
            return -EFAULT;
        struct security_log_anchor *list = kmalloc(sizeof *list * max);
        if (list == NULL)
            return -ENOMEM;
        size_t n = security_store_log_anchors(list, max);
        err = n > 0 && copy_to_user((void *)a, list, n * sizeof *list) < 0 ? -EFAULT : 0;
        kfree(list);
        return err < 0 ? err : (int64_t)n;
    }
    case SECURITY_RANDOM_FOLD:
        /* The person's own act (abi/security.h): never an agent's (its
         * lot refuses it before this), never another account's. */
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        if (me.agent != 0 || !audio_may_change_volume(&me))
            return -EPERM;
        return random_fold_now();
    case ACCOUNT_SVC_FIRST ... ACCOUNT_SVC_LAST:
        return accounts_service_syscall(op, a, b, c);
    case AGENT_FIRST ... AGENT_LAST:
        return agent_syscall(op, a, b, c, d);   /* security/agents.c */
    default:
        return -EINVAL;
    }
}
