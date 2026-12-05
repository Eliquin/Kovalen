/*
 * throttle.c - the growing wait after wrong passwords (S10). See
 * security.h for the rules; here is why they are built this way.
 *
 * NOT-BEFORE INSTEAD OF SLEEPING
 * Until v0.2 a wrong password made the CALLER sleep (1 to 10 s). That
 * slows one guesser, but two programs guessing at once each sleep on
 * their own: twice the guesses. Now each account has a "not before"
 * time: a try that comes earlier is refused at once (-EAGAIN), without
 * even looking at the password. However many try in parallel, an account
 * gets at most one guess per wait.
 *
 * ONE RECORD PER NAME (K56)
 * The record for a name must exist whether or not the account does - a
 * guesser must not learn that "alice" exists because her name, unlike
 * "zzz", starts to wait. Until v0.2.1 names were hashed into 64 shared
 * buckets: two names in one bucket shared a wait, and the right password
 * for one cleared the other's count. Now each name has its own entry in
 * a table of SECURITY_THROTTLE_ENTRIES.
 *
 * An entry is found by a keyed digest of the name (HMAC-SHA-256 with a
 * key chosen at boot), not by the name itself: what is typed into the
 * name field is often a password typed there by mistake, and it should
 * not sit in kernel memory for fifteen minutes. Two different names
 * never have the same 32-byte digest in practice, so this is as exact as
 * comparing the names.
 *
 * WHEN THE TABLE IS FULL: NOTHING AN ATTACKER CAN CHEAPLY UNDO
 * Anyone can type made-up names, so the table can fill up. The question
 * is what a flood of names must never achieve: resetting the wait of
 * "root" (or anyone's) by pushing its entry out. So:
 *  - An entry whose wait is still running, or whose password check is
 *    running right now, is never taken.
 *  - Otherwise the entry taken is one with no failures (a name that just
 *    logged in) or else the one that failed longest ago - but its count
 *    is not lost: it is folded into a keyed bucket of 64 (as before
 *    v0.2.1: the larger count and the later times win), and a name that
 *    gets a new entry starts from its bucket. So a pushed-out "root"
 *    comes back with at least the count it had.
 *  - If every entry is in a running wait (someone is failing on 128 names
 *    at once), a new name uses its bucket directly, exactly as before
 *    v0.2.1; a right password there only ends the check, it does not
 *    clear the count other names may share.
 * Sharing a bucket can only make guessing slower, never faster. Buckets
 * are used only after an eviction or when the table is full, so with
 * normal use every name keeps a wait of its own.
 *
 * NEVER LOCKED OUT
 * The wait is capped at 30 s and forgotten after 15 quiet minutes: the
 * worst someone else's wrong guesses can do to the owner is make them
 * wait 30 seconds before typing their (right) password.
 */
#include "security/security.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "lib/random.h"
#include "lib/sha256.h"
#include "lib/string.h"

struct record {
    uint32_t failures;              /* wrong passwords in a row      */
    uint64_t not_before;            /* uptime ms                     */
    uint64_t last_failure;          /* uptime ms (or the last success) */
    /* A check is running right now (throttle_begin .. failed/succeeded):
     * a second try on the same name waits for its verdict. Without this,
     * many tries started at the same moment (one `su` per terminal) would
     * all find "no wait" and be checked side by side. */
    uint32_t busy;
};

struct entry {
    bool          used;
    uint8_t       id[SHA256_SIZE];  /* keyed digest of the name      */
    uint32_t      bucket;           /* where its count goes if evicted */
    struct record r;
};

/* Who a name is: its digest and its bucket. Worked out before taking the
 * lock (the digest takes a few microseconds). */
struct who {
    uint8_t  id[SHA256_SIZE];
    uint32_t bucket;
};

static struct spinlock throttle_lock = SPINLOCK_INIT("password throttle");
static struct entry    entries[SECURITY_THROTTLE_ENTRIES];
static struct record   buckets[SECURITY_THROTTLE_BUCKETS];
static uint8_t         key[32];
static bool            have_key;
/* On, unless the accounts' test mode turned it off (accounts_test_mode):
 * then only a test that wants it turns it back on. */
static bool            enabled = true;
static uint64_t        fake_now;

static uint64_t now_ms(void)
{
    return fake_now != 0 ? fake_now : timer_uptime_ms();
}

static void identify(const char *name, struct who *w)
{
    if (!__atomic_load_n(&have_key, __ATOMIC_ACQUIRE)) {
        uint8_t k[sizeof key];
        random_bytes(k, sizeof k);
        uint64_t flags = spin_lock_irqsave(&throttle_lock);
        if (!have_key) {
            memcpy(key, k, sizeof key);
            __atomic_store_n(&have_key, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&throttle_lock, flags);
    }
    hmac_sha256(key, sizeof key, name, strlen(name), w->id);
    uint64_t h;
    memcpy(&h, w->id, sizeof h);
    w->bucket = (uint32_t)(h % SECURITY_THROTTLE_BUCKETS);
}

/* Lock held: forget a record nobody failed on for a long time. */
static void age_locked(struct record *r, uint64_t now)
{
    if (r->failures != 0 && !r->busy && now - r->last_failure >= SECURITY_THROTTLE_FORGET_MS)
        memset(r, 0, sizeof *r);
}

/* Neither waiting nor being checked: an entry that may be taken. */
static bool idle(const struct record *r, uint64_t now)
{
    return !r->busy && r->not_before <= now;
}

/* Lock held: the entry of w, if it has one. Entries quiet for the
 * forgetting time are freed on the way. */
static struct entry *find_locked(const struct who *w, uint64_t now)
{
    struct entry *found = NULL;
    for (size_t i = 0; i < SECURITY_THROTTLE_ENTRIES; i++) {
        struct entry *e = &entries[i];
        if (!e->used)
            continue;
        if (!e->r.busy && now - e->r.last_failure >= SECURITY_THROTTLE_FORGET_MS) {
            memset(e, 0, sizeof *e);
            continue;
        }
        if (found == NULL && memcmp(e->id, w->id, sizeof e->id) == 0)
            found = e;
    }
    return found;
}

/* Lock held: the record to use for w. With `create`, a name without an
 * entry gets one if it can (above); otherwise, or without `create`, its
 * bucket stands in. */
static struct record *record_locked(const struct who *w, uint64_t now, bool create)
{
    struct entry *e = find_locked(w, now);
    if (e != NULL)
        return &e->r;
    struct record *b = &buckets[w->bucket];
    age_locked(b, now);
    /* A check running on the bucket must end on the bucket. */
    if (!create || b->busy)
        return b;

    struct entry *chosen = NULL;
    for (size_t i = 0; i < SECURITY_THROTTLE_ENTRIES; i++) {
        struct entry *c = &entries[i];
        uint32_t c_rank, chosen_rank;
        if (!c->used) {
            chosen = c;
            break;
        }
        if (!idle(&c->r, now))
            continue;
        /* Rather one with no failures; else the one that failed longest ago. */
        c_rank = c->r.failures == 0 ? 0 : 1;
        chosen_rank = chosen == NULL ? 2 : chosen->r.failures == 0 ? 0 : 1;
        if (c_rank < chosen_rank ||
            (c_rank == chosen_rank && c->r.last_failure < chosen->r.last_failure))
            chosen = c;
    }
    if (chosen == NULL)
        return b;                       /* every entry is in a running wait */
    if (chosen->used && chosen->r.failures != 0) {
        /* Its count goes to its bucket, not away. */
        struct record *to = &buckets[chosen->bucket];
        age_locked(to, now);
        if (chosen->r.failures > to->failures)
            to->failures = chosen->r.failures;
        if (chosen->r.not_before > to->not_before)
            to->not_before = chosen->r.not_before;
        if (chosen->r.last_failure > to->last_failure)
            to->last_failure = chosen->r.last_failure;
    }
    memset(chosen, 0, sizeof *chosen);
    chosen->used = true;
    memcpy(chosen->id, w->id, sizeof chosen->id);
    chosen->bucket = w->bucket;
    chosen->r.failures = b->failures;   /* starts from its bucket */
    chosen->r.not_before = b->not_before;
    chosen->r.last_failure = b->failures != 0 ? b->last_failure : now;
    return &chosen->r;
}

/* The wait after the n-th wrong password in a row: 1, 2, 4, 8, 16, 30 s. */
static uint64_t wait_after(uint32_t n)
{
    if (n == 0)
        return 0;
    uint64_t ms = 1000ull << (n - 1 < 5 ? n - 1 : 5);
    return ms > SECURITY_THROTTLE_MAX_MS ? SECURITY_THROTTLE_MAX_MS : ms;
}

uint64_t throttle_wait_ms(const char *name)
{
    if (!enabled)
        return 0;
    struct who w;
    identify(name, &w);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct record *r = record_locked(&w, now, false);
    uint64_t left = r->not_before > now ? r->not_before - now : 0;
    spin_unlock_irqrestore(&throttle_lock, flags);
    return left;
}

uint64_t throttle_begin(const char *name)
{
    if (!enabled)
        return 0;
    struct who w;
    identify(name, &w);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct record *r = record_locked(&w, now, true);
    uint64_t left = r->not_before > now ? r->not_before - now : 0;
    if (left == 0 && r->busy)
        left = THROTTLE_BUSY_MS;        /* another check of it is running */
    if (left == 0)
        r->busy = 1;
    spin_unlock_irqrestore(&throttle_lock, flags);
    return left;
}

uint64_t throttle_failed(const char *name)
{
    if (!enabled)
        return 0;
    struct who w;
    identify(name, &w);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    /* Where throttle_begin put the check: its entry (busy, so still
     * there), or the bucket. */
    struct record *r = record_locked(&w, now, false);
    if (r->failures < 1000)
        r->failures++;
    uint64_t wait = wait_after(r->failures);
    r->last_failure = now;
    r->not_before = now + wait;
    r->busy = 0;
    spin_unlock_irqrestore(&throttle_lock, flags);
    return wait;
}

void throttle_succeeded(const char *name)
{
    struct who w;
    identify(name, &w);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct entry *e = find_locked(&w, now);
    if (e != NULL) {
        /* The count starts again. The entry stays (until it is needed for
         * another name) so the name doesn't take up its bucket's count. */
        e->r.failures = 0;
        e->r.not_before = 0;
        e->r.last_failure = now;
        e->r.busy = 0;
    } else {
        /* Checked on its bucket (the table was full): the check is over,
         * but the count may be other names' too, so it stays. */
        buckets[w.bucket].busy = 0;
    }
    spin_unlock_irqrestore(&throttle_lock, flags);
}

void throttle_test_enable(bool on)
{
    enabled = on;
}

void throttle_test_clock(uint64_t now)
{
    fake_now = now;
}

void throttle_test_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    memset(entries, 0, sizeof entries);
    memset(buckets, 0, sizeof buckets);
    spin_unlock_irqrestore(&throttle_lock, flags);
}

uint32_t throttle_test_bucket(const char *name)
{
    struct who w;
    identify(name, &w);
    return w.bucket;
}

bool throttle_test_has_entry(const char *name)
{
    struct who w;
    identify(name, &w);
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    bool has = find_locked(&w, now_ms()) != NULL;
    spin_unlock_irqrestore(&throttle_lock, flags);
    return has;
}
