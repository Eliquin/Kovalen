/*
 * service.c - the protected security service (S4), and SYS_SECURITY.
 * See security.h; PLAN.md's S4 row says what "protected" promises.
 *
 * THE PARTS
 *   the keeper    a kernel thread: starts /bin/securityk (as root,
 *                 protected), waits for it, and starts it again when it
 *                 ends - unless it ended three times within a minute (then
 *                 it gives up, loudly, and does the service's one job
 *                 that needs a thread, writing the log, itself), or the
 *                 kernel itself stopped it (shutdown).
 *   the slot      one request at a time from the kernel to the service
 *                 (a whole store file to write); the kernel waits for the
 *                 answer at most REQUEST_TIMEOUT_MS. A service that does
 *                 not answer is stopped (and restarted by the keeper) BEFORE
 *                 the kernel writes the file itself, so a late answer can
 *                 never put an older file back over a newer one.
 *   the log       events not yet in security.log are offered to the
 *                 service as an APPEND request whenever it asks for work.
 *
 * WHAT MOVED OUT OF THE KERNEL, AND WHAT DID NOT (honestly)
 * The service is now the only writer of the store while it runs; the
 * kernel's own guard (store.c) makes sure nobody else is. Checking
 * passwords, the wait after wrong ones, and SYS_LOGIN stay in the kernel:
 * if the service is broken, the owner must still be able to log in, and
 * the kernel's check is what fails safe. Moving the checks themselves
 * into the service (the kernel asking it, with the kernel's check only as
 * the fallback) is debt K51.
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
#include "security/security.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/accounts.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "abi/exceptions.h"

#define REQUEST_TIMEOUT_MS    5000
#define STOP_WAIT_MS          2000
#define RESTART_DELAY_MS      500
#define CRASH_WINDOW_MS       60000
#define LOG_RETRY_MS          5000
#define FALLBACK_POLL_MS      5000

static struct spinlock service_lock = SPINLOCK_INIT("security service");
/* The protected process (read without the lock too: atomics). */
static struct process *protected_process;
static int64_t         protected_pid;
static bool            running;             /* it is up and may be asked  */
static bool            gave_up;
static bool            stopped_by_us;       /* we stopped it: restart it  */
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
static uint64_t log_request_last;
static uint64_t log_retry_after;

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
    return p != NULL && __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == p;
}

bool security_service_is_current(void)
{
    struct process *me = process_current();
    return me != NULL && security_process_protected(me);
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
        /* It did not answer: stop it (the keeper starts it again), and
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
static bool make_log_request(struct security_request *out)
{
    char folder[FILE_PATH_MAX];
    if (!security_store_path(folder))
        return false;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool busy = log_in_flight || timer_uptime_ms() < log_retry_after;
    spin_unlock_irqrestore(&service_lock, flags);
    if (busy)
        return false;
    uint64_t last;
    size_t n = security_events_pending_text((char *)out->data, sizeof out->data, &last);
    if (n == 0)
        return false;
    flags = spin_lock_irqsave(&service_lock);
    out->id = next_id++;
    log_in_flight = true;
    log_request_id = out->id;
    log_request_last = last;
    spin_unlock_irqrestore(&service_lock, flags);
    out->kind = SECURITY_REQUEST_APPEND;
    out->size = (uint32_t)n;
    ksnprintf(out->path, sizeof out->path, "%s/%s", folder, SECURITY_LOG_FILE);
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
        memset(req, 0, sizeof *req);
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
    if (result == 1 && copy_to_user(user_out, req, sizeof *req) < 0) {
        /* (user_range_ok passed, so only an unmapped page gets here.) The
         * request goes back to wait for the next ask. */
        uint64_t flags = spin_lock_irqsave(&service_lock);
        if (slot.active && slot.id == req->id)
            slot.taken = false;
        if (log_in_flight && log_request_id == req->id)
            log_in_flight = false;
        spin_unlock_irqrestore(&service_lock, flags);
        result = -EFAULT;
    }
    kfree(req);
    return result;
}

int64_t security_service_done(uint64_t id, int64_t result)
{
    if (!security_service_is_current())
        return -EPERM;
    if (result > 0)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int64_t err = -EINVAL;
    uint64_t written = 0;
    if (slot.active && slot.taken && !slot.completed && slot.id == id) {
        slot.result = result;
        slot.completed = true;
        wait_queue_wake_all(&done_queue);
        err = 0;
    } else if (log_in_flight && log_request_id == id) {
        log_in_flight = false;
        if (result == 0)
            written = log_request_last;
        else
            log_retry_after = timer_uptime_ms() + LOG_RETRY_MS;
        err = 0;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (written != 0)
        security_events_written(written);
    return err;
}

/* -------------------------------------------------------------- keeper -- */

/* No service (securityk=off, or it gave up): the kernel writes the log
 * itself, from this thread (events are recorded where file work is
 * impossible - inside the file system's own lock, for one). */
__attribute__((noreturn)) static void fallback_forever(void)
{
    char *text = kmalloc(SECURITY_REQUEST_DATA_MAX);
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&service_lock);
        wait_queue_wait(&work_queue, &service_lock, timer_deadline_ms(FALLBACK_POLL_MS));
        spin_unlock_irqrestore(&service_lock, flags);
        if (text == NULL) {
            text = kmalloc(SECURITY_REQUEST_DATA_MAX);
            continue;
        }
        char folder[FILE_PATH_MAX];
        if (!security_store_path(folder))
            continue;
        uint64_t last;
        size_t n = security_events_pending_text(text, SECURITY_REQUEST_DATA_MAX, &last);
        if (n > 0 && security_store_write_kernel(SECURITY_REQUEST_APPEND, SECURITY_LOG_FILE,
                                                 text, n) == 0)
            security_events_written(last);
    }
}

static bool too_many(uint64_t *times, int *count, uint64_t now)
{
    int kept = 0;
    for (int i = 0; i < *count; i++)
        if (now - times[i] < CRASH_WINDOW_MS)
            times[kept++] = times[i];
    *count = kept;
    times[(*count)++] = now;
    return *count >= SECURITY_SERVICE_MAX_CRASHES;
}

/* How keep() ended. */
enum keeper_end {
    KEEPER_GAVE_UP = 1,         /* too many failures in a minute */
    KEEPER_STOPPED,             /* the kernel stopped the service (shutdown) */
};

/*
 * Keep the service running: start it, wait for it, start it again - the
 * keeper's whole job, until it gives up or the kernel stops the service.
 * `modes` is NULL for the real keeper. A test (security_service_test_keep)
 * passes one test mode per start instead, the argument securityk gets
 * ("--test-stall", "--test-crash", or NULL for none): that is how the
 * tests make the service hang or crash on purpose (debt K58) while the
 * code that copes with it is exactly this one.
 */
static enum keeper_end keep(const char *const *modes, unsigned mode_count)
{
    uint64_t times[SECURITY_SERVICE_MAX_CRASHES];
    int count = 0;
    for (unsigned attempt = 1;; attempt++) {
        const char *mode = modes != NULL && attempt <= mode_count ? modes[attempt - 1] : NULL;
        const char *argv[] = { SECURITY_SERVICE_PROGRAM, mode };
        struct process *p;
        struct cred root = CRED_ROOT;
        int err = process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, mode != NULL ? 2 : 1, NULL,
                                   "/", SPAWN_PROTECTED, &root, &p);
        const char *why;
        char reason[64];
        if (err < 0) {
            ksnprintf(reason, sizeof reason, "can't be started: %s", error_name(err));
            why = reason;
        } else {
            uint64_t flags = spin_lock_irqsave(&service_lock);
            protected_pid = process_pid(p);
            running = true;
            stopped_by_us = false;
            spin_unlock_irqrestore(&service_lock, flags);
            if (attempt > 1)
                __atomic_add_fetch(&restarts, 1, __ATOMIC_RELAXED);
            security_event(SECURITY_EVENT_SERVICE, UID_ROOT, process_pid(p),
                           SECURITY_SERVICE_PROGRAM, "%s (process %ld), protected",
                           attempt > 1 ? "started again" : "started", process_pid(p));
            security_service_kick();

            int code = 0;
            process_wait(p, &code, false, WAIT_FOREVER);
            flags = spin_lock_irqsave(&service_lock);
            running = false;
            bool ours = stopped_by_us;
            log_in_flight = false;
            __atomic_store_n(&protected_process, NULL, __ATOMIC_RELEASE);
            protected_pid = 0;
            wait_queue_wake_all(&done_queue);       /* a waiting request: no answer */
            spin_unlock_irqrestore(&service_lock, flags);
            process_release(p);

            if (code == EXIT_KILLED && !ours) {
                /* The kernel stopped it: shutdown stops every program. */
                klog_info("Security: the security service was stopped by the kernel");
                return KEEPER_STOPPED;
            }
            if (EXIT_IS_CRASH(code))
                ksnprintf(reason, sizeof reason, "crashed: %s",
                          exception_name_of(EXIT_CRASH_VECTOR(code)));
            else if (code == EXIT_KILLED)
                ksnprintf(reason, sizeof reason, "was stopped (it did not answer)");
            else
                ksnprintf(reason, sizeof reason, "ended with exit code %d", code);
            why = reason;
        }
        security_event(SECURITY_EVENT_SERVICE, UID_ROOT, 0, SECURITY_SERVICE_PROGRAM, "%s", why);
        if (too_many(times, &count, timer_uptime_ms())) {
            __atomic_store_n(&gave_up, true, __ATOMIC_RELEASE);
            klog_fail("Security: THE SECURITY SERVICE FAILED %d TIMES IN A MINUTE: not "
                      "starting it again. Logins still work (the kernel checks passwords); "
                      "the kernel writes the account store and the log itself.",
                      SECURITY_SERVICE_MAX_CRASHES);
            security_event(SECURITY_EVENT_SERVICE, UID_ROOT, 0, SECURITY_SERVICE_PROGRAM,
                           "gave up after %d failures; the kernel does its work",
                           SECURITY_SERVICE_MAX_CRASHES);
            return KEEPER_GAVE_UP;
        }
        thread_sleep_ms(RESTART_DELAY_MS);
    }
}

static int keeper(void *argument)
{
    cred_set_current(CRED_ROOT);
    if (argument == NULL)
        keep(NULL, 0);
    /* securityk=off, gave up, or stopped by the kernel: from now on the
     * kernel writes the log itself. */
    fallback_forever();
}

/* The real keeper runs once a boot; while it does, the tests may not
 * start a keeper of their own. */
static bool keeper_started;

void security_service_start(void)
{
    if (__atomic_exchange_n(&keeper_started, true, __ATOMIC_ACQ_REL))
        return;
    bool off = boot_cmdline_has("securityk=off");
    /* The service's old name (before Boot hardening item 1), accepted for
     * one version. */
    if (!off && boot_cmdline_has("securityd=off")) {
        klog_warn("Security: 'securityd=off' is the old name of 'securityk=off'; it will "
                  "stop working in the next version");
        off = true;
    }
    if (off) {
        __atomic_store_n(&gave_up, true, __ATOMIC_RELEASE);
        klog_warn("Security: the security service is OFF for this boot (securityk=off): "
                  "the kernel writes the account store and the log itself");
        security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "boot",
                       "securityk=off: the security service is not started");
    }
    /* With securityk=off the thread still runs: it writes the log. */
    struct thread *t = thread_create("securityk-keeper", keeper, off ? (void *)1 : NULL);
    if (t == NULL) {
        __atomic_store_n(&gave_up, true, __ATOMIC_RELEASE);
        klog_fail("Security: can't start the security service's keeper: out of memory. "
                  "The kernel writes the account store itself.");
        return;
    }
    thread_detach(t);
}

/* ---------------------------------------------------------------- tests -- */

struct test_keeper {
    const char *const *modes;
    unsigned count;
};

static int test_keeper(void *argument)
{
    cred_set_current(CRED_ROOT);
    struct test_keeper *k = argument;
    enum keeper_end end = keep(k->modes, k->count);
    kfree(k);
    return (int)end;
}

struct thread *security_service_test_keep(const char *const *modes, unsigned count)
{
    /* Never beside the real keeper (a normal boot), never twice at once. */
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool free = !__atomic_load_n(&keeper_started, __ATOMIC_ACQUIRE) && !running &&
                __atomic_load_n(&protected_process, __ATOMIC_ACQUIRE) == NULL;
    spin_unlock_irqrestore(&service_lock, flags);
    if (!free)
        return NULL;
    struct test_keeper *k = kmalloc(sizeof *k);
    if (k == NULL)
        return NULL;
    k->modes = modes;
    k->count = count;
    struct thread *t = thread_create("securityk-test-keeper", test_keeper, k);
    if (t == NULL)
        kfree(k);
    return t;
}

void security_service_test_restore(bool failed, uint32_t restart_count)
{
    __atomic_store_n(&gave_up, failed, __ATOMIC_RELEASE);
    __atomic_store_n(&restarts, restart_count, __ATOMIC_RELAXED);
}

int security_service_test_adopt(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int err = security_process_protected(p) && !running ? 0 : -EINVAL;
    if (err == 0) {
        protected_pid = process_pid(p);
        running = true;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    return err;
}

void security_service_test_release(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    if (protected_pid == process_pid(p)) {
        running = false;
        protected_pid = 0;
        log_in_flight = false;
        wait_queue_wake_all(&done_queue);
    }
    spin_unlock_irqrestore(&service_lock, flags);
    security_unprotect(p);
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
    if (account_root_password_is_default())
        s.flags |= SECURITY_STATUS_DEFAULT_ROOT;
    s.service_pid = pid;
    s.places = (uint32_t)exec_policy_places(NULL, 0);
    s.service_restarts = security_service_restarts();
    s.exec_refused = exec_policy_refused();
    s.last_event = security_events_last();
    return copy_to_user((void *)out, &s, sizeof s) < 0 ? -EFAULT : 0;
}

int64_t security_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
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
            return exec_policy_allow(path, (uint32_t)b);
        return exec_policy_disallow(path);
    case SECURITY_CHECK_EXEC:
        if ((err = user_path(a, path)) < 0)
            return err;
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
        return security_events_report(me.uid, p != NULL ? process_pid(p) : 0,
                                      p != NULL ? p->name : thread_current_name(), text);
    }
    case SECURITY_SERVICE_WAIT:
        return security_service_wait((struct security_request *)a, b);
    case SECURITY_SERVICE_DONE:
        return security_service_done(a, (int64_t)b);
    default:
        return -EINVAL;
    }
}
