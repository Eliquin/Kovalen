/*
 * loop.c - initk as process 1: the event loop that runs the services
 * (docs/SERVICES.md sections 2, 5 and 6). The decisions are the pure
 * functions of config.c, graph.c and policy.c; this file only carries
 * them out with the kernel's mechanisms and tells the world.
 *
 * ONE LOOP, NO THREADS
 * Everything happens in one thread, in one SYS_HANDLE_WAIT over:
 *   - the "init" port (requests: section 6);
 *   - a process handle for each service's first process (readable when
 *     it ended - no polling, no signals);
 *   - the read end of each service's output pipe (its standard output
 *     and error, written into the kernel log line by line);
 * with a timeout at the earliest deadline (a restart pause, a start or
 * stop timeout, a group to drain). Nothing here blocks anywhere else, so
 * a request is always answered, whatever a service does.
 *
 * WHEN IS A SERVICE "ENDED"?
 * When its whole group is (abi/process.h): its first process ending is
 * the start of that. The rest of the group gets SIGTERM, and SIGKILL
 * after the service's stop_timeout; once the group's count is 0 the
 * policy hears of the end, with the FIRST process's exit code. Group
 * members whose parents ended are process 1's children by then (the
 * kernel adopts orphans), and are collected here like every child.
 *
 * WHAT A SERVICE PRINTS
 * goes to the kernel log as "<service>: <line>", at most
 * OUTPUT_BURST lines per OUTPUT_WINDOW_MS per service (a service printing
 * in a loop must not bury the log); what is dropped is counted and said.
 *
 * EACH SERVICE'S LAST LINES (K148)
 * Every line initk logs about a service (its state changes, its output,
 * the signals it was sent) is also kept for that service, the last
 * INIT_LOG_KEPT of them, and so are the lines its processes wrote with
 * SYS_LOG (abi/log.h): the kernel keeps those with the writer's group,
 * and the loop reads them (LOG_READ) on every pass and when asked. A
 * group is the service's until its next start. INIT_MSG_LOG gives them
 * to root - the Task Manager's Services page, `service log NAME`.
 *
 * STARTING AT BOOT (K148)
 * The service files are on the read-only /res; root's choice of which
 * of them start at boot is a list in root's own Settings
 * (INITK_OVERRIDES_FOLDER/services.conf, initk.h), read once here before
 * initk_prepare and changed by INIT_MSG_ENABLE / DISABLE - root only,
 * never for a service the system needs, and only from the next boot on
 * (a save waits at most LIST_LOCK_WAIT_MS for another's lock: -EBUSY).
 * With encrypted homes root's home is not there at boot; every
 * LIST_LOOK_MS the loop looks whether it came into reach (watch_list)
 * and then reads the list again and stops what it turns off, dependants
 * first (reread_list) - never a service the system needs. Once the list
 * is where it stays (a disk, the opened encrypted homes) the looks stop
 * (list_settled, K1431): an idle initk then sleeps until an event.
 *
 * SHUTDOWN
 * INIT_MSG_POWER (from root, the foreground program or the kernel's own
 * console): nothing starts any more, the services stop in the reverse
 * order of `needs` and `after` (initk_may_stop), each with its stop timeout; then
 * INIT_POWER, and the kernel ends the remaining programs, writes the
 * disks and switches off. A shutdown that takes longer than
 * SHUTDOWN_LIMIT_MS switches off all the same: the person pressed the
 * button. An urgent one (INIT_POWER_URGENT, only from the kernel: the
 * battery empty, heat) gives the services INIT_URGENT_LIMIT_MS in all;
 * an urgent request during a normal shutdown cuts that one short to the
 * same (audit 13): the kernel then saves at once.
 */
#include "abi/accountservice.h"
#include "initk.h"
#include "abi/init.h"
#include "settings.h"
#include "security.h"       /* agent_service_refused (K1433) */

#define OUTPUT_BURST        50          /* log lines per service...       */
#define OUTPUT_WINDOW_MS    10000       /* ...in this long                */
#define OUTPUT_LINE_MAX     160         /* longer lines are cut           */
#define SHUTDOWN_LIMIT_MS   60000
#define REAP_FALLBACK_MS    1000        /* drain checks while a group lingers */
#define BOOT_OPTIONS_MAX    1024
#define LIST_LOCK_WAIT_MS   200         /* root's list: never stall longer */
#define LIST_LOOK_MS        1000        /* has root's list come into reach? */

/* What the loop keeps per service beside the policy's run state. */
struct live {
    int      handle;                    /* process handle, -1 none        */
    int      output;                    /* pipe read end, -1 none         */
    int64_t  group;                     /* 0 none                         */
    int      rgroup;                    /* its resource group's handle, -1
                                           none (K1430: only with limits) */
    bool     first_ended;               /* its first process ended        */
    int      first_code;
    uint64_t drain_kill_ms;             /* SIGKILL the leftovers then; 0 sent */
    char     line[OUTPUT_LINE_MAX + 1];
    size_t   line_length;
    bool     line_cut;
    uint64_t window_start_ms;
    uint32_t window_lines;
    uint32_t dropped_lines;
};

static struct initk_registry registry;   /* big: not on the stack */
static struct live live[INITK_SERVICES_MAX];
/* Where root's list of services turned off at boot is (K148). */
static char overrides_folder[FILE_PATH_MAX];
static char overrides_path[FILE_PATH_MAX];
static bool test_mode;

/* Where the list is now: the volume of its folder (or of the nearest
 * folder above it) and whether the folder and the file are there. A
 * change, with a file there, means it came into reach: read again. */
struct list_place {
    bool known;                         /* a volume could be asked          */
    char device[16];                    /* fs_info's: "" in memory          */
    bool folder, file;
};
static struct list_place list_place;
static uint64_t list_looked_ms;
static bool list_final;                 /* where it stays: no more looks (K1431) */
static int port = -1;
static bool shutting_down;
static bool shutdown_urgent;
static unsigned shutdown_action;
static uint64_t shutdown_deadline_ms;

/* ---------------------------------------------------------- logging -- */

/* A service's last lines (INIT_MSG_LOG): made at its first line. */
struct service_log {
    struct init_log_line lines[INIT_LOG_KEPT];  /* line n at n % INIT_LOG_KEPT */
    uint32_t total;
};
static struct service_log *service_logs[INITK_SERVICES_MAX];
static int64_t last_group[INITK_SERVICES_MAX];  /* kept after it ended; 0 none */
static uint64_t record_cursor;                  /* LOG_READ's */

static void keep_line(size_t i, unsigned level, unsigned from, const char *text, uint64_t ms)
{
    if (i >= INITK_SERVICES_MAX)
        return;
    struct service_log *l = service_logs[i];
    if (l == NULL) {
        l = malloc(sizeof *l);
        if (l == NULL)
            return;                     /* the kernel log still has it */
        memset(l, 0, sizeof *l);
        service_logs[i] = l;
    }
    struct init_log_line *e = &l->lines[l->total % INIT_LOG_KEPT];
    memset(e, 0, sizeof *e);
    e->time_ms = ms;
    e->number = l->total++;
    e->level = (uint8_t)level;
    e->from = (uint8_t)from;
    strlcpy(e->text, text, sizeof e->text);
    /* As the kernel log has it: a service's output can't put an escape
     * sequence on the screen of whoever reads its lines. */
    for (char *c = e->text; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7f)
            *c = '?';
}

/* Into the kernel log; kept for service `service` too (-1: none). */
static void log_text(int service, unsigned level, const char *format, va_list args)
{
    char text[INIT_LOG_LINE_MAX + 1];
    size_t n = vsnprintf(text, sizeof text, format, args);
    if (n == 0)
        return;
    if (init_log(level, text) < 0)
        printf("%s\n", text);           /* not process 1 (impossible): the console */
    if (service >= 0)
        keep_line((size_t)service, level, INIT_LOG_FROM_INITK, text, uptime_ms());
}

static void log_line(unsigned level, const char *format, ...) PRINTF_FORMAT(2, 3);
static void log_about(size_t i, unsigned level, const char *format, ...) PRINTF_FORMAT(3, 4);

static void log_line(unsigned level, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    log_text(-1, level, format, args);
    va_end(args);
}

static void log_about(size_t i, unsigned level, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    log_text((int)i, level, format, args);
    va_end(args);
}

/* The lines the services' processes wrote with SYS_LOG since the last
 * look, each to the service whose group wrote it. */
static void collect_service_lines(void)
{
    static struct log_record records[16];
    for (unsigned pass = 0; pass < LOG_RECORDS_KEPT / 16; pass++) {
        long n = log_read(&record_cursor, records, 16);
        for (long k = 0; k < n; k++) {
            const struct log_record *r = &records[k];
            for (size_t i = 0; r->group > 0 && i < registry.count; i++) {
                if (last_group[i] != r->group)
                    continue;
                char text[INIT_LOG_TEXT_SIZE];
                snprintf(text, sizeof text, "%.*s[%ld]: %.*s", (int)sizeof r->name, r->name,
                         (long)r->pid, (int)sizeof r->text, r->text);
                unsigned level = r->level == LOG_PROBLEM ? INIT_LOG_FAIL
                               : r->level == LOG_WARNING ? INIT_LOG_WARN : INIT_LOG_INFO;
                keep_line(i, level, INIT_LOG_FROM_SERVICE, text, r->time_ms);
                break;
            }
        }
        if (n < 16)
            return;
    }
}

/* Carry out what one policy event asked for. */
static void apply(size_t i, const struct initk_step *step)
{
    struct initk_service *s = &registry.services[i];
    for (unsigned k = 0; k < step->lines; k++) {
        unsigned level = INIT_LOG_INFO;
        if (step->changed && step->to == INITK_FAILED)
            level = INIT_LOG_FAIL;
        else if (step->changed && step->to == INITK_READY)
            level = INIT_LOG_OK;
        else if (step->changed && step->to == INITK_WAITING)
            level = INIT_LOG_WARN;
        log_about(i, level, "initk: %s", step->line[k]);
    }
    if (step->action != INITK_ACTION_NONE && live[i].group > 0) {
        int sig = step->action == INITK_ACTION_KILL ? SIGKILL : SIGTERM;
        long n = process_group_signal(live[i].group, sig);
        if (n < 0)
            log_about(i, INIT_LOG_WARN, "initk: %s: %s to its processes: %s", s->name,
                     sig == SIGKILL ? "SIGKILL" : "SIGTERM", error_name((int)-n));
    }
    if (step->outcome == INITK_OUTCOME_RESCUE) {
        char reason[INIT_LOG_LINE_MAX];
        snprintf(reason, sizeof reason, "the critical service %s failed: %s", s->name,
                 s->run.why);
        log_about(i, INIT_LOG_FAIL, "initk: %s; the system can't work without it", reason);
        int err = init_rescue(reason);
        if (err < 0)
            log_line(INIT_LOG_FAIL, "initk: the rescue console could not be opened: %s",
                     error_name(-err));
    } else if (step->outcome == INITK_OUTCOME_DEGRADED) {
        log_about(i, INIT_LOG_WARN, "initk: the optional service %s failed; the system goes on "
                 "without it", s->name);
    }
}

/* ------------------------------------------------------ the services -- */

/* The account a service runs as: its numbers, or false. */
static bool account_numbers(const char *name, uint32_t *uid, uint32_t *gid)
{
    /* People and the service accounts (netk ...): the whole directory. */
    static struct account_entry accounts[ACCOUNT_SVC_DIRECTORY_MAX];
    long n = account_list(accounts, ACCOUNT_SVC_DIRECTORY_MAX);
    for (long k = 0; k < n; k++) {
        if (strncmp(accounts[k].name, name, sizeof accounts[k].name) == 0) {
            *uid = accounts[k].uid;
            *gid = accounts[k].gid;
            return true;
        }
    }
    return false;
}

static void forget_live(size_t i)
{
    struct live *l = &live[i];
    if (l->handle >= 0)
        handle_close(l->handle);
    if (l->output >= 0)
        handle_close(l->output);
    if (l->rgroup >= 0)
        handle_close(l->rgroup);
    memset(l, 0, sizeof *l);
    l->handle = -1;
    l->output = -1;
    l->rgroup = -1;
}

/*
 * A service with limits (K1430) runs in a resource group of its own: the
 * memory, process and files limits with END ON LIMIT, so the kernel ends
 * the whole service when one refuses it (check_drained then asks which),
 * and the CPU cap, which only holds it back. The handle, or the error:
 * a service whose limits can't be set is not started without them.
 */
/* `end`: the group ends when a limit refuses (END ON LIMIT). Not for a
 * service the kernel never kills (securityk, accountk): the kernel refuses
 * END ON LIMIT for their group (review of K1430, L4), so their limits are
 * plain refusals, the error only. */
static int make_limits_group(const struct initk_service *s, bool end)
{
    struct process_rgroup_limits limits = {
        .memory_bytes = (uint64_t)s->memory_max_mib << 20,
        .cpu_permille = s->cpu_max_permille,
    };
    strlcpy(limits.name, s->name, sizeof limits.name);
    int group = rgroup_create(&limits);
    if (group < 0)
        return group;
    struct process_rgroup_more_limits more = {
        .processes_max = s->processes_max, .handles_max = s->files_max,
        .flags = end ? PROCESS_RGROUP_END_ON_LIMIT : 0,
    };
    int err = rgroup_set_more_limits(group, &more);
    if (err < 0) {
        handle_close(group);
        return err;
    }
    return group;
}

static void start_service(size_t i, uint64_t now)
{
    struct initk_service *s = &registry.services[i];
    struct initk_step step;
    forget_live(i);

    uint32_t uid, gid;
    if (!account_numbers(s->user, &uid, &gid)) {
        if (initk_on_spawn_failed(s, -ENOENT, now, &step))
            apply(i, &step);
        log_about(i, INIT_LOG_FAIL, "initk: %s: there is no account '%s'", s->name, s->user);
        return;
    }
    const char *argv[SPAWN_MAX_ARGS];
    size_t argc = initk_argv(s, argv, SPAWN_MAX_ARGS);

    /* Its output and errors: a pipe whose read end the loop watches. */
    int ends[2] = { -1, -1 };
    int err = pipe_create(ends, 0);
    /* Process 1 must never block on a read (audit 16 L9): a read end that
     * can't be made non-blocking is not used - the service writes to the
     * console instead, as without a pipe. Set before the spawn, so the
     * child never holds a write end nobody reads. */
    if (err == 0) {
        err = pipe_set_flags(ends[0], PIPE_NONBLOCK);
        if (err < 0) {
            handle_close(ends[0]);
            handle_close(ends[1]);
            ends[0] = ends[1] = -1;
        }
    }
    if (err < 0)
        log_about(i, INIT_LOG_WARN, "initk: %s: no pipe for its output (%s); it writes to the "
                 "console", s->name, error_name(-err));
    uint32_t flags = PROCESS_SPAWN_NEW_GROUP;
    /* The kernel's protected flag is securityk's alone; the account
     * service is protected by its role (the kernel protects whoever holds
     * the account-service channel), and asking for both is refused. */
    if (s->protect && s->role != INITK_ROLE_ACCOUNTS)
        flags |= PROCESS_SPAWN_PROTECTED;
    if (s->role == INITK_ROLE_SESSION)
        flags |= PROCESS_SPAWN_SESSION_MANAGER;
    if (s->role == INITK_ROLE_NET)
        flags |= PROCESS_SPAWN_NET_SERVICE;
    if (s->role == INITK_ROLE_ACCOUNTS)
        flags |= PROCESS_SPAWN_ACCOUNT_SERVICE;
    if (s->role == INITK_ROLE_DISKS)
        flags |= PROCESS_SPAWN_DISK_SERVICE;
    struct process_spawn request = {
        .program = (uint64_t)(uintptr_t)argv[0], .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc, .cwd = (uint64_t)(uintptr_t)"/",
        .std = { PIPE_SPAWN_INHERIT, ends[1] >= 0 ? ends[1] : PIPE_SPAWN_INHERIT,
                 ends[1] >= 0 ? ends[1] : PIPE_SPAWN_INHERIT },
        .flags = flags, .uid = uid, .gid = gid,
    };
    struct process_spawned spawned;
    int64_t pid;
    int group = -1;
    if (initk_has_limits(s)) {
        group = make_limits_group(s, !(flags & (PROCESS_SPAWN_PROTECTED |
                                                PROCESS_SPAWN_ACCOUNT_SERVICE)));
        if (group < 0) {
            pid = group;
            log_about(i, INIT_LOG_FAIL, "initk: %s: its limits can't be set (%s): not started "
                     "without them", s->name, error_name(-group));
        } else {
            struct process_spawn_env in_group = { .spawn = request };
            pid = rgroup_spawn(&in_group, group, &spawned);
        }
    } else {
        pid = process_spawn(&request, &spawned);
    }
    if (ends[1] >= 0)
        handle_close(ends[1]);          /* the child has its own now */
    if (pid < 0) {
        if (group >= 0)
            handle_close(group);
        if (ends[0] >= 0)
            handle_close(ends[0]);
        if (initk_on_spawn_failed(s, (int)pid, now, &step))
            apply(i, &step);
        return;
    }
    struct live *l = &live[i];
    l->handle = spawned.handle;
    l->group = spawned.group;
    l->rgroup = group;
    last_group[i] = spawned.group;
    l->output = ends[0];                /* (non-blocking already) */
    if (initk_on_started(s, pid, now, &step))
        apply(i, &step);
}

/* Its output: whole lines into the log, within the burst limit. */
static void emit_output_line(size_t i, uint64_t now)
{
    struct live *l = &live[i];
    if (now - l->window_start_ms >= OUTPUT_WINDOW_MS) {
        if (l->dropped_lines > 0)
            log_about(i, INIT_LOG_WARN, "%s: (%u more lines not logged: it printed too much)",
                     registry.services[i].name, l->dropped_lines);
        l->window_start_ms = now;
        l->window_lines = 0;
        l->dropped_lines = 0;
    }
    if (l->window_lines < OUTPUT_BURST) {
        l->window_lines++;
        l->line[l->line_length] = '\0';
        log_about(i, INIT_LOG_INFO, "%s: %s%s", registry.services[i].name, l->line,
                 l->line_cut ? "..." : "");
    } else {
        l->dropped_lines++;
    }
    l->line_length = 0;
    l->line_cut = false;
}

/*
 * One pass reads at most this much of one service's output, and takes at
 * most this many requests from the port: a service that never stops
 * writing, or a client that keeps sending, must not keep process 1 from
 * everything else (exits, deadlines, shutdown, the other services). What
 * is left waits in the pipe or the port, which stay ready (syscall.h,
 * struct handle_wait), so the next pass goes on with it - nothing is
 * dropped. The log's own limit (OUTPUT_BURST) is separate.
 */
#define OUTPUT_PASS_CHUNKS   16         /* 16 x 512 bytes = 8 KiB a pass */
#define PORT_PASS_MESSAGES   16

/* `all`: to the end (its last words: nobody writes any more, and a pipe
 * holds at most PIPE_BUFFER_SIZE), else one pass's worth. */
static void read_output(size_t i, uint64_t now, bool all)
{
    struct live *l = &live[i];
    char chunk[512];
    for (unsigned pass = 0; all || pass < OUTPUT_PASS_CHUNKS; pass++) {
        long n = file_read(l->output, chunk, sizeof chunk);
        if (n <= 0) {
            if (n == 0 || (n < 0 && n != -EAGAIN)) {
                if (l->line_length > 0)
                    emit_output_line(i, now);
                handle_close(l->output);
                l->output = -1;
            }
            break;
        }
        for (long k = 0; k < n; k++) {
            char c = chunk[k];
            if (c == '\n') {
                emit_output_line(i, now);
            } else if (c == '\r') {
                continue;
            } else if (l->line_length < OUTPUT_LINE_MAX) {
                l->line[l->line_length++] = c;
            } else {
                l->line_cut = true;
            }
        }
    }
}

/* Its first process ended: drain the rest of its group. */
static void first_process_ended(size_t i, uint64_t now)
{
    struct live *l = &live[i];
    struct process_status st;
    int code = EXIT_KILLED;
    if (process_status(l->handle, &st) == 0 && st.state == PROCESS_STATUS_ENDED)
        code = st.exit_code;
    handle_close(l->handle);
    l->handle = -1;
    l->first_ended = true;
    l->first_code = code;
    if (l->group > 0 && process_group_count(l->group) > 0) {
        process_group_signal(l->group, SIGTERM);
        l->drain_kill_ms = now + (uint64_t)registry.services[i].stop_timeout_s * 1000;
    }
}

/* A drained group is the end of the service. True if it ended now. */
static bool check_drained(size_t i, uint64_t now)
{
    struct live *l = &live[i];
    if (!l->first_ended)
        return false;
    long left = l->group > 0 ? process_group_count(l->group) : 0;
    if (left > 0) {
        if (l->drain_kill_ms != 0 && now >= l->drain_kill_ms) {
            log_about(i, INIT_LOG_WARN, "initk: %s: %ld process(es) still running %u s after its "
                     "first one ended: SIGKILL", registry.services[i].name, left,
                     registry.services[i].stop_timeout_s);
            process_group_signal(l->group, SIGKILL);
            l->drain_kill_ms = 0;
        }
        return false;
    }
    if (l->output >= 0)
        read_output(i, now, true);      /* its last words */
    int code = l->first_code;
    /* Ended by the kernel at one of its limits (K1430)? Then that is
     * why, not the kill it took. */
    char cause[INITK_REASON_SIZE / 2];
    long passed = l->rgroup >= 0 ? rgroup_passed(l->rgroup) : 0;
    if (passed > 0)
        initk_limit_text(&registry.services[i], (uint32_t)passed, cause, sizeof cause);
    forget_live(i);
    struct initk_step step;
    if (initk_on_exit_because(&registry.services[i], code, passed > 0 ? cause : NULL, now,
                              &step))
        apply(i, &step);
    return true;
}

/* Collect every ended child: services' first processes (their handles
 * keep the exit codes) and adopted orphans alike. */
static void reap(void)
{
    int code;
    while (wait_any(&code, WAIT_NO_HANG) > 0)
        ;
}

/* ---------------------------------------------------------- requests -- */

/* The asker's group, from the kernel (INIT_MSG_READY: is it one of a
 * starting service's processes?), while it still runs. pid 0 is the
 * kernel itself (its console's shutdown). Its ACCOUNT is never taken from
 * the pid: the kernel stamps every message with the sender's uid and
 * agent as it sent it (SYS_PORT_RECEIVE_WHO), and a pid can be reused by
 * another account's program once the sender has ended (audit 16). */
static bool asker_group(int64_t pid, int64_t *group)
{
    if (pid == 0) {
        *group = 0;
        return true;
    }
    int h = process_open(pid);
    if (h < 0)
        return false;
    struct process_status st;
    bool ok = process_status(h, &st) == 0 && st.state == PROCESS_STATUS_RUNNING;
    handle_close(h);
    if (ok)
        *group = st.group;
    return ok;
}

static bool in_foreground(int64_t pid)
{
    static struct process_entry entries[PROCESS_LIST_MAX];
    long n = process_list(entries, PROCESS_LIST_MAX);
    for (long k = 0; k < n; k++)
        if (entries[k].pid == pid)
            return (entries[k].flags & PROCESS_ENTRY_FOREGROUND) != 0;
    return false;
}

static uint8_t abi_state(enum initk_state state)
{
    switch (state) {
    case INITK_STOPPED:  return INIT_STATE_STOPPED;
    case INITK_STARTING: return INIT_STATE_STARTING;
    case INITK_READY:    return INIT_STATE_READY;
    case INITK_STOPPING: return INIT_STATE_STOPPING;
    case INITK_WAITING:  return INIT_STATE_WAITING;
    default:             return INIT_STATE_FAILED;
    }
}

static uint8_t abi_flags(const struct initk_service *s)
{
    uint8_t f = 0;
    if (s->critical)
        f |= INIT_SERVICE_CRITICAL;
    if (s->protect)
        f |= INIT_SERVICE_PROTECTED;
    if (s->role == INITK_ROLE_SESSION)
        f |= INIT_SERVICE_SESSION;
    if (s->role == INITK_ROLE_NET)
        f |= INIT_SERVICE_NET;
    if (s->role == INITK_ROLE_ACCOUNTS)
        f |= INIT_SERVICE_ACCOUNTS;
    if (s->exclusion != INITK_INCLUDED)
        f |= INIT_SERVICE_LEFT_OUT;
    if (s->run.wanted)
        f |= INIT_SERVICE_WANTED;
    if (s->run.has_exited)
        f |= INIT_SERVICE_EXITED;
    return f;
}

/* ------------------------------------------- root's list's place -- */

static void look_at_list(struct list_place *p)
{
    memset(p, 0, sizeof *p);
    struct file_info info;
    p->folder = file_stat(overrides_folder, &info) == 0 && info.type == FILE_TYPE_DIR;
    p->file = file_stat(overrides_path, &info) == 0;
    /* The folder, else /home/root, else /home: the volume root's home is
     * on even before root saved anything. */
    char where[FILE_PATH_MAX];
    strlcpy(where, overrides_folder, sizeof where);
    for (int up = 0; up < 3; up++) {
        struct fs_info fs;
        if (fs_info(where, &fs) == 0) {
            p->known = true;
            strlcpy(p->device, fs.device, sizeof p->device);
            return;
        }
        char *slash = strrchr(where, '/');
        if (slash == NULL || slash == where)
            return;
        *slash = '\0';
    }
}

/* INIT_BOOT_LIST_*: whether a change to the list will last. */
static uint8_t boot_list_kind(void)
{
    if (test_mode)
        return INIT_BOOT_LIST_DISK;     /* the test's folder stands for a disk */
    struct list_place p;
    look_at_list(&p);
    struct login_info info;
    bool in_memory = login_info(&info) == 0 && (info.flags & LOGIN_FLAG_IN_MEMORY);
    return initk_boot_list_kind(p.known, p.device, in_memory);
}

/* The same, for the log line of a change ("" when it simply lasts). */
static const char *boot_list_note(void)
{
    switch (boot_list_kind()) {
    case INIT_BOOT_LIST_ENCRYPTED:
        return "; with encrypted homes it counts once they open, at each boot's first login";
    case INIT_BOOT_LIST_MEMORY:
        return "; but root's home is in memory and forgotten at shutdown: it won't last "
               "past this boot";
    case INIT_BOOT_LIST_LOCKED:
        return "; but root's home is not open yet: the change is lost when the encrypted "
               "homes open";
    default:
        return "";
    }
}

static uint8_t abi_boot(const struct initk_service *s)
{
    return s->required ? INIT_BOOT_REQUIRED : s->boot_off ? INIT_BOOT_DISABLED
                                                          : INIT_BOOT_ENABLED;
}

/*
 * Root's list (K148): `name` starts at boot (`on`) or not, written with
 * the settings library (atomic, merged with what is there: root may have
 * edited the file by hand meanwhile). On: its line goes, so the default -
 * it starts - counts again. The folder is made when it is missing.
 */
static int write_boot_choice(const char *name, bool on)
{
    struct settings *st = settings_open_in(overrides_folder, INITK_OVERRIDES_DOMAIN);
    if (st == NULL)
        return -ENOMEM;
    /* Someone else saving it (root's editor): don't stall every service
     * for seconds - say -EBUSY and let root try again. */
    settings_set_lock_wait(st, LIST_LOCK_WAIT_MS);
    int err = on ? settings_remove(st, INITK_OVERRIDES_SECTION, name)
                 : settings_set_bool(st, INITK_OVERRIDES_SECTION, name, false);
    if (err == 0) {
        err = settings_save(st);
        if (err == -ENOENT && dir_create(overrides_folder) == 0)
            err = settings_save(st);
    }
    settings_close(st);
    return err;
}

/* "process 12", or `kernel` for pid 0 (a request the kernel sent). */
static void asker_text(int64_t pid, const char *kernel, char *out, size_t size)
{
    if (pid == 0)
        snprintf(out, size, "%s", kernel);
    else
        snprintf(out, size, "process %ld", (long)pid);
}

static void begin_shutdown(unsigned action, bool urgent, uint64_t now, int64_t asker_pid)
{
    shutting_down = true;
    shutdown_urgent = urgent;
    shutdown_action = action;
    shutdown_deadline_ms = now + (urgent ? INIT_URGENT_LIMIT_MS : SHUTDOWN_LIMIT_MS);
    char who[48];
    asker_text(asker_pid, "the kernel", who, sizeof who);
    log_line(INIT_LOG_INFO, "initk: %s%s asked for by %s: stopping the services (at most %d s)",
             urgent ? "urgent " : "", action == POWER_RESTART ? "restart" : "shutdown", who,
             (urgent ? INIT_URGENT_LIMIT_MS : SHUTDOWN_LIMIT_MS) / 1000);
    initk_begin_shutdown(&registry);
}

/* An urgent request while a shutdown is on its way: it can't wait the
 * rest of the normal limit (the battery ran out meanwhile). */
static void hurry_shutdown(uint64_t now)
{
    if (shutdown_urgent)
        return;
    shutdown_urgent = true;
    if (shutdown_deadline_ms > now + INIT_URGENT_LIMIT_MS)
        shutdown_deadline_ms = now + INIT_URGENT_LIMIT_MS;
    log_line(INIT_LOG_WARN, "initk: the shutdown became urgent: the services get at most %d s "
             "more", INIT_URGENT_LIMIT_MS / 1000);
}

static void watch_list(uint64_t now, bool now_please);

/* What an agent may ask of initk (audit 16, AI.md 3.1: narrow, explicit
 * permissions): only to look. Starting, stopping, restarting, the boot
 * list, a service's log lines (root's) and the power are the person's -
 * no agent grant covers them, whoever the agent works for. */
static bool agent_may(uint32_t op)
{
    return op == INIT_MSG_LIST || op == INIT_MSG_STATUS;
}

static const char *op_name(uint32_t op)
{
    switch (op) {
    case INIT_MSG_READY:   return "ready";
    case INIT_MSG_ALIVE:   return "alive";
    case INIT_MSG_START:   return "start";
    case INIT_MSG_STOP:    return "stop";
    case INIT_MSG_RESTART: return "restart";
    case INIT_MSG_ENABLE:  return "enable";
    case INIT_MSG_DISABLE: return "disable";
    case INIT_MSG_LOG:     return "log";
    case INIT_MSG_POWER:   return "power";
    default:               return "an unknown request";
    }
}

static void handle_request(const struct init_request *rq, size_t size,
                           const struct port_message_who *info, uint64_t now)
{
    struct init_reply reply;
    memset(&reply, 0, sizeof reply);
    reply.op = size >= sizeof(uint32_t) ? rq->op : 0;
    /* The account as the kernel stamped it when the message was sent;
     * PORT_UID_UNKNOWN (UINT32_MAX) is nobody's. */
    uint32_t uid = info->sender_uid;
    int64_t group = 0;
    bool known = asker_group(info->sender_pid, &group);
    int result = 0;
    int i = -1;
    char name[INIT_SERVICE_NAME_SIZE];

    if (size != sizeof *rq) {
        result = -EINVAL;
        goto answer;
    }
    if (info->sender_agent != 0 && !agent_may(rq->op)) {
        /* Said with the rule that decided: the record a person (or a log
         * reader) can see - at most one line a second, so an agent that
         * keeps asking can't flood the log (the rest are counted). */
        result = -EACCES;
        /* Into the agent's own action record too (K1433): `agents
         * records NAME` shows it beside the kernel's refusals. The
         * kernel holds it to one record per message the agent sent, so
         * this is never a way to write into an agent's record unasked. */
        {
            char what[AGENT_REFUSAL_WHAT_MAX];
            char shown_name[INIT_SERVICE_NAME_SIZE];
            memcpy(shown_name, rq->name, sizeof shown_name);
            shown_name[sizeof shown_name - 1] = '\0';
            snprintf(what, sizeof what, "%s%s%s", op_name(rq->op),
                     shown_name[0] != '\0' ? " of " : "", shown_name);
            agent_service_refused(info->sender_agent, info->sender_pid, -EACCES, what,
                                  "services are the person's: only list, status");
        }
        static uint64_t said_ms;
        static unsigned quiet;
        if (said_ms != 0 && now - said_ms < 1000) {
            quiet++;
            goto answer;
        }
        said_ms = now != 0 ? now : 1;
        char shown[INIT_SERVICE_NAME_SIZE];
        memcpy(shown, rq->name, sizeof shown);
        shown[sizeof shown - 1] = '\0';
        for (char *c = shown; *c != '\0'; c++)
            if ((unsigned char)*c < 0x20 || *c == 0x7f)
                *c = '?';
        log_line(INIT_LOG_WARN, "initk: refused %s%s%s from process %ld, agent %u: services "
                 "are the person's; no agent grant covers them (only list and status)%s",
                 op_name(rq->op), shown[0] != '\0' ? " of " : "", shown,
                 (long)info->sender_pid, info->sender_agent,
                 quiet > 0 ? " (and more refused meanwhile)" : "");
        quiet = 0;
        goto answer;
    }
    memcpy(name, rq->name, sizeof name);
    if (name[sizeof name - 1] != '\0') {
        result = -EINVAL;
        goto answer;
    }
    if (rq->op != INIT_MSG_LIST && rq->op != INIT_MSG_POWER && rq->op != INIT_MSG_READY &&
        rq->op != INIT_MSG_ALIVE) {
        i = initk_find(&registry, name);
        if (i < 0) {
            result = -ENOENT;
            goto answer;
        }
    }
    bool root = uid == 0;
    struct initk_step step;
    char why[96];
    switch (rq->op) {
    case INIT_MSG_READY: {
        /* From a process of a starting service's group. */
        result = -EPERM;
        for (size_t k = 0; known && group > 0 && k < registry.count; k++) {
            if (live[k].group == group) {
                result = 0;
                if (initk_on_ready(&registry.services[k], now, &step))
                    apply(k, &step);
                break;
            }
        }
        break;
    }
    case INIT_MSG_ALIVE: {
        /* The watchdog's ping (audit 16 M5): from a process of a service's
         * group, like READY. */
        result = -EPERM;
        for (size_t k = 0; known && group > 0 && k < registry.count; k++) {
            if (live[k].group == group) {
                result = 0;
                initk_on_alive(&registry.services[k], now);
                break;
            }
        }
        break;
    }
    case INIT_MSG_LIST: {
        reply.total = (uint32_t)registry.count;
        for (size_t k = rq->arg; k < registry.count && reply.count < INIT_LIST_PAGE; k++) {
            const struct initk_service *s = &registry.services[k];
            struct init_service_brief *b = &reply.list[reply.count++];
            strlcpy(b->name, s->name, sizeof b->name);
            b->state = abi_state(s->run.state);
            b->flags = abi_flags(s);
            b->boot = abi_boot(s);
            b->restarts = s->run.restarts;
        }
        break;
    }
    case INIT_MSG_STATUS: {
        const struct initk_service *s = &registry.services[i];
        struct init_service_status *st = &reply.status;
        strlcpy(st->name, s->name, sizeof st->name);
        strlcpy(st->description, s->description, sizeof st->description);
        strlcpy(st->why, s->exclusion != INITK_INCLUDED && s->run.why[0] == '\0'
                             ? s->excluded_why : s->run.why, sizeof st->why);
        st->pid = s->run.pid;
        st->since_ms = s->run.since_ms;
        st->restarts = s->run.restarts;
        st->last_exit = s->run.has_exited ? s->run.last_exit : 0;
        st->state = abi_state(s->run.state);
        st->flags = abi_flags(s);
        st->boot = abi_boot(s);
        st->boot_list = boot_list_kind();
        strlcpy(st->user, s->user, sizeof st->user);
        break;
    }
    case INIT_MSG_ENABLE:
    case INIT_MSG_DISABLE: {
        /* Root's list of services turned off at boot (K148): root's alone,
         * and never a service the system needs. From the next boot on. */
        struct initk_service *s = &registry.services[i];
        bool on = rq->op == INIT_MSG_ENABLE;
        if (!root || (!on && s->required)) {
            result = -EPERM;
            break;
        }
        /* A change of the list's place since the last look (the homes
         * opened a moment ago) is taken first: after our own write below
         * it could not be told from it any more, and the list that came
         * into reach would not be read this boot (audit 16 L8). */
        watch_list(now, true);
        result = write_boot_choice(s->name, on);
        char who[48];
        asker_text(info->sender_pid, "the kernel", who, sizeof who);
        if (result < 0) {
            log_about((size_t)i, INIT_LOG_WARN, "initk: %s: root's list of services turned "
                      "off at boot could not be written (%s)", s->name, error_name(-result));
            break;
        }
        if (s->boot_off != !on)
            log_about((size_t)i, INIT_LOG_INFO, "initk: %s: %s at boot from the next boot on "
                      "(asked for by %s)%s", s->name, on ? "starts" : "does not start", who,
                      boot_list_note());
        s->boot_off = !on;
        look_at_list(&list_place);      /* our own write: not "came into reach" */
        break;
    }
    case INIT_MSG_START:
    case INIT_MSG_STOP:
    case INIT_MSG_RESTART: {
        if (!root) {
            result = -EPERM;
            break;
        }
        if (shutting_down) {
            result = -EBUSY;
            break;
        }
        struct initk_service *s = &registry.services[i];
        if (s->exclusion != INITK_INCLUDED) {
            result = -EINVAL;           /* left out of this boot: its why says why */
            break;
        }
        if (s->protect && rq->op != INIT_MSG_START) {
            /* S4: nobody stops the protected security service, root
             * included; only a shutdown does (or service.securityk=off at boot). */
            result = -EPERM;
            break;
        }
        char who[48];
        asker_text(info->sender_pid, "the kernel", who, sizeof who);
        snprintf(why, sizeof why, "%s asked for by %s",
                 rq->op == INIT_MSG_START ? "start" : rq->op == INIT_MSG_STOP ? "stop"
                                                                              : "restart", who);
        bool changed;
        if (rq->op == INIT_MSG_START)
            changed = initk_on_start_request(s, why, now, &step);
        else if (rq->op == INIT_MSG_STOP)
            changed = initk_on_stop_request(s, why, now, &step);
        else
            changed = initk_on_restart_request(s, why, now, &step);
        if (changed)
            apply((size_t)i, &step);
        else if (rq->op != INIT_MSG_RESTART)
            result = -EALREADY;
        break;
    }
    case INIT_MSG_LOG: {
        /* The kernel log is root's; so is a service's share of it. */
        if (!root) {
            result = -EPERM;
            break;
        }
        collect_service_lines();
        const struct service_log *l = service_logs[i];
        uint32_t total = l != NULL ? l->total : 0;
        uint32_t oldest = total > INIT_LOG_KEPT ? total - INIT_LOG_KEPT : 0;
        uint32_t want = rq->arg < oldest ? oldest : rq->arg;
        reply.total = total;
        if (want < total) {
            reply.count = 1;
            reply.log = l->lines[want % INIT_LOG_KEPT];
        }
        break;
    }
    case INIT_MSG_POWER: {
        /* Urgent only from the kernel itself (its power policy): a
         * program can't shorten the services' time to save. */
        bool urgent = (rq->arg & INIT_POWER_URGENT) != 0;
        unsigned action = rq->arg & ~INIT_POWER_URGENT;
        if ((action != POWER_OFF && action != POWER_RESTART) ||
            (urgent && info->sender_pid != 0)) {
            result = -EINVAL;
            break;
        }
        if (!root && !(known && in_foreground(info->sender_pid))) {
            result = -EPERM;
            break;
        }
        if (shutting_down) {
            if (urgent)
                hurry_shutdown(now);
            result = -EBUSY;
            break;
        }
        begin_shutdown(action, urgent, now, info->sender_pid);
        break;
    }
    default:
        result = -EINVAL;
        break;
    }

answer:
    reply.result = result;
    if (info->handle >= 0) {
        port_send(info->handle, &reply, sizeof reply, -1, 0);
        handle_close(info->handle);
    }
}

/*
 * Up to PORT_PASS_MESSAGES requests. The buffer takes the largest message
 * any port carries (audit 16 H1): a message bigger than the buffer would
 * be answered -EMSGSIZE and put back at the FRONT of the queue, so one
 * oversized message from anyone (the port is public) would block every
 * request behind it and keep the port readable - process 1 spinning for
 * the rest of the boot. Every size arrives here; handle_request answers
 * any but a request's own with -EINVAL (and closes what came with it).
 */
static void drain_port(uint64_t now)
{
    static union {
        struct init_request rq;
        uint8_t bytes[PORT_MESSAGE_MAX];
    } in;
    _Static_assert(sizeof(struct init_request) <= PORT_MESSAGE_MAX, "a request fits a port");
    for (unsigned k = 0; k < PORT_PASS_MESSAGES; k++) {
        struct port_message_who info;
        long n = port_receive_who(port, in.bytes, sizeof in.bytes, &info, 0);
        if (n < 0) {
            /* Empty now (-ETIMEDOUT/-EAGAIN), or a failure: never the
             * same message again and again (it can't be too big). */
            if (n != -ETIMEDOUT && n != -EAGAIN && n != -EINTR)
                log_line(INIT_LOG_WARN, "initk: reading a request failed (%s)",
                         error_name((int)-n));
            return;
        }
        handle_request(&in.rq, (size_t)n, &info, now);
    }
}

/* ------------------------------------------------------------- setup -- */

static void log_problems_from(size_t first)
{
    for (size_t k = first; k < registry.problem_count; k++) {
        const struct initk_problem *p = &registry.problems[k];
        unsigned level = p->severity == INITK_ERROR ? INIT_LOG_FAIL : INIT_LOG_WARN;
        const char *kind = p->severity == INITK_ERROR ? "error" : "warning";
        if (p->file[0] == '\0')
            log_line(level, "initk: %s: %s", kind, p->message);
        else if (p->line == 0)
            log_line(level, "initk: %s: %s: %s", p->file, kind, p->message);
        else
            log_line(level, "initk: %s, line %u: %s: %s", p->file, p->line, kind, p->message);
    }
}

static void log_problems(void)
{
    log_problems_from(0);
    if (registry.problems_dropped > 0)
        log_line(INIT_LOG_FAIL, "initk: ... and %zu more problems", registry.problems_dropped);
    for (size_t k = 0; k < registry.count; k++) {
        const struct initk_service *s = &registry.services[k];
        if (s->exclusion != INITK_INCLUDED)
            log_about(k, s->run.state == INITK_FAILED ? INIT_LOG_FAIL : INIT_LOG_WARN,
                      "initk: %s is not started: %s", s->name, s->excluded_why);
    }
}

/* The boot options. The old names of the security service's switch
 * (securityk=off, securityd=off) were accepted for one version and are
 * gone (K1432): only service.securityk=off turns it off now; the old
 * words are ordinary unknown options. */
static void boot_options(char *out, size_t size)
{
    long n = init_boot_options(out, size);
    if (n < 0) {
        log_line(INIT_LOG_WARN, "initk: can't read the boot options (%s); using none",
                 error_name((int)-n));
        out[0] = '\0';
    }
}

/*
 * Services a re-read list left out while they ran (K1432), stopped
 * dependants first: one is stopped only once every service that needs it
 * has ended (initk_may_stop_leaving), so a service and one that needs it
 * never get SIGTERM in the same pass. Looked at after the re-read and
 * each turn of the loop (a dependant's end wakes it); a shutdown takes
 * over from here.
 */
static bool leaving[INITK_SERVICES_MAX];
static char leaving_why[INITK_SERVICES_MAX][INITK_REASON_SIZE];

static void stop_leaving(uint64_t now)
{
    if (shutting_down)
        return;
    /* A stop can let the next one go in the same turn (a dependant that
     * was only waiting to restart is stopped at once): round again, at
     * most once per service. */
    bool stopped = true;
    for (size_t round = 0; stopped && round <= registry.count; round++) {
        stopped = false;
        for (size_t i = 0; i < registry.count; i++) {
            if (!leaving[i])
                continue;
            struct initk_service *s = &registry.services[i];
            enum initk_state state = s->run.state;
            if (state == INITK_STOPPED || state == INITK_FAILED) {
                leaving[i] = false;     /* ended */
                continue;
            }
            /* Ending already (nothing to wait for: it ends as stopped), or
             * nothing that needs it runs any more: stopped now. */
            if (state != INITK_STOPPING && !initk_may_stop_leaving(&registry, i))
                continue;               /* what needs it still runs */
            struct initk_step step;
            if (initk_on_stop_request(s, leaving_why[i], now, &step))
                apply(i, &step);
            log_about(i, INIT_LOG_INFO, "initk: %s: stopped: %s", s->name, leaving_why[i]);
            leaving[i] = false;         /* asked once; its end needs nothing more */
            stopped = true;
        }
    }
}

/*
 * Root's list came into reach after the boot (K148): the encrypted homes
 * opened at the first login, or a disk with the homes came. Read it
 * again and stop what it turns off now - and what needs that - as if
 * root had stopped them, dependants first (stop_leaving); never a service
 * the system needs (initk_reread_overrides marks none). Looked at every
 * LIST_LOOK_MS; our own writes don't count (look_at_list after them).
 */
static void reread_list(uint64_t now)
{
    static enum initk_exclusion before[INITK_SERVICES_MAX];
    for (size_t i = 0; i < registry.count; i++)
        before[i] = registry.services[i].exclusion;
    size_t problems = registry.problem_count;
    initk_load_overrides(&registry, overrides_path);
    log_line(INIT_LOG_INFO, "initk: root's list of services turned off at boot came into "
             "reach (%s): reading it again", overrides_path);
    initk_reread_overrides(&registry);
    log_problems_from(problems);
    for (size_t i = 0; i < registry.count; i++) {
        struct initk_service *s = &registry.services[i];
        if (before[i] != INITK_INCLUDED || s->exclusion == INITK_INCLUDED)
            continue;
        if (s->required) {              /* (can't happen: never marked) */
            s->exclusion = before[i];
            continue;
        }
        if (s->exclusion == INITK_DISABLED)
            snprintf(leaving_why[i], sizeof leaving_why[i], "disabled at boot in %s.conf",
                     INITK_OVERRIDES_DOMAIN);
        else
            strlcpy(leaving_why[i], s->excluded_why, sizeof leaving_why[i]);
        s->run.wanted = false;          /* no restart meanwhile */
        leaving[i] = true;
    }
    stop_leaving(now);
}

/*
 * Is the list where it stays for this boot (K1431)? On a disk, or on the
 * opened encrypted homes, it can't come into reach any more - it is in
 * reach, and only our own writes change it - so the loop stops waking
 * every LIST_LOOK_MS to look. Homes in memory (a disk with them may still
 * come) or still locked: looked at on. In a test run the test's folder
 * stands for the locked homes until the list appears in it.
 */
static bool list_settled(const struct list_place *p)
{
    if (test_mode)
        return p->file;
    uint8_t kind = initk_boot_list_kind(p->known, p->device, false);
    return kind == INIT_BOOT_LIST_DISK || kind == INIT_BOOT_LIST_ENCRYPTED;
}

static void watch_list(uint64_t now, bool now_please)
{
    if (shutting_down || (!now_please && (list_final || now - list_looked_ms < LIST_LOOK_MS)))
        return;
    list_looked_ms = now;
    struct list_place p;
    look_at_list(&p);
    bool changed = p.known != list_place.known || p.folder != list_place.folder ||
                   p.file != list_place.file || strcmp(p.device, list_place.device) != 0;
    list_place = p;
    if (changed && p.file)
        reread_list(now);
    if (list_settled(&p))
        list_final = true;
}

/* --------------------------------------------------------- the loop -- */

int initk_process_one(const char *dir, bool test)
{
    /* Nothing may end process 1 (the kernel refuses), but a write to a
     * pipe with no reader would still say SIGPIPE: never die of that. */
    signal_ignore(SIGPIPE);
    for (size_t k = 0; k < INITK_SERVICES_MAX; k++) {
        live[k].handle = -1;
        live[k].output = -1;
        live[k].rgroup = -1;
    }
    log_line(INIT_LOG_INFO, "initk: process %ld, the service manager, is running",
             (long)getpid());

    static char options[BOOT_OPTIONS_MAX];
    boot_options(options, sizeof options);
    initk_registry_init(&registry, &initk_system_checks);
    int loaded = initk_load_dir(&registry, dir);
    /* Root's list of services turned off at boot (K148): none, or a
     * broken one, starts everything - it can only leave things out. */
    test_mode = test;
    if (test)
        snprintf(overrides_folder, sizeof overrides_folder, "%s/settings", dir);
    else
        strlcpy(overrides_folder, INITK_OVERRIDES_FOLDER, sizeof overrides_folder);
    snprintf(overrides_path, sizeof overrides_path, "%s/%s.conf", overrides_folder,
             INITK_OVERRIDES_DOMAIN);
    look_at_list(&list_place);          /* a change later: it came into reach */
    list_looked_ms = uptime_ms();
    list_final = list_settled(&list_place);
    initk_load_overrides(&registry, overrides_path);
    initk_prepare(&registry, options);
    log_problems();
    log_line(loaded >= 0 ? INIT_LOG_OK : INIT_LOG_FAIL, "initk: %zu service file(s) in %s, "
             "%zu problem(s)", registry.count, dir,
             registry.problem_count + registry.problems_dropped);
    enum initk_outcome start_outcome = initk_outcome(&registry);
    if (start_outcome == INITK_OUTCOME_RESCUE) {
        /* A critical service can't start at all (a broken file, a cycle). */
        for (size_t k = 0; k < registry.count; k++) {
            const struct initk_service *s = &registry.services[k];
            if (s->critical && s->run.state == INITK_FAILED) {
                char reason[INIT_LOG_LINE_MAX];
                snprintf(reason, sizeof reason, "the critical service %s can't start: %s",
                         s->name, s->excluded_why);
                log_line(INIT_LOG_FAIL, "initk: %s", reason);
                init_rescue(reason);
                break;
            }
        }
    }
    char missing[INIT_LOG_LINE_MAX];
    if (!test && start_outcome != INITK_OUTCOME_RESCUE &&
        initk_core_missing(&registry, loaded, dir, missing, sizeof missing)) {
        /* No way to log in would follow: say so, and hand over to the
         * rescue console instead of running on with nothing to show. */
        log_line(INIT_LOG_FAIL, "initk: %s; nobody could log in", missing);
        init_rescue(missing);
    }

    port = port_create();
    int err = port < 0 ? port : port_publish(port, INIT_PORT_NAME);
    if (err < 0)
        log_line(INIT_LOG_FAIL, "initk: can't publish the '%s' port (%s): nobody can ask for "
                 "anything", INIT_PORT_NAME, error_name(-err));

    static struct handle_wait items[1 + 2 * INITK_SERVICES_MAX];
    static int item_service[1 + 2 * INITK_SERVICES_MAX];
    static bool item_is_output[1 + 2 * INITK_SERVICES_MAX];
    bool powered = false;
    unsigned power_tries = 0;           /* INIT_POWER asked, and refused */
    for (;;) {
        uint64_t now = uptime_ms();
        collect_service_lines();
        watch_list(now, false);
        stop_leaving(now);

        /* Start what may start; fail what never can. A start can make
         * another service startable in the same turn (a service that is
         * ready at once, listed after one that waits for it), and nothing
         * would wake the loop for it: go round until nothing more starts
         * (at most once per service, so a spawn that fails at once can't
         * keep the loop here). */
        bool started = true;
        for (size_t round = 0; started && round <= registry.count; round++) {
            started = false;
            for (size_t i = 0; i < registry.count; i++) {
                if (initk_may_start(&registry, i, now)) {
                    start_service(i, now);
                    started = true;
                }
            }
        }
        for (size_t i = 0; i < registry.count; i++) {
            int need = initk_failed_need(&registry, i);
            struct initk_step step;
            if (need >= 0 && initk_on_need_failed(&registry.services[i],
                                                  registry.services[need].name, now, &step))
                apply(i, &step);
        }

        /* Shutdown: stop what may stop; switch off when all are. */
        if (shutting_down && !powered) {
            for (size_t i = 0; i < registry.count; i++) {
                struct initk_service *s = &registry.services[i];
                struct initk_step step;
                if (s->run.state != INITK_STOPPING && initk_may_stop(&registry, i) &&
                    initk_on_stop_request(s, "shutdown", now, &step))
                    apply(i, &step);
            }
            bool all = initk_all_stopped(&registry);
            /* After a refused switch-off, the deadline is the next try. */
            if (power_tries > 0 ? now >= shutdown_deadline_ms
                                : all || now >= shutdown_deadline_ms) {
                if (power_tries == 0 && !all)
                    log_line(INIT_LOG_WARN, "initk: the services did not all stop within %d s; "
                             "switching off all the same",
                             (shutdown_urgent ? INIT_URGENT_LIMIT_MS : SHUTDOWN_LIMIT_MS) / 1000);
                else if (power_tries == 0)
                    log_line(INIT_LOG_OK, "initk: every service stopped");
                if (test) {
                    log_line(INIT_LOG_INFO, "initk: test run over (--test): not switching off");
                    exit(0);
                }
                err = init_power(shutdown_action);
                power_tries++;
                switch (initk_power_after(err, power_tries)) {
                case INITK_POWER_DONE:
                    if (err < 0)
                        log_line(INIT_LOG_INFO, "initk: the kernel is switching off already "
                                 "(%s)", error_name(-err));
                    powered = true;
                    break;
                case INITK_POWER_AGAIN:
                    log_line(INIT_LOG_WARN, "initk: the kernel refused to switch off (%s); "
                             "trying again in %d s (try %u of %d)", error_name(-err),
                             INITK_POWER_RETRY_MS / 1000, power_tries, INITK_POWER_TRIES);
                    shutdown_deadline_ms = now + INITK_POWER_RETRY_MS;
                    break;
                case INITK_POWER_RESCUE: {
                    char reason[INIT_LOG_LINE_MAX];
                    snprintf(reason, sizeof reason, "the services are stopped, but the kernel "
                             "refused to switch off %d times (%s)", INITK_POWER_TRIES,
                             error_name(-err));
                    log_line(INIT_LOG_FAIL, "initk: %s; opening the rescue console", reason);
                    init_rescue(reason);
                    powered = true;
                    break;
                }
                }
            }
        }

        /* What to wait for. */
        size_t count = 0;
        if (port >= 0) {
            items[count] = (struct handle_wait){ .handle = port, .wanted = HANDLE_READABLE };
            item_service[count] = -1;
            item_is_output[count] = false;
            count++;
        }
        bool draining = false;
        for (size_t i = 0; i < registry.count; i++) {
            if (live[i].handle >= 0) {
                items[count] = (struct handle_wait){ .handle = live[i].handle,
                                                     .wanted = HANDLE_READABLE };
                item_service[count] = (int)i;
                item_is_output[count] = false;
                count++;
            }
            if (live[i].output >= 0) {
                items[count] = (struct handle_wait){ .handle = live[i].output,
                                                     .wanted = HANDLE_READABLE };
                item_service[count] = (int)i;
                item_is_output[count] = true;
                count++;
            }
            if (live[i].first_ended)
                draining = true;
        }
        uint64_t deadline = initk_next_deadline(&registry);
        if (shutting_down && !powered && shutdown_deadline_ms < deadline)
            deadline = shutdown_deadline_ms;
        uint64_t timeout = deadline == UINT64_MAX ? TIMEOUT_FOREVER
                         : deadline <= now ? 0 : deadline - now;
        if (draining && (timeout == TIMEOUT_FOREVER || timeout > REAP_FALLBACK_MS / 10))
            timeout = REAP_FALLBACK_MS / 10;    /* a group's count has no event */
        if (!shutting_down && !list_final &&
            (timeout == TIMEOUT_FOREVER || timeout > LIST_LOOK_MS))
            timeout = LIST_LOOK_MS;             /* root's list: no event either */
        if (count == 0) {
            sleep_ms(timeout == TIMEOUT_FOREVER ? 1000 : timeout);
        } else {
            long ready = handle_wait(items, count, timeout);
            if (ready < 0 && ready != -EINTR) {
                log_line(INIT_LOG_FAIL, "initk: waiting failed: %s", error_name((int)-ready));
                sleep_ms(100);          /* never spin */
            }
        }
        now = uptime_ms();

        /* What happened. */
        for (size_t k = 0; k < count; k++) {
            if (items[k].ready == 0)
                continue;
            int i = item_service[k];
            if (i < 0) {
                drain_port(now);
            } else if (item_is_output[k]) {
                if (live[i].output == items[k].handle)
                    read_output((size_t)i, now, false);
            } else if (live[i].handle == items[k].handle &&
                       (items[k].ready & HANDLE_READABLE)) {
                first_process_ended((size_t)i, now);
            }
        }
        reap();
        for (size_t i = 0; i < registry.count; i++)
            check_drained(i, now);
        for (size_t i = 0; i < registry.count; i++) {
            struct initk_step step;
            if (initk_tick(&registry.services[i], now, &step))
                apply(i, &step);
        }
    }
}
