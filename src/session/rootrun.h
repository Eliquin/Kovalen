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

/* Version 2 (K539; abi/syscall.h struct login_root_run2). */
/* Does every string of `r` end with '\0' inside its field? */
bool rootrun_request2_terminated(const struct login_root_run2 *r);
/* LOGIN_ROOT_JOB_LIST: the same request as version 1's into *r1, which
 * rootrun_request_argv then judges. 0, -EPERM (longer than any entry of
 * the list), -EINVAL (an unused argument not empty). */
int  rootrun_request2_list(const struct login_root_run2 *r2, struct login_root_run *r1);
/* LOGIN_ROOT_JOB_PROGRAM's text: version, job, reserved, unused args
 * empty, std[] all PIPE_SPAWN_INHERIT (-EINVAL otherwise); the program
 * "/bin/NAME" and allowed (login_root_program_ok) and every argument
 * shown-safe text (-EPERM, *why the rule in words). The file itself is
 * judged when it is opened (SPAWN_BOOT_IMAGE). */
int  rootrun_request2_program(const struct login_root_run2 *r, const char **why);
/* Start `path` (a boot-image program, checked again on the open file:
 * SPAWN_BOOT_IMAGE) with `args` as root, detached: no parent, its own
 * group, in "/", root's default environment, no standard handles. 0 and
 * *pid_out, or the spawn's error (-EPERM: not the boot image's own). */
int  rootrun_start_program(const char *path, const char *const *args, size_t count,
                           int64_t *pid_out);

/* The system calls (session_sys_login sends them here). The request is a
 * user pointer to a struct login_root_run or login_root_run2: its first
 * word, the version, says which. `user_ask` is the dialog's struct
 * login_root_ask (K1400: root's password is asked on the secure screen,
 * session/rootprompt.c), or NULL - enough only for LOGIN_ROOT_JOB_REFUSED. */
int64_t rootrun_sys_run(struct process *me, const void *user_ask, const void *user_request);

/* K1400: a request carrying a password is the old way - root's password
 * typed into the desktop - and is refused: -EPERM if `password` (a field
 * of `size` bytes) holds anything, else 0. */
int  rootrun_password_refused(const char *password, size_t size);

/* K1400: the job in words for the secure screen, from the request as the
 * kernel read it (never the dialog's words), and the button's word.
 * `argv`/`argc` from rootrun_request_argv. 0, or -E2BIG if it can't be
 * said whole in `size` bytes (then refused: never shown cut). */
int  rootrun_describe_list(const char *const *argv, size_t argc, char *what, size_t size,
                           const char **action);
int  rootrun_describe_program(const struct login_root_run2 *r, char *what, size_t size);
/* LOGIN_ROOT_DIALOG (K488): the session's desktop names the portalk it
 * just started for a root dialog (0: none). 0, -EPERM (not the desktop),
 * -ESRCH (no such process), -EINVAL (not the desktop's /bin/portalk
 * running as the person). */
int64_t rootrun_sys_dialog(struct process *me, int64_t pid);
int64_t rootrun_sys_password(struct process *me, const char *old_password,
                             const char *new_password);

/* K539 review: a start in the security log, the whole command line: one
 * event "started as root, detached (process N), C argument(s)", then the
 * program and each argument in parts of 40 bytes ("process N argument A
 * (part P of Q): ..."), so nothing is cut. */
/* A LOGIN_ROOT_JOB_REFUSED request (the dialog refused it up front):
 * -EINVAL if malformed (a password given, a bad field), else -EPERM with
 * *rule - the kernel's own rule for it, or the dialog's. Never starts
 * anything, never checks a password. */
int rootrun_request2_refused(const struct login_root_run2 *r, const char **rule);

/* The LOGIN_ROOT_JOB_REFUSED job for the checked caller `me` (uid `uid`):
 * judged and logged (rootrun_request2_refused, rootrun_log_refusal), and
 * the dialog's naming used up (one job per dialog, K488). -EPERM, or
 * -EINVAL for a malformed request. */
int64_t rootrun_refused_job(struct process *me, uint32_t uid, const struct login_root_run2 *r);
/* For the kernel's tests: name a portalk as the desktop would
 * (rootrun_sys_dialog without its checks), and read who is named (0:
 * nobody). */
void rootrun_test_name(int64_t pid, int64_t desktop);
int64_t rootrun_test_named(void);

/* A refused version-2 request in the security log, whole: the rule that
 * decided, the program and each argument in parts, nothing cut. */
void rootrun_log_refusal(uint32_t uid, int64_t caller, const char *rule,
                         const struct login_root_run2 *r);
void rootrun_log_start(uint32_t uid, int64_t caller, int64_t pid, const char *program,
                       const char *const *args, size_t count);

#endif
