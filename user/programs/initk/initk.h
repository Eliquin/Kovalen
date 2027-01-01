/*
 * initk.h - initk, process 1 and the service manager: the shared
 * declarations of its pure logic. docs/SERVICES.md is the binding design;
 * this file implements its sections 4 (service files) and 5 (states and
 * policy). When the code and that file disagree, one of them is a bug.
 *
 * THE PARTS
 *
 *   config.c    Reads service files (/res/services/<name>.conf, in the
 *               settings format of user/include/settings.h) and checks
 *               every rule of SERVICES.md section 4. A file that breaks
 *               a rule is REFUSED: each problem is kept with the file's
 *               name and, where there is one, the line, and the other
 *               files are read as if it weren't there.
 *   graph.c     Turns the names in `needs` and `after` into indices,
 *               finds dependency cycles, applies the `service.<name>=off`
 *               boot options, and leaves out every service that needs
 *               one that can't start - each with the reason in plain
 *               words. Then the two decisions the event loop asks for
 *               again and again: which services may start now, and which
 *               may be stopped now (at shutdown: only after everything
 *               that needs them has stopped).
 *   policy.c    The state machine of one service:
 *
 *        stopped --start--> starting --ready--> ready --stop--> stopping --> stopped
 *                              |                  |
 *                              +-- crash/timeout --+--> waiting to restart --> starting
 *                                                       (or failed, if over the limit)
 *
 *               One function per event (started, ready, start deadline,
 *               exited, stop asked for, stop deadline). Time is GIVEN to
 *               every function as `now_ms` and never read inside, so the
 *               self-test runs restart pauses and deadlines of minutes in
 *               no time at all. Every state change produces one log line,
 *               "<name>: <old> -> <new> (<why>)"; the event loop prints it
 *               behind "initk: ".
 *   main.c      `initk --selftest`, `initk --check DIR`, and process 1.
 *   loop.c      Process 1's event loop: everything below, carried out.
 *   selftest.c  The tests of all of the above, on service files written
 *               in memory (src/proc/initk_app_test.c runs them).
 *
 * WHAT IS NOT HERE
 * Nothing in these files makes a system call except loading a folder of
 * files (initk_load_dir) and the real checks behind initk_system_checks
 * (does /bin/<program> exist, does the account exist). Spawning, signals,
 * process handles and the `init` port belong to the process-1 event loop,
 * which is written on top of these functions and the kernel's phase-A
 * mechanisms (SERVICES.md section 3). The event loop owns the registry
 * and is its only user: nothing here takes a lock.
 *
 * HOW THE EVENT LOOP USES IT (the intended shape)
 *
 *   initk_registry_init(&r, &initk_system_checks);
 *   initk_load_dir(&r, INITK_SERVICES_DIR);
 *   initk_prepare(&r, boot_options);         log every problem and every
 *                                            service left out (its why)
 *   loop:
 *     for each i with initk_may_start(&r, i, now): spawn it (initk_argv),
 *         then initk_on_started() - or initk_on_spawn_failed()
 *     for each i with initk_failed_need(&r, i) >= 0: initk_on_need_failed()
 *     wait for a process to end, a message, or initk_next_deadline(&r)
 *     a service's group is gone   -> initk_on_exit(code)
 *     INIT_MSG_READY from a group -> initk_on_ready()
 *     a deadline passed           -> initk_tick() for every service
 *     after each call: print step.line[], do step.action (SIGTERM or
 *     SIGKILL to the group), and on step.outcome == INITK_OUTCOME_RESCUE
 *     ask the kernel for the rescue console.
 *   shutdown: initk_begin_shutdown(), then initk_on_stop_request() for
 *     every i with initk_may_stop(), until initk_all_stopped().
 */
#ifndef INITK_INITK_H
#define INITK_INITK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kovalen.h"

#define INITK_SERVICES_DIR      "/res/services"
#define INITK_FILE_SUFFIX       ".conf"
/* Root's list of services turned off at boot (K148): the settings file
 * <folder>/<domain>.conf, section [boot], `NAME = false`. In root's own
 * Settings, which nobody else can see or write (session/homes.h), beside
 * root's disks.conf. `initk --test DIR` uses DIR/settings instead. */
#define INITK_OVERRIDES_FOLDER  "/home/root/Settings"
#define INITK_OVERRIDES_DOMAIN  "services"
#define INITK_OVERRIDES_SECTION "boot"

/* SERVICES.md section 4's limits. */
#define INITK_SERVICES_MAX      64      /* service files, refused ones included */
#define INITK_NEEDS_MAX         16      /* names in `needs`                     */
#define INITK_AFTER_MAX         16      /* names in `after` (as many as needs)  */
#define INITK_NAME_MAX          31      /* characters in a service name         */
#define INITK_TIMEOUT_MIN_S     1       /* start_timeout, stop_timeout          */
#define INITK_TIMEOUT_MAX_S     600
/* A service's limits (K1430): memory_max_mib, processes_max, files_max
 * (handles per process: the kernel's table holds 128, a program needs
 * its three standard ones), cpu_max_permille (of the whole machine). */
#define INITK_MEMORY_MAX_MIB    1048576 /* 1 TiB                                */
#define INITK_PROCESSES_MAX     4096
#define INITK_FILES_MIN         3
#define INITK_FILES_MAX         128
#define INITK_CPU_MAX_PERMILLE  1000
/* Limits SERVICES.md leaves open, chosen here (see the comments in
 * config.c): a restart_limit can't be unbounded, because every restart
 * within the window is remembered. */
#define INITK_RESTART_LIMIT_MAX 100
#define INITK_WINDOW_MIN_S      1       /* restart_window                       */
#define INITK_WINDOW_MAX_S      3600
/* The kernel's own spawn limits (abi/syscall.h): argv[0] is the program,
 * so a service has at most SPAWN_MAX_ARGS - 1 arguments, and the program
 * name plus every argument, each with its '\0', fit in
 * SPAWN_MAX_ARG_BYTES. Checked when the file is read, not at spawn. */
#define INITK_ARGUMENTS_MAX     (SPAWN_MAX_ARGS - 1)

/* Restart pauses (SERVICES.md section 5). */
#define INITK_BACKOFF_FIRST_MS  500
#define INITK_BACKOFF_MAX_MS    30000

#define INITK_NAME_SIZE         (INITK_NAME_MAX + 1)
#define INITK_FILE_SIZE         64      /* a file name as kept in a problem     */
#define INITK_DESCRIPTION_SIZE  128
#define INITK_PROGRAM_SIZE      PROGRAM_NAME_MAX
#define INITK_USER_SIZE         ACCOUNT_NAME_MAX
#define INITK_MESSAGE_SIZE      200     /* one problem                          */
#define INITK_REASON_SIZE       200     /* why a service is where it is         */
#define INITK_LOG_MAX           288     /* one log line                         */
#define INITK_PROBLEMS_MAX      160

/* ------------------------------------------------------------ fields -- */

enum initk_restart {
    INITK_RESTART_ALWAYS,
    INITK_RESTART_ON_FAILURE,       /* only after an exit code other than 0 */
    INITK_RESTART_NEVER,
};

enum initk_ready {
    INITK_READY_STARTED,            /* ready as soon as it is spawned        */
    INITK_READY_NOTIFY,             /* ready when it sends INIT_MSG_READY    */
};

enum initk_role {
    INITK_ROLE_NONE,
    INITK_ROLE_SESSION,             /* the session service (SERVICES.md 7)   */
    INITK_ROLE_NET,                 /* the network service (SERVICES.md 12)  */
    INITK_ROLE_ACCOUNTS,            /* the account service (SERVICES.md 13)  */
    INITK_ROLE_DISKS,               /* the disk service (SERVICES.md 15)     */
};

/* Whether a service takes part in this boot, and if not, why not. The
 * first three are mistakes in the files (the service is FAILED from the
 * start: for a critical one, the rescue console); the other two are the
 * owner's choice for this boot (it is just stopped). */
enum initk_exclusion {
    INITK_INCLUDED,
    INITK_REFUSED,                  /* its file broke a rule                 */
    INITK_IN_CYCLE,                 /* a member of a needs/after cycle       */
    INITK_NEEDS_BROKEN,             /* needs a service of the three above    */
    INITK_DISABLED,                 /* service.<name>=off, or root's list    */
    INITK_NEEDS_DISABLED,           /* needs a disabled one (or one that does) */
};

/* --------------------------------------------------------- run state -- */

enum initk_state {
    INITK_STOPPED,
    INITK_STARTING,
    INITK_READY,
    INITK_STOPPING,
    INITK_WAITING,                  /* waiting to restart                    */
    INITK_FAILED,
    INITK_STATE_COUNT,
};

/* Why a service is in INITK_STOPPING: a stop that was asked for ends in
 * "stopped" (or a new start, for a restart); a start that took too long
 * ends as a failed start. */
enum initk_stop_cause {
    INITK_STOP_NONE,
    INITK_STOP_REQUESTED,
    INITK_STOP_START_TIMEOUT,
    INITK_STOP_WATCHDOG,            /* ready, but silent past its watchdog   */
};

struct initk_run {
    enum initk_state state;
    bool     wanted;                /* should be running (false: stopped on
                                       purpose, left out, or shutting down) */
    uint64_t since_ms;              /* entered this state                    */
    uint64_t deadline_ms;           /* 0: none. STARTING (notify): the ready
                                       deadline; STOPPING: when to SIGKILL;
                                       WAITING: when it may start again;
                                       READY (watchdog): when it must have
                                       said INIT_MSG_ALIVE by               */
    uint64_t started_ms;            /* last spawn                            */
    uint64_t ready_since_ms;        /* this run became ready (0: not ready) */
    int64_t  pid;                   /* its first process, 0 when none        */
    uint32_t backoff_ms;            /* the pause before the next restart     */
    uint32_t restarts;              /* restarts so far (status)              */
    /* When each restart within the window was decided, oldest first. */
    uint64_t restart_times[INITK_RESTART_LIMIT_MAX];
    uint32_t restart_count;
    enum initk_stop_cause stop_cause;
    bool     kill_sent;             /* STOPPING: SIGKILL was asked for       */
    bool     has_exited;            /* last_exit is valid                    */
    int      last_exit;             /* its last exit code (EXIT_* included)  */
    char     why[INITK_REASON_SIZE];/* why it is in this state               */
};

/* ----------------------------------------------------------- service -- */

struct initk_service {
    /* From the file. */
    char     name[INITK_NAME_SIZE];         /* the file name without .conf  */
    char     file[INITK_FILE_SIZE];         /* "securityk.conf"             */
    char     description[INITK_DESCRIPTION_SIZE];
    char     program[INITK_PROGRAM_SIZE];   /* in /bin                       */
    char     user[INITK_USER_SIZE];         /* the account it runs as        */
    uint32_t argument_count;
    uint16_t argument_offset[INITK_ARGUMENTS_MAX];   /* into argument_text  */
    char     argument_text[SPAWN_MAX_ARG_BYTES];     /* each with its '\0'  */
    uint32_t need_count, after_count;
    char     needs[INITK_NEEDS_MAX][INITK_NAME_SIZE];
    char     after[INITK_AFTER_MAX][INITK_NAME_SIZE];
    unsigned needs_line, after_line;        /* where they were set (0: not)  */
    bool     critical;
    bool     critical_known;                /* false: the line was broken    */
    enum initk_restart restart;
    uint32_t restart_limit;
    uint32_t restart_window_s;
    enum initk_ready ready;
    uint32_t start_timeout_s;
    uint32_t stop_timeout_s;
    uint32_t watchdog_s;                    /* 0: none; else it must say
                                             * INIT_MSG_ALIVE at least this
                                             * often while ready (audit 16) */
    /* Limits (K1430): 0 = none. The service runs in a resource group of
     * its own with these, and passing memory, processes or files ends it
     * (the kernel's END ON LIMIT): restarted by its restart rules, the
     * limit said in the log. cpu_max_permille only holds it back. */
    uint32_t memory_max_mib;
    uint32_t processes_max;
    uint32_t files_max;                     /* handles per process           */
    uint32_t cpu_max_permille;
    bool     protect_requested;             /* `protected = true`            */
    bool     protect;                       /* ...and honoured (securityk)   */
    enum initk_role role;
    unsigned user_unknown_line;             /* user not listed yet (0: is)   */

    /* Made by initk_prepare(). */
    uint8_t  need_index[INITK_NEEDS_MAX];
    uint8_t  after_index[INITK_AFTER_MAX];
    enum initk_exclusion exclusion;
    char     excluded_why[INITK_REASON_SIZE];
    /* Starting at boot (K148). `required`: the system can't do without
     * it, so root's list can't turn it off (required_why says why);
     * `boot_off`: root's list turns it off (from initk_prepare, then
     * kept up to date by INIT_MSG_ENABLE / DISABLE). */
    bool     required;
    char     required_why[INITK_REASON_SIZE];
    bool     boot_off;

    /* While it runs (policy.c). */
    struct initk_run run;
};

/* ---------------------------------------------------------- problems -- */

enum initk_severity {
    INITK_ERROR,                    /* the file is refused                   */
    INITK_WARNING,                  /* logged; the service still starts      */
};

struct initk_problem {
    enum initk_severity severity;
    char     file[INITK_FILE_SIZE]; /* "" for a boot option                  */
    unsigned line;                  /* 0: about the whole file               */
    char     message[INITK_MESSAGE_SIZE];
};

/* Checks that need the running system, given as functions so that the
 * self-test can answer them itself. */
struct initk_checks {
    bool (*program_exists)(void *context, const char *program);   /* in /bin */
    bool (*user_exists)(void *context, const char *user);
    void *context;
};

/* The real ones: /bin/<program> is a file; the account is listed. */
extern const struct initk_checks initk_system_checks;

struct initk_registry {
    struct initk_service services[INITK_SERVICES_MAX];
    size_t   count;
    struct initk_problem problems[INITK_PROBLEMS_MAX];
    size_t   problem_count;
    size_t   problems_dropped;      /* beyond INITK_PROBLEMS_MAX             */
    const struct initk_checks *checks;
    /* Root's list of services turned off at boot (K148), if there is one:
     * its text (not owned) and the name to report problems under. */
    const char *overrides;
    size_t   overrides_size;
    char     overrides_file[INITK_FILE_SIZE];
    bool     prepared;              /* initk_prepare() ran                   */
    bool     shutting_down;
};

/* ------------------------------------------------------------ config -- */

void initk_registry_init(struct initk_registry *r, const struct initk_checks *checks);

/*
 * Read one service file from memory: `file_name` is its name as in the
 * folder ("securityk.conf"), which gives the service its name. Returns 0
 * if the service was accepted; -EINVAL if the file was refused (it is
 * still listed, as INITK_REFUSED, when its file name was a valid one, so
 * that `needs` on it says "refused" rather than "no such service");
 * -ENOSPC when there are already INITK_SERVICES_MAX services. Problems
 * are added to r->problems either way.
 */
int  initk_add_service_text(struct initk_registry *r, const char *file_name,
                            const char *text, size_t size);

/* Read every *.conf file in `dir` (in name order, so the result never
 * depends on the order the folder lists them in). Returns how many
 * services were accepted, or an error if the folder can't be read (also
 * kept as a problem). */
int  initk_load_dir(struct initk_registry *r, const char *dir);

/*
 * Root's list of services turned off at boot (K148), applied by the next
 * initk_prepare(). initk_set_overrides gives its text (kept by pointer:
 * it must live until initk_prepare; NULL for none), `file` naming it in
 * problems. initk_load_overrides reads the file at `path` into a buffer
 * of its own and sets it: the file's size, -ENOENT when there is none
 * (no problem: every service starts), or another error, which is kept as
 * a warning - the list is then ignored, never the boot stopped.
 */
void initk_set_overrides(struct initk_registry *r, const char *file, const char *text,
                         size_t size);
long initk_load_overrides(struct initk_registry *r, const char *path);

/* Add a problem ("" file for none, line 0 for none). Used by graph.c too. */
void initk_problem(struct initk_registry *r, enum initk_severity severity, const char *file,
                   unsigned line, const char *format, ...) PRINTF_FORMAT(5, 6);
/* Refuse service i (a rule broke): an error problem, and INITK_REFUSED. */
void initk_refuse(struct initk_registry *r, size_t i, unsigned line, const char *format, ...)
    PRINTF_FORMAT(4, 5);

/* Is this a valid service name? (letters, digits, '-', '_'; 1-31 long) */
bool initk_name_valid(const char *name);
/* The index of the service called `name`, or -1. */
int  initk_find(const struct initk_registry *r, const char *name);
/* argv for spawning service s: argv[0] = its program, then its
 * arguments. `max` must be at least SPAWN_MAX_ARGS. Returns argc. */
size_t initk_argv(const struct initk_service *s, const char **argv, size_t max);
/* How many errors (not warnings) there are. */
size_t initk_error_count(const struct initk_registry *r);

const char *initk_restart_name(enum initk_restart restart);   /* "on-failure" */
const char *initk_ready_name(enum initk_ready ready);         /* "notify"     */
const char *initk_role_name(enum initk_role role);            /* "" "session" "net" */

/* ------------------------------------------------------------- graph -- */

/*
 * After every file is read: resolve `needs` and `after`, refuse names
 * that aren't services, find cycles, apply the boot options (the kernel
 * command line as one string of words; only `service.<name>=off` words
 * mean anything here, others are ignored), and leave out every service
 * that needs one that can't start. Then every service gets its first
 * run state: stopped and wanted if included, stopped and not wanted if
 * left out by choice, failed if left out by a mistake. Call once.
 *
 * Root's list of services turned off at boot (initk_set_overrides) is
 * applied right after the boot options, the same way: `NAME = false` in
 * [boot] leaves NAME out (stopped, not failed). It is forgiving, unlike a
 * service file: a line it can't read, another section, a name that is no
 * service, a value that is not true or false, and a service the system
 * needs (s->required) are each a warning and skipped - the rest counts.
 */
void initk_prepare(struct initk_registry *r, const char *boot_options);

/*
 * Root's list came into reach after the boot (K148: the encrypted homes
 * opened at the first login, or a disk with the homes came): the list
 * set with initk_set_overrides is applied again, as initk_prepare did -
 * problems added as warnings - and what it turns off now, and whatever
 * needs that, is marked left out (INITK_DISABLED, INITK_NEEDS_DISABLED).
 * Only marked: the caller stops those that run. A service the system
 * needs is never marked (s->required: its needs are required too), and
 * nothing is ever turned back on.
 */
void initk_reread_overrides(struct initk_registry *r);

/*
 * Where root's list is kept now, as INIT_BOOT_LIST_* (abi/init.h): from
 * the volume its folder (or the nearest folder above it) is on - `known`
 * false if none could be asked, `device` as fs_info says ("" in memory,
 * "crypt0" the encrypted homes) - and whether the system keeps homes in
 * memory only (LOGIN_FLAG_IN_MEMORY).
 */
uint8_t initk_boot_list_kind(bool known, const char *device, bool homes_in_memory);

/* May service i be spawned now? (included, not shutting down; stopped
 * and wanted, or waiting to restart with its pause over; every `needs`
 * service ready; no `after` service still starting or about to.) */
bool initk_may_start(const struct initk_registry *r, size_t i, uint64_t now_ms);
/* For a service that waits to start (stopped and wanted, or waiting to
 * restart): the index of a `needs` service that has failed, so it can
 * never start; -1 if there is none. initk_on_need_failed() then. */
int  initk_failed_need(const struct initk_registry *r, size_t i);
/* May service i be stopped now? (it is starting, ready or waiting to
 * restart, and every service that needs it is stopped or failed.) */
bool initk_may_stop(const struct initk_registry *r, size_t i);
/* The same for a service a re-read list of root's left out while it runs
 * (K148, K1432): every service that needs it, left out too or not, is
 * stopped or failed - so a service and one that needs it never get their
 * stop in the same pass. */
bool initk_may_stop_leaving(const struct initk_registry *r, size_t i);

/* Shutdown: nothing may start any more, nothing is wanted. */
void initk_begin_shutdown(struct initk_registry *r);
/* Is every service stopped or failed? */
bool initk_all_stopped(const struct initk_registry *r);

/*
 * The kernel answered the switch-off (INIT_POWER) with `err` on try
 * `tries` (1, 2, ...): what now (audit 16 L1)? DONE: it took it (0), or
 * a save is already on its way (-EBUSY: the machine goes off all the
 * same). AGAIN: a passing refusal (-ENOMEM: no thread for the save now)
 * - try again after INITK_POWER_RETRY_MS, at most INITK_POWER_TRIES
 * tries in all. RESCUE: still refused - every service is stopped, so the
 * rescue console is opened with the reason rather than leaving a machine
 * that does nothing.
 */
#define INITK_POWER_TRIES     5
#define INITK_POWER_RETRY_MS  1000
enum initk_power_next { INITK_POWER_DONE, INITK_POWER_AGAIN, INITK_POWER_RESCUE };
enum initk_power_next initk_power_after(int err, unsigned tries);

/*
 * The order a boot would start the included services in, and the order
 * a shutdown would stop them in, as WAVES: services of the same wave
 * don't wait for each other. wave[i] is service i's wave (1, 2, ...) or
 * 0 if it is not included. Worked out with initk_may_start and
 * initk_may_stop on a simulated boot, so it is what the event loop will
 * do. Returns the number of waves.
 */
unsigned initk_start_waves(const struct initk_registry *r, unsigned wave[INITK_SERVICES_MAX]);
unsigned initk_stop_waves(const struct initk_registry *r, unsigned wave[INITK_SERVICES_MAX]);

/* ------------------------------------------------------------ policy -- */

/* What the caller must do after an event. */
enum initk_action {
    INITK_ACTION_NONE,
    INITK_ACTION_TERMINATE,         /* SIGTERM to the service's group        */
    INITK_ACTION_KILL,              /* SIGKILL to the service's group        */
};

/* What a failure means for the whole system. */
enum initk_outcome {
    INITK_OUTCOME_NONE,
    INITK_OUTCOME_DEGRADED,         /* an optional service failed: go on     */
    INITK_OUTCOME_RESCUE,           /* a critical service failed: INIT_RESCUE */
};

/* The result of one event: up to two log lines (a spawn of a
 * `ready = started` service is two changes at once), what to do, and
 * what it means. */
struct initk_step {
    bool     changed;               /* the state changed                     */
    enum initk_state from, to;
    unsigned lines;
    char     line[2][INITK_LOG_MAX];
    enum initk_action action;
    enum initk_outcome outcome;
};

const char *initk_state_name(enum initk_state state);  /* "waiting to restart" */

/* It was spawned (from stopped or waiting to restart); pid is its first
 * process. A `ready = started` service is ready at once. */
bool initk_on_started(struct initk_service *s, int64_t pid, uint64_t now_ms,
                      struct initk_step *step);
/* It could not be spawned: `error` is the negative error code. A missing
 * or unusable program (-ENOENT, -ENOEXEC, -EACCES, -EPERM, -E2BIG) is
 * failed for good; anything else (out of memory) counts as a failed
 * start, under the restart policy. */
bool initk_on_spawn_failed(struct initk_service *s, int error, uint64_t now_ms,
                           struct initk_step *step);
/* It said it is alive (INIT_MSG_ALIVE, audit 16): a ready service with a
 * watchdog gets watchdog_s more. Never a change of state (false). */
bool initk_on_alive(struct initk_service *s, uint64_t now_ms);

/* It said it is ready (INIT_MSG_READY). Only counts for a `ready =
 * notify` service that is starting; false (nothing changes) otherwise. */
bool initk_on_ready(struct initk_service *s, uint64_t now_ms, struct initk_step *step);
/* It ended (its group is empty): `exit_code` as SYS_WAIT gives it,
 * EXIT_KILLED, EXIT_CRASHED() and EXIT_SIGNALED() included. */
bool initk_on_exit(struct initk_service *s, int exit_code, uint64_t now_ms,
                   struct initk_step *step);
/* The same, when the kernel ended it for `cause` (K1430: a limit it
 * passed, initk_limit_text) - said instead of the exit code, and always
 * a failure: its restart rules decide. */
bool initk_on_exit_because(struct initk_service *s, int exit_code, const char *cause,
                           uint64_t now_ms, struct initk_step *step);
/* "passed its memory limit (64 MiB)" for PROCESS_RGROUP_PASSED_* bits. */
void initk_limit_text(const struct initk_service *s, uint32_t passed, char *out, size_t size);
/* Does it have any limit (K1430)? Then it runs in a group of its own. */
static inline bool initk_has_limits(const struct initk_service *s)
{
    return s->memory_max_mib != 0 || s->processes_max != 0 || s->files_max != 0 ||
           s->cpu_max_permille != 0;
}
/* Stop it, for `why` ("stop asked for by root", "shutdown"). It stays
 * stopped (not wanted) afterwards. */
bool initk_on_stop_request(struct initk_service *s, const char *why, uint64_t now_ms,
                           struct initk_step *step);
/* Start it (it is wanted again); a failed service starts afresh, its
 * restart count and pause forgotten. */
bool initk_on_start_request(struct initk_service *s, const char *why, uint64_t now_ms,
                            struct initk_step *step);
/* Stop it and start it again (or just start it, if it isn't running). */
bool initk_on_restart_request(struct initk_service *s, const char *why, uint64_t now_ms,
                              struct initk_step *step);
/* A service it needs failed while it waited to start: it fails too. */
bool initk_on_need_failed(struct initk_service *s, const char *need, uint64_t now_ms,
                          struct initk_step *step);
/* Its deadline (s->run.deadline_ms) may have passed: a notify service not
 * ready in time is stopped (SIGTERM); one that did not stop in time is
 * killed (SIGKILL). A pause that is over changes nothing here:
 * initk_may_start() then says yes. */
bool initk_tick(struct initk_service *s, uint64_t now_ms, struct initk_step *step);

/* The earliest deadline of any service, or UINT64_MAX if there is none. */
uint64_t initk_next_deadline(const struct initk_registry *r);
/* RESCUE if a critical service is failed, DEGRADED if an optional one
 * is, NONE otherwise. */
enum initk_outcome initk_outcome(const struct initk_registry *r);
/*
 * At boot (not `initk --test`): is something missing that no boot can do
 * without? The service folder read and not empty, and an account service
 * and a session service that will start (not refused, in a cycle or
 * turned off): without them nobody can log in, and initk would just sit
 * there. true with the reason in `why`: the caller opens the rescue
 * console. `loaded` is what initk_load_dir returned.
 */
bool initk_core_missing(const struct initk_registry *r, int loaded, const char *dir,
                        char *why, size_t size);
/* "1.5 s" */
void initk_format_ms(uint64_t ms, char *out, size_t size);

int initk_selftest(void);

/* ------------------------------------------------------------- loop.c -- */

/* Run as process 1: start the services, serve the "init" port, stop
 * everything in order at shutdown. Never returns. */
/* Process 1's loop (loop.c): the services in `dir`. `test`: a kernel
 * test runs it - at a power request it exits 0 once every service has
 * stopped, instead of switching off. */
int initk_process_one(const char *dir, bool test) __attribute__((noreturn));

#endif
