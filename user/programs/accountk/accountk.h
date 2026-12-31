/*
 * accountk.h - the account service (docs/SERVICES.md section 13).
 *
 * accountk keeps the accounts: the file (accounts.c), the passwords'
 * PBKDF2 hashes, the wait after wrong passwords (throttle.c) and every
 * change - creating, deleting, setting and changing passwords. The
 * kernel asks it (abi/accountservice.h) and keeps only what must be a
 * mechanism: credentials, and the directory of names and numbers that
 * accountk publishes, without hashes.
 *
 *   accountk              the service: initk starts it
 *                         (res/services/accountk.conf), or the kernel
 *                         for the rescue console
 *   accountk --selftest   the file, the hashes, the waits and the rules,
 *                         without the kernel (exit 0: all passed)
 *
 * Its decisions are lines on its standard output, which initk puts in the
 * kernel log as "accountk: ..."; what the security log must have
 * (logins that failed, accounts made and deleted) goes there too.
 */
#ifndef ACCOUNTK_H
#define ACCOUNTK_H

#include "kovalen.h"
#include "abi/accountservice.h"
#include "abi/security.h"

/* What accountk does to the world: the kernel (main.c), or the
 * self-test's stand-in (selftest.c). */
struct accountk_io {
    /* The file's bytes: the size, -ENOENT, -ESTALE (none, but a damaged
     * one kept aside), -ENODEV (no system disk), or the disk's error. */
    int64_t  (*store_read)(void *out, size_t size);
    int      (*store_replace)(const void *data, size_t size);
    /* The damaged file to accounts.damaged-N: N (> 0), or an error. */
    int      (*store_set_aside)(void);
    /* K426: the verdict on what store_read gave, if that was an
     * unfinished first save (accounts.new without accounts): whole - it
     * becomes the file; not - kept aside, as before the save. 1 if so, 0
     * if accounts itself was read, or an error. */
    int      (*store_settle)(bool whole);
    /* K427: the newest damaged file kept aside (accounts.damaged-N), for
     * a recovery after a restart: its size, -ENOENT, -ENODEV, -EFBIG, or
     * the disk's error. Hostile input: only salvaged. */
    int64_t  (*store_read_aside)(void *out, size_t size);
    /* Wait a moment (a read error that may pass is tried again). */
    void     (*pause_ms)(uint64_t ms);
    int      (*publish)(const struct account_svc_entry *list, size_t count);
    /* A line for the security log, about request `request` (0: none). */
    void     (*event)(uint64_t request, uint32_t type, const char *who, const char *text);
    /* Fresh random bytes: 0, or -ENOTREADY while the kernel's generator
     * is not ready (K470: the request is answered "not yet", nothing is
     * changed). */
    int      (*random)(void *out, size_t size);
    uint64_t (*now_ms)(void);
    /* Bytes held by the kernel for the next accountk of this boot. */
    int      (*keep)(const void *data, size_t size);
    int64_t  (*recall)(void *out, size_t size);  /* its size, 0: none   */
};
extern const struct accountk_io *accountk_io;

void accountk_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
extern bool accountk_quiet;             /* the self-test: no lines        */

/* ------------------------------------------------------ accounts.c -- */

/* The boot's facts (abi/accountservice.h ACCOUNT_SVC_BOOT_*). */
void accounts_start(uint32_t boot_flags);
/* The store came or went (ACCOUNT_REQ_RELOAD), or read it again. */
void accounts_reload(bool persistent);
/* One request, answered into `out` (its id already set). */
void accounts_handle(const struct account_svc_request *request, struct account_svc_answer *out);

/* The rules, for the self-test too. */
bool accounts_name_valid(const char *name);
bool accounts_password_valid(const char *password);
bool accounts_new_password_acceptable(const char *password);

/* The self-test looks inside. */
#define ACCOUNTK_SALT       16
#define ACCOUNTK_HASH       32
struct accountk_account {
    bool     used;
    bool     default_password;          /* root, password still "toor"     */
    uint32_t uid, gid;
    char     name[ACCOUNT_NAME_MAX];
    uint32_t iterations;
    uint8_t  salt[ACCOUNTK_SALT];
    uint8_t  hash[ACCOUNTK_HASH];
};
/* The file into `out` (ACCOUNT_LIST_MAX): 0, or -EINVAL (refused whole).
 * *next_uid_out (may be NULL): the uid the next account gets - the
 * file's next-uid line or one past its highest uid, whichever is higher
 * (K499: never a uid given before). */
int    accounts_parse(const char *text, size_t size, struct accountk_account *out,
                      uint32_t *next_uid_out);
/* A damaged file's whole lines (G8): every line that keeps the rules on
 * its own, root's left out, a name or number twice left out both times.
 * `out` holds ACCOUNT_LIST_MAX; returns how many. *report (may be NULL):
 * how many account lines were not kept (broken, twice, past the most),
 * and the next uid the file remembered, if its next-uid line was whole
 * (K427, K499: a recovery never gives a uid twice either; 0 if none). */
struct accounts_salvage_report {
    size_t   refused;
    uint32_t next_uid;
};
size_t accounts_salvage(const char *text, size_t size, struct accountk_account *out,
                        struct accounts_salvage_report *report);
/* The file's text: the next-uid line says `next` (or one past the
 * highest uid in `list`, if that is higher). */
size_t accounts_format(const struct accountk_account *list, uint32_t next, char *out,
                       size_t size);
/* Does `text` end with the file's end line, which only a whole file has
 * (K426: a first save cut short is a prefix)? */
bool   accounts_complete(const char *text, size_t size);

#define ACCOUNTK_DEFAULT_ROOT_PASSWORD  "toor"
/* PBKDF2-HMAC-SHA256 rounds for every new hash (audit 16 M4, K997 part):
 * 200 000, measured at about 0.18 s per check on a 2.1 GHz x86-64 core
 * (the Legion's i7-10750H is as fast or faster; its vault's 600 000 took
 * at most 1.45 s, so this is under 0.5 s even at that rate). A login
 * waits for one check; accountk answers one request at a time. Hashes
 * stored with fewer rounds (30 000 before) are still read, and made again
 * with these at the account's next right password. */
#define ACCOUNTK_ITERATIONS             200000u
#define ACCOUNTK_TEST_ITERATIONS        2u      /* the kernel's tests          */

/* ------------------------------------------------------ throttle.c -- */

/* The wait after wrong passwords (S10; throttle.c says why it is built
 * this way). Times are accountk_io->now_ms(). */
#define THROTTLE_ENTRIES    128
#define THROTTLE_BUCKETS    64
#define THROTTLE_MAX_MS     30000
#define THROTTLE_FORGET_MS  (15 * 60 * 1000)

/* The waits' key, made once: 0, or -ENOTREADY (the random generator is
 * not ready; asked again at the next request). Every request that
 * looks up a name's wait calls it first (accounts_handle): the
 * functions below need the key and must not be reached without it. */
int      throttle_prepare(void);
uint64_t throttle_wait_ms(const char *name);
uint64_t throttle_failed(const char *name);     /* the wait it now has */
void     throttle_succeeded(const char *name);
void     throttle_enable(bool on);              /* off in the kernel's tests */
void     throttle_reset(void);
uint32_t throttle_bucket(const char *name);     /* the self-test */
bool     throttle_has_entry(const char *name);
/* A restart keeps the waits: the state for ACCOUNT_SVC_KEEP (its size, 0
 * if `size` is too small) and back from ACCOUNT_SVC_RECALL (false: not
 * one of ours, nothing taken). */
bool     throttle_changed(void);                /* since the last save   */
size_t   throttle_save(void *out, size_t size);
bool     throttle_restore(const void *data, size_t size);

int accountk_selftest(void);

#endif
