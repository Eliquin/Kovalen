/*
 * security.h - the kernel's half of Kovalen's security track items S3,
 * S4 and S10 (PLAN.md section 5). Four parts, one file each:
 *
 *   policy.c    EXECUTION CONTROL (S3). Every program start goes through
 *               exec_policy_load(): the program file is opened ONCE, the
 *               file system it is really on decides whether it may run
 *               (the read-only boot image /bin, or a place root allowed
 *               on the disk it allowed it on), and the bytes are read
 *               from that same open file - so nothing can be swapped in
 *               between the check and the load.
 *   store.c     THE SECURITY STORE: the folder on the system disk with the
 *               account store, the execution policy and the security log
 *               (Kovalen/System). Only the security service - and the
 *               kernel itself when the service is down - may change
 *               anything in it; the VFS asks security_store_guard() before
 *               every change, whoever the caller is, root included.
 *   events.c    THE SECURITY LOG: failed logins, waits, exec refusals,
 *               policy and password changes, the service's life. Kept in
 *               a bounded ring in memory (SECURITY_EVENTS, root only) and
 *               appended to Kovalen/System/security.log by the service.
 *   service.c   THE PROTECTED SECURITY SERVICE (S4): `securityd`, a
 *               program from the boot image that the session starts and
 *               restarts, that nobody - root included - can end, and the
 *               only writer of the store. The kernel hands it the files to
 *               write; when it is not running, the kernel writes them
 *               itself and says so loudly (fail-safe: nobody is locked
 *               out because a service crashed).
 *   throttle.c  THE WAIT AFTER WRONG PASSWORDS (S10): per account, 1, 2,
 *               4, 8, 16, then at most 30 s, enforced here and not in any
 *               login screen.
 *
 * The one system call is SYS_SECURITY (abi/security.h); syscall.c.
 *
 * RECOVERY (the owner must never be locked out): boot options that only
 * someone at the keyboard can give, in the boot menu (Limine: press E on
 * the entry and add the word to its cmdline):
 *   execpolicy=off        execution control off for this boot
 *   securityd=off         don't start the security service; the kernel
 *                         writes the store itself (as before v0.2)
 *   reset-root-password   root's password back to the built-in "toor"
 *                         (to be changed at the next login)
 * Each is logged as a warning and as a SECURITY_EVENT_RECOVERY event.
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

struct process;
struct filesystem;

/* --------------------------------------------------------- policy.c -- */

/*
 * The program loader's only way to read a program file (proc/process.c).
 * `path` is absolute and normalised. Opens it as the calling thread,
 * checks that it is in a trusted place, and reads it whole into a new
 * kmalloc'd buffer (at most `max_size` bytes). 0, -EUNTRUSTED (logged),
 * -EISDIR, -EFBIG, or the file system's error.
 */
int  exec_policy_load(const char *path, size_t max_size, void **image_out, size_t *size_out);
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

#define EXEC_POLICY_FILE   "exec-policy"      /* in the store folder */

/* ---------------------------------------------------------- store.c -- */

/* The store folder is `folder` ("Kovalen/System") on the file system `fs`
 * mounted at `mount` ("/disk"). Marks it (see store.c), reads the
 * policy. NULL fs: there is no store (accounts in memory). */
void security_store_attach(struct filesystem *fs, const char *mount, const char *folder);
void security_store_detach(void);
/* "/disk/Kovalen/System" (FILE_PATH_MAX), or false if there is none. */
bool security_store_path(char *out);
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
/* The kernel's own write (REPLACE or APPEND), not asking the service:
 * for the marker, and the log when there is no service. */
int  security_store_write_kernel(uint32_t kind, const char *name, const void *data, size_t size);
/* For load functions: read a whole store file (as the kernel). */
int  security_store_read(const char *name, size_t max, void **data_out, size_t *size_out);

#define SECURITY_STORE_MARKER ".kovalen-security-store"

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
/* For the service: the not yet written events as log lines, at most
 * `size` bytes into `out`; *last_out = the seq of the last one in it.
 * Returns the bytes (0: nothing new). */
size_t security_events_pending_text(char *out, size_t size, uint64_t *last_out);
void   security_events_written(uint64_t last);
/* SECURITY_REPORT, rate-limited. 0 or -EAGAIN. */
int    security_events_report(uint32_t uid, int64_t pid, const char *program,
                              const char *text);

#define SECURITY_LOG_FILE  "security.log"

/* -------------------------------------------------------- service.c -- */

/*
 * Start the security service and keep it running: a kernel thread
 * spawns /bin/securityd as root and protected, and starts it again when
 * it crashes (at most SECURITY_SERVICE_MAX_CRASHES within a minute, then
 * it gives up and the kernel does the service's work). Called once by
 * the session (securityd=off: not at all, logged).
 */
void security_service_start(void);
#define SECURITY_SERVICE_PROGRAM      "securityd"
#define SECURITY_SERVICE_MAX_CRASHES  3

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

/* For tests only: a securityd the test started itself (SPAWN_PROTECTED)
 * takes the kernel's requests as if the keeper had started it; release
 * after the test ended it. (The keeper runs once a boot and never stops,
 * so the tests can't use it.) */
int  security_service_test_adopt(struct process *p);
void security_service_test_release(struct process *p);
/* For tests only (debt K58): run the keeper's own loop in a new kernel
 * thread (joinable), starting securityd with modes[i] as its argument at
 * the i-th start ("--test-stall": takes a request and never answers;
 * "--test-crash": crashes at once; NULL: normal). The thread ends when
 * the keeper gives up (exit code 1) or the kernel stops the service (2).
 * NULL if the real keeper runs (a normal boot) or a service is up. The
 * modes array must outlive the thread. Afterwards, restore what
 * security_service_failed() and _restarts() said before. */
struct thread *security_service_test_keep(const char *const *modes, unsigned count);
void security_service_test_restore(bool failed, uint32_t restart_count);

/* SYS_SECURITY's service operations. */
int64_t security_service_wait(struct security_request *user_out, uint64_t timeout_ms);
int64_t security_service_done(uint64_t id, int64_t result);

/* SYS_SECURITY (proc/syscall.c's table). */
int64_t security_syscall(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* -------------------------------------------------------- throttle.c -- */

/*
 * The wait after wrong passwords, per account name (unknown names too,
 * the same way, so it doesn't tell which names exist). Each name has its
 * own record in a table of SECURITY_THROTTLE_ENTRIES; when it is full, no
 * amount of tries on other names resets a name's wait (throttle.c says
 * how: counts of evicted names go to SECURITY_THROTTLE_BUCKETS keyed
 * buckets, never away).
 *
 *   throttle_wait_ms   ms left before `name` may be tried again (0: now)
 *   throttle_failed    a wrong password: the next wait is 1, 2, 4, 8,
 *                      16, 30, 30 ... s; returns it
 *   throttle_succeeded the right one: the count starts again
 *
 * A record with no failure for SECURITY_THROTTLE_FORGET_MS is forgotten.
 * The wait never exceeds SECURITY_THROTTLE_MAX_MS: nobody can be locked
 * out for longer than that by someone else's wrong guesses.
 */
uint64_t throttle_wait_ms(const char *name);
/* Before checking a password: like throttle_wait_ms, but when it is 0
 * the name is marked busy until throttle_failed/throttle_succeeded, and
 * a try that comes meanwhile gets THROTTLE_BUSY_MS - one check of a name
 * at a time. Every 0 must be followed by one of the two. */
uint64_t throttle_begin(const char *name);
#define THROTTLE_BUSY_MS 1000
uint64_t throttle_failed(const char *name);
void     throttle_succeeded(const char *name);
/* For tests: on/off (off in test mode until a test turns it on), and a
 * clock to use instead of the timer (0: the real one). */
void     throttle_test_enable(bool on);
void     throttle_test_clock(uint64_t now_ms);
void     throttle_test_reset(void);
/* For tests: the bucket a name falls into when it has no entry of its
 * own, and whether it has one. */
uint32_t throttle_test_bucket(const char *name);
bool     throttle_test_has_entry(const char *name);

#define SECURITY_THROTTLE_ENTRIES   128
#define SECURITY_THROTTLE_BUCKETS   64
#define SECURITY_THROTTLE_MAX_MS    30000
#define SECURITY_THROTTLE_FORGET_MS (15 * 60 * 1000)

#endif
