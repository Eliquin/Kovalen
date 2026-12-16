/*
 * check_budget.c - how often an account may ask the kernel to hash an
 * app (G8, PLAN.md item 6; security.h).
 *
 * WHY
 * Two SYS_SECURITY operations are open to anyone and can make the kernel
 * read and hash a whole installed app - up to APPS_FILES_MAX files and
 * APPS_BYTES_MAX bytes, seconds of work on a USB stick:
 *   SECURITY_APP_CHECK   always (`apps check NAME`: every file hashed)
 *   SECURITY_CHECK_EXEC  when the app's "yes" is not in the verdict cache
 *                        (apps.c; then a whole manifest hash)
 * A program looping on either kept a processor and the disk busy for
 * nothing, and held apps_mutex's users waiting. So each account has a
 * BUDGET per kind: a token bucket (a burst, then a steady rate). Out of
 * tokens: -EAGAIN, at once, before any work. Root is not limited (its
 * `apps check` is the repair tool, and root can stop any program anyway).
 *
 * WHY NOT THE VERDICT CACHE ALONE
 * The cache already makes a repeated CHECK_EXEC of an unchanged app cheap
 * (stamps, no hash) - which is why its budget is generous. But a "no" is
 * never cached (on purpose: apps.c), so a changed app is hashed at every
 * ask, and APP_CHECK lists every difference against the record, which the
 * cache can't answer. A budget bounds both whatever the app's state.
 *
 * THE TABLE
 * BUDGET_ACCOUNTS records, by uid; a new uid takes a free record or the
 * one used longest ago - but never one whose bucket is not full again
 * yet (taking it would hand its account a fresh burst). When none can be
 * taken, the new uid shares the OVERFLOW record: sharing only ever slows
 * the sharers down. Under budget_lock (a spinlock: a few comparisons).
 */
#include "security/security.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "proc/cred.h"
#include "lib/string.h"
#include "lib/errno.h"

#define BUDGET_ACCOUNTS 16

struct budget_kind {
    uint32_t burst;                     /* tokens when full              */
    uint32_t refill_ms;                 /* one token back every ...      */
};

static const struct budget_kind kinds[SECURITY_BUDGET_KINDS] = {
    [SECURITY_BUDGET_APP_CHECK]  = { 4, 2000 },     /* 4 at once, then one per 2 s  */
    [SECURITY_BUDGET_CHECK_EXEC] = { 32, 100 },     /* 32 at once, then 10 a second */
};

struct bucket {
    uint32_t tokens;
    uint64_t at_ms;                     /* when `tokens` was right       */
};

struct budget {
    bool     used;
    uint32_t uid;
    uint64_t last_ms;
    struct bucket b[SECURITY_BUDGET_KINDS];
};

static struct spinlock budget_lock = SPINLOCK_INIT("security check budget");
static struct budget   budgets[BUDGET_ACCOUNTS];
static struct budget   overflow;

/* Lock held: the tokens of `b` now (refilled up to the burst). */
static void refill(struct bucket *b, const struct budget_kind *k, uint64_t now)
{
    if (now <= b->at_ms)
        return;
    uint64_t gained = (now - b->at_ms) / k->refill_ms;
    if (gained == 0)
        return;
    uint64_t tokens = b->tokens + gained;
    b->tokens = tokens > k->burst ? k->burst : (uint32_t)tokens;
    /* Keep the part of a token already earned, unless full. */
    b->at_ms = b->tokens == k->burst ? now : b->at_ms + gained * k->refill_ms;
}

static void fill(struct budget *r, uint64_t now)
{
    for (int k = 0; k < SECURITY_BUDGET_KINDS; k++) {
        r->b[k].tokens = kinds[k].burst;
        r->b[k].at_ms = now;
    }
}

/* Lock held: is every bucket of `r` full again (nothing to lose)? */
static bool full(struct budget *r, uint64_t now)
{
    for (int k = 0; k < SECURITY_BUDGET_KINDS; k++) {
        refill(&r->b[k], &kinds[k], now);
        if (r->b[k].tokens < kinds[k].burst)
            return false;
    }
    return true;
}

/* Lock held: `uid`'s record (see THE TABLE). */
static struct budget *record_of(uint32_t uid, uint64_t now)
{
    struct budget *free_one = NULL, *oldest = NULL;
    for (size_t i = 0; i < BUDGET_ACCOUNTS; i++) {
        struct budget *r = &budgets[i];
        if (!r->used) {
            if (free_one == NULL)
                free_one = r;
        } else if (r->uid == uid) {
            return r;
        } else if (full(r, now) && (oldest == NULL || r->last_ms < oldest->last_ms)) {
            oldest = r;
        }
    }
    struct budget *r = free_one != NULL ? free_one : oldest;
    if (r == NULL) {
        if (!overflow.used) {
            overflow.used = true;
            fill(&overflow, now);
        }
        return &overflow;
    }
    memset(r, 0, sizeof *r);
    r->used = true;
    r->uid = uid;
    fill(r, now);
    return r;
}

int security_check_budget(uint32_t uid, enum security_budget_kind kind)
{
    if (uid == UID_ROOT)
        return 0;
    if ((unsigned)kind >= SECURITY_BUDGET_KINDS)
        return -EINVAL;
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&budget_lock);
    struct budget *r = record_of(uid, now);
    r->last_ms = now;
    struct bucket *b = &r->b[kind];
    refill(b, &kinds[kind], now);
    int err = 0;
    if (b->tokens == 0)
        err = -EAGAIN;
    else if (b->tokens-- == kinds[kind].burst)
        b->at_ms = now;                 /* the refill counts from the first use */
    spin_unlock_irqrestore(&budget_lock, flags);
    return err;
}

void security_check_budget_test_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&budget_lock);
    memset(budgets, 0, sizeof budgets);
    memset(&overflow, 0, sizeof overflow);
    spin_unlock_irqrestore(&budget_lock, flags);
}
