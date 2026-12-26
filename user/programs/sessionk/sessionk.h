/*
 * sessionk.h - the session manager: a service of initk (role
 * "session", res/services/sessionk.conf) that decides what the person at
 * the computer gets - the graphical login or the console, their desktop
 * or their console shell - and looks after the desktop: started again
 * after a crash, given up on when it keeps crashing or never starts
 * (docs/SERVICES.md section 7).
 *
 * The kernel does what it asks through SYS_SESSION (abi/session.h) and
 * keeps the parts that must not be a program's word: the password checks,
 * who is logged in, the console. sessionk can crash; initk starts it again
 * and it picks up where the computer is (main.c: recover).
 *
 * THE PARTS
 *   policy.c    the decisions, as pure functions of what happened and
 *               when: no system calls, so --selftest can try every case
 *   main.c      the loop that asks the kernel and follows the policy
 *   selftest.c  `sessionk --selftest`
 */
#ifndef SESSIONK_H
#define SESSIONK_H

#include "kovalen.h"

/* A desktop crashing this often within the window is given up on. */
#define SESSIONK_MAX_CRASHES        3
#define SESSIONK_CRASH_WINDOW_MS    60000
/* A desktop that fails before it said "ready" is tried this many times in
 * a row, then given up on: it is not going to start. */
#define SESSIONK_MAX_START_FAILURES 2
/* ...and one that hasn't said "ready" this long after it started is ended
 * and counted as a failed start: a hang while starting. */
#define SESSIONK_READY_DEADLINE_MS  30000
/* After a crash, a short pause before the restart: the crashed desktop's
 * programs notice it is gone and close in the meantime. */
#define SESSIONK_RESTART_DELAY_MS   500

/* -------------------------------------------------------- the desktop -- */

/* How a desktop run ended - what the policy needs to know. */
struct sessionk_end {
    int      exit_code;         /* process_status.exit_code                */
    int64_t  ended_by;          /* process_status.ended_by; 0 if we did    */
    bool     timed_out;         /* we ended it: no "ready" by the deadline */
    bool     was_ready;         /* it said ready before it ended           */
    bool     logout_requested;  /* `logout`, Start > Log out               */
    uint64_t now;               /* uptime, ms                              */
};

enum sessionk_verdict {
    SESSIONK_RESTART,           /* start it again (after the pause)        */
    SESSIONK_LOGOUT,            /* the person left: end the session        */
    SESSIONK_FAILED,            /* it stopped with an error                */
    SESSIONK_GAVE_UP,           /* it crashed (or was ended) too often     */
    SESSIONK_NEVER_READY,       /* it failed while starting, again         */
    SESSIONK_CANT_START,        /* it could not be started at all          */
};

/* The desktop's history in this session (zero it for a new one). */
struct sessionk_desktop {
    uint64_t crash_times[SESSIONK_MAX_CRASHES];
    int      crash_count;
    int      start_failures;    /* in a row, before "ready"                */
};

/* What to do now that the desktop ended. `why` gets one line for the log
 * (may be NULL). */
enum sessionk_verdict sessionk_desktop_ended(struct sessionk_desktop *d,
                                             const struct sessionk_end *end,
                                             char *why, size_t why_size);

/* A short description of a verdict, for messages ("crashed too often"). */
const char *sessionk_verdict_name(enum sessionk_verdict v);

/* The words for the person, at the console, after the desktop gave out. */
void sessionk_console_message(enum sessionk_verdict v, char *out, size_t size);

/* ---------------------------------------------------- the login screen -- */

/* The login screen's own history: one that keeps crashing makes way for
 * the console (zero it at the start). */
struct sessionk_login {
    uint64_t broken_times[SESSIONK_MAX_CRASHES];
    int      broken_count;
};

enum sessionk_login_verdict {
    SESSIONK_LOGIN_AGAIN,       /* show it again (after the pause)         */
    SESSIONK_LOGIN_CONSOLE_ONCE,/* ended on purpose: the console this once */
    SESSIONK_LOGIN_CONSOLE,     /* it keeps failing: the console from now on */
};

/* The login screen ended without logging anyone in (`broken`: it crashed
 * or could not be started; otherwise it was closed on purpose -
 * Ctrl+Alt+Backspace). */
enum sessionk_login_verdict sessionk_login_ended(struct sessionk_login *l, bool broken,
                                                 uint64_t now);

int sessionk_selftest(void);
/* SYS_SESSION's refusals, asked as the session manager (K462: the
 * reserved rule for a call only sessionk may make); nothing it asks
 * changes the session. Exit 0: all held. */
int sessionk_check_calls(void);

#endif
