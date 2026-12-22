/*
 * throttle.c - the growing wait after wrong passwords (S10), moved out of
 * the kernel (src/security/throttle.c until Foundation 2 item 3) with the
 * same rules.
 *
 * NOT-BEFORE INSTEAD OF SLEEPING
 * Each name has a "not before" time: a try that comes earlier is refused
 * at once (-EAGAIN), without even looking at the password. However many
 * try in parallel, an account gets at most one guess per wait. accountk
 * answers one request at a time, so a check always ends before the next
 * one starts: the kernel's "a check of this name is running" mark is not
 * needed here.
 *
 * ONE RECORD PER NAME (K56)
 * The record for a name must exist whether or not the account does - a
 * guesser must not learn that "alice" exists because her name, unlike
 * "zzz", starts to wait. Each name has its own entry in a table of
 * THROTTLE_ENTRIES, found by a keyed digest of the name (HMAC-SHA-256
 * with a key chosen at start), not by the name: what is typed into the
 * name field is often a password typed there by mistake, and it should
 * not sit in memory for fifteen minutes.
 *
 * WHEN THE TABLE IS FULL: NOTHING AN ATTACKER CAN CHEAPLY UNDO
 * Anyone can type made-up names, so the table can fill up. A flood of
 * names must never reset the wait of "root" (or anyone's) by pushing its
 * entry out. So:
 *  - an entry whose wait is still running is never taken;
 *  - otherwise the entry taken is one with no failures (a name that just
 *    logged in) or else the one that failed longest ago - but its count
 *    is folded into a keyed bucket of 64 (the larger count and the later
 *    times win), and a name that gets a new entry starts from its bucket.
 *    So a pushed-out "root" comes back with at least the count it had;
 *  - if every entry is in a running wait, a new name uses its bucket.
 * Sharing a bucket can only make guessing slower, never faster.
 *
 * NEVER LOCKED OUT
 * The wait is capped at 30 s and forgotten after 15 quiet minutes: the
 * worst someone else's wrong guesses can do to the owner is make them
 * wait 30 seconds before typing their (right) password.
 *
 * A RESTART KEEPS THE WAITS (K142)
 * After every change the whole state - the key, the entries and the
 * buckets - is handed to the kernel (ACCOUNT_SVC_KEEP), which holds it
 * unread for the next accountk of this boot; that one takes it back
 * (ACCOUNT_SVC_RECALL) before its first request. So crashing accountk,
 * or stopping it, does not clear anyone's wait. The times are the
 * kernel's uptime, which a restart doesn't change. A new boot starts
 * with no waits: a restart of the machine takes longer than the longest
 * wait (30 s), so it buys a guesser nothing.
 */
#include "accountk.h"
#include "lib/sha256.h"

struct record {
    uint32_t failures;                  /* wrong passwords in a row       */
    uint64_t not_before;                /* now_ms                         */
    uint64_t last_failure;              /* now_ms (or the last success)   */
};

struct entry {
    bool          used;
    uint8_t       id[SHA256_SIZE];      /* keyed digest of the name       */
    uint32_t      bucket;               /* where its count goes if evicted */
    struct record r;
};

struct who {
    uint8_t  id[SHA256_SIZE];
    uint32_t bucket;
};

static struct entry  entries[THROTTLE_ENTRIES];
static struct record buckets[THROTTLE_BUCKETS];
static uint8_t       key[32];
static bool          have_key;
static bool          enabled = true;
static bool          changed;           /* since throttle_save            */

/* What KEEP holds: the whole state, recognised by its first bytes. */
#define SAVED_MAGIC     0x6b74687230315443ull       /* "CT10rhtk" */
struct saved {
    uint64_t      magic;
    uint32_t      entries_count, buckets_count;
    uint8_t       key[32];
    struct entry  entries[THROTTLE_ENTRIES];
    struct record buckets[THROTTLE_BUCKETS];
};
_Static_assert(sizeof(struct saved) <= ACCOUNT_SVC_KEEP_MAX, "fits KEEP");

int throttle_prepare(void)
{
    if (have_key)
        return 0;
    int err = accountk_io->random(key, sizeof key);
    if (err < 0) {
        secure_zero(key, sizeof key);
        return err;
    }
    have_key = true;
    return 0;
}

static void identify(const char *name, struct who *w)
{
    /* Never a guessable key (a fallback would let names be steered into
     * one bucket): the callers made it first (throttle_prepare). An
     * internal assumption, so it fails loudly. */
    if (!have_key)
        abort_with("accountk: a wait looked up before the waits' key was made");
    hmac_sha256(key, sizeof key, name, strlen(name), w->id);
    uint64_t h;
    memcpy(&h, w->id, sizeof h);
    w->bucket = (uint32_t)(h % THROTTLE_BUCKETS);
}

static void age(struct record *r, uint64_t now)
{
    if (r->failures != 0 && now - r->last_failure >= THROTTLE_FORGET_MS)
        memset(r, 0, sizeof *r);
}

/* The entry of w, if it has one. Entries quiet for the forgetting time
 * are freed on the way. */
static struct entry *find(const struct who *w, uint64_t now)
{
    struct entry *found = NULL;
    for (size_t i = 0; i < THROTTLE_ENTRIES; i++) {
        struct entry *e = &entries[i];
        if (!e->used)
            continue;
        if (now - e->r.last_failure >= THROTTLE_FORGET_MS) {
            memset(e, 0, sizeof *e);
            continue;
        }
        if (found == NULL && memcmp(e->id, w->id, sizeof e->id) == 0)
            found = e;
    }
    return found;
}

/* The record to use for w. With `create`, a name without an entry gets
 * one if it can; otherwise its bucket stands in. */
static struct record *record_of(const struct who *w, uint64_t now, bool create)
{
    struct entry *e = find(w, now);
    if (e != NULL)
        return &e->r;
    struct record *b = &buckets[w->bucket];
    age(b, now);
    if (!create)
        return b;

    struct entry *chosen = NULL;
    for (size_t i = 0; i < THROTTLE_ENTRIES; i++) {
        struct entry *c = &entries[i];
        if (!c->used) {
            chosen = c;
            break;
        }
        if (c->r.not_before > now)
            continue;                   /* its wait is running: never taken */
        /* Rather one with no failures; else the one that failed longest ago. */
        int c_rank = c->r.failures == 0 ? 0 : 1;
        int chosen_rank = chosen == NULL ? 2 : chosen->r.failures == 0 ? 0 : 1;
        if (c_rank < chosen_rank ||
            (c_rank == chosen_rank && c->r.last_failure < chosen->r.last_failure))
            chosen = c;
    }
    if (chosen == NULL)
        return b;                       /* every entry is in a running wait */
    if (chosen->used && chosen->r.failures != 0) {
        /* Its count goes to its bucket, not away. */
        struct record *to = &buckets[chosen->bucket];
        age(to, now);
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
    return ms > THROTTLE_MAX_MS ? THROTTLE_MAX_MS : ms;
}

uint64_t throttle_wait_ms(const char *name)
{
    if (!enabled)
        return 0;
    struct who w;
    identify(name, &w);
    uint64_t now = accountk_io->now_ms();
    struct record *r = record_of(&w, now, false);
    return r->not_before > now ? r->not_before - now : 0;
}

uint64_t throttle_failed(const char *name)
{
    if (!enabled)
        return 0;
    struct who w;
    identify(name, &w);
    uint64_t now = accountk_io->now_ms();
    struct record *r = record_of(&w, now, true);
    if (r->failures < 1000)
        r->failures++;
    uint64_t wait = wait_after(r->failures);
    r->last_failure = now;
    r->not_before = now + wait;
    changed = true;
    return wait;
}

void throttle_succeeded(const char *name)
{
    struct who w;
    identify(name, &w);
    uint64_t now = accountk_io->now_ms();
    struct entry *e = find(&w, now);
    if (e != NULL) {
        /* The count starts again. The entry stays (until it is needed for
         * another name) so the name doesn't take up its bucket's count. */
        e->r.failures = 0;
        e->r.not_before = 0;
        e->r.last_failure = now;
        changed = true;
    }
    /* Checked on its bucket (the table was full): the count may be other
     * names' too, so it stays. */
}

void throttle_enable(bool on)
{
    enabled = on;
}

void throttle_reset(void)
{
    memset(entries, 0, sizeof entries);
    memset(buckets, 0, sizeof buckets);
    secure_zero(key, sizeof key);
    have_key = false;
    changed = false;
}

bool throttle_changed(void)
{
    return changed;
}

size_t throttle_save(void *out, size_t size)
{
    /* No key: no name was ever looked up, so there is nothing to keep. */
    if (size < sizeof(struct saved) || !have_key)
        return 0;
    struct saved *s = out;
    memset(s, 0, sizeof *s);
    s->magic = SAVED_MAGIC;
    s->entries_count = THROTTLE_ENTRIES;
    s->buckets_count = THROTTLE_BUCKETS;
    memcpy(s->key, key, sizeof key);
    memcpy(s->entries, entries, sizeof entries);
    memcpy(s->buckets, buckets, sizeof buckets);
    changed = false;
    return sizeof *s;
}

bool throttle_restore(const void *data, size_t size)
{
    const struct saved *s = data;
    if (size != sizeof *s || s->magic != SAVED_MAGIC ||
        s->entries_count != THROTTLE_ENTRIES || s->buckets_count != THROTTLE_BUCKETS)
        return false;
    memcpy(key, s->key, sizeof key);
    have_key = true;
    memcpy(entries, s->entries, sizeof entries);
    memcpy(buckets, s->buckets, sizeof buckets);
    /* Only bucket numbers inside the table: a broken copy must not make
     * an eviction write outside it. */
    for (size_t i = 0; i < THROTTLE_ENTRIES; i++)
        entries[i].bucket %= THROTTLE_BUCKETS;
    changed = false;
    return true;
}

uint32_t throttle_bucket(const char *name)
{
    struct who w;
    identify(name, &w);
    return w.bucket;
}

bool throttle_has_entry(const char *name)
{
    struct who w;
    identify(name, &w);
    return find(&w, accountk_io->now_ms()) != NULL;
}
