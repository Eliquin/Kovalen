/*
 * abi/accountservice.h - the channel between the kernel and the account
 * service, accountk (docs/SERVICES.md section 13).
 *
 * accountk keeps the accounts file, checks passwords, keeps the wait
 * after wrong ones and makes every change to the accounts. The kernel
 * keeps credentials and the directory (names and numbers, no hashes),
 * and asks accountk whenever a password must be checked or an account
 * changed: the console's login, SYS_LOGIN for the session, the shell's
 * su, sudo, passwd and users.
 *
 * Only the one process started with PROCESS_SPAWN_ACCOUNT_SERVICE
 * (abi/process.h; process 1 gives it, and the kernel itself for the
 * rescue console) may use these operations: -EPERM for everyone else,
 * root included. They are SYS_SECURITY operations:
 *
 *   ACCOUNT_SVC_ATTACH (struct account_svc_boot *out)
 *       Become the account service (-EBUSY if another is attached).
 *       `out` says what this boot asks for (test mode, the boot option
 *       reset-root-password ...). Requests already waiting stay queued.
 *   ACCOUNT_SVC_WAIT (struct account_svc_request *out, timeout_ms)
 *       The next request: 0, or -ETIMEDOUT. Its passwords are wiped from
 *       the kernel once copied out; the caller wipes its copy.
 *   ACCOUNT_SVC_ANSWER (const struct account_svc_answer *answer)
 *       The result of request `id`. -ENOENT if nobody waits for it any
 *       more (it timed out): nothing happens then.
 *   ACCOUNT_SVC_PUBLISH (const struct account_svc_entry *list, count)
 *       The directory, replaced whole. Checked first (-EINVAL): valid
 *       names, no name or number twice, "root" with uid 0 and gid 0,
 *       service accounts exactly the built-in ones below (with the SERVICE
 *       flag), people 1000..65533, gid = uid.
 *   ACCOUNT_SVC_STORE_READ (void *out, size)
 *       The accounts file's bytes (or, after a crash between the two
 *       steps of a save, accounts.new's): the size, -ENOENT without a
 *       file, -ESTALE without one but with a damaged one kept aside
 *       (STORE_SET_ASIDE: the accounts are still damaged - not a new
 *       disk), -ENODEV without a system disk (accounts in memory only),
 *       -EROFS with a system disk that takes no writes (K1022: keep the
 *       accounts in memory, every change refused as unsaved; the other
 *       STORE_ calls answer -EROFS then too), -EFBIG if it doesn't fit in
 *       `size`, or the disk's error.
 *   ACCOUNT_SVC_STORE_REPLACE (const void *data, size)
 *       Write the whole file (through the security service, as every
 *       store file). -ENODEV without a system disk, -EROFS with one that
 *       takes no writes.
 *   ACCOUNT_SVC_EVENT (const struct account_svc_event *event)
 *       A line for the security log, about request `request_id` (who
 *       asked is taken from it; 0: accountk itself).
 *   ACCOUNT_SVC_KEEP (const void *data, size)
 *       Up to ACCOUNT_SVC_KEEP_MAX bytes the kernel holds, unread, for
 *       the next account service of this boot (replacing what was kept):
 *       the waits after wrong passwords, so a crash or a restart does not
 *       wipe them. Gone at the next boot.
 *   ACCOUNT_SVC_RECALL (void *out, size)
 *       What was last kept: its size, 0 if nothing, -EFBIG if it doesn't
 *       fit in `size`.
 *   ACCOUNT_SVC_STORE_SET_ASIDE ()
 *       The accounts file is damaged: the kernel renames it to
 *       accounts.damaged-N in the store (never written over; G8 FAIL
 *       CLOSED). N (1..16), or an error (then it stays where it is).
 *   ACCOUNT_SVC_STORE_SETTLE (whole)
 *       What accountk found in what STORE_READ gave (K426): if that was
 *       accounts.new without accounts (a first save cut before its
 *       rename), whole (1) makes it accounts; not whole (0) keeps it aside
 *       as accounts.damaged-N - damaged: root locked until a recovery
 *       (K498, fail closed; a read finds -ESTALE from then on). 1 if so, 0 if
 *       there was nothing unfinished (accounts itself was read: damaged
 *       is damaged), -ENODEV without a system disk, or an error (it stays
 *       where it is).
 *   ACCOUNT_SVC_STORE_READ_ASIDE (void *out, size)
 *       K427: the newest damaged file kept aside (accounts.damaged-N, the
 *       highest N): its size, -ENOENT if none, -ENODEV without a system
 *       disk, -EFBIG if it doesn't fit in `size` (at most
 *       ACCOUNT_SVC_FILE_MAX is read), or the disk's error. A damaged
 *       file is hostile input: accountk keeps only lines that keep every
 *       rule on their own (accounts_salvage), for the next RECOVER.
 */
#ifndef ABI_ACCOUNTSERVICE_H
#define ABI_ACCOUNTSERVICE_H

#include <stdint.h>
#include "abi/syscall.h"                /* ACCOUNT_NAME_MAX, ACCOUNT_LIST_MAX */

#define ACCOUNT_SVC_ATTACH          32u
#define ACCOUNT_SVC_WAIT            33u
#define ACCOUNT_SVC_ANSWER          34u
#define ACCOUNT_SVC_PUBLISH         35u
#define ACCOUNT_SVC_STORE_READ      36u
#define ACCOUNT_SVC_STORE_REPLACE   37u
#define ACCOUNT_SVC_EVENT           38u
#define ACCOUNT_SVC_KEEP            39u     /* (data, size): keep this for the
                                             * next account service this boot */
#define ACCOUNT_SVC_RECALL          40u     /* (buffer, size): what the last one
                                             * kept; returns its size (0: none) */
#define ACCOUNT_SVC_STORE_SET_ASIDE 41u     /* (): accounts -> accounts.damaged-N */
#define ACCOUNT_SVC_STORE_SETTLE    42u     /* (whole): an unfinished first save */
#define ACCOUNT_SVC_STORE_READ_ASIDE 43u    /* (buffer, size): accounts.damaged-N back */
#define ACCOUNT_SVC_FIRST           ACCOUNT_SVC_ATTACH
#define ACCOUNT_SVC_LAST            ACCOUNT_SVC_STORE_READ_ASIDE
#define ACCOUNT_SVC_KEEP_MAX        16384   /* KEEP's most bytes                */

#define ACCOUNT_SVC_SECRET_MAX      136     /* a password (128) and its '\0' */
#define ACCOUNT_SVC_FILE_MAX        8192    /* the accounts file             */
#define ACCOUNT_SVC_TEXT_MAX        96      /* a security log line           */
/* The directory: the people (ACCOUNT_LIST_MAX) and the service accounts. */
#define ACCOUNT_SVC_DIRECTORY_MAX   (ACCOUNT_LIST_MAX + 8)

#define ACCOUNT_SVC_SERVICE_FIRST   100u    /* service accounts' numbers   */
#define ACCOUNT_SVC_SERVICE_LAST    999u
#define ACCOUNT_SVC_PEOPLE_FIRST    1000u
#define ACCOUNT_SVC_PEOPLE_LAST     65533u  /* 65534 is nobody             */

/* account_svc_boot.flags */
#define ACCOUNT_SVC_BOOT_TEST           (1u << 0)   /* the kernel's tests: few
                                                     * PBKDF2 rounds, no waits */
#define ACCOUNT_SVC_BOOT_RESET_ROOT     (1u << 1)   /* reset-root-password, not
                                                     * yet done this boot      */
#define ACCOUNT_SVC_BOOT_KEEP_DEFAULT   (1u << 2)   /* test-keep-default-password */
#define ACCOUNT_SVC_BOOT_STORE          (1u << 3)   /* a system disk keeps them */
#define ACCOUNT_SVC_BOOT_RESCUE         (1u << 4)   /* started by the kernel for
                                                     * the rescue console      */

struct account_svc_boot {
    uint32_t flags;
    uint32_t reserved;
};

/* account_svc_request.kind */
#define ACCOUNT_REQ_CHECK       1u      /* name, secret: is it the password?    */
#define ACCOUNT_REQ_WAIT_MS     2u      /* name: how long must it still wait?   */
#define ACCOUNT_REQ_CHANGE      3u      /* name, secret (old), secret2 (new)    */
#define ACCOUNT_REQ_SET         4u      /* name, secret (new): root's say-so    */
#define ACCOUNT_REQ_CREATE      5u      /* name, secret                         */
#define ACCOUNT_REQ_DELETE      6u      /* name                                 */
#define ACCOUNT_REQ_RELOAD      7u      /* the store came or went: read it again */
#define ACCOUNT_REQ_RECOVER     8u      /* name "root", secret (new): the accounts
                                         * file is damaged or can't be read, and
                                         * the kernel has established who asks
                                         * (flags: how). Only then: -EALREADY
                                         * when the accounts are whole */

/* account_svc_request.flags */
#define ACCOUNT_REQ_STORE       (1u << 0)   /* RELOAD: a system disk keeps them now */
#define ACCOUNT_REQ_BY_RECOVERY_KEY (1u << 1) /* RECOVER: the encrypted homes'
                                               * recovery key was given          */
#define ACCOUNT_REQ_BY_RESCUE   (1u << 2)   /* RECOVER: at the rescue console, on
                                             * a computer without encrypted homes */

struct account_svc_request {
    uint64_t id;
    uint32_t kind;
    uint32_t flags;
    uint32_t asker_uid;                 /* who asked (for the log)            */
    uint32_t reserved;
    int64_t  asker_pid;                 /* 0: the kernel (the console)        */
    char     name[ACCOUNT_NAME_MAX];
    char     secret[ACCOUNT_SVC_SECRET_MAX];
    char     secret2[ACCOUNT_SVC_SECRET_MAX];
};

/* What a request's result means: 0 yes / done; -EACCES wrong password;
 * -EAGAIN wait first (wait_ms); -EINVAL a name or password not allowed;
 * -EEXIST, -ENOENT, -ENOSPC, -EPERM; a store error from saving. */
struct account_svc_answer {
    uint64_t id;
    int64_t  result;
    uint32_t uid, gid;                  /* CHECK and CREATE: the account      */
    uint64_t wait_ms;                   /* WAIT_MS, and CHECK with -EAGAIN    */
};

/* account_svc_entry.flags */
#define ACCOUNT_ENTRY_DEFAULT_PASSWORD  (1u << 0)   /* root: still the built-in */
#define ACCOUNT_ENTRY_MUST_CHANGE       (1u << 1)   /* must choose a new one at
                                                     * the next login           */
#define ACCOUNT_ENTRY_SERVICE           (1u << 2)   /* a service account: no
                                                     * password, no login       */
/* Root only, and never with the two password flags: the accounts file is
 * damaged (kept aside) or can't be read, so accountk holds root alone,
 * LOCKED - no password opens it - until a recovery (ACCOUNT_REQ_RECOVER;
 * G8, FAIL CLOSED). */
#define ACCOUNT_ENTRY_STORE_DAMAGED     (1u << 3)
#define ACCOUNT_ENTRY_STORE_UNREADABLE  (1u << 4)

struct account_svc_entry {
    char     name[ACCOUNT_NAME_MAX];
    uint32_t uid, gid;
    uint32_t flags;
    uint32_t reserved;
};

/*
 * The built-in service accounts (debts K141, K142): fixed, never in the
 * accounts file, never able to log in (no password, no home). The kernel
 * knows them from the first moment of the boot - initk must find
 * `securityk` and `accountk` before the account service has published
 * anything - and PUBLISH must carry exactly these, no more and no fewer.
 * Their names are reserved for people.
 */
#define ACCOUNT_SVC_UID_NETK        100u    /* the network service (section 12) */
#define ACCOUNT_SVC_UID_ACCOUNTK    101u    /* the account service (section 13) */
#define ACCOUNT_SVC_UID_SECURITYK   102u    /* the security service: owns the
                                             * store, Kovalen/System            */
#define ACCOUNT_SVC_UID_DISKK       103u    /* the disk service (section 15)   */
#define ACCOUNT_SVC_SERVICE_COUNT   4
#define ACCOUNT_SVC_SERVICE_ACCOUNTS {          \
    { "netk",      ACCOUNT_SVC_UID_NETK },      \
    { "accountk",  ACCOUNT_SVC_UID_ACCOUNTK },  \
    { "securityk", ACCOUNT_SVC_UID_SECURITYK }, \
    { "diskk",     ACCOUNT_SVC_UID_DISKK },     \
}

/* account_svc_event.type: the security log's (abi/security.h,
 * SECURITY_EVENT_LOGIN_FAILED, _ACCOUNT, _PASSWORD_CHANGED, _RECOVERY). */
struct account_svc_event {
    uint64_t request_id;
    uint32_t type;
    uint32_t reserved;
    char     who[ACCOUNT_NAME_MAX];     /* the account it is about            */
    char     text[ACCOUNT_SVC_TEXT_MAX];
};

_Static_assert(sizeof(struct account_svc_boot) == 8, "ABI");
_Static_assert(sizeof(struct account_svc_request) == 336, "ABI");
_Static_assert(sizeof(struct account_svc_answer) == 32, "ABI");
_Static_assert(sizeof(struct account_svc_entry) == 48, "ABI");
_Static_assert(sizeof(struct account_svc_event) == 144, "ABI");

#endif
