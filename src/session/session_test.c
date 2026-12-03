/*
 * session_test.c - the session's rules (session/session.h): which outcome
 * each way a program can end maps to, and that a program crashing again
 * and again is given up on instead of restarted forever.
 *
 * The desktop itself is tested elsewhere (proc/proc_test.c); here small
 * programs stand in for it, through session_run - the very code the
 * desktop session uses.
 */
#include "test/ktest.h"
#include "session/session.h"
#include "drivers/timer.h"
#include "lib/string.h"

KTEST(session_finds_the_desktop_on_the_test_machine)
{
    /* The test machine has a screen and the desktop on its boot disk:
     * nothing should stop the session from starting it. */
    KCHECK(session_desktop_unavailable() == NULL);
    KCHECK_STR_EQ(session_desktop_program(), "desktop");
}

KTEST(session_maps_how_programs_end_to_outcomes)
{
    /* Exit code 0: the user left it. */
    const char *hello[] = { "hello" };
    KCHECK_EQ(session_run(hello, 1, "/"), SESSION_LEFT);
    /* An error exit (crashme without arguments exits with 1): not
     * restarted - an error is not going to go away by itself. */
    const char *usage[] = { "crashme" };
    KCHECK_EQ(session_run(usage, 1, "/"), SESSION_FAILED);
    /* A program that isn't there. */
    const char *missing[] = { "no-such-program" };
    KCHECK_EQ(session_run(missing, 1, "/"), SESSION_CANT_START);
}

KTEST(session_gives_up_on_a_program_that_keeps_crashing)
{
    const char *crash[] = { "crashme", "null" };
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(session_run(crash, 2, "/"), SESSION_GAVE_UP);
    /* Exactly SESSION_MAX_CRASHES runs, with a pause before each restart -
     * not an endless loop, and not given up after the first crash. */
    uint64_t took = timer_uptime_ms() - start;
    KCHECK(took >= 400 * (SESSION_MAX_CRASHES - 1));
    KCHECK(took < SESSION_CRASH_WINDOW_MS);
    KCHECK_STR_EQ(session_end_name(SESSION_GAVE_UP), "crashed too often");
}
