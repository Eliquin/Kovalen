/*
 * abi/session.h - SYS_SESSION: what the session manager (sessionk, a
 * service of initk) asks the kernel (docs/SERVICES.md section 7).
 *
 * WHO DECIDES WHAT
 *   sessionk decides: graphical login or console, when to start the
 *   desktop again after a crash, when to give up on it, the deadline for
 *   "ready". It is an ordinary program and can crash; initk starts it
 *   again and it picks up where the computer is (SESSION_INFO).
 *
 *   The kernel keeps what must not be a program's word: who is logged in
 *   (the password checks, SYS_LOGIN), which process is the login screen
 *   and which the desktop (so that only they may ask SYS_LOGIN's
 *   questions), the person's home, and the console - the kernel's own
 *   shell, which runs in a kernel thread.
 *
 * WHO MAY CALL
 *   Only the session manager: a root process started with
 *   PROCESS_SPAWN_SESSION_MANAGER (only process 1 may give that), and
 *   only one at a time. Everyone else: -EPERM. While the rescue console
 *   runs (INIT_RESCUE) every operation but SESSION_INFO is -EBUSY: the
 *   console is the person's, and stays theirs.
 *
 * OPERATIONS (SYS_SESSION, op, a, b)
 *   SESSION_INFO (struct session_info *out) -> 0
 *       Where things are now - also for a sessionk that was just started
 *       again after a crash: who is logged in, which login screen or
 *       desktop runs, whether the console runs.
 *   SESSION_LOGIN_SCREEN () -> process handle
 *       Starts /bin/login as nobody, in the foreground from its first
 *       instruction. -EBUSY if a login screen, a desktop or the console
 *       runs, or someone is logged in.
 *   SESSION_LOGIN_RESULT () -> 1 someone logged in, 0 nobody
 *       After the login screen ended: if it logged someone in (and the
 *       kernel agrees: S10's built-in-password rule), that person's
 *       session begins - their home, their account. -EBUSY while it runs.
 *   SESSION_DESKTOP () -> process handle
 *       Starts the desktop as the logged-in person, in their home, in the
 *       foreground. -ENOENT nobody is logged in; -EBUSY one runs.
 *   SESSION_LOGOUT () -> 0
 *       Ends the session: every program but the services (process 1's,
 *       and what they started), the clipboard, /tmp; the home is put
 *       away. -ENOENT nobody is logged in; -EBUSY a desktop still runs.
 *   SESSION_CONSOLE (uint32_t mode, const char *message) -> SESSION_CONSOLE_*
 *       The console, in the kernel's console thread, and wait for it:
 *         SESSION_CONSOLE_LOGIN     "login:" there, then the person's
 *                                   shell (nobody may be logged in);
 *         SESSION_CONSOLE_CONTINUE  the logged-in person's shell, after
 *                                   their desktop failed: `message` (up
 *                                   to SESSION_MESSAGE_MAX bytes, or
 *                                   NULL) is shown first;
 *         SESSION_CONSOLE_WAIT      only wait for the one that runs.
 *       Returns SESSION_CONSOLE_LOGGED_OUT (they logged out: the kernel
 *       ended their session) or SESSION_CONSOLE_DESKTOP (they typed
 *       `desktop`: still logged in, start their desktop). -EINTR: a
 *       signal; the console goes on - WAIT for it again.
 */
#ifndef ABI_SESSION_H
#define ABI_SESSION_H

#include <stdint.h>

#define SESSION_INFO            1u
#define SESSION_LOGIN_SCREEN    2u
#define SESSION_LOGIN_RESULT    3u
#define SESSION_DESKTOP         4u
#define SESSION_LOGOUT          5u
#define SESSION_CONSOLE         6u

#define SESSION_CONSOLE_LOGIN       1u
#define SESSION_CONSOLE_CONTINUE    2u
#define SESSION_CONSOLE_WAIT        3u

#define SESSION_CONSOLE_LOGGED_OUT  0
#define SESSION_CONSOLE_DESKTOP     1

#define SESSION_MESSAGE_MAX     256

/* session_info.flags */
#define SESSION_LOGGED_IN        (1u << 0)
#define SESSION_LOGIN_RUNNING    (1u << 1)  /* login_pid is the login screen     */
#define SESSION_DESKTOP_RUNNING  (1u << 2)  /* desktop_pid is the desktop        */
#define SESSION_DESKTOP_READY    (1u << 3)  /* it said so (SYS_LOGIN LOGIN_READY) */
#define SESSION_LOGOUT_REQUESTED (1u << 4)  /* `logout`, Start > Log out        */
#define SESSION_CONSOLE_RUNNING  (1u << 5)  /* the console thread runs a session */
#define SESSION_RESCUE           (1u << 6)  /* the rescue console has the screen */
#define SESSION_LOGIN_SHOWN      (1u << 7)  /* the login screen drew its first frame */

#define SESSION_TEXT_MAX        128

struct session_info {
    uint32_t flags;                 /* SESSION_* above                      */
    uint32_t uid;                   /* the logged-in person's (LOGGED_IN)   */
    int64_t  login_pid;             /* LOGIN_RUNNING                        */
    int64_t  desktop_pid;           /* DESKTOP_RUNNING                      */
    uint64_t desktop_ready_ms;      /* uptime when it said ready; 0 not yet */
    char     user[32];              /* the logged-in person's name          */
    /* Why the login must be at the console, or "" for the graphical login:
     * the boot menu asked for it, no screen, the login program missing. */
    char     console_reason[SESSION_TEXT_MAX];
    /* Why the desktop can't run here, or "". */
    char     desktop_problem[SESSION_TEXT_MAX];
};

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct session_info) == 320, "ABI");

#endif
