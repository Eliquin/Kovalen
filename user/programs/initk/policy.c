/*
 * policy.c - the life of one service: its states, and what each event
 * does to them (docs/SERVICES.md section 5; initk.h has the diagram).
 *
 * TIME IS GIVEN, NEVER READ
 * Every function takes `now_ms` (milliseconds since boot, as uptime_ms()
 * gives them) and nothing here asks the clock. Deadlines are stored as
 * moments in that same time, and the event loop wakes up for the earliest
 * one (initk_next_deadline). So the self-test can walk a service through
 * a minute of crash loop in a few lines, and the policy can't depend on
 * how fast the machine is.
 *
 * RESTARTS
 * After a failure (and after any end, for `restart = always`) the
 * service waits, then starts again. The pause is 0.5 s, then twice as
 * long each time, at most 30 s: a service that fails at once doesn't
 * keep the machine busy, and one that failed for a passing reason (a
 * disk not there yet) comes back soon. The pause goes back to 0.5 s once
 * a run stayed ready for a whole restart_window: the service is healthy
 * again, and its next failure is a new story.
 *
 * Each restart is remembered with the moment it was decided; those older
 * than restart_window are forgotten. A failure that finds restart_limit
 * restarts already remembered would be one more than the limit, so the
 * service is FAILED instead. (With restart_limit 2 and restart_window 60,
 * that is exactly what the kernel's own keeper of securityk did: the
 * third failure within a minute gives up.)
 *
 * WHAT COUNTS AS A FAILURE
 * An exit code other than 0 - a kill (EXIT_KILLED), a crash
 * (EXIT_CRASHED), a signal (EXIT_SIGNALED) are all "other than 0" - and
 * every start that did not become ready: an end before INIT_MSG_READY,
 * the start deadline passing, a spawn that failed for a passing reason.
 * With `restart = on-failure` an exit code 0 means "finished": the
 * service stays stopped. With `never` it stays stopped after exit code 0
 * and is failed after anything else.
 *
 * FAILED
 * A failed service is not started again until someone asks (`service
 * start`). Each step that makes a service failed says what that means
 * for the system: a critical one sends it to the rescue console, an
 * optional one leaves it running without that service ("degraded").
 */
#include "initk.h"

const char *initk_state_name(enum initk_state state)
{
    switch (state) {
    case INITK_STOPPED:     return "stopped";
    case INITK_STARTING:    return "starting";
    case INITK_READY:       return "ready";
    case INITK_STOPPING:    return "stopping";
    case INITK_WAITING:     return "waiting to restart";
    case INITK_FAILED:      return "failed";
    case INITK_STATE_COUNT: break;
    }
    return "?";
}

void initk_format_ms(uint64_t ms, char *out, size_t size)
{
    uint64_t whole = ms / 1000, part = ms % 1000;
    if (part == 0) {
        snprintf(out, size, "%lu s", (unsigned long)whole);
        return;
    }
    /* Milliseconds as a decimal fraction without trailing zeros:
     * 500 -> ".5", 250 -> ".25", 5 -> ".005". */
    char digits[4] = { (char)('0' + part / 100), (char)('0' + part / 10 % 10),
                       (char)('0' + part % 10), '\0' };
    for (int k = 2; k > 0 && digits[k] == '0'; k--)
        digits[k] = '\0';
    snprintf(out, size, "%lu.%s s", (unsigned long)whole, digits);
}

static uint64_t seconds_ms(uint32_t seconds)
{
    return (uint64_t)seconds * 1000;
}

/* How long since `then`; 0 if the clock seems to have gone back (it
 * can't, but a wrong answer here must not turn into a huge number). */
static uint64_t elapsed(uint64_t now_ms, uint64_t then)
{
    return now_ms > then ? now_ms - then : 0;
}

static void begin(struct initk_step *step)
{
    memset(step, 0, sizeof *step);
}

static bool is_critical(const struct initk_service *s)
{
    /* A file whose `critical` line could not be read: it may have said
     * true. The rescue console with the reason is the safe side of that
     * guess - a missing critical service would leave a broken system. */
    return s->critical || !s->critical_known;
}

/* Add a log line that is not a state change ("still running after
 * SIGTERM"). */
static void note(const struct initk_service *s, struct initk_step *step, const char *format,
                 ...) PRINTF_FORMAT(3, 4);
static void note(const struct initk_service *s, struct initk_step *step, const char *format,
                 ...)
{
    if (step->lines == 2)
        return;
    char why[INITK_REASON_SIZE];
    va_list args;
    va_start(args, format);
    vsnprintf(why, sizeof why, format, args);
    va_end(args);
    snprintf(step->line[step->lines++], INITK_LOG_MAX, "%s: %s", s->name, why);
}

/* Change state, with the reason; one log line "<name>: <old> -> <new>
 * (<why>)". */
static void move(struct initk_service *s, enum initk_state to, uint64_t now_ms,
                 struct initk_step *step, const char *format, ...) PRINTF_FORMAT(5, 6);
static void move(struct initk_service *s, enum initk_state to, uint64_t now_ms,
                 struct initk_step *step, const char *format, ...)
{
    enum initk_state from = s->run.state;
    va_list args;
    va_start(args, format);
    vsnprintf(s->run.why, sizeof s->run.why, format, args);
    va_end(args);
    if (step->lines < 2)
        snprintf(step->line[step->lines++], INITK_LOG_MAX, "%s: %s -> %s (%s)", s->name,
                 initk_state_name(from), initk_state_name(to), s->run.why);
    if (!step->changed)
        step->from = from;
    step->changed = true;
    step->to = to;
    s->run.state = to;
    s->run.since_ms = now_ms;
    if (to != INITK_STARTING && to != INITK_STOPPING && to != INITK_WAITING)
        s->run.deadline_ms = 0;
    if (to == INITK_FAILED)
        step->outcome = is_critical(s) ? INITK_OUTCOME_RESCUE : INITK_OUTCOME_DEGRADED;
}

/*
 * After a failure (or, for `always`, any end): wait and start again, or
 * fail for good. `why` says what happened.
 */
static void after_end(struct initk_service *s, uint64_t now_ms, struct initk_step *step,
                      const char *why)
{
    struct initk_run *run = &s->run;
    if (s->restart == INITK_RESTART_NEVER) {
        move(s, INITK_FAILED, now_ms, step, "%s; restart = never", why);
        return;
    }

    uint64_t window = seconds_ms(s->restart_window_s);
    /* A run that stayed ready a whole window: healthy again. */
    if (run->state == INITK_READY && run->ready_since_ms != 0 &&
        elapsed(now_ms, run->ready_since_ms) >= window)
        run->backoff_ms = INITK_BACKOFF_FIRST_MS;

    /* Forget the restarts that are out of the window. */
    uint32_t kept = 0;
    for (uint32_t k = 0; k < run->restart_count; k++)
        if (elapsed(now_ms, run->restart_times[k]) < window)
            run->restart_times[kept++] = run->restart_times[k];
    run->restart_count = kept;

    if (run->restart_count >= s->restart_limit) {
        if (s->restart_limit == 0)
            move(s, INITK_FAILED, now_ms, step, "%s; restart_limit is 0", why);
        else
            move(s, INITK_FAILED, now_ms, step,
                 "%s; restarted %u times within %u s already: not started again", why,
                 run->restart_count, s->restart_window_s);
        return;
    }
    if (run->restart_count < INITK_RESTART_LIMIT_MAX)     /* always true: limit <= max */
        run->restart_times[run->restart_count++] = now_ms;
    uint32_t pause = run->backoff_ms != 0 ? run->backoff_ms : INITK_BACKOFF_FIRST_MS;
    run->backoff_ms = pause >= INITK_BACKOFF_MAX_MS / 2 ? INITK_BACKOFF_MAX_MS : pause * 2;
    char text[24];
    initk_format_ms(pause, text, sizeof text);
    move(s, INITK_WAITING, now_ms, step, "%s; starting again in %s", why, text);
    run->deadline_ms = now_ms + pause;
}

/* Ready: with a watchdog, it must say it is alive within watchdog_s
 * (audit 16 M5); without one, nothing waits. */
static void arm_watchdog(struct initk_service *s, uint64_t now_ms)
{
    s->run.deadline_ms = s->watchdog_s != 0 ? now_ms + seconds_ms(s->watchdog_s) : 0;
}

bool initk_on_alive(struct initk_service *s, uint64_t now_ms)
{
    if (s->run.state == INITK_READY && s->watchdog_s != 0)
        arm_watchdog(s, now_ms);
    return false;
}

bool initk_on_started(struct initk_service *s, int64_t pid, uint64_t now_ms,
                      struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    if (s->exclusion != INITK_INCLUDED ||
        (run->state != INITK_STOPPED && run->state != INITK_WAITING))
        return false;
    bool again = run->state == INITK_WAITING;
    if (again)
        run->restarts++;
    run->pid = pid;
    run->started_ms = now_ms;
    run->ready_since_ms = 0;
    run->stop_cause = INITK_STOP_NONE;
    run->kill_sent = false;
    char what[48];
    if (again)
        snprintf(what, sizeof what, "started again (restart %u), process %ld", run->restarts,
                 (long)pid);
    else
        snprintf(what, sizeof what, "started, process %ld", (long)pid);
    if (s->ready == INITK_READY_NOTIFY) {
        move(s, INITK_STARTING, now_ms, step, "%s; it must say it is ready within %u s", what,
             s->start_timeout_s);
        run->deadline_ms = now_ms + seconds_ms(s->start_timeout_s);
    } else {
        move(s, INITK_STARTING, now_ms, step, "%s", what);
        run->ready_since_ms = now_ms;
        move(s, INITK_READY, now_ms, step, "ready = started: ready at once");
        arm_watchdog(s, now_ms);
    }
    return true;
}

bool initk_on_spawn_failed(struct initk_service *s, int error, uint64_t now_ms,
                           struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    if (s->exclusion != INITK_INCLUDED ||
        (run->state != INITK_STOPPED && run->state != INITK_WAITING))
        return false;
    run->pid = 0;
    int e = error < 0 ? -error : error;
    char why[96];
    snprintf(why, sizeof why, "can't be started: %s", error_name(error));
    /* The program is missing or can't be a program: trying again can't
     * help, so it fails now, whatever its restart setting. */
    if (e == ENOENT || e == ENOEXEC || e == EACCES || e == EPERM || e == E2BIG)
        move(s, INITK_FAILED, now_ms, step, "%s", why);
    else
        after_end(s, now_ms, step, why);
    return true;
}

bool initk_on_ready(struct initk_service *s, uint64_t now_ms, struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    if (run->state != INITK_STARTING || s->ready != INITK_READY_NOTIFY)
        return false;
    char took[24];
    initk_format_ms(elapsed(now_ms, run->started_ms), took, sizeof took);
    run->ready_since_ms = now_ms;
    move(s, INITK_READY, now_ms, step, "said it is ready, after %s", took);
    arm_watchdog(s, now_ms);
    return true;
}

void initk_limit_text(const struct initk_service *s, uint32_t passed, char *out, size_t size)
{
    /* Which limits refused it, with their values, e.g. "passed its
     * memory limit (64 MiB)". More than one: each, joined by "and". */
    char part[3][48];
    size_t n = 0;
    if (passed & PROCESS_RGROUP_PASSED_MEMORY)
        snprintf(part[n++], sizeof part[0], "memory limit (%u MiB)", s->memory_max_mib);
    if (passed & PROCESS_RGROUP_PASSED_PROCESSES)
        snprintf(part[n++], sizeof part[0], "process limit (%u)", s->processes_max);
    if (passed & PROCESS_RGROUP_PASSED_HANDLES)
        snprintf(part[n++], sizeof part[0], "files limit (%u per process)", s->files_max);
    if (n == 0) {
        snprintf(out, size, "passed a limit");
        return;
    }
    snprintf(out, size, "passed its %s%s%s%s%s", part[0], n > 1 ? " and " : "",
             n > 1 ? part[1] : "", n > 2 ? " and " : "", n > 2 ? part[2] : "");
}

bool initk_on_exit(struct initk_service *s, int exit_code, uint64_t now_ms,
                   struct initk_step *step)
{
    return initk_on_exit_because(s, exit_code, NULL, now_ms, step);
}

bool initk_on_exit_because(struct initk_service *s, int exit_code, const char *cause,
                           uint64_t now_ms, struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    if (run->state != INITK_STARTING && run->state != INITK_READY &&
        run->state != INITK_STOPPING)
        return false;               /* nothing of it was running */
    run->pid = 0;
    run->has_exited = true;
    run->last_exit = exit_code;
    char how[96], why[INITK_REASON_SIZE];
    if (cause != NULL)
        snprintf(how, sizeof how, "%s", cause);     /* the kernel ended it for this */
    else
        describe_exit_code(exit_code, how, sizeof how);

    switch (run->state) {
    case INITK_STARTING:
        snprintf(why, sizeof why, "ended before it was ready (%s)", how);
        after_end(s, now_ms, step, why);
        break;
    case INITK_READY:
        snprintf(why, sizeof why, "ended (%s)", how);
        if (exit_code != 0 || cause != NULL || s->restart == INITK_RESTART_ALWAYS) {
            after_end(s, now_ms, step, why);
        } else {
            /* on-failure or never, and exit code 0: it finished. */
            run->wanted = false;
            move(s, INITK_STOPPED, now_ms, step, "%s: finished, not started again", why);
        }
        break;
    case INITK_STOPPING:
        if (run->stop_cause == INITK_STOP_START_TIMEOUT && run->wanted) {
            snprintf(why, sizeof why, "not ready within %u s (then %s)", s->start_timeout_s,
                     how);
            after_end(s, now_ms, step, why);
        } else if (run->stop_cause == INITK_STOP_WATCHDOG && run->wanted) {
            /* A hang is a failure: its restart policy decides, and it
             * counts in the window like a crash. */
            snprintf(why, sizeof why, "silent past its %u s watchdog (then %s)", s->watchdog_s,
                     how);
            after_end(s, now_ms, step, why);
        } else if (run->wanted) {
            move(s, INITK_STOPPED, now_ms, step, "stopped (%s); to be started again", how);
        } else {
            move(s, INITK_STOPPED, now_ms, step, "stopped (%s)", how);
        }
        run->stop_cause = INITK_STOP_NONE;
        run->kill_sent = false;
        break;
    default:
        break;
    }
    return true;
}

/* Ask a starting or ready service to end: SIGTERM now, SIGKILL at the
 * deadline. */
static void terminate(struct initk_service *s, enum initk_stop_cause cause, uint64_t now_ms,
                      struct initk_step *step, const char *why)
{
    s->run.stop_cause = cause;
    s->run.kill_sent = false;
    move(s, INITK_STOPPING, now_ms, step, "%s; SIGTERM, SIGKILL after %u s", why,
         s->stop_timeout_s);
    s->run.deadline_ms = now_ms + seconds_ms(s->stop_timeout_s);
    step->action = INITK_ACTION_TERMINATE;
}

bool initk_on_stop_request(struct initk_service *s, const char *why, uint64_t now_ms,
                           struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    run->wanted = false;
    switch (run->state) {
    case INITK_STARTING:
    case INITK_READY:
        terminate(s, INITK_STOP_REQUESTED, now_ms, step, why);
        return true;
    case INITK_STOPPING:
        /* Already ending; it now ends as stopped, whatever the cause was
         * (a start timeout must not turn into a restart). */
        run->stop_cause = INITK_STOP_REQUESTED;
        return true;
    case INITK_WAITING:
        move(s, INITK_STOPPED, now_ms, step, "%s; its restart is called off", why);
        return true;
    default:
        /* Stopped or failed: nothing runs, nothing changes - the caller
         * answers -EALREADY (abi/init.h; audit 16). It stays unwanted. */
        return false;
    }
}

bool initk_on_start_request(struct initk_service *s, const char *why, uint64_t now_ms,
                            struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    /* A service left out for this boot stays out: a broken file or a
     * cycle can't run, and service.<name>=off is the owner's word. */
    if (s->exclusion != INITK_INCLUDED)
        return false;
    run->wanted = true;
    switch (run->state) {
    case INITK_FAILED:
        run->restart_count = 0;
        run->backoff_ms = INITK_BACKOFF_FIRST_MS;
        move(s, INITK_STOPPED, now_ms, step, "%s; it starts afresh", why);
        return true;
    case INITK_WAITING:
        run->deadline_ms = now_ms;  /* no need to wait out the pause */
        return true;
    case INITK_STARTING:
    case INITK_READY:
        return false;               /* already on its way or running: -EALREADY */
    default:
        return true;                /* stopped (it starts when it may), or stopping
                                       (it starts again once it has ended) */
    }
}

bool initk_on_restart_request(struct initk_service *s, const char *why, uint64_t now_ms,
                              struct initk_step *step)
{
    begin(step);
    if (s->exclusion != INITK_INCLUDED)
        return false;
    if (s->run.state == INITK_STARTING || s->run.state == INITK_READY) {
        s->run.wanted = true;
        char text[INITK_REASON_SIZE];
        snprintf(text, sizeof text, "%s; it starts again once it has ended", why);
        terminate(s, INITK_STOP_REQUESTED, now_ms, step, text);
        return true;
    }
    return initk_on_start_request(s, why, now_ms, step);
}

bool initk_on_need_failed(struct initk_service *s, const char *need, uint64_t now_ms,
                          struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    bool waiting = (run->state == INITK_STOPPED && run->wanted) || run->state == INITK_WAITING;
    if (s->exclusion != INITK_INCLUDED || !waiting)
        return false;
    move(s, INITK_FAILED, now_ms, step, "needs '%s', which failed", need);
    return true;
}

bool initk_tick(struct initk_service *s, uint64_t now_ms, struct initk_step *step)
{
    begin(step);
    struct initk_run *run = &s->run;
    if (run->deadline_ms == 0 || now_ms < run->deadline_ms)
        return false;
    switch (run->state) {
    case INITK_STARTING: {
        char why[64];
        snprintf(why, sizeof why, "not ready within %u s", s->start_timeout_s);
        terminate(s, INITK_STOP_START_TIMEOUT, now_ms, step, why);
        return true;
    }
    case INITK_STOPPING:
        if (!run->kill_sent) {
            run->kill_sent = true;
            run->deadline_ms = now_ms + seconds_ms(s->stop_timeout_s);
            step->action = INITK_ACTION_KILL;
            note(s, step, "still running %u s after SIGTERM: SIGKILL", s->stop_timeout_s);
        } else {
            /* SIGKILL can't be refused; if the group still hasn't
             * emptied, say so once and wait for its end without a
             * deadline (there is nothing stronger to send). */
            run->deadline_ms = 0;
            note(s, step, "still not ended %u s after SIGKILL", s->stop_timeout_s);
        }
        return true;
    case INITK_WAITING:
        return false;               /* initk_may_start() says yes now */
    case INITK_READY:
        if (s->watchdog_s != 0) {
            char why[64];
            snprintf(why, sizeof why, "did not say it is alive within %u s (watchdog)",
                     s->watchdog_s);
            terminate(s, INITK_STOP_WATCHDOG, now_ms, step, why);
            return true;
        }
        run->deadline_ms = 0;
        return false;
    default:
        run->deadline_ms = 0;       /* a stale deadline: nothing waits for it */
        return false;
    }
}

uint64_t initk_next_deadline(const struct initk_registry *r)
{
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < r->count; i++) {
        const struct initk_run *run = &r->services[i].run;
        if (run->deadline_ms != 0 && run->deadline_ms < next &&
            (run->state == INITK_STARTING || run->state == INITK_STOPPING ||
             run->state == INITK_WAITING || run->state == INITK_READY))
            next = run->deadline_ms;
    }
    return next;
}

enum initk_outcome initk_outcome(const struct initk_registry *r)
{
    enum initk_outcome outcome = INITK_OUTCOME_NONE;
    for (size_t i = 0; i < r->count; i++) {
        const struct initk_service *s = &r->services[i];
        if (s->run.state != INITK_FAILED)
            continue;
        if (is_critical(s))
            return INITK_OUTCOME_RESCUE;
        outcome = INITK_OUTCOME_DEGRADED;
    }
    return outcome;
}

/* One role the boot can't do without: someone included has it. If not,
 * say why - turned off, can't start, or no service has it at all. */
static bool core_role(const struct initk_registry *r, enum initk_role role, const char *what,
                      char *why, size_t size)
{
    const struct initk_service *other = NULL;
    for (size_t i = 0; i < r->count; i++) {
        const struct initk_service *s = &r->services[i];
        if (s->role != role)
            continue;
        if (s->exclusion == INITK_INCLUDED)
            return true;
        if (other == NULL || s->exclusion == INITK_DISABLED)
            other = s;
    }
    if (other == NULL)
        snprintf(why, size, "there is no %s: no service file says role = \"%s\"", what,
                 initk_role_name(role));
    else if (other->exclusion == INITK_DISABLED)
        snprintf(why, size, "the %s %s is %s", what, other->name, other->excluded_why);
    else
        snprintf(why, size, "the %s %s can't start: %s", what, other->name, other->excluded_why);
    return false;
}

bool initk_core_missing(const struct initk_registry *r, int loaded, const char *dir,
                        char *why, size_t size)
{
    if (loaded < 0) {
        snprintf(why, size, "the service folder %s can't be read (%s)", dir,
                 error_name(-loaded));
        return true;
    }
    if (r->count == 0) {
        snprintf(why, size, "the service folder %s has no service files", dir);
        return true;
    }
    return !core_role(r, INITK_ROLE_ACCOUNTS, "account service", why, size) ||
           !core_role(r, INITK_ROLE_SESSION, "session service", why, size);
}

enum initk_power_next initk_power_after(int err, unsigned tries)
{
    if (err == 0 || err == -EBUSY)
        return INITK_POWER_DONE;
    return tries < INITK_POWER_TRIES ? INITK_POWER_AGAIN : INITK_POWER_RESCUE;
}
