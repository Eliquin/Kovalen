/*
 * session/secure.h - the secure screen and the session's lock
 * (session/secure.c, docs/SERVICES.md section 14).
 */
#ifndef SESSION_SECURE_H
#define SESSION_SECURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/syscall.h"

/* Start the secure screen's thread and take Ctrl+Alt+Del (once). */
void session_secure_start(void);

/* Is `pid` the secure screen the kernel started? (DISPLAY_OPEN_SECURE,
 * INPUT_OPEN_SECURE, LOGIN_UNLOCK, LOGIN_SECURE_INFO.) */
bool session_is_secure_screen(int64_t pid);
/* If `pid` is the secure screen started for a root request (K1400): the
 * number of the one request it was started for (rootprompt.c's `seq`),
 * else 0. A screen is bound to that request only (K1400 review F4). */
uint64_t session_secure_root_request(int64_t pid);

/* Wake the secure screen's thread (a root request waits: rootprompt.c). */
void session_secure_wake(void);

/* Is the session locked? */
bool session_locked(void);

/* LOGIN_LOCK: the session's desktop or the secure screen. 0, -EPERM,
 * -ENOENT (nobody logged in), -ENODEV (no thread to keep the lock). */
int session_lock(int64_t caller_pid);
/* The shell's `lock`: the person logged in (or root) locks their session,
 * as the desktop would. 0, -EPERM, -ENOENT, -ENODEV, -EBUSY. */
struct cred;
int session_lock_for(const struct cred *who);

/* LOGIN_UNLOCK: the secure screen only; a right password unlocks.
 * 0, -EACCES, -EAGAIN (the wait after wrong passwords), -EPERM, -ENOENT. */
int session_unlock(int64_t caller_pid, const char *password_user);

/* LOGIN_SECURE_INFO: the secure screen only; LOGIN_SECURE_* or -errno. */
int64_t session_secure_info(int64_t caller_pid, struct login_info *user_info);

/* LOGIN_LOCK_LOOK: the session's desktop gives the person's choices for
 * the curtain (0, -EPERM, -ENOENT, -EFAULT, -EINVAL). LOGIN_SECURE_LOOK:
 * the secure screen reads them (the defaults until given; 0, -EPERM,
 * -ENOENT, -EFAULT). session_lock_look_valid: the values' rule. */
int  session_lock_look_set(int64_t caller_pid, const struct login_lock_look *look_user);
int  session_secure_look(int64_t caller_pid, struct login_lock_look *look_user);
bool session_lock_look_valid(const struct login_lock_look *look);
/* Their kernel halves, no caller check (the calls above and the tests):
 * keep a valid look (-EINVAL for any other), and the look kept now - the
 * defaults (24-hour, weeks from Monday, day first) until the desktop gave
 * one, and again after a logout. */
int  session_lock_look_store(const struct login_lock_look *look);
void session_lock_look_current(struct login_lock_look *out);

/* The session ended (session.c's logout): no lock, no hold, no screen. */
void session_secure_logged_out(void);

/* Tests only: none of these is in a release kernel (K1400 review F9,
 * secure.c). */
/* Tests: `p` stands as the secure screen started for the root request
 * `request` (held while it does; NULL: none again). False if a real
 * secure screen runs. With the thread paused (session_secure_test_pause). */
struct process;
bool session_secure_test_pose(struct process *p, uint64_t request);
/* Tests: start this instead of /bin/login --secure (NULL: the real one);
 * and a Ctrl+Alt+Del as from the keyboard. */
void session_secure_test_program(const char *const *argv, size_t argc);
void session_secure_test_attention(void);
/* Tests: lock as the desktop would (with no desktop to ask); how many
 * secure screens were started; did the lock give up (and end the session)? */
void session_secure_test_lock(void);
int  session_secure_test_starts(void);
bool session_secure_test_gave_up(void);
/* Tests: keep the thread from looking (true; it finishes the look it is
 * in first) until false - what the interrupt alone does, then the thread,
 * in an order the test chooses instead of the scheduler. */
void session_secure_test_pause(bool pause);
/* Tests (audit 8, K983): a one-shot hook stop_screen calls between
 * reading the screen and ending it; the running secure screen's pid (0:
 * none). */
void session_secure_test_stop_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool session_secure_test_stop_hook_disarm(void);
int64_t session_secure_test_screen_pid(void);

#endif
