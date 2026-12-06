/*
 * session.h - what the user gets once the kernel has started: the
 * graphical desktop, or the text console (the kernel shell).
 *
 * THE BOUNDARY BETWEEN THE CONSOLE AND THE GRAPHICAL ENVIRONMENT
 *
 * Kovalen has exactly two "front ends", and this module is the one place
 * that decides which of them the user is looking at:
 *
 *   the CONSOLE   - the kernel's own text screen (drivers/screen.c) and
 *                   the shell (shell/). Part of the kernel, always there,
 *                   needs nothing but the framebuffer (or just the serial
 *                   port). It is the fallback for everything.
 *
 *   the DESKTOP   - user/programs/desktop: an ORDINARY USER PROGRAM, the
 *                   window server. It knows nothing about the kernel's
 *                   insides and reaches the hardware only through three
 *                   system-call families: display_* (the screen),
 *                   input_* (keyboard and mouse) and power.
 *
 * Who owns what, and how it changes hands:
 *
 *   resource      owner while the desktop runs     owner otherwise
 *   ----------    ------------------------------   ----------------
 *   framebuffer   the desktop (display handle)     the console
 *   keyboard,     the desktop (input handle)       the shell's line
 *   mouse                                          editor (input/tty.c)
 *   kernel text   still written - into the         the screen
 *   output        console's BACK BUFFER, unseen;
 *                 serial port as always
 *
 * Only the FOREGROUND process (and its children) may open the display or
 * the input (proc/process.c: process_set_foreground). The session makes
 * the desktop the foreground BEFORE it runs (SPAWN_FOREGROUND), so there
 * is no window in which anything else could grab the screen.
 *
 * The screen comes back to the console - with everything written while it
 * was away - when the desktop:
 *   - exits (Start > Shut down's "Exit to console", or an error),
 *   - crashes (the kernel closes its handles like any process's),
 *   - is stopped by Ctrl+Alt+Backspace (proc/syscall_display.c), or
 *   - the kernel PANICS: panic_begin() takes the screen back by force, so
 *     a crash report is always visible, whatever was on the screen.
 *
 * The kernel never draws on the screen while the desktop owns it, and the
 * desktop never sees kernel structures: the boundary is the system-call
 * interface, nothing else. A future graphical environment (a different
 * window server, a login screen) plugs in here by being a different
 * program - see session_desktop_program().
 *
 * WHAT HAPPENS AT THE END OF THE BOOT (session_start)
 *
 *   desktop, unless one of these says "console" (each is logged):
 *     - the kernel command line has the word "console" (the boot menu's
 *       "Kovalen (console only)" entry), or "selftest" (kernel tests)
 *     - there is no framebuffer, or it can't be lent to programs
 *     - the desktop program isn't on the boot disk
 *   then: the desktop runs; if it crashes - or a task manager ends it
 *   (SYS_PROCESS_END) - it is started again (but not
 *   more than SESSION_MAX_CRASHES times within SESSION_CRASH_WINDOW_MS:
 *   a desktop that keeps crashing is broken, and the console is better
 *   than a crash loop). "Started" is not "ready": the desktop says ready
 *   (SYS_LOGIN LOGIN_READY) once its first frame is shown and it reads
 *   input. A crash BEFORE that is "failed while starting": tried once
 *   more, then given up (SESSION_MAX_START_FAILURES in a row,
 *   SESSION_NEVER_READY) - a broken start is not fixed by a crash loop.
 *   Not ready within SESSION_READY_DEADLINE_MS counts the same: it is
 *   ended (a hang while starting would otherwise leave a black screen).
 *   A crash AFTER it is restarted as above. When it ends, for whatever reason, the shell
 *   starts; its `desktop` command starts a new desktop session.
 *
 * Serial log markers (stable, for tests/hw-matrix.sh and for people
 * reading a log): every decision is one klog line starting "Session: ".
 */
#ifndef SESSION_SESSION_H
#define SESSION_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "proc/cred.h"

struct login_info;

#define SESSION_MAX_CRASHES      3
/* A desktop that crashes before it said "ready" (LOGIN_READY) is tried
 * this many times in a row, then given up on: it is not going to start. */
#define SESSION_MAX_START_FAILURES 2
/* ...and one that hasn't said "ready" this long after it started is
 * ended and counted as a failed start: a hang while starting. */
#define SESSION_READY_DEADLINE_MS  30000

/* Tests only: a shorter deadline (0: back to SESSION_READY_DEADLINE_MS). */
void session_set_ready_deadline(uint64_t milliseconds);
#define SESSION_CRASH_WINDOW_MS  60000

/* How a desktop session ended. */
enum session_end {
    SESSION_LEFT,           /* the user left it (Exit to console, Ctrl+C)  */
    SESSION_FAILED,         /* it stopped with an error (exit code != 0)    */
    SESSION_GAVE_UP,        /* it crashed too often; not restarted          */
    SESSION_CANT_START,     /* it could not be started at all               */
    SESSION_NEVER_READY,    /* it crashed while starting, again and again   */
};

/* The program that is the graphical environment. */
const char *session_desktop_program(void);

/*
 * Why the desktop can't run on this machine, or NULL if it can: no
 * screen, graphics unavailable, the program is missing. Doesn't look at
 * the command line (the `desktop` command may start it anyway).
 */
const char *session_desktop_unavailable(void);

/*
 * Run the desktop in the foreground until it ends, restarting it after
 * crashes (see above). `cwd` is its working directory. Messages for the
 * user go to the console (they are seen when it ends) and to the log.
 */
enum session_end session_run_desktop(const char *cwd);

/* The same policy for any program (argv[0] names it): what
 * session_run_desktop uses, and what the kernel tests drive with
 * misbehaving programs. */
enum session_end session_run(const char *const *argv, size_t argc, const char *cwd);

/* A short description of an outcome, for messages ("crashed too often"). */
const char *session_end_name(enum session_end end);

/*
 * The end of the boot, and from then on the computer's whole life: the
 * login screen (or a login at the console), the person's desktop (or
 * console shell) as them, and when they log out, everything of theirs
 * ended and the login screen again. Never returns.
 */
__attribute__((noreturn)) void session_start(void);

/* Who is logged in: false if nobody is. `name` (may be NULL) gets the
 * name, `out` (may be NULL) the credentials. */
bool session_user(char *name, size_t size, struct cred *out);
/* The credentials the session's programs get: the logged-in person's,
 * or (nobody logged in: tests) the caller's own. */
struct cred session_cred(void);

/* A program put a frame on the screen (SYS_DISPLAY_PRESENT): the login
 * screen's or the desktop's first one is a boot step. */
void session_frame_shown(int64_t pid);

/* Log out: ends the desktop; the console shell notices after the
 * command it is running. */
void session_request_logout(void);
bool session_logout_requested(void);

/* SYS_LOGIN (abi/syscall.h). */
int64_t session_sys_login(uint32_t op, const char *name, const char *password,
                          struct login_info *info);

#endif
