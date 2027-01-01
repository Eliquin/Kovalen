/*
 * initk_run_test.c - initk as process 1, for real: `initk --test DIR`
 * started with SPAWN_INIT, on service files the test writes - including
 * broken ones on purpose (fault injection): a service that crashes over
 * and over, one that never says it is ready, a file that isn't one, a
 * cycle, a critical service that fails for good (the rescue console),
 * and the protected security service, which nobody but a shutdown stops.
 * Every run ends with a power request from the kernel, as the console's
 * `shutdown` sends it: initk stops the services in order, then (--test)
 * exits instead of switching off. The test hook hears process 1 end
 * instead of the panic.
 *
 * What initk did is read back from the kernel log, after a marker line
 * each run writes first.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "fs/vfs.h"
#include "session/session.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "abi/init.h"
#include "abi/hwinfo.h"
#include "security/security.h"
#include "security/agents.h"
#include "proc/accounts.h"
#include "abi/agent.h"
#include "proc/json_run_test.h"       /* K1785: service --json */
#include "test/ktest.h"

#define DIR       "/tmp/ktinitk"
#define LOG_SIZE  (96 * 1024)

/* --------------------------------------------------------- the files -- */

static void put_file(const char *name, const char *text)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", DIR, name);
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
}

static void fresh_dir(void)
{
    struct vfs_file *dir;
    struct file_entry entry;
    char path[FILE_PATH_MAX];
    while (vfs_open(DIR, FILE_READ | FILE_DIRECTORY, &dir) == 0) {
        int r = vfs_readdir(dir, &entry);
        vfs_close(dir);
        if (r <= 0)
            break;
        ksnprintf(path, sizeof path, "%s/%s", DIR, entry.name);
        if (vfs_unlink(path) < 0)
            break;
    }
    vfs_mkdir(DIR);
}

static void remove_dir(void)
{
    fresh_dir();
    vfs_rmdir(DIR);
}

/* A service file: `lines` after the [service] header. */
static void service(const char *name, const char *lines)
{
    char text[1024], file[64];
    ksnprintf(text, sizeof text, "[service]\nuser = \"root\"\n%s", lines);
    ksnprintf(file, sizeof file, "%s.conf", name);
    put_file(file, text);
}

/* -------------------------------------------------------- the log -- */

static char *log_text;
static unsigned run_number;
static char marker[48];

/* The log since this run's marker ("" if it can't be read). */
static const char *log_since(void)
{
    if (log_text == NULL)
        log_text = kmalloc(LOG_SIZE);
    if (log_text == NULL)
        return "";
    klog_history_text(log_text, LOG_SIZE);
    const char *at = NULL;
    for (const char *p = strstr(log_text, marker); p != NULL; p = strstr(p + 1, marker))
        at = p;                         /* the last one: this run's */
    return at != NULL ? at : "";
}

static bool seen(const char *text)
{
    return strstr(log_since(), text) != NULL;
}

/* Wait up to `ms` until `text` is in the log. */
static bool wait_seen(const char *text, uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    while (!seen(text)) {
        if (timer_uptime_ms() > end)
            return false;
        thread_sleep_ms(50);
    }
    return true;
}

/* Does `first` appear in the log before `second` (both present)? */
static bool before(const char *first, const char *second)
{
    const char *text = log_since();
    const char *a = strstr(text, first), *b = strstr(text, second);
    return a != NULL && b != NULL && a < b;
}

/* ------------------------------------------------------- process 1 -- */

static volatile bool init_ended;
static volatile int init_code;

static void init_hook(int code)
{
    init_code = code;
    __atomic_store_n(&init_ended, true, __ATOMIC_RELEASE);
}

static struct process *start_initk(void)
{
    ksnprintf(marker, sizeof marker, "ktest: initk run %u", ++run_number);
    klog_info("%s", marker);
    init_ended = false;
    init_code = -1;
    process_init_test_hook(init_hook);
    const char *argv[] = { "initk", "--test", DIR };
    struct process *p;
    if (process_spawn_flags("initk", argv, 3, NULL, "/", SPAWN_INIT | SPAWN_NEW_GROUP, &p) < 0)
        return NULL;
    return p;
}

/* The power request, as the kernel console sends it. */
static int ask_power(void)
{
    struct port *port = NULL;
    for (int i = 0; i < 100 && (port = port_lookup(INIT_PORT_NAME)) == NULL; i++)
        thread_sleep_ms(20);
    if (port == NULL)
        return -ENOENT;
    struct init_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = INIT_MSG_POWER;
    rq.arg = POWER_OFF;
    int err = port_send(port, &rq, sizeof rq, 0, NULL, 0);
    kobject_put(&port->object);
    return err;
}

/* An INIT_MSG_POWER with `arg`, sent as `sender` (0: the kernel), and
 * initk's answer: its result, or an error of asking. */
static int ask_power_answered(uint32_t arg, int64_t sender)
{
    struct port *init = NULL;
    for (int i = 0; i < 100 && (init = port_lookup(INIT_PORT_NAME)) == NULL; i++)
        thread_sleep_ms(20);
    if (init == NULL)
        return -ENOENT;
    struct port *answers = port_create();
    if (answers == NULL) {
        kobject_put(&init->object);
        return -ENOMEM;
    }
    struct init_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = INIT_MSG_POWER;
    rq.arg = arg;
    kobject_get(&answers->object);              /* the message takes this one */
    int err = port_send(init, &rq, sizeof rq, sender, &answers->object,
                        RIGHT_SEND | RIGHT_TRANSFER);
    kobject_put(&init->object);
    if (err < 0) {
        kobject_put(&answers->object);
        kobject_put(&answers->object);
        return err;
    }
    struct port_message *m = NULL;
    err = port_receive(answers, &m, timer_deadline_ms(5000));
    if (err == 0) {
        struct init_reply reply;
        memset(&reply, 0, sizeof reply);
        memcpy(&reply, m->data, m->size < sizeof reply ? m->size : sizeof reply);
        err = m->size == sizeof reply ? reply.result : -EPROTO;
        port_message_free(m);
    }
    kobject_put(&answers->object);
    return err;
}

/* Shut it down and collect it. initk's exit code (0: every service
 * stopped), or -1 if it did not end within `ms` (then it is forgotten
 * as process 1 and killed, so nothing is left for the next test). */
static int stop_initk(struct process *p, uint64_t ms)
{
    int asked = ask_power();
    int code = -1;
    if (asked < 0 || process_wait(p, &code, false, timer_deadline_ms(ms)) < 0) {
        process_init_test_forget();
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    process_init_test_hook(NULL);
    return code;
}

/* ------------------------------------------------------------ tests -- */

KTEST(initk_starts_services_in_order_and_stops_them_in_reverse)
{
    fresh_dir();
    service("ktbase", "program = \"spin\"\narguments = [\"sleep\"]\nrestart = \"always\"\n");
    service("kttop", "program = \"spin\"\narguments = [\"sleep\"]\nneeds = [\"ktbase\"]\n");
    service("ktlate", "program = \"spin\"\narguments = [\"sleep\"]\nafter = [\"ktbase\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool both = wait_seen("initk: kttop: starting -> ready", 5000);
    bool order = before("initk: ktbase: starting -> ready", "initk: kttop: stopped -> starting");
    bool after_order = wait_seen("initk: ktlate: starting -> ready", 5000) &&
                       before("initk: ktbase: starting -> ready", "initk: ktlate: stopped -> starting");
    int code = stop_initk(init, 20000);
    bool stop_order = before("initk: kttop: stopping", "initk: ktbase: stopping");
    bool after_stop = before("initk: ktlate: stopping -> stopped", "initk: ktbase: ready -> stopping");
    bool all = seen("initk: every service stopped");
    remove_dir();

    KCHECK(both);
    KCHECK(order);                      /* needs: after it is ready */
    KCHECK(after_order);                /* after: once it finished starting */
    KCHECK_EQ(code, 0);
    KCHECK(stop_order);                 /* the reverse at shutdown */
    KCHECK(after_stop);                 /* after too: ktlate is gone first */
    KCHECK(all);
    KCHECK(init_ended);
    KCHECK_EQ(init_code, 0);
}

KTEST(initk_gives_up_on_a_service_that_keeps_crashing_and_carries_on)
{
    fresh_dir();
    service("ktcrash", "program = \"crashme\"\narguments = [\"null\"]\nrestart = \"always\"\n"
                       "restart_limit = 2\nrestart_window = 60\n");
    service("ktfine", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool failed = wait_seen("ktcrash: ready -> failed", 10000);
    bool restarted = seen("ktcrash: waiting to restart -> starting");
    bool fine = seen("initk: ktfine: starting -> ready");
    bool no_rescue = !session_rescue_active();
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(failed);
    KCHECK(restarted);                  /* restarted before it gave up */
    KCHECK(fine);                       /* the others carry on */
    KCHECK(no_rescue);                  /* not critical: no rescue */
    KCHECK_EQ(code, 0);                 /* initk itself is fine */
}

KTEST(initk_fails_a_service_that_never_says_it_is_ready)
{
    fresh_dir();
    service("kthang", "program = \"spin\"\narguments = [\"sleep\"]\nready = \"notify\"\n"
                      "start_timeout = 1\nrestart = \"never\"\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    uint64_t t0 = timer_uptime_ms();
    bool failed = wait_seen("initk: kthang: starting -> ", 6000) &&
                  wait_seen("-> failed", 6000);
    uint64_t took = timer_uptime_ms() - t0;
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(failed);
    KCHECK(took >= 900);                /* at its deadline, not before */
    KCHECK_EQ(code, 0);
}

/*
 * Review fix 2: two services that write without end (no newline, ever)
 * and one that keeps sending initk requests must not keep process 1 from
 * its other work: another service's start deadline is still kept on
 * time, a crash is still noticed, and the shutdown still happens.
 */
KTEST(initk_keeps_up_while_services_flood_it)
{
    fresh_dir();
    service("ktflood1", "program = \"spin\"\narguments = [\"flood\"]\n");
    service("ktflood2", "program = \"spin\"\narguments = [\"flood\"]\n");
    service("ktflooder", "program = \"spin\"\narguments = [\"flood-init\"]\n");
    service("ktlate", "program = \"spin\"\narguments = [\"sleep\"]\nready = \"notify\"\n"
                      "start_timeout = 1\nrestart = \"never\"\nafter = [\"ktflood1\", "
                      "\"ktflood2\", \"ktflooder\"]\n");
    service("ktdies", "program = \"crashme\"\narguments = [\"null\"]\nrestart = \"never\"\n"
                      "after = [\"ktflood1\", \"ktflood2\", \"ktflooder\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool flooding = wait_seen("initk: ktflooder: starting -> ready", 5000);
    uint64_t t0 = timer_uptime_ms();
    bool late_failed = wait_seen("initk: ktlate: stopping -> failed", 8000);
    uint64_t took = timer_uptime_ms() - t0;
    bool crash_seen = wait_seen("initk: ktdies: ready -> ", 5000);
    uint64_t t1 = timer_uptime_ms();
    int code = stop_initk(init, 20000);
    uint64_t stopping = timer_uptime_ms() - t1;
    remove_dir();

    KCHECK(flooding);
    KCHECK(late_failed);
    KCHECK(took < 4000);                /* its 1 s deadline, kept */
    KCHECK(crash_seen);
    KCHECK_EQ(code, 0);                 /* every service stopped */
    KCHECK(stopping < 10000);
}

KTEST(initk_reports_broken_files_and_cycles_and_starts_the_rest)
{
    fresh_dir();
    put_file("ktbroken.conf", "this is not a service file\n[service\n");
    service("ktcyca", "program = \"spin\"\narguments = [\"sleep\"]\nneeds = [\"ktcycb\"]\n");
    service("ktcycb", "program = \"spin\"\narguments = [\"sleep\"]\nneeds = [\"ktcyca\"]\n");
    service("ktgood", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool good = wait_seen("initk: ktgood: starting -> ready", 5000);
    bool broken = seen("ktbroken.conf");
    bool cycle_a = seen("initk: ktcyca is not started");
    bool cycle_b = seen("initk: ktcycb is not started");
    bool never_a = !seen("initk: ktcyca: stopped -> starting");
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(good);
    KCHECK(broken);
    KCHECK(cycle_a);
    KCHECK(cycle_b);
    KCHECK(never_a);
    KCHECK_EQ(code, 0);
}

KTEST(a_critical_service_that_fails_for_good_opens_the_rescue_console)
{
    fresh_dir();
    service("ktcrit", "program = \"crashme\"\narguments = [\"null\"]\ncritical = true\n"
                      "restart = \"always\"\nrestart_limit = 1\nrestart_window = 60\n");
    KCHECK(!session_rescue_active());
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool rescue = false;
    for (int i = 0; i < 200 && !rescue; i++) {
        rescue = session_rescue_active();
        thread_sleep_ms(50);
    }
    bool said = wait_seen("Rescue: THE RESCUE CONSOLE TAKES OVER", 2000);
    bool why = seen("ktcrit");
    int code = stop_initk(init, 20000);
    session_test_forget();              /* the rescue console too */
    remove_dir();

    KCHECK(rescue);
    KCHECK(said);
    KCHECK(why);
    KCHECK_EQ(code, 0);                 /* process 1 keeps running */
    KCHECK(!session_rescue_active());
}

KTEST(a_critical_service_that_cannot_start_opens_the_rescue_console)
{
    fresh_dir();
    service("ktmiss", "program = \"no-such-program\"\ncritical = true\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool rescue = false;
    for (int i = 0; i < 100 && !rescue; i++) {
        rescue = session_rescue_active();
        thread_sleep_ms(50);
    }
    bool why = wait_seen("critical service ktmiss", 2000);
    int code = stop_initk(init, 20000);
    session_test_forget();
    remove_dir();

    KCHECK(rescue);
    KCHECK(why);
    KCHECK_EQ(code, 0);
    KCHECK(!session_rescue_active());
}

/* Run a program as the kernel's console does (root); its exit code. */
static int run_program(const char *const *argv, size_t argc)
{
    struct process *p;
    if (process_spawn(argv[0], argv, argc, NULL, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/*
 * S4 under initk: root may not stop or restart the protected security
 * service through initk - only a shutdown stops it, and promptly (the
 * kernel lets process 1's SIGTERM reach it), not after initk's SIGKILL
 * deadline.
 */
KTEST(initk_stops_the_protected_security_service_only_at_shutdown)
{
    bool failed_before = security_service_failed();
    uint32_t restarts_before = security_service_restarts();
    fresh_dir();
    service("securityk", "program = \"securityk\"\nprotected = true\nrestart = \"always\"\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: securityk: starting -> ready", 5000);
    bool running = ready && security_service_running(NULL);
    const char *stop[] = { "service", "stop", "securityk" };
    const char *restart[] = { "service", "restart", "securityk" };
    int stop_code = run_program(stop, 3);
    int restart_code = run_program(restart, 3);
    bool still = security_service_running(NULL) && !seen("initk: securityk: ready -> stopping");
    uint64_t t0 = timer_uptime_ms();
    int code = stop_initk(init, 20000);
    uint64_t took = timer_uptime_ms() - t0;
    bool stopped = seen("initk: securityk: stopping -> stopped");
    bool no_kill = !seen("initk: securityk: still running");
    bool down = !security_service_running(NULL);
    security_service_test_restore(failed_before, restarts_before);
    remove_dir();

    KCHECK(ready);
    KCHECK(running);                    /* protected, as the kernel sees it */
    KCHECK_EQ(stop_code, 1);            /* refused, root included */
    KCHECK_EQ(restart_code, 1);
    KCHECK(still);
    KCHECK_EQ(code, 0);
    KCHECK(stopped);
    KCHECK(no_kill);                    /* SIGTERM reached it */
    KCHECK(took < 4000);
    KCHECK(down);
}

/* `taskmgr ARGS...` as `who` (root, or an ordinary account); its exit code. */
static int run_taskmgr_as(struct cred who, const char *const *argv, size_t argc)
{
    struct process *p;
    if (process_spawn_as("taskmgr", argv, argc, NULL, "/", 0, &who, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* The process list's entry for `pid` (false: not there). */
static struct process_entry entries[PROCESS_LIST_MAX];

static bool entry_of(int64_t pid, struct process_entry *out)
{
    size_t n = process_list(entries, PROCESS_LIST_MAX, 0);
    for (size_t i = 0; i < n; i++)
        if (entries[i].pid == pid) {
            *out = entries[i];
            return true;
        }
    return false;
}

/* A running program called `name` whose parent is `parent`, or 0. */
static int64_t child_named(int64_t parent, const char *name)
{
    size_t n = process_list(entries, PROCESS_LIST_MAX, 0);
    for (size_t i = 0; i < n; i++)
        if (entries[i].parent_pid == parent && entries[i].state == PROCESS_ENTRY_RUNNING &&
            strcmp(entries[i].name, name) == 0)
            return entries[i].pid;
    return 0;
}

/*
 * The Task Manager's Services page, end to end, without its window: the
 * process list marks process 1 and the services (its "Kovalen processes"
 * group), `taskmgr --services` lists them through initk's port, and its
 * buttons' code (`taskmgr --service ACTION NAME`) gets exactly initk's
 * rules: root restarts an ordinary service; nobody - root included -
 * stops the protected one; an ordinary account changes nothing.
 */
KTEST(task_manager_lists_and_controls_services_only_as_initk_allows)
{
    bool failed_before = security_service_failed();
    uint32_t restarts_before = security_service_restarts();
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\nrestart = \"always\"\n");
    service("securityk", "program = \"securityk\"\nprotected = true\nrestart = \"always\"\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000) &&
                 wait_seen("initk: securityk: starting -> ready", 5000);
    /* What the Processes page groups by. */
    struct process_entry e;
    int64_t init_pid = process_pid(init);
    bool init_flagged = entry_of(init_pid, &e) && (e.flags & PROCESS_ENTRY_INIT) &&
                        !(e.flags & PROCESS_ENTRY_SERVICE);
    int64_t svc = child_named(init_pid, "spin");
    bool svc_flagged = svc > 0 && entry_of(svc, &e) && (e.flags & PROCESS_ENTRY_SERVICE) &&
                       !(e.flags & PROCESS_ENTRY_INIT);

    const struct cred root = CRED_ROOT, user = CRED_USER;
    const char *list[] = { "taskmgr", "--services" };
    int list_code = run_taskmgr_as(root, list, 2);
    int list_user_code = run_taskmgr_as(user, list, 2);     /* anyone may look */
    /* An ordinary account: initk refuses, nothing happens. */
    const char *restart[] = { "taskmgr", "--service", "restart", "ktsvc" };
    int user_code = run_taskmgr_as(user, restart, 4);
    bool user_nothing = !seen("initk: ktsvc: ready -> stopping");
    /* root: the protected service is refused, root included. */
    const char *stop_protected[] = { "taskmgr", "--service", "stop", "securityk" };
    int protected_code = run_taskmgr_as(root, stop_protected, 4);
    bool still = security_service_running(NULL) && !seen("initk: securityk: ready -> stopping");
    /* root: an ordinary service restarts. */
    int root_code = run_taskmgr_as(root, restart, 4);
    bool restarted = wait_seen("initk: ktsvc: ready -> stopping", 5000) &&
                     wait_seen("restart asked for by", 1000);
    const char *nosuch[] = { "taskmgr", "--service", "start", "ktnosuch" };
    int nosuch_code = run_taskmgr_as(root, nosuch, 4);
    const char *bad[] = { "taskmgr", "--service", "bounce", "ktsvc" };
    int bad_code = run_taskmgr_as(root, bad, 4);
    int code = stop_initk(init, 20000);
    security_service_test_restore(failed_before, restarts_before);
    remove_dir();

    KCHECK(ready);
    KCHECK(init_flagged);
    KCHECK(svc_flagged);
    KCHECK_EQ(list_code, 0);
    KCHECK_EQ(list_user_code, 0);
    KCHECK_EQ(user_code, 1);
    KCHECK(user_nothing);
    KCHECK_EQ(protected_code, 1);
    KCHECK(still);
    KCHECK_EQ(root_code, 0);
    KCHECK(restarted);
    KCHECK_EQ(nosuch_code, 1);
    KCHECK_EQ(bad_code, 2);
    KCHECK_EQ(code, 0);
}

/* INIT_MSG_LOG `name` line `number`, asked as the kernel (pid 0: root to
 * initk). initk's answer in *reply; its result, or an error of asking. */
static int ask_log(const char *name, uint32_t number, struct init_reply *reply)
{
    memset(reply, 0, sizeof *reply);
    struct port *init = port_lookup(INIT_PORT_NAME);
    if (init == NULL)
        return -ENOENT;
    struct port *answers = port_create();
    if (answers == NULL) {
        kobject_put(&init->object);
        return -ENOMEM;
    }
    struct init_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = INIT_MSG_LOG;
    rq.arg = number;
    strlcpy(rq.name, name, sizeof rq.name);
    kobject_get(&answers->object);              /* the message takes this one */
    int err = port_send(init, &rq, sizeof rq, 0, &answers->object, RIGHT_SEND | RIGHT_TRANSFER);
    kobject_put(&init->object);
    if (err < 0) {
        kobject_put(&answers->object);
        kobject_put(&answers->object);
        return err;
    }
    struct port_message *m = NULL;
    err = port_receive(answers, &m, timer_deadline_ms(5000));
    if (err == 0) {
        memcpy(reply, m->data, m->size < sizeof *reply ? m->size : sizeof *reply);
        err = m->size == sizeof *reply ? reply->result : -EPROTO;
        port_message_free(m);
    }
    kobject_put(&answers->object);
    return err;
}

/* Every line initk keeps for `name`, as `service log` reads them, into
 * text (one per line, "from|text"). The number of lines, or an error. */
static int service_lines(const char *name, char *text, size_t size)
{
    struct init_reply reply;
    uint32_t number = 0;
    int count = 0;
    size_t used = 0;
    text[0] = '\0';
    for (int k = 0; k < 4 * INIT_LOG_KEPT; k++) {
        int err = ask_log(name, number, &reply);
        if (err < 0)
            return err;
        if (reply.count == 0)
            break;
        reply.log.text[sizeof reply.log.text - 1] = '\0';
        used += ksnprintf(text + used, size - used, "%u|%s\n", reply.log.from, reply.log.text);
        if (used >= size)
            break;
        count++;
        number = reply.log.number + 1;
    }
    return count;
}

/*
 * K148: initk keeps each service's last lines - its own about the
 * service, the service's output, and what the service's processes wrote
 * with SYS_LOG (its first process and a child in the same group) - and
 * gives them to root only.
 */
KTEST(initk_keeps_each_services_last_lines_for_root)
{
    fresh_dir();
    service("ktlog", "program = \"spin\"\narguments = [\"log\"]\n");
    service("ktquiet", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktlog: starting -> ready", 5000) &&
                 wait_seen("ktlog: spin: a printed line", 5000) &&
                 wait_seen("spin: a logged line from the child", 5000);
    static char lines[8192], quiet[4096];
    int n = service_lines("ktlog", lines, sizeof lines);
    int quiet_n = service_lines("ktquiet", quiet, sizeof quiet);
    struct init_reply reply;
    int nosuch = ask_log("ktnosuch", 0, &reply);
    const struct cred root = CRED_ROOT, user = CRED_USER;
    const char *show[] = { "service", "log", "ktlog" };
    int root_code = -1, user_code = -1;
    struct process *p;
    if (process_spawn_as("service", show, 3, NULL, "/", 0, &root, &p) == 0) {
        process_wait(p, &root_code, false, WAIT_FOREVER);
        process_release(p);
    }
    if (process_spawn_as("service", show, 3, NULL, "/", 0, &user, &p) == 0) {
        process_wait(p, &user_code, false, WAIT_FOREVER);
        process_release(p);
    }
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(ready);
    KCHECK(n >= 4);
    KCHECK(strstr(lines, "0|initk: ktlog: stopped -> starting") != NULL);
    KCHECK(strstr(lines, "0|ktlog: spin: a printed line\n") != NULL);
    KCHECK(strstr(lines, "]: spin: a logged line from ") != NULL);
    KCHECK(strstr(lines, "1|spin[") != NULL);
    KCHECK(strstr(lines, "]: spin: a logged line from the child\n") != NULL);
    /* Only its own: nothing of the other service's. */
    KCHECK(strstr(lines, "ktquiet") == NULL);
    KCHECK(quiet_n >= 1);
    KCHECK(strstr(quiet, "spin: a logged line") == NULL);
    KCHECK_EQ(nosuch, -ENOENT);
    KCHECK_EQ(root_code, 0);
    KCHECK_EQ(user_code, 1);            /* root's only */
    KCHECK_EQ(code, 0);
}

/* ------------------------------------------------- starting at boot -- */

#define BOOT_FOLDER DIR "/settings"
#define BOOT_LIST   BOOT_FOLDER "/services.conf"

/* `argv` as `who`; its exit code (-1: it did not run). */
static int run_as(struct cred who, const char *const *argv, size_t argc)
{
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &who, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* `path`'s first `size` - 1 bytes, as text ("" if it can't be read). */
static void read_text(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    struct vfs_file *f;
    if (vfs_open(path, FILE_READ, &f) < 0)
        return;
    long n = vfs_read(f, out, size - 1);
    vfs_close(f);
    out[n > 0 ? n : 0] = '\0';
}

static void write_bytes(const char *path, const char *bytes, size_t size)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, bytes, size);
        vfs_close(f);
    }
}

/* initk's settings folder in the test's, files and all. */
static void remove_boot_folder(void)
{
    struct vfs_file *dir;
    struct file_entry entry;
    char path[FILE_PATH_MAX];
    while (vfs_open(BOOT_FOLDER, FILE_READ | FILE_DIRECTORY, &dir) == 0) {
        int r = vfs_readdir(dir, &entry);
        vfs_close(dir);
        if (r <= 0)
            break;
        ksnprintf(path, sizeof path, "%s/%s", BOOT_FOLDER, entry.name);
        if (vfs_unlink(path) < 0)
            break;
    }
    vfs_rmdir(BOOT_FOLDER);
}

/*
 * K148, end to end: root turns an ordinary service off at boot with
 * `service disable` (initk writes its list, making the folder); an
 * ordinary account may not, and nobody may turn off a critical one. On
 * the next start of initk the service is not started and the critical
 * one is - with a list full of broken lines, each logged and skipped.
 * `service enable` turns it on again. A list that is not text at all is
 * ignored: every service starts.
 */
KTEST(initk_leaves_out_services_root_turned_off_at_boot_and_never_core_ones)
{
    const struct cred root = CRED_ROOT, user = CRED_USER;
    static char list[2048], broken[3072], after[2048];
    struct file_info info;
    remove_boot_folder();
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\nrestart = \"always\"\n");
    service("ktcrit", "program = \"spin\"\narguments = [\"sleep\"]\ncritical = true\n"
                      "restart = \"always\"\n");

    /* Run 1: the choices. */
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready1 = wait_seen("initk: ktsvc: starting -> ready", 5000) &&
                  wait_seen("initk: ktcrit: starting -> ready", 5000);
    const char *disable[] = { "service", "disable", "ktsvc" };
    const char *disable_crit[] = { "service", "disable", "ktcrit" };
    const char *tm_disable_crit[] = { "taskmgr", "--service", "disable", "ktcrit" };
    int user_disable = run_as(user, disable, 3);
    bool user_nothing = vfs_stat(BOOT_LIST, &info) < 0;
    int crit_disable = run_as(root, disable_crit, 3);
    int tm_crit_disable = run_as(root, tm_disable_crit, 4);
    int root_disable = run_as(root, disable, 3);
    bool said = wait_seen("initk: ktsvc: does not start at boot from the next boot on", 2000);
    bool running = !seen("initk: ktsvc: ready -> stopping");      /* this boot: as it was */
    int code1 = stop_initk(init, 20000);
    read_text(BOOT_LIST, list, sizeof list);

    /* Run 2: started again on that list, broken lines around it. */
    ksnprintf(broken, sizeof broken, "this is not a setting\n%s"
              "ktcrit = false\nktnosuch = false\nktsvc = 12\n[other]\nktsvc = true\n", list);
    put_file("settings/services.conf", broken);
    init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool crit_up = wait_seen("initk: ktcrit: starting -> ready", 5000);
    bool left_out = wait_seen("initk: ktsvc is not started: turned off at boot by root", 2000);
    bool not_run = !seen("initk: ktsvc: stopped -> starting");
    bool warned_line = seen("services.conf, line 1: warning:");
    bool warned_crit = seen("ktcrit can't be turned off at boot");
    bool warned_nosuch = seen("there is no service 'ktnosuch'");
    bool warned_value = seen("ktsvc: true (it starts at boot) or false");
    bool warned_section = seen("[other] is not a section");
    const char *enable[] = { "service", "enable", "ktsvc" };
    const char *tm_enable[] = { "taskmgr", "--service", "enable", "ktsvc" };
    int user_enable = run_as(user, enable, 3);
    int tm_user_enable = run_as(user, tm_enable, 4);
    int root_enable = run_as(root, enable, 3);
    bool said_on = wait_seen("initk: ktsvc: starts at boot from the next boot on", 2000);
    int code2 = stop_initk(init, 20000);
    read_text(BOOT_LIST, after, sizeof after);

    /* Run 3: not a text file - ignored, everything starts. */
    static const char binary[] = "[boot]\nktsvc = false\n\0\x01\x02garbage";
    write_bytes(BOOT_LIST, binary, sizeof binary - 1);
    init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool all_up = wait_seen("initk: ktsvc: starting -> ready", 5000) &&
                  wait_seen("initk: ktcrit: starting -> ready", 5000);
    bool warned_binary = seen("not a text file");
    int code3 = stop_initk(init, 20000);
    remove_boot_folder();
    remove_dir();

    KCHECK(ready1);
    KCHECK_EQ(user_disable, 1);         /* root's alone */
    KCHECK(user_nothing);
    KCHECK_EQ(crit_disable, 1);         /* the system needs it, root included */
    KCHECK_EQ(tm_crit_disable, 1);
    KCHECK_EQ(root_disable, 0);
    KCHECK(said);
    KCHECK(running);
    KCHECK_EQ(code1, 0);
    KCHECK(strstr(list, "[boot]") != NULL);
    KCHECK(strstr(list, "ktsvc = false") != NULL);
    KCHECK(strstr(list, "ktcrit") == NULL);

    KCHECK(crit_up);
    KCHECK(left_out);
    KCHECK(not_run);
    KCHECK(warned_line);
    KCHECK(warned_crit);
    KCHECK(warned_nosuch);
    KCHECK(warned_value);
    KCHECK(warned_section);
    KCHECK_EQ(user_enable, 1);
    KCHECK_EQ(tm_user_enable, 1);
    KCHECK_EQ(root_enable, 0);
    KCHECK(said_on);
    KCHECK_EQ(code2, 0);
    KCHECK(strstr(after, "ktsvc = false") == NULL);

    KCHECK(all_up);
    KCHECK(warned_binary);
    KCHECK_EQ(code3, 0);
}

/*
 * K148, after the boot: root's list comes into reach while initk runs
 * (as when the encrypted homes open at the first login: here it appears
 * in the test's folder). initk reads it again and stops what it turns off
 * and what needs that - never a critical service nor what one needs. And
 * a list someone else holds locked: initk gives up within a fraction of a
 * second with a clear error, instead of stalling every service.
 */
KTEST(initk_reads_roots_list_again_when_it_comes_into_reach)
{
    const struct cred root = CRED_ROOT;
    remove_boot_folder();
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\nrestart = \"always\"\n");
    service("ktdep", "program = \"spin\"\narguments = [\"sleep\"]\nneeds = [\"ktsvc\"]\n");
    service("ktbase", "program = \"spin\"\narguments = [\"sleep\"]\n");
    service("ktcrit", "program = \"spin\"\narguments = [\"sleep\"]\ncritical = true\n"
                      "needs = [\"ktbase\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktdep: starting -> ready", 5000) &&
                 wait_seen("initk: ktcrit: starting -> ready", 5000);

    /* The list appears whole (written aside, then renamed in). */
    vfs_mkdir(BOOT_FOLDER);
    put_file("settings/list.tmp", "[boot]\nktsvc = false\nktcrit = false\nktbase = false\n");
    vfs_rename(BOOT_FOLDER "/list.tmp", BOOT_LIST);
    bool reread = wait_seen("came into reach", 4000);
    bool svc_stopped = wait_seen("initk: ktsvc: stopped: disabled at boot in services.conf", 3000);
    bool dep_stopped = wait_seen("initk: ktdep: stopped: needs 'ktsvc'", 3000);
    bool warned_crit = seen("ktcrit can't be turned off at boot");
    bool warned_base = seen("ktbase can't be turned off at boot");
    thread_sleep_ms(1500);              /* time for a wrong restart or stop */
    bool core_kept = !seen("initk: ktcrit: ready -> stopping") &&
                     !seen("initk: ktbase: ready -> stopping");
    const char *after_stop = strstr(log_since(), "initk: ktsvc: stopped: disabled at boot");
    bool no_restart = after_stop != NULL &&
                      strstr(after_stop, "initk: ktsvc: stopped -> starting") == NULL;
    /* K1432: the one that needs it is stopped first, and ktsvc only once
     * ktdep has ended - never both in the same pass. */
    bool dep_first = before("initk: ktdep: ready -> stopping", "initk: ktsvc: ready -> stopping") &&
                     before("initk: ktdep: stopping -> stopped", "initk: ktsvc: ready -> stopping");

    /* Someone holds the list's lock: a clear -EBUSY, quickly. */
    struct vfs_file *lock = NULL;
    vfs_open(BOOT_LIST ".lock", FILE_WRITE | FILE_CREATE, &lock);
    const char *enable[] = { "service", "enable", "ktsvc" };
    uint64_t t0 = timer_uptime_ms();
    int busy_code = run_as(root, enable, 3);
    uint64_t busy_took = timer_uptime_ms() - t0;
    bool busy_said = wait_seen("could not be written", 1000);
    if (lock != NULL)
        vfs_close(lock);
    vfs_unlink(BOOT_LIST ".lock");
    int code = stop_initk(init, 20000);
    remove_boot_folder();
    remove_dir();

    KCHECK(ready);
    KCHECK(reread);
    KCHECK(svc_stopped);
    KCHECK(dep_stopped);                /* it needs a service turned off */
    KCHECK(dep_first);
    KCHECK(warned_crit);
    KCHECK(warned_base);                /* the critical one needs it */
    KCHECK(core_kept);
    KCHECK(no_restart);
    KCHECK(lock != NULL);
    KCHECK_EQ(busy_code, 1);
    KCHECK(busy_took < 2000);           /* initk waited 0.2 s, not 3 */
    KCHECK(busy_said);
    KCHECK_EQ(code, 0);
}

/*
 * Audit 13: a shutdown that can't wait (the battery empty, heat). Only the
 * kernel may ask for it urgently; the services then get 5 s in all, not
 * their stop timeouts - and an urgent request during a normal shutdown
 * cuts that one short too. A service that ignores SIGTERM with a 30 s
 * stop timeout shows it.
 */
KTEST(initk_urgent_shutdown_gives_the_services_5_s)
{
    fresh_dir();
    service("ktstubborn", "program = \"signaltest\"\narguments = [\"termignore\"]\n"
                          "stop_timeout = 30\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktstubborn: starting -> ready", 5000);
    /* Urgent from a program: refused, nothing starts. */
    int from_program = ask_power_answered(POWER_OFF | INIT_POWER_URGENT, 12345);
    /* A normal shutdown first... */
    int normal = ask_power_answered(POWER_OFF, 0);
    thread_sleep_ms(1000);
    bool waiting = !init_ended;
    /* ...then the battery runs out. */
    uint64_t t0 = timer_uptime_ms();
    int urgent = ask_power_answered(POWER_OFF | INIT_POWER_URGENT, 0);
    int code = -1;
    bool ended = process_wait(init, &code, false, timer_deadline_ms(12000)) == 0;
    uint64_t took = timer_uptime_ms() - t0;
    if (!ended) {
        process_init_test_forget();
        process_kill(init);
        process_wait(init, NULL, false, WAIT_FOREVER);
    }
    process_release(init);
    process_init_test_hook(NULL);
    /* initk --test "switches off" without killing what would not stop:
     * the stubborn service is still running. Ended here, as the power-off
     * would have done (the runner's after-test check counts a program a
     * test left running as a failure). */
    struct process_info *list = kcalloc(PROCESS_MAX_TOTAL, sizeof *list);
    size_t n = list != NULL ? process_snapshot(list, PROCESS_MAX_TOTAL) : 0;
    for (size_t i = 0; i < n; i++) {
        if (list[i].state != PROCESS_ALIVE || strcmp(list[i].name, "signaltest") != 0)
            continue;
        struct process *left = process_find(list[i].pid);
        if (left == NULL)
            continue;
        process_kill(left);
        process_wait(left, NULL, false, timer_deadline_ms(5000));
        process_put(left);
    }
    kfree(list);
    bool hurried = seen("initk: the shutdown became urgent");
    bool all_same = seen("did not all stop within 5 s");
    remove_dir();

    KCHECK(ready);
    KCHECK_EQ(from_program, -EINVAL);
    KCHECK_EQ(normal, 0);
    KCHECK(waiting);
    KCHECK_EQ(urgent, -EBUSY);          /* on its way already: hurried */
    KCHECK(ended);
    KCHECK(took < 8000);                /* not the 30 s stop timeout */
    KCHECK(hurried);
    KCHECK(all_same);
}

/* ------------------------------------------------------- audit 16 -- */

/* `size` bytes of `data` to "init", sent as pid `pid`, account `uid` and
 * agent `agent` (what the kernel would stamp for such a sender), with an
 * answer port when `reply` is not NULL; then initk's answer, within 2 s:
 * its result, or an error of asking (-ETIMEDOUT: no answer). */
static int ask_as(const void *data, size_t size, int64_t pid, uint32_t uid, uint32_t agent,
                  struct init_reply *reply)
{
    struct port *init = NULL;
    for (int i = 0; i < 100 && (init = port_lookup(INIT_PORT_NAME)) == NULL; i++)
        thread_sleep_ms(20);
    if (init == NULL)
        return -ENOENT;
    struct port *answers = reply != NULL ? port_create() : NULL;
    if (reply != NULL && answers == NULL) {
        kobject_put(&init->object);
        return -ENOMEM;
    }
    if (answers != NULL)
        kobject_get(&answers->object);          /* the message takes this one */
    int err = port_send_as(init, data, size, pid, uid, agent,
                           answers != NULL ? &answers->object : NULL,
                           answers != NULL ? RIGHT_SEND | RIGHT_TRANSFER : 0);
    kobject_put(&init->object);
    if (err < 0) {
        if (answers != NULL) {
            kobject_put(&answers->object);
            kobject_put(&answers->object);
        }
        return err;
    }
    if (answers == NULL)
        return 0;
    struct port_message *m = NULL;
    err = port_receive(answers, &m, timer_deadline_ms(2000));
    if (err == 0) {
        memset(reply, 0, sizeof *reply);
        memcpy(reply, m->data, m->size < sizeof *reply ? m->size : sizeof *reply);
        err = m->size == sizeof *reply ? reply->result : -EPROTO;
        port_message_free(m);
    }
    kobject_put(&answers->object);
    return err;
}

static int ask_op_as(uint32_t op, const char *name, uint32_t uid, uint32_t agent,
                     struct init_reply *reply)
{
    struct init_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = op;
    if (name != NULL)
        strlcpy(rq.name, name, sizeof rq.name);
    return ask_as(&rq, sizeof rq, 0, uid, agent, reply);
}

/*
 * Audit 16 H1: one message bigger than a request (any program may send to
 * the public "init" port) was answered -EMSGSIZE by the kernel and put
 * back at the front of initk's queue: every later request waited behind
 * it for ever, and process 1 spun on a port that stayed readable. Now
 * any size is read and refused; LIST is answered at once, and process 1
 * is not left busy (its CPU time over the next 2 s stays small).
 */
KTEST(initk_reads_past_an_oversized_message_from_anyone)
{
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000);
    static uint8_t big[PORT_MESSAGE_MAX];
    memset(big, 0x41, sizeof big);
    /* A plain program's: pid 4242, an ordinary account; one just past a
     * request, one of the largest size, both with an answer port. */
    struct init_reply reply;
    int one_past = ask_as(big, sizeof(struct init_request) + 1, 4242, UID_USER, 0, &reply);
    int largest = ask_as(big, sizeof big, 4242, UID_USER, 0, NULL);
    int listed = ask_op_as(INIT_MSG_LIST, NULL, UID_USER, 0, &reply);
    uint32_t total = reply.total;
    uint64_t cpu0 = process_cpu_time_ns(init);
    thread_sleep_ms(2000);
    uint64_t cpu = (process_cpu_time_ns(init) - cpu0) / 1000000;
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(ready);
    KCHECK_EQ(one_past, -EINVAL);       /* read, and refused */
    KCHECK_EQ(largest, 0);              /* (sent) */
    KCHECK_EQ(listed, 0);               /* answered: nothing blocks the queue */
    KCHECK_EQ(total, 1u);
    KCHECK(cpu < 500);                  /* not spinning */
    KCHECK_EQ(code, 0);
}

/*
 * Audit 16 M3 and L2. An agent's program holding an "init" handle - even
 * one working for root - may only look (LIST, STATUS): STOP, START,
 * DISABLE, LOG and POWER are -EACCES, nothing changes, and the log names
 * the rule. And the documented -EALREADY: a STOP of a stopped service, a
 * START of a running one.
 */
KTEST(initk_lets_agents_only_look_and_says_already_when_nothing_changes)
{
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000);
    struct init_reply reply;
    const uint32_t agent = 7;
    int agent_list = ask_op_as(INIT_MSG_LIST, NULL, UID_ROOT, agent, &reply);
    int agent_status = ask_op_as(INIT_MSG_STATUS, "ktsvc", UID_ROOT, agent, &reply);
    int agent_stop = ask_op_as(INIT_MSG_STOP, "ktsvc", UID_ROOT, agent, &reply);
    int agent_disable = ask_op_as(INIT_MSG_DISABLE, "ktsvc", UID_ROOT, agent, &reply);
    int agent_log = ask_op_as(INIT_MSG_LOG, "ktsvc", UID_ROOT, agent, &reply);
    struct init_request power;
    memset(&power, 0, sizeof power);
    power.op = INIT_MSG_POWER;
    power.arg = POWER_OFF;
    int agent_power = ask_as(&power, sizeof power, 0, UID_ROOT, agent, &reply);
    thread_sleep_ms(300);
    bool untouched = !seen("initk: ktsvc: ready -> stopping") &&
                     !seen("stopping the services");
    bool said = seen("no agent grant covers them");
    /* Root itself (no agent): a stop works; a second one changes nothing. */
    int start_ready = ask_op_as(INIT_MSG_START, "ktsvc", UID_ROOT, 0, &reply);
    int stop1 = ask_op_as(INIT_MSG_STOP, "ktsvc", UID_ROOT, 0, &reply);
    bool stopped = wait_seen("initk: ktsvc: stopping -> stopped", 5000);
    int stop2 = ask_op_as(INIT_MSG_STOP, "ktsvc", UID_ROOT, 0, &reply);
    /* An account the kernel couldn't name is nobody's: not root. */
    int unknown = ask_op_as(INIT_MSG_START, "ktsvc", PORT_UID_UNKNOWN, 0, &reply);
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(ready);
    KCHECK_EQ(agent_list, 0);
    KCHECK_EQ(agent_status, 0);
    KCHECK_EQ(agent_stop, -EACCES);
    KCHECK_EQ(agent_disable, -EACCES);
    KCHECK_EQ(agent_log, -EACCES);
    KCHECK_EQ(agent_power, -EACCES);
    KCHECK(untouched);
    KCHECK(said);
    KCHECK_EQ(start_ready, -EALREADY);
    KCHECK_EQ(stop1, 0);
    KCHECK(stopped);
    KCHECK_EQ(stop2, -EALREADY);
    KCHECK_EQ(unknown, -EPERM);
    KCHECK_EQ(code, 0);
}

/*
 * K1433: initk's refusal of an agent's request goes into that agent's own
 * action record (AGENT_SERVICE_REFUSED), named by the kernel as initk's,
 * with the rule; `agents records NAME` shows it. A service initk started
 * (agenttest servicecheck) may make the call, but every malformed one and
 * one for an agent whose message it never took is refused (its exit code
 * 0 says each refusal was the right one).
 */
static bool initk_record_of(uint32_t id, struct agent_record *out)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n && !found; i++) {
        if (r[i].kind == AGENT_RECORD_SERVICE) {
            *out = r[i];
            found = true;
        }
    }
    kfree(r);
    return found;
}

KTEST(initk_puts_its_refusal_of_an_agent_into_the_agents_record)
{
    uint32_t owner = 0, id = 0;
    struct account_entry e;
    if (account_by_name("ktinitkowner", &e))
        owner = e.uid;
    else
        KCHECK_EQ(account_create("ktinitkowner", "initk agent test password 1", &owner), 0);
    KCHECK_EQ(agent_create("ktinitkagent", owner, UID_ROOT, &id), 0);
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\n");
    service("ktcheck", "program = \"agenttest\"\narguments = [\"servicecheck\"]\n"
                       "restart = \"never\"\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000);
    bool checked = wait_seen("ended (exit code 0): finished", 5000);
    struct init_reply reply;
    int stop = ask_op_as(INIT_MSG_STOP, "ktsvc", UID_ROOT, id, &reply);
    struct agent_record r;
    memset(&r, 0, sizeof r);
    bool recorded = false;
    for (int i = 0; i < 40 && !(recorded = initk_record_of(id, &r)); i++)
        thread_sleep_ms(50);
    int code = stop_initk(init, 20000);
    remove_dir();
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);

    KCHECK(ready);
    KCHECK(checked);
    KCHECK_EQ(stop, -EACCES);
    KCHECK(recorded);
    KCHECK_EQ(r.rule, AGENT_RULE_SERVICE);
    KCHECK_EQ(r.result, -EACCES);
    KCHECK_EQ(r.uid, owner);
    KCHECK_EQ(r.pid, 0);                /* as the kernel stamped the message */
    KCHECK(strcmp(r.target, "initk: stop of ktsvc") == 0);
    KCHECK(strstr(r.detail, "only list, status") != NULL);
    KCHECK_EQ(code, 0);
}

/*
 * Audit 16 L8: root's list comes into reach, and a DISABLE arrives before
 * initk's next once-a-second look. Its own write used to be taken as the
 * list's new place, so the list that had come into reach was never read
 * this boot. Now the change is looked at first: the list is read, and
 * what it turns off stops.
 */
KTEST(initk_reads_roots_list_that_came_into_reach_just_before_a_change)
{
    remove_boot_folder();
    fresh_dir();
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\n");
    service("ktother", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000) &&
                 wait_seen("initk: ktother: starting -> ready", 5000);
    thread_sleep_ms(1200);              /* just past a look: the next is ~1 s away */
    vfs_mkdir(BOOT_FOLDER);
    put_file("settings/list.tmp", "[boot]\nktsvc = false\n");
    vfs_rename(BOOT_FOLDER "/list.tmp", BOOT_LIST);
    struct init_reply reply;
    int disabled = ask_op_as(INIT_MSG_DISABLE, "ktother", UID_ROOT, 0, &reply);
    bool reread = wait_seen("came into reach", 4000);
    bool svc_stopped = wait_seen("initk: ktsvc: stopped: disabled at boot in services.conf",
                                 3000);
    int code = stop_initk(init, 20000);
    remove_boot_folder();
    remove_dir();

    KCHECK(ready);
    KCHECK_EQ(disabled, 0);
    KCHECK(reread);
    KCHECK(svc_stopped);
    KCHECK_EQ(code, 0);
}

/*
 * Audit 16 M5: a service with `watchdog = 1` that stops saying it is alive
 * (it pings 5 times, then hangs) is ended and restarted by its policy;
 * one that keeps pinging is left alone.
 */
KTEST(initk_restarts_a_service_that_goes_silent_past_its_watchdog)
{
    fresh_dir();
    service("kthangs", "program = \"spin\"\narguments = [\"alive\", \"200\", \"5\"]\n"
                       "watchdog = 1\nstop_timeout = 1\nrestart = \"always\"\n");
    service("ktpings", "program = \"spin\"\narguments = [\"alive\", \"200\", \"1000000\"]\n"
                       "watchdog = 1\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: kthangs: starting -> ready", 5000) &&
                 wait_seen("initk: ktpings: starting -> ready", 5000);
    bool ended = wait_seen("kthangs: ready -> stopping (did not say it is alive within 1 s", 6000);
    bool restarted = wait_seen("kthangs: waiting to restart -> starting", 6000);
    bool pinger_kept = !seen("ktpings: ready -> stopping");
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(ready);
    KCHECK(ended);
    KCHECK(restarted);
    KCHECK(pinger_kept);
    KCHECK_EQ(code, 0);
}

/*
 * K1430: a service with limits runs in a resource group of its own; one
 * that passes its process, files or memory limit is ended by the kernel
 * and restarted by its rules, the limit named in the log; one within its
 * limits is left alone.
 */
KTEST(initk_restarts_a_service_that_passes_its_limits)
{
    fresh_dir();
    service("ktmanykids", "program = \"spin\"\narguments = [\"tree\", \"5\"]\n"
                          "processes_max = 3\nrestart = \"always\"\n");
    service("ktmanyfiles", "program = \"spin\"\narguments = [\"handles\", \"20\"]\n"
                           "files_max = 8\nrestart = \"always\"\n");
    service("ktleaks", "program = \"spin\"\narguments = [\"grow\", \"5\"]\n"
                       "memory_max_mib = 24\nrestart = \"always\"\n");
    service("ktfits", "program = \"spin\"\narguments = [\"tree\", \"2\"]\n"
                      "processes_max = 3\nfiles_max = 16\nmemory_max_mib = 64\n"
                      "cpu_max_permille = 500\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool kids = wait_seen("ktmanykids: ready -> waiting to restart (ended (passed its process "
                          "limit (3))", 6000);
    bool files = wait_seen("ktmanyfiles: ready -> waiting to restart (ended (passed its files "
                           "limit (8 per process))", 6000);
    bool leaks = wait_seen("ktleaks: ready -> waiting to restart (ended (passed its memory "
                           "limit (24 MiB))", 8000);
    bool restarted = wait_seen("ktmanykids: waiting to restart -> starting", 6000);
    bool fits_ready = seen("initk: ktfits: starting -> ready");
    bool fits_kept = !seen("ktfits: ready ->");
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(kids);
    KCHECK(files);
    KCHECK(leaks);
    KCHECK(restarted);
    KCHECK(fits_ready);
    KCHECK(fits_kept);
    KCHECK_EQ(code, 0);
}

/* initk's wake-ups so far (all its threads); false if it isn't listed. */
static bool initk_wakeups(int64_t pid, uint64_t *wakeups)
{
    struct hwinfo_app_energy *e = kzalloc(sizeof *e);
    if (e == NULL)
        return false;
    process_energy_snapshot(e, 0, true);
    bool found = false;
    for (uint32_t i = 0; i < e->count; i++)
        if (e->apps[i].pid == pid) {
            *wakeups = e->apps[i].wakeups;
            found = true;
        }
    kfree(e);
    return found;
}

/*
 * Audit 16 L3 (K1431): once root's list is where it stays for the boot
 * (here: in the test's folder from the start; on a machine, on a disk or
 * the opened encrypted homes) initk stops looking for it every second: an
 * idle initk sleeps until something happens. Before, it woke once a
 * second for ever. Without a list yet it still looks (the two tests
 * above: the list coming into reach is read).
 */
KTEST(initk_left_alone_stops_looking_for_roots_list_once_it_is_read)
{
    remove_boot_folder();
    fresh_dir();
    vfs_mkdir(BOOT_FOLDER);
    put_file("settings/services.conf", "[boot]\n");
    service("ktsvc", "program = \"spin\"\narguments = [\"sleep\"]\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktsvc: starting -> ready", 5000);
    thread_sleep_ms(1500);              /* settled */
    uint64_t w0 = 0, w1 = 0;
    bool listed0 = initk_wakeups(process_pid(init), &w0);
    uint64_t start = timer_uptime_ms();
    thread_sleep_ms(5000);
    uint64_t elapsed = timer_uptime_ms() - start;
    bool listed1 = initk_wakeups(process_pid(init), &w1);
    kprintf("    idle initk: %llu wake-ups in %llu ms\n", (unsigned long long)(w1 - w0),
            (unsigned long long)elapsed);
    int code = stop_initk(init, 20000);
    remove_boot_folder();
    remove_dir();

    KCHECK(ready);
    KCHECK(listed0 && listed1);
    KCHECK(w1 - w0 <= 1);               /* was one a second: 5 */
    KCHECK_EQ(code, 0);
}

/*
 * K1785: `service --json` and `service --json status NAME` with a real
 * initk - one service ready, one that crashed until initk gave up - as
 * root and as another account (anyone may look, as with the text). The
 * output is one whole object with the keys of docs/JSON_OUTPUT.md, read
 * by /bin/jsoncheck; the states and counts are initk's.
 */
KTEST(service_json_gives_initk_s_answers_whole)
{
    fresh_dir();
    service("ktjfine", "program = \"spin\"\narguments = [\"sleep\"]\n");
    service("ktjcrash", "program = \"crashme\"\narguments = [\"null\"]\nrestart = \"always\"\n"
                        "restart_limit = 2\nrestart_window = 60\n");
    struct process *init = start_initk();
    KCHECK(init != NULL);
    if (init == NULL)
        return;
    bool ready = wait_seen("initk: ktjfine: starting -> ready", 5000);
    bool failed = wait_seen("ktjcrash: ready -> failed", 10000) ||
                  seen("ktjcrash: starting -> failed");
    static const char *const list_keys[] = {
        "command", "version", "services", "name", "state", "restarts", "at_boot", "critical",
        "protected", "session", "network_service", "account_service", "left_out", "ready",
        "failed", "total", "cut", "errors", "ok", NULL,
    };
    static const char *const status_keys[] = {
        "command", "version", "service", "name", "description", "state", "since_ms", "why",
        "pid", "user", "restarts", "last_exit_status", "last_exit", "should_run", "at_boot",
        "at_boot_note", "errors", "ok", NULL,
    };
    const char *list[] = { "service", "--json" };
    const char *status_fine[] = { "service", "--json", "status", "ktjfine" };
    const char *status_crash[] = { "service", "--json", "status", "ktjcrash" };
    const char *status_none[] = { "service", "--json", "status", "ktjnone" };
    struct cred root = CRED_ROOT, user = CRED_USER;
    struct json_run as_root, as_user, fine, crash, none;
    json_run(&root, list, 2, &as_root);
    json_run(&user, list, 2, &as_user);
    json_run(&root, status_fine, 4, &fine);
    json_run(&root, status_crash, 4, &crash);
    json_run(&root, status_none, 4, &none);
    int code = stop_initk(init, 20000);
    remove_dir();

    KCHECK(ready);
    KCHECK(failed);
    KCHECK_EQ(as_root.code, 0);
    KCHECK(as_root.out != NULL && json_run_check(as_root.out, list_keys) == 0);
    KCHECK(as_root.out != NULL &&
           strstr(as_root.out, "{\"name\":\"ktjfine\",\"state\":\"ready\"") != NULL &&
           strstr(as_root.out, "{\"name\":\"ktjcrash\",\"state\":\"failed\"") != NULL &&
           strstr(as_root.out, "\"failed\":1,") != NULL);
    KCHECK_EQ(as_user.code, 0);                 /* anyone may look */
    KCHECK(as_user.out != NULL && json_run_check(as_user.out, list_keys) == 0);
    KCHECK_EQ(fine.code, 0);
    KCHECK(fine.out != NULL && json_run_check(fine.out, status_keys) == 0);
    KCHECK(fine.out != NULL && strstr(fine.out, "\"last_exit\":null") != NULL &&
           strstr(fine.out, "\"should_run\":true") != NULL);
    KCHECK_EQ(crash.code, 0);
    KCHECK(crash.out != NULL && json_run_check(crash.out, status_keys) == 0);
    KCHECK(crash.out != NULL && strstr(crash.out, "\"last_exit\":\"") != NULL &&
           strstr(crash.out, "\"pid\":null") != NULL);
    KCHECK_EQ(none.code, 1);                    /* no such service: said, whole */
    KCHECK(none.out != NULL && strstr(none.out, "no service called ktjnone") != NULL &&
           strstr(none.out, "\"ok\":false}\n") != NULL);
    KCHECK_EQ(code, 0);
    json_run_free(&as_root);
    json_run_free(&as_user);
    json_run_free(&fine);
    json_run_free(&crash);
    json_run_free(&none);
}
