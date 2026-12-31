/*
 * security.h - the kernel's half of Kovalen's security track items S3,
 * S4 and S10 (PLAN.md section 5). Four parts, one file each:
 *
 *   policy.c    EXECUTION CONTROL (S3). Every program start goes through
 *               exec_policy_open_image(): the program file is opened
 *               ONCE, the file system it is really on decides whether it
 *               may run (the read-only boot image /bin, or a place root
 *               allowed on the disk it allowed it on), and the bytes are
 *               mapped from that same open file, which nobody may write
 *               while the program runs - so nothing can be swapped in
 *               between the check and the load, or after it.
 *   store.c     THE SECURITY STORE: the folder on the system disk with the
 *               account store, the execution policy and the security log
 *               (Kovalen/System). Only the security service - and the
 *               kernel itself when the service is down - may change
 *               anything in it; the VFS asks security_store_guard() before
 *               every change, whoever the caller is, root included.
 *   events.c    THE SECURITY LOG: failed logins, waits, exec refusals,
 *               policy and password changes, the service's life. Kept in
 *               a bounded ring in memory (SECURITY_EVENTS, root only) and
 *               appended to Kovalen/System/security.log by the service;
 *               programs' reports in a ring and a file of their own
 *               (reports.log), with a budget per account (G8).
 *   agents.c    AGENTS (G8, security/agents.h, docs/AGENTS.md): an
 *               identity separate from accounts that every program started
 *               as it carries, its grants (folders, network destinations)
 *               checked by the VFS, the firewall and the system call gate,
 *               and its action records, in a log file of its own.
 *   service.c   THE PROTECTED SECURITY SERVICE (S4): `securityk`, a
 *               program from the boot image that the session starts and
 *               restarts, that nobody - root included - can end, and the
 *               only writer of the store. The kernel hands it the files to
 *               write; when it is not running, the kernel writes them
 *               itself and says so loudly (fail-safe: nobody is locked
 *               out because a service crashed).
 * The wait after wrong passwords (S10) is the account service's
 * (user/programs/accountk/throttle.c, proc/accounts.h) since Foundation 2
 * item 3.
 *
 * The one system call is SYS_SECURITY (abi/security.h); syscall.c.
 *
 * RECOVERY (the owner must never be locked out): boot options that only
 * someone at the keyboard can give, in the boot menu (Limine: press E on
 * the entry and add the word to its cmdline):
 *   execpolicy=off        execution control off for this boot
 *   securityk=off         don't start the security service; the kernel
 *                         writes the store itself (as before v0.2)
 *   reset-root-password   root's password back to the built-in "toor"
 *                         (to be changed at the next login)
 * Each is logged as a warning and as a SECURITY_EVENT_RECOVERY event.
 * A release kernel ignores all three (boot_weakening_option, said in the
 * log; PLAN.md K155).
 */
#ifndef SECURITY_SECURITY_H
#define SECURITY_SECURITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "abi/security.h"
#include "abi/errno.h"
#include "proc/cred.h"
#include "abi/accountservice.h"     /* ACCOUNT_SVC_UID_SECURITYK */

struct process;
struct filesystem;

/* --------------------------------------------------------- policy.c -- */

/*
 * The program loader's only way to open a program file (proc/process.c).
 * `path` is absolute and normalised. Opens it as the calling thread,
 * checks that it is in a trusted place, and returns that same open with
 * writing to the file denied (vfs_deny_write: what was checked is what
 * gets mapped and runs, debt K90) and its size (at most `max_size`).
 * 0, -EUNTRUSTED (logged), -EISDIR, -EFBIG, -ETXTBSY (open for writing
 * now), or the file system's error. exec_policy_close_image undoes it,
 * when the program's memory is gone.
 */
struct vfs_file;
int  exec_policy_open_image(const char *path, uint64_t max_size, struct vfs_file **file_out,
                            uint64_t *size_out);
void exec_policy_close_image(struct vfs_file *file);
/* K539: is `file` (open) a program of the boot image itself - on the
 * read-only boot file system, directly in /bin ("/bin/NAME", no folder
 * under it)? Whatever the execution policy says (an "open" policy trusts
 * everything; this never does). */
bool exec_policy_boot_image(const struct vfs_file *file);
/* Would a program at `path` (absolute) be allowed to run? 0 or
 * -EUNTRUSTED, or why it can't be found. Logs nothing. */
int  exec_policy_check(const char *path);

/* SECURITY_ALLOW / SECURITY_DISALLOW, the caller's rights already
 * checked. Saved through the store. */
int  exec_policy_allow(const char *path, uint32_t flags);
int  exec_policy_disallow(const char *path);
/* The places: up to `max` into `out`; returns how many there are. */
size_t exec_policy_places(struct security_place *out, size_t max);
/* Read the policy file from the store (security_store_attach does). */
void exec_policy_load_store(void);
/* Programs refused since boot; is execution control off (execpolicy=off)? */
uint32_t exec_policy_refused(void);
bool exec_policy_open(void);
/* For tests: drop every allowed place (not saved), and turn the
 * execpolicy=off override on or off. */
void exec_policy_test_reset(void);
void exec_policy_test_open(bool open);
/* The override itself: -1 (none: execpolicy=off on the command line
 * decides), 0 (closed) or 1 (open); returns what it was. */
int  exec_policy_test_override(int value);
/* For tests (K994): a one-shot hook exec_policy_allow calls after adding
 * the place and before saving it (the place is not trusted then). */
void exec_policy_test_allow_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool exec_policy_test_allow_hook_disarm(void);

#define EXEC_POLICY_FILE   "exec-policy"      /* in the store folder */

/* ---------------------------------------------------------- store.c -- */

/* The store folder is `folder` ("Kovalen/System") on the file system `fs`
 * mounted at `mount` ("/disk"). Marks it (see store.c), reads the
 * policy. NULL fs: there is no store (accounts in memory). A store whose
 * marker path does not fit FILE_PATH_MAX is refused the same way: logged,
 * and no store at all rather than a path cut short (lib/path_join.h). */
void security_store_attach(struct filesystem *fs, const char *mount, const char *folder);
void security_store_detach(void);
/* "/disk/Kovalen/System" (FILE_PATH_MAX), or false if there is none. */
bool security_store_path(char *out);
/* Is a store attached on a volume that takes writes? False with none, or
 * on a read-only one (what the disk gates mount read-only is never the
 * system volume; this is the check for everything else). *volume_out
 * (may be NULL): the store's file system, to tell one volume from
 * another - compared, never used. */
bool security_store_writable(const void **volume_out);
/* Changes at every attach and detach (K814: what was read from one store
 * is never taken for another's, even one at the same address). */
uint64_t security_store_generation(void);
/* For tests: the attached store's parts (to attach it again after). */
bool security_store_test_get(struct filesystem **fs_out, char *mount, char *folder);

/*
 * The VFS asks this before changing anything (opening for writing,
 * creating, deleting, renaming, chmod, chown) at `relative` on `fs`,
 * with fs's lock held. 0, or -EPERM if it is in the store and the caller
 * is not the security service (nor the kernel writing the store itself).
 * The refusal is logged.
 */
int  security_store_guard(struct filesystem *fs, const char *relative);

/*
 * Write a whole file in the store atomically, as the security service -
 * or, when it is not running or does not answer, as the kernel itself
 * (logged loudly). `name` is a file name in the store folder. 0 or an
 * error; -ENOENT when there is no store.
 */
int  security_store_replace(const char *name, const void *data, size_t size);
/* The kernel's own write (REPLACE, APPEND, or SECURITY_REQUEST_REMOVE_MARK:
 * the file taken away, the folder synced), not asking the service: for
 * the marker, and the log when there is no service. */
#define SECURITY_REQUEST_REMOVE_MARK 0x100u     /* the kernel's own, never a request */
int  security_store_write_kernel(uint32_t kind, const char *name, const void *data, size_t size);
/*
 * K440 (store.c, "WHICH STRAY BYTES ARE ATTESTED"): may the next write to
 * the log `name` attest bytes after its last linked line as an
 * interrupted write? Only after an unclean stop (until the log is first
 * written in this start) or after a write to it failed or was cut.
 * security_store_log_written: how a write to it ended (0, or the error:
 * also -EPIPE for a writer that died in the middle). The kernel's own
 * appends (security_store_write_kernel) do both themselves.
 * security_store_logs_open: false once the shutdown closed the logs.
 * security_store_close_logs: the shutdown's (service.c): no append after
 * it; "stopped cleanly" is written unless `busy` (the service may still
 * be writing) or a log waits to be attested (-EBUSY then).
 */
bool security_store_log_may_attest(const char *name);
void security_store_log_written(const char *name, int err);
bool security_store_logs_open(void);
int  security_store_close_logs(bool busy);
/*
 * K439 (store.c, THE KERNEL'S ANCHOR): the service's log writes tell the
 * kernel before (the log's full path; this boot's first write reads where
 * its chain ends; returns the write's token, 0 for a log past the table)
 * and after (with that token: the end read back, unless the next write
 * ended it already), so the kernel knows each log's chain for the boot;
 * the kernel's own appends do both themselves.
 * security_store_log_anchors: the records (SECURITY_LOG_ANCHORS).
 */
uint64_t security_store_log_anchor_before(const char *path);
void   security_store_log_anchor_after(const char *path, uint64_t token);
size_t security_store_log_anchors(struct security_log_anchor *out, size_t max);
/* For tests: forget what this start knows of the logs, as at a new start
 * after a clean (or unclean) stop, and open them again. The next attach
 * is taken as a new start's too (it reads "stopped cleanly" again). */
void security_store_test_restart(bool clean);
/* For load functions: read a whole store file (as the kernel). NAME.new
 * is read when NAME is missing (what a first save cut before its rename
 * leaves: it may be short; store.c "what a power cut left"), and the
 * reader then settles it (below). */
int  security_store_read(const char *name, size_t max, void **data_out, size_t *size_out);

/*
 * K426: a reader's verdict on what it read. If NAME is missing and
 * NAME.new is there (an unfinished first save, read in NAME's place):
 * `whole` - it becomes NAME; not whole (it doesn't parse: cut short) -
 * it is kept aside as NAME.unfinished-N (never read, never deleted) and
 * the file is as before that save, none. Then 1 (*number_out: N when
 * kept aside). 0: nothing unfinished (NAME is the file, or neither is
 * there, or no store) - a damaged NAME is the reader's to handle as
 * before. An error: it stays where it is. Only the file's own writer may
 * call it, holding its own lock from the read to the settle (K500: the
 * policy's change_mutex, apps_mutex, accountk's one request at a time),
 * so no save of that file runs in between and what is settled is what
 * was read. `whole` must be the format's own completeness check (an end
 * line), not "it parses": a prefix cut between two lines parses too.
 */
int  security_store_settle(const char *name, bool whole, unsigned *number_out);
/* The same, but a short leftover is kept aside as NAME.damaged-N: a
 * reader that FAILS CLOSED on a cut first save (the accounts, K498) -
 * security_store_has_aside and _read_aside then see it, after a restart
 * too, as for any damaged file. */
int  security_store_settle_damaged(const char *name, bool whole, unsigned *number_out);

/*
 * A store file found damaged is KEPT ASIDE, never written over (G8, the
 * accounts' FAIL CLOSED): NAME (or, without it, NAME.new) is renamed to
 * NAME.damaged-N, the first N of 1..SECURITY_STORE_ASIDE_MAX not taken,
 * as the kernel itself, and synced. 0 and *number_out, or an error and
 * the file stays where it is (-ENOSPC: every N is taken; -ENOENT: no such
 * file). security_store_has_aside: is any NAME.damaged-N there?
 */
#define SECURITY_STORE_ASIDE_MAX 16
int  security_store_set_aside(const char *name, unsigned *number_out);
bool security_store_has_aside(const char *name);
/* K427: read the newest damaged copy back (NAME.damaged-N, the highest N
 * there): 0 with a kmalloc'd *data_out (the caller wipes and frees it),
 * its size and N; -ENOENT (none), -EFBIG (more than `max`), -EISDIR, or
 * the disk's error. What is in it is hostile input to whoever reads it. */
int  security_store_read_aside(const char *name, size_t max, void **data_out,
                               size_t *size_out, unsigned *number_out);

/* For tests: the next `count` security_store_read()s of `name` fail with
 * `err` (a disk that can't be read); NULL or count 0 ends it. */
void security_store_test_fail_reads(const char *name, int err, uint32_t count);
/* For tests: the next `count` reads of the end of the log `name` (a file
 * name; K439's anchor and the chain's own) fail with -EIO; NULL ends it. */
void security_store_test_fail_end_reads(const char *name, uint32_t count);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool security_store_test_fail_reads_disarm(void);
/* For tests, on any folder (no store attached): what an attach does with
 * leftover NAME.new files (0, or the first error; how many were left for
 * their reader - no NAME - and how many deleted), and the kernel's own
 * whole-file write. */
int  security_store_test_tidy(const char *folder, unsigned *left, unsigned *removed);
/* For tests: security_store_settle on any absolute path (no store). */
int  security_store_test_settle(const char *path, bool whole, unsigned *number_out);
int  security_store_test_write(const char *path, const void *data, size_t size);

#define SECURITY_STORE_MARKER ".kovalen-security-store"

/* ---------------------------------------------------- check_budget.c -- */

/* How often an account (not root) may make the kernel hash an app: a
 * burst, then a steady rate, per kind (check_budget.c says why). 0, or
 * -EAGAIN: none left now (nothing was done). */
enum security_budget_kind {
    SECURITY_BUDGET_APP_CHECK = 0,      /* SECURITY_APP_CHECK              */
    SECURITY_BUDGET_CHECK_EXEC = 1,     /* SECURITY_CHECK_EXEC             */
};
#define SECURITY_BUDGET_KINDS 2
int  security_check_budget(uint32_t uid, enum security_budget_kind kind);
void security_check_budget_test_reset(void);

/* --------------------------------------------------------- events.c -- */

/*
 * Record an event: in the ring, in the kernel log, and (by the service)
 * in the log file. `uid`/`pid`: who did it (pid 0: the kernel). `subject`
 * may be NULL. Never blocks for long; safe from any thread that may
 * sleep.
 */
void security_event(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                    const char *format, ...) __attribute__((format(printf, 5, 6)));
/* SECURITY_EVENTS: events with seq > after, oldest first. */
size_t security_events_copy(struct security_event *out, size_t max, uint64_t after);
uint64_t security_events_last(void);
/* A command line in the log (K539): `header` as one event, then the rule
 * that decided (if any, whole), the program and each argument in parts of
 * SECURITY_LOG_PART bytes ("TAG argument A (part P of Q): ..."). At most
 * SECURITY_LOG_COMMAND_PARTS parts of the line (about 400 bytes), so a
 * long line can't flood the ring; a longer one ends with "TAG cut here:
 * the line is N bytes" and "TAG sha256 HEX" (security_command_hash). For
 * the root dialog's starts and refusals and a root task's refusals. At
 * most 3 + rule parts + SECURITY_LOG_COMMAND_PARTS events. */
#define SECURITY_LOG_PART           40
#define SECURITY_LOG_COMMAND_PARTS  10
/* The SHA-256 of a command line as logged: the program and each argument,
 * each with its '\0', in order, a secret argument as SECURITY_SECRET_TEXT
 * (security_argument_is_secret); *bytes their total length. */
void security_command_hash(const char *program, const char *const *args, size_t count,
                           uint8_t out[32], size_t *bytes);
void security_log_command(uint32_t kind, uint32_t uid, int64_t pid, const char *subject,
                          const char *header, const char *tag, const char *rule,
                          const char *program, const char *const *args, size_t count);
/* Is args[index] of `program args...` a secret that the log must not
 * hold (review r3, finding 1)? `wifi connect NAME PASSWORD`'s password;
 * every word after `users create NAME`; any argument of passwd or su
 * but an account's name; `run` and `sudo` judged by the line they run.
 * security_log_command writes SECURITY_SECRET_TEXT in its place. */
bool security_argument_is_secret(const char *program, const char *const *args, size_t count,
                                 size_t index);
#define SECURITY_SECRET_TEXT "(a secret: not logged)"
/* For the service: the not yet written events as log lines, at most
 * `size` bytes into `out`; *last_out = the seq of the last one in it.
 * Returns the bytes (0: nothing new). */
size_t security_events_pending_text(char *out, size_t size, uint64_t *last_out);
void   security_events_written(uint64_t last);
/* For tests (K989): the "lost" line pending_text starts with, into `size`
 * (> 1) bytes; its length (< size). */
size_t security_events_test_lost_notice(char *out, size_t size, uint64_t lost,
                                        const char *what);
/* SECURITY_REPORT: a budget per account and a limit over all (abi/
 * security.h). 0 or -EAGAIN. */
int    security_events_report(uint32_t uid, int64_t pid, const char *program,
                              const char *text);

#define SECURITY_LOG_FILE      "security.log"
#define SECURITY_REPORTS_FILE  "reports.log"

/*
 * The writers of the store's logs (the service, and the kernel's own
 * writer while it is down) take the next lines of whichever log has some
 * - security.log, reports.log, an agent's agent-UID-NAME.log - with
 * security_logs_pending: the bytes (0: nothing waiting), and in *b which
 * file and how far; once they are on the disk, security_logs_written(b).
 */
#define SECURITY_LOG_EVENTS   1u
#define SECURITY_LOG_REPORTS  2u
#define SECURITY_LOG_AGENT    3u
struct security_log_batch {
    uint32_t source;                    /* SECURITY_LOG_*                  */
    uint32_t agent;                     /* _AGENT: which                   */
    uint64_t last;                      /* how far (the source's own mark) */
    char     name[64];                  /* the file in the store folder    */
};
size_t security_logs_pending(char *out, size_t size, struct security_log_batch *b);
void   security_logs_written(const struct security_log_batch *b);

/* -------------------------------------------------------- service.c -- */

/*
 * The security service is a service of process 1 (initk,
 * res/services/securityk.conf): initk starts /bin/securityk as root with
 * SPAWN_PROTECTED and starts it again when it ends, by its restart
 * policy. The kernel hears of each start and end from process.c
 * (security_service_started / _ended) and keeps what its requests need.
 *
 * security_service_init, once at the boot before process 1 starts: the
 * kernel's log writer, which writes the events to security.log while the
 * service is not running (not started yet, being restarted, given up, or
 * off for this boot - service.securityk=off).
 */
void security_service_init(void);
void security_service_started(struct process *p);  /* process.c, at spawn  */
void security_service_ended(struct process *p, int exit_code); /* at exit */
#define SECURITY_SERVICE_PROGRAM      "securityk"
/* The account it runs as (K142): the store folder is its own, 0700, so it
 * needs nothing of root's. */
#define SECURITY_SERVICE_UID          ACCOUNT_SVC_UID_SECURITYK
#define SECURITY_SERVICE_CRED         ((struct cred){ SECURITY_SERVICE_UID, SECURITY_SERVICE_UID, 0 })

/*
 * THE PROTECTED PROCESS. The kernel marks one process, the security
 * service, as protected when it starts it (process.c, SPAWN_PROTECTED):
 * then no other process may end it, suspend it, change its priority, read
 * or write its memory or take its handles - root's programs included.
 * Every place that does one of those to another process asks
 * security_process_protected() first and refuses (-EPERM).
 */
int  security_protect(struct process *p);          /* process.c, at spawn */
void security_unprotect(struct process *p);        /* process.c: spawn failed */
bool security_process_protected(const struct process *p);
/* Is the calling thread the protected service's? */
bool security_service_is_current(void);
bool security_service_running(int64_t *pid_out);
uint32_t security_service_restarts(void);
bool security_service_failed(void);

/* Hand the service a request and wait for its answer (store.c): 0 =
 * done, else why not (-ENOENT: no service; -ETIMEDOUT: it did not
 * answer, and it was stopped). */
int  security_service_request(uint32_t kind, const char *path, const void *data, size_t size);
/* Wake the service: there are events to write. */
void security_service_kick(void);
/* The shutdown (storage_shutdown, K440): no more log lines are handed out
 * (to the service or the kernel's own writer); a write the service is
 * doing is waited for (a moment), then the store closes the logs
 * (security_store_close_logs). */
void security_logs_close(void);

/* For tests only: put back what security_service_failed() and _restarts()
 * said before a test started and ended services of its own. */
void security_service_test_restore(bool failed, uint32_t restart_count);

/* SYS_SECURITY's service operations. */
int64_t security_service_wait(struct security_request *user_out, uint64_t timeout_ms);
int64_t security_service_done(uint64_t id, int64_t result);

/* SYS_SECURITY (proc/syscall.c's table). */
int64_t security_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* SECURITY_SERVICE_DONE's result (K889): 0 or -1..-SECURITY_SERVICE_ERRNO_MAX,
 * the range of the kernel's error numbers; anything else is refused. */
#define SECURITY_SERVICE_ERRNO_MAX 4095
bool security_service_result_valid(int64_t result);

#endif
