/*
 * accounts.h - the user accounts: names, numbers, passwords.
 *
 * WHO THERE IS
 *   root     uid 0      the administrator. Password "toor" until changed
 *                       (`passwd`); may do anything, including create the
 *                       other accounts (`users create NAME`).
 *   NAME     uid 1000+  a person who uses the computer. Each has a group
 *                       of its own (gid = uid, same name) and a home
 *                       folder, /home/NAME, that only they and root can
 *                       see (session/homes.h).
 *   nobody   uid 65534  not a person: what the login screen runs as, so
 *                       it can touch nothing at all. Can't log in.
 *
 * PASSWORDS
 * A password is never stored. What is stored is a salted PBKDF2 hash
 * (lib/sha256.h): 16 random bytes of salt, then HMAC-SHA-256 repeated
 * `iterations` times. Checking one costs a fraction of a second; that is
 * the point - guessing millions costs years. Root's built-in password is
 * the one exception: until it is changed it is marked "default" and
 * compared with "toor" directly (still in constant time).
 *
 * A wrong password makes THAT ACCOUNT wait (1, 2, 4, 8, 16, then 30 s)
 * before the next try is even looked at (security/throttle.c, S10): a
 * try during the wait gets -EAGAIN at once, however many programs try at
 * the same time. An unknown name is checked and made to wait exactly
 * like a known one, so trying names doesn't tell which ones exist.
 *
 * ROOT'S BUILT-IN PASSWORD MUST BE CHANGED (S10)
 * While root still has "toor", logging in as root first asks for a new
 * password (the login screen, the console login); the session refuses to
 * start root's desktop or shell before that (session.c). The one
 * exception is the boot option "test-keep-default-password", for scripted
 * tests that drive the login screen with root / toor: their ISO's
 * limine.conf adds it to the cmdline (or it is typed at the boot menu
 * with `e`). The ISO people boot never has it, and it gives nobody
 * anything: it only spares changing a password everyone knows. A
 * forgotten root password is recovered
 * with the boot option "reset-root-password" (security/security.h).
 *
 * WHERE THEY ARE KEPT
 * In memory, always; on the disk too once there is a system disk
 * (accounts_set_store): the file Kovalen/System/accounts, which only root
 * can read (fs/fat.c gives everything outside the homes to root). It is
 * text, one account per line:
 *
 *     name:uid:gid:iterations:salt-hex:hash-hex
 *     root:0:0:default::                         (password still "toor")
 *
 * It is written whole to a temporary file, then renamed over the old one,
 * so a crash in the middle leaves the old file, never half of one - by
 * the security service, the only program allowed to change it (S4,
 * security/store.c), or by the kernel itself when the service is down.
 */
#ifndef PROC_ACCOUNTS_H
#define PROC_ACCOUNTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "proc/cred.h"

#define UID_NOBODY             65534u
#define GID_NOBODY             65534u
#define CRED_NOBODY            ((struct cred){ UID_NOBODY, GID_NOBODY })
#define ACCOUNT_FIRST_UID      1000u
#define ACCOUNT_PASSWORD_MAX   128          /* bytes, without the '\0'  */
#define ACCOUNT_ITERATIONS     30000u       /* PBKDF2 rounds for new ones */
#define ACCOUNT_DEFAULT_ROOT_PASSWORD "toor"
#define ACCOUNTS_FILE          "accounts"   /* in the store folder       */

/* At boot: just root (password "toor"). */
void accounts_init(void);

/*
 * The folder the accounts are kept in ("/disk/Kovalen/System"), or NULL
 * for memory only. Setting one reads the file there, if there is one: it
 * replaces the accounts in memory. With no file yet, the accounts in
 * memory are written there. 0, or an error reading/writing it (then the
 * accounts in memory stay as they were).
 */
int  accounts_set_store(const char *folder);
/* Read the file again (someone may have restored it). 0 or an error. */
int  accounts_reload(void);
/* Is there a store (do changes survive a restart)? */
bool accounts_persistent(void);

/* Is `name` acceptable for a new account: 1-31 of a-z 0-9 _ -, starting
 * with a letter or _, and not reserved ("nobody", "login", ...)? */
bool account_name_valid(const char *name);

/*
 * Is `password` the password of `name`? 0 with the account's credentials
 * in *out, or -EACCES (wrong password, or no such account: the same
 * answer, after the same time), or -EAGAIN (that name must wait after
 * wrong passwords; see the top - account_wait_ms says how long). Every
 * wrong one is in the security log. `out` may be NULL.
 */
int  account_check_password(const char *name, const char *password, struct cred *out);
/* Milliseconds `name` must still wait before it may be tried (0: now). */
uint64_t account_wait_ms(const char *name);

/* Must `name` choose a new password before logging in (root with the
 * built-in one; see the top)? */
bool account_must_change_password(const char *name);
/* May `password` be someone's new password at a forced change: valid, at
 * least LOGIN_NEW_PASSWORD_MIN characters, not the built-in one? */
bool account_new_password_acceptable(const char *password);
/* The forced change: check `old_password` (like account_check_password,
 * same errors), then set `new_password` (-EINVAL if not acceptable). */
int  account_change_password(const char *name, const char *old_password,
                             const char *new_password);

/* Root only (the callers check). 0 or -EINVAL (bad name or password),
 * -EEXIST, -ENOSPC (ACCOUNT_LIST_MAX accounts), -ENOMEM; the store's
 * write error if the change could not be saved (then it is undone). */
int  account_create(const char *name, const char *password, uint32_t *uid_out);
int  account_delete(const char *name);                  /* not root */
int  account_set_password(const char *name, const char *password);

/* Does root still have the built-in password? */
bool account_root_password_is_default(void);

/* The owner of a home folder called `name` (any case): the account of
 * that name, or root. For the FAT driver: never blocks for long. */
uint32_t account_home_owner(const char *name, size_t length);

/* Who is logged in: their uid, or UID_ROOT when nobody is (the session
 * sets it). Disks without owners (USB sticks) belong to them. */
void     account_session_set(uint32_t uid);
uint32_t account_session_uid(void);

/* For tests: fewer PBKDF2 rounds for new passwords, and no waits after
 * wrong ones (a test of the waits turns them on: throttle_test_enable). */
void accounts_test_mode(bool on);

#endif
