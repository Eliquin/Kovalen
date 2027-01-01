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
 * WHO DECIDES (docs/SERVICES.md section 7)
 *
 *   sessionk, a service of initk (res/services/sessionk.conf), decides:
 *   the graphical login or the console, starting the desktop again after
 *   a crash, giving up on it, the deadline for "ready". It asks the
 *   kernel through SYS_SESSION (abi/session.h): start the login screen,
 *   take its result, start the desktop, log out, run the console.
 *
 *   The kernel keeps what must not be a program's word: who is logged
 *   in (the password checks, SYS_LOGIN), which process is the login
 *   screen and which the desktop (only they may ask SYS_LOGIN's
 *   questions), the person's home, what a logout ends, and the console
 *   itself - the kernel's shell, in the console thread
 *   (session_console_thread: the boot thread, once process 1 runs).
 *
 *   THE RESCUE CONSOLE (session_rescue): when process 1 can't run the
 *   computer - /bin/initk missing or failing, or a critical service
 *   failed for good (INIT_RESCUE) - the console thread takes the screen
 *   and the input from whatever graphical program has them, ends the
 *   session there was, and from then on offers "login:" and the
 *   person's shell, with the reason, for as long as the computer runs.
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

/* The program that is the graphical environment. */
const char *session_desktop_program(void);

/*
 * Why the desktop can't run on this machine, or NULL if it can: no
 * screen, graphics unavailable, the program is missing. Doesn't look at
 * the command line (the `desktop` command may start it anyway).
 */
const char *session_desktop_unavailable(void);

/*
 * The boot thread's work once process 1 runs, for the rest of the
 * computer's life: the console sessions SYS_SESSION asks for, and the
 * rescue console. Never returns.
 */
__attribute__((noreturn)) void session_console_thread(void);

/* The kernel shell's `desktop` command at the console: the session
 * manager starts it once the shell has ended (in the rescue console: once,
 * here, without restarts). */
void session_console_desktop(void);

/* Open the rescue console with `reason` (see above). -EALREADY: it is
 * open already (the reason is logged). */
int  session_rescue(const char *reason);
bool session_rescue_active(void);

/* Who is logged in: false if nobody is. `name` (may be NULL) gets the
 * name, `out` (may be NULL) the credentials. */
bool session_user(char *name, size_t size, struct cred *out);
/*
 * Delete an account and retire its home (K496): root's `users delete`
 * and SYS_ACCOUNT's ACCOUNT_DELETE. "Not the person logged in", the
 * delete and the home's retirement happen under the session's login
 * gate, which every login also takes to commit (and which then checks
 * the account still exists with the uid the password check gave). So a
 * login can't slip in between the check and the home's deletion, and a
 * login whose password was checked before the delete can't commit
 * after it. -EBUSY: the account is logged in now; otherwise
 * account_delete's result. On 0, *home_error gets homes_retire's (0 or
 * a negative error) and `kept` where the files were kept (or "").
 */
int session_delete_account(const char *name, bool delete_home, char *kept, size_t size,
                           int *home_error);

/* Is process `pid` the session's login screen, while nobody is logged
 * in and before it has logged anyone in? (K770: it alone, then, may
 * switch the keyboard layout; proc/syscall_input.c.) */
bool session_is_login_screen(int64_t pid);

/* May `c` (process `pid`) learn that root still has the built-in password
 * (SECURITY_STATUS, LOGIN_INFO; K889)? It tells anyone the way to root,
 * so only those who must act on it: root, the login screen (its hint),
 * the person logged in (Settings' warning, which leads them to change
 * it); never an agent, a service account or another account's program. */
bool session_may_know_root_default(const struct cred *c, int64_t pid);
/* LOGIN_INFO's flags for `caller` (process `pid`): the built-in root
 * password's two flags only where session_may_know_root_default says. */
uint32_t session_login_flags(const struct cred *caller, int64_t pid);
/* Its two root flags from root's state, for one who may know or not. */
uint32_t session_login_root_flags(bool may_know, bool is_default, bool must_change);
/* LOGIN_FLAG_DISK_* from fs/storage.h's STORAGE_REFUSED_* bits (K1412). */
uint32_t session_login_disk_flags(uint32_t refusals);

/* The session's desktop process, or 0. */
int64_t session_desktop_pid(void);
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

/* SYS_SESSION (abi/session.h). */
int64_t session_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* Tests only: SESSION_CONSOLE calls `runner` (NULL: back to the console
 * thread) - the test kernel has no console thread; a person "logged in"
 * without a password check (session_test_login); and everything
 * forgotten again (session_test_forget). */
void session_test_console_runner(int (*runner)(uint32_t mode, const char *message));
void session_test_login(const char *name, struct cred who);
/* Tests only: log `name` in through the real commit (the login gate and
 * the account check, K496), without a password check or a home: true if
 * it was committed. */
bool session_test_login_commit(const char *name, struct cred who);
/* Tests only: `hook` runs inside session_delete_account, after its "not
 * logged in" check and before the delete, with the account marked as
 * being deleted and the login gate free (K501; NULL: none). */
void session_test_delete_hook(void (*hook)(const char *name));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool session_test_delete_hook_disarm(void);
void session_test_forget(void);
/* Tests only: the logout counts process `pid` as one of the person's
 * programs still running but never tells it to end - a program that does
 * not end when told (0: none). session_test_logout: SESSION_LOGOUT as
 * the session manager's call does it (-ENOENT: nobody logged in; -EBUSY
 * while a login screen, desktop or console runs). */
void session_test_unstoppable(int64_t pid);
int64_t session_test_logout(void);
/* Tests: the login screen's pid, as if sessionk had started it (0:
 * none); session_test_login_round: open (true) the login round's layout
 * record as login_screen_op does, or forget it (K770's tests; a login's
 * restore is tested through session_test_login_commit). */
void session_test_login_pid(int64_t pid);
void session_test_login_round(bool open);
/* Tests: the desktop's pid, as if sessionk had started it (rootrun.c
 * checks the root dialog's parent against it); 0 forgets it. */
void session_test_desktop_pid(int64_t pid);
/* Tests only: SESSION_DESKTOP starts argv[0] with these arguments instead
 * of the desktop (NULL: the desktop again). `argv` must outlive its use. */
void session_test_desktop(const char *const *argv, size_t argc);
/* ...and for the login screen (NULL: the real one again). */
void session_test_login_program(const char *const *argv, size_t argc);
/* The login screen's pid once it drew its first frame, else 0. */
int64_t session_test_login_shown(void);

/* The console's "login:" after the password was read (review r3,
 * finding 12): `how` is shell_read_secret's result (enum shell_secret,
 * shell/common.h). A Ctrl+C or a password too long is no try at all -
 * ASK_AGAIN, never a wrong password that counts against the name (S10) -
 * and only an empty password ENTERED for root may start the rescue
 * console's recovery (`rescue_possible`: the rescue console, no encrypted
 * homes, a locked accounts file). Else CHECK it. For login_console and
 * its tests. */
enum console_login_step {
    CONSOLE_LOGIN_ASK_AGAIN,
    CONSOLE_LOGIN_RESCUE,
    CONSOLE_LOGIN_CHECK,
};
enum console_login_step session_console_login_step(const char *name, int how,
                                                   const char *secret, bool rescue_possible);

/* SYS_LOGIN (abi/syscall.h). */
int64_t session_sys_login(uint32_t op, const char *name, const char *password,
                          struct login_info *info);

#endif
