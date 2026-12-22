/*
 * session/rootrun.h - the root dialog's kernel side (TK5c).
 *
 * SYS_LOGIN's LOGIN_ROOT_RUN: the system's root dialog (/bin/portalk,
 * started by the session's desktop) asks the person for root's password
 * and the kernel starts ONE program of a short list as root. Nothing
 * else can use it: an app that wants root work asks the desktop for the
 * dialog (wm_choose, WM_CHOOSE_ROOT), and the person sees the system
 * mark, the action and its argument before typing anything.
 *
 * And LOGIN_PASSWORD: the caller changes its own password with the old
 * one (Settings > Users), so no program types passwords into a hidden
 * terminal any more.
 *
 * Why a kernel list and not "any program as root": the dialog is a door
 * the person opens with root's password, and a door that opens onto
 * everything would make every app that may ask for it a root app. The
 * list names exactly the root work Settings does today; docs/TOOLKIT.md
 * section 9 says how an entry is added (a kernel change, reviewed).
 */
#ifndef SESSION_ROOTRUN_H
#define SESSION_ROOTRUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/syscall.h"
#include "proc/cred.h"

struct process;

/* The program every entry of the list starts (the boot image's). */
#define ROOTRUN_PROGRAM "settings"
#define ROOTRUN_PROGRAM_PATH "/bin/settings"
/* The root dialog's own program: only it may call LOGIN_ROOT_RUN. */
#define ROOTRUN_DIALOG  "/bin/portalk"
/* The most argv a list entry has (program, action, argument, options:
 * an install's --no-window, --expect=NAME and --sha256=HEX, K487). */
#define ROOTRUN_ARGV_MAX 6

/* Who may call LOGIN_ROOT_RUN, from the facts about the caller (kept
 * apart so a test can try each one): /bin/portalk from the boot image,
 * whose parent is the session's desktop, running as the logged-in
 * person, not as an agent. 0 or -EPERM. */
int  rootrun_caller_allowed(bool system_program, const char *path, int64_t parent_pid,
                            int64_t desktop_pid, const struct cred *cred,
                            bool logged_in, uint32_t person_uid);

/* K488: is the caller the portalk the desktop named for the root dialog
 * (LOGIN_ROOT_DIALOG), named by the session's desktop of now? 0 or -EPERM
 * (the facts kept apart so a test can try each). */
int  rootrun_dialog_named(int64_t caller_pid, int64_t named, int64_t named_by,
                          int64_t desktop_pid);

/* Is the request one of the list? Its strings must already be checked to
 * end inside their fields (rootrun_request_terminated). Fills argv
 * (pointing into `r`) and *argc with what the kernel starts. 0, -EPERM
 * (not on the list) or -EINVAL (a malformed request). */
int  rootrun_request_argv(const struct login_root_run *r, const char *argv[ROOTRUN_ARGV_MAX],
                          size_t *argc);

/* Does every string of `r` end with '\0' inside its field? */
bool rootrun_request_terminated(const struct login_root_run *r);

/* The system calls (session_sys_login sends them here). */
int64_t rootrun_sys_run(struct process *me, struct login_root_run *user_request);
/* LOGIN_ROOT_DIALOG (K488): the session's desktop names the portalk it
 * just started for a root dialog (0: none). 0, -EPERM (not the desktop),
 * -ESRCH (no such process), -EINVAL (not the desktop's /bin/portalk
 * running as the person). */
int64_t rootrun_sys_dialog(struct process *me, int64_t pid);
int64_t rootrun_sys_password(struct process *me, const char *old_password,
                             const char *new_password);

#endif
