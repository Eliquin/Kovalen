/*
 * policy.c - the session manager's decisions (sessionk.h), as pure
 * functions: no system calls, the time comes in as an argument.
 */
#include "sessionk.h"

/* Note one more crash at `now`; true if that makes too many within the
 * window. `times` holds up to SESSIONK_MAX_CRASHES entries. */
static bool too_many(uint64_t *times, int *count, uint64_t now)
{
    int kept = 0;
    for (int i = 0; i < *count; i++)
        if (now - times[i] < SESSIONK_CRASH_WINDOW_MS)
            times[kept++] = times[i];
    *count = kept;
    if (*count < SESSIONK_MAX_CRASHES)
        times[(*count)++] = now;
    return *count >= SESSIONK_MAX_CRASHES;
}

static void say(char *why, size_t size, const char *format, ...)
{
    if (why == NULL || size == 0)
        return;
    va_list args;
    va_start(args, format);
    vsnprintf(why, size, format, args);
    va_end(args);
}

enum sessionk_verdict sessionk_desktop_ended(struct sessionk_desktop *d,
                                             const struct sessionk_end *e,
                                             char *why, size_t why_size)
{
    char how[64];
    describe_exit_code(e->exit_code, how, sizeof how);
    /* Item 7 (Boot hardening): did it get as far as "ready"? A failure
     * before is a broken start - restarting rarely helps - and one after
     * is a crash of a working desktop, restarted. */
    if (e->was_ready)
        d->start_failures = 0;

    if (e->logout_requested) {
        say(why, why_size, "ended for the logout");
        return SESSIONK_LOGOUT;
    }
    if (e->timed_out) {
        if (++d->start_failures >= SESSIONK_MAX_START_FAILURES) {
            say(why, why_size, "did not say it was ready, %d times in a row; not starting it "
                "again", d->start_failures);
            return SESSIONK_NEVER_READY;
        }
        say(why, why_size, "did not say it was ready in time; starting it once more");
        return SESSIONK_RESTART;
    }
    /*
     * Ended from a task manager (SYS_PROCESS_END; ended_by is who asked, -1
     * the kernel's own task-manager call; main.c leaves out our own): the
     * person wanted THIS desktop gone - typically because it stopped
     * responding - not to leave the session. So it is started again, like
     * after a crash, and counted like one: something that ends the desktop
     * over and over is not left to loop forever.
     */
    if (e->exit_code == EXIT_KILLED && e->ended_by != 0) {
        if (too_many(d->crash_times, &d->crash_count, e->now)) {
            say(why, why_size, "was ended %d times within %d s; not starting it again",
                d->crash_count, SESSIONK_CRASH_WINDOW_MS / 1000);
            return SESSIONK_GAVE_UP;
        }
        say(why, why_size, "was ended by process %ld; starting it again", (long)e->ended_by);
        return SESSIONK_RESTART;
    }
    /*
     * Ended by the kernel for lack of memory (audit 16): it chose the
     * desktop as the biggest program to free RAM, or the desktop's own
     * page could not be given any. Nobody asked for it - least of all the
     * person, whose other programs (with their unsaved work) a logout
     * would end. Started again like after a crash, and counted like one.
     */
    if (e->exit_code == EXIT_OUT_OF_MEMORY) {
        if (too_many(d->crash_times, &d->crash_count, e->now)) {
            say(why, why_size, "was ended by the kernel for lack of memory %d times within "
                "%d s; not starting it again", d->crash_count, SESSIONK_CRASH_WINDOW_MS / 1000);
            return SESSIONK_GAVE_UP;
        }
        say(why, why_size, "was ended by the kernel: out of memory; starting it again");
        return SESSIONK_RESTART;
    }
    if (e->exit_code == 0 || e->exit_code == EXIT_KILLED) {
        say(why, why_size, "closed (%s)", e->exit_code == 0 ? "by the person" : "stopped");
        return SESSIONK_LOGOUT;
    }
    if (!EXIT_IS_CRASH(e->exit_code)) {
        say(why, why_size, "stopped: %s%s", how, e->was_ready ? "" : " while starting");
        return SESSIONK_FAILED;
    }
    if (!e->was_ready) {
        if (++d->start_failures >= SESSIONK_MAX_START_FAILURES) {
            say(why, why_size, "failed while starting (%s), %d times in a row; not starting "
                "it again", how, d->start_failures);
            return SESSIONK_NEVER_READY;
        }
        say(why, why_size, "failed while starting (%s); trying once more", how);
        return SESSIONK_RESTART;
    }
    if (too_many(d->crash_times, &d->crash_count, e->now)) {
        say(why, why_size, "crashed %d times within %d s (%s); not starting it again",
            d->crash_count, SESSIONK_CRASH_WINDOW_MS / 1000, how);
        return SESSIONK_GAVE_UP;
    }
    say(why, why_size, "crashed after it was ready (%s); starting it again", how);
    return SESSIONK_RESTART;
}

const char *sessionk_verdict_name(enum sessionk_verdict v)
{
    switch (v) {
    case SESSIONK_RESTART:     return "is starting again";
    case SESSIONK_LOGOUT:      return "was closed";
    case SESSIONK_FAILED:      return "stopped with an error";
    case SESSIONK_GAVE_UP:     return "crashed too often";
    case SESSIONK_NEVER_READY: return "failed while starting";
    case SESSIONK_CANT_START:  return "could not be started";
    }
    return "ended";
}

void sessionk_console_message(enum sessionk_verdict v, char *out, size_t size)
{
    snprintf(out, size, "The desktop %s. You are at the console; 'desktop' tries again,\n"
             "'log problems' shows what went wrong, 'logout' logs you out.",
             sessionk_verdict_name(v));
}

enum sessionk_login_verdict sessionk_login_ended(struct sessionk_login *l, bool broken,
                                                 uint64_t now)
{
    if (!broken)
        return SESSIONK_LOGIN_CONSOLE_ONCE;
    if (too_many(l->broken_times, &l->broken_count, now))
        return SESSIONK_LOGIN_CONSOLE;
    return SESSIONK_LOGIN_AGAIN;
}
