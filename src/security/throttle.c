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
 * BUCKETS, NOT A LIST OF NAMES
 * The record for a name must exist whether or not the account does - a
 * guesser must not learn that "alice" exists because her name, unlike
 * "zzz", starts to wait. Keeping a record per name typed would let a
 * flood of made-up names push out the record of "root" (and so reset
 * its wait). So names are hashed - with a random key chosen at boot, so
 * nobody can pick names that collide on purpose - into a fixed table that
 * is never evicted. Two names in one bucket share a wait: that can only
 * make guessing slower.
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
#include "lib/string.h"

struct record {
    uint32_t failures;              /* wrong passwords in a row      */
    uint64_t not_before;            /* uptime ms                     */
    uint64_t last_failure;          /* uptime ms                     */
    /* A check is running right now (throttle_begin .. failed/succeeded):
     * a second try on the same name waits for its verdict. Without this,
     * many tries started at the same moment (one `su` per terminal) would
     * all find "no wait" and be checked side by side. */
    uint32_t busy;
};

static struct spinlock throttle_lock = SPINLOCK_INIT("password throttle");
static struct record   records[SECURITY_THROTTLE_BUCKETS];
static uint64_t        key[2];
static bool            have_key;
/* On, unless the accounts' test mode turned it off (accounts_test_mode):
 * then only a test that wants it turns it back on. */
static bool            enabled = true;
static uint64_t        fake_now;

static uint64_t now_ms(void)
{
    return fake_now != 0 ? fake_now : timer_uptime_ms();
}

/* FNV-1a over the key and the name: a keyed hash is all that is needed
 * (bucket choice, not secrecy of the name). */
static size_t bucket_of(const char *name)
{
    if (!__atomic_load_n(&have_key, __ATOMIC_ACQUIRE)) {
        uint64_t k[2];
        random_bytes(k, sizeof k);
        uint64_t flags = spin_lock_irqsave(&throttle_lock);
        if (!have_key) {
            key[0] = k[0];
            key[1] = k[1];
            __atomic_store_n(&have_key, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&throttle_lock, flags);
    }
    uint64_t h = 0xcbf29ce484222325ull ^ key[0];
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h ^= *p;
        h *= 0x100000001b3ull;
    }
    h ^= key[1];
    h *= 0x100000001b3ull;
    return (size_t)(h % SECURITY_THROTTLE_BUCKETS);
}

/* Lock held: forget a record nobody failed on for a long time. */
static void age_locked(struct record *r, uint64_t now)
{
    if (r->failures != 0 && !r->busy && now - r->last_failure >= SECURITY_THROTTLE_FORGET_MS)
        memset(r, 0, sizeof *r);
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
    size_t b = bucket_of(name);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct record *r = &records[b];
    age_locked(r, now);
    uint64_t left = r->not_before > now ? r->not_before - now : 0;
    spin_unlock_irqrestore(&throttle_lock, flags);
    return left;
}

uint64_t throttle_begin(const char *name)
{
    if (!enabled)
        return 0;
    size_t b = bucket_of(name);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct record *r = &records[b];
    age_locked(r, now);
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
    size_t b = bucket_of(name);
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    struct record *r = &records[b];
    age_locked(r, now);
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
    size_t b = bucket_of(name);
    uint64_t flags = spin_lock_irqsave(&throttle_lock);
    memset(&records[b], 0, sizeof records[b]);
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
    memset(records, 0, sizeof records);
    spin_unlock_irqrestore(&throttle_lock, flags);
}
