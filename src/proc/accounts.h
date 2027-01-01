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
 *   netk ... uid 100+   service accounts: a service runs as one so that
 *                       a bug in it doesn't hand out root. No password,
 *                       no home, no login (debt K141).
 *   nobody   uid 65534  not a person: what the login screen runs as, so
 *                       it can touch nothing at all. Can't log in.
 *
 * WHO KEEPS THEM (docs/SERVICES.md section 13)
 * The account service, accountk (user/programs/accountk), keeps the
 * accounts file, the passwords' PBKDF2 hashes, checks passwords, keeps
 * the growing wait after wrong ones (S10) and makes every change. The
 * kernel ASKS it (abi/accountservice.h) and waits for the answer, at most
 * ACCOUNTS_REQUEST_TIMEOUT_MS. The functions below keep their old names,
 * so the console, SYS_LOGIN and the shell's su, sudo, passwd and users
 * work as before; they block while accountk works.
 *
 * What the kernel keeps itself:
 *   - the DIRECTORY: each account's name, uid, gid and flags, as accountk
 *     last published it (no hashes). Names for ls and id, private homes,
 *     SYS_ACCOUNT_LIST and "must root change its password" are read from
 *     it, without asking - so they work, and never block, while accountk
 *     is away. Before the first publication it holds root alone.
 *   - credentials: an identity is given only for a CHECK the kernel sent
 *     itself, and only the uid and gid the directory has for that name.
 *
 * WHEN accountk ISN'T RUNNING every check and change fails with
 * -EHOSTDOWN ("the account service is not running"); the directory stays.
 *
 * ROOT'S BUILT-IN PASSWORD MUST BE CHANGED (S10)
 * While root still has "toor", logging in as root first asks for a new
 * password (the login screen, the console login); the session refuses to
 * start root's desktop or shell before that (session.c). The one
 * exception is the boot option "test-keep-default-password", for scripted
 * tests that drive the login screen with root / toor. A forgotten root
 * password is recovered with the boot option "reset-root-password"
 * (security/security.h), which the kernel hands to accountk once a boot.
 *
 * WHERE THEY ARE KEPT
 * In accountk's memory, always; on the disk too once there is a system
 * disk (accounts_set_store): the file Kovalen/System/accounts in the
 * security store, which only the security service may change (S4).
 */
#ifndef PROC_ACCOUNTS_H
#define PROC_ACCOUNTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "proc/cred.h"
#include "abi/accountservice.h"

struct process;

#define UID_NOBODY             65534u
#define GID_NOBODY             65534u
#define CRED_NOBODY            ((struct cred){ UID_NOBODY, GID_NOBODY, 0 })
#define ACCOUNT_FIRST_UID      ACCOUNT_SVC_PEOPLE_FIRST
#define ACCOUNT_PASSWORD_MAX   128          /* bytes, without the '\0'  */
#define ACCOUNT_DEFAULT_ROOT_PASSWORD "toor"
#define ACCOUNTS_FILE          "accounts"   /* in the store folder       */
#define ACCOUNTS_SERVICE_PROGRAM "accountk"
#define ACCOUNTS_REQUEST_TIMEOUT_MS 10000

/* At boot: the directory holds root alone. */
void accounts_init(void);

/*
 * The folder the accounts are kept in ("/disk/Kovalen/System"), or NULL
 * for memory only. accountk is told (it reads the file there, or writes
 * the accounts it has into it). 0, or -EHOSTDOWN when accountk isn't
 * running (it is told when it attaches).
 */
int  accounts_set_store(const char *folder);
/*
 * A system disk is there but takes no writes (it went read-only, its
 * layout could not be made: homes.c, K1022) - true; false: no such disk.
 * Not the same as memory only: accountk keeps the accounts in memory, but
 * every change is refused as unsaved (-EROFS from the store) instead of
 * reported done and forgotten at the next start. A store set by
 * accounts_set_store ends it. 0, or accountk's error when told.
 */
int  accounts_store_refused(bool refused);
/* accountk reads the file again (someone may have restored it). */
int  accounts_reload(void);
/* Is there a store (do changes survive a restart)? */
bool accounts_persistent(void);

/* Could `name` be an account's: 1-31 of a-z 0-9 _ -, starting with a
 * letter or _, and not root or nobody? (accountk has the full rules:
 * more names are reserved.) */
bool account_name_valid(const char *name);

/*
 * Is `password` the password of `name`? 0 with the account's credentials
 * in *out, or -EACCES (wrong password, or no such account: the same
 * answer, after the same time), or -EAGAIN (that name must wait after
 * wrong passwords; account_wait_ms says how long), -EHOSTDOWN (no account
 * service), -ETIMEDOUT (it didn't answer). Every wrong one is in the
 * security log. `out` may be NULL. A name with a control byte is refused
 * at once, before the encrypted homes are tried (K985). 
 */
int  account_check_password(const char *name, const char *password, struct cred *out);
/* Milliseconds `name` must still wait before it may be tried (0: now,
 * or no account service to ask). */
uint64_t account_wait_ms(const char *name);

/* Must `name` choose a new password before logging in (root with the
 * built-in one; see the top)? From the directory. */
bool account_must_change_password(const char *name);
/* May `password` be someone's new password (a change, create, set or
 * recovery): valid, the rule of lib/password_rule.h (at least
 * PASSWORD_MIN_CHARACTERS (8) characters, not a most common one; K1435), not
 * the built-in one? */
bool account_new_password_acceptable(const char *password);
/* The forced change: check `old_password` (like account_check_password,
 * same errors), then set `new_password` (-EINVAL if not acceptable). */
int  account_change_password(const char *name, const char *old_password,
                             const char *new_password);

/* Root only (the callers check). 0 or -EINVAL (bad name, or a password
 * that isn't acceptable: account_new_password_acceptable; set_password
 * also takes root's built-in one back, which must be changed again),
 * -EEXIST, -ENOSPC (ACCOUNT_LIST_MAX accounts), -EHOSTDOWN; the store's
 * write error if the change could not be saved (then it didn't happen).
 * -EROFS while `homes release` has the homes in memory (K986): the change
 * could not be kept, so none is made (account_change_password too). */
int  account_create(const char *name, const char *password, uint32_t *uid_out);
int  account_delete(const char *name);                  /* not root */
int  account_set_password(const char *name, const char *password);

/* Does root still have the built-in password? (The directory.) */
bool account_root_password_is_default(void);

/*
 * FAIL CLOSED (G8, the owner's decision): when the accounts file is
 * damaged (kept aside as accounts.damaged-N, never written over) or
 * can't be read, accountk holds root alone, LOCKED: no password opens
 * anything, nobody else can log in, no account changes. From the
 * directory: 0, ACCOUNT_ENTRY_STORE_DAMAGED or _UNREADABLE.
 */
uint32_t account_store_locked(void);
/*
 * The way back, only once the kernel knows who asks (`how`):
 *   ACCOUNT_REQ_BY_RECOVERY_KEY  the encrypted homes' recovery key was
 *       given as root's password (account_check_password does it, and a
 *       locked volume opened with the key: vault.c);
 *   ACCOUNT_REQ_BY_RESCUE  at the rescue console of a computer without
 *       encrypted homes (session.c), where whoever holds the computer
 *       could already take the disk out and delete the file.
 * Root gets `password` (account_new_password_acceptable, else -EINVAL),
 * the people whose lines in the damaged file are whole come back with
 * their own passwords, and a new accounts file is written. -EALREADY
 * when the accounts are not locked.
 */
int  account_recover_root(const char *password, uint32_t how);
/* vault.c: the recovery key opened the homes for root - it becomes
 * root's password (a recovery when the accounts are locked). */
int  account_root_recovery_key_used(const char *key);

/* The owner of a home folder called `name` (any case): the person of
 * that name, or root. For the FAT driver: never blocks for long. */
uint32_t account_home_owner(const char *name, size_t length);
/* People and root in the directory (not the service accounts). */
size_t   account_people_count(void);

/* Who is logged in: their uid, or UID_ROOT when nobody is (the session
 * sets it). Disks without owners (USB sticks) belong to them. */
void     account_session_set(uint32_t uid);
uint32_t account_session_uid(void);

/* The kernel's tests: accountk is told at attach to use few PBKDF2
 * rounds and no waits (ACCOUNT_SVC_BOOT_TEST). */
void accounts_test_mode(bool on);
bool accounts_in_test_mode(void);

/* ------------------------------------------------ the account service -- */

/* Would PUBLISH take this directory? (Its checks, for the tests.) */
bool accounts_directory_acceptable(const struct account_svc_entry *list, size_t count);

/* SYS_SECURITY ACCOUNT_SVC_* (abi/accountservice.h). */
int64_t accounts_service_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3);
/* process.c: a process started with SPAWN_ACCOUNT_SERVICE ended. */
void    accounts_service_ended(struct process *p);
bool    accounts_service_attached(void);
/* The attached service, with a reference (process_put it), or NULL. */
struct process *accounts_service_process(void);
/*
 * Start /bin/accountk as the account service (the kernel's own: the
 * tests, the rescue console) and wait up to `wait_ms` for it to attach.
 * 0 (attached, or one already was), or why not.
 */
int     accounts_service_start(bool rescue, uint64_t wait_ms);

#endif
