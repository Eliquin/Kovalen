/*
 * rgroup.c - resource groups (see rgroup.h).
 *
 * THE CPU CAP
 * A capped group's budget for one period is cap/1000 of RGROUP_PERIOD_NS
 * on every online processor (300 permille on 4 processors: 120 ms of CPU
 * time per 100 ms period). The scheduler charges a member's thread at
 * every switch and at every tick (rgroup_charge; sched.c, charge_rgroup):
 * a thread that never leaves its processor must be counted too - before
 * the tick charged, a cap on 4 processors let a group run twice its share
 * (measured, G2). Once the budget is used
 * the group is THROTTLED: each member thread, on its next way back to user
 * mode (the tick's own interrupt, at the latest one tick later), waits in
 * rgroup_wait_for_period until the period is over. The period moves on
 * lazily: whoever looks next at a group whose period has ended starts a
 * new one, with nothing used.
 *
 * How exact: a member stops within one tick (1 ms) of the budget running
 * out, on each processor it runs on, so a period can run past its budget
 * by up to a tick per processor - and by more in a virtual machine whose
 * host holds a processor back, as the next tick then charges the time it
 * was away. That overrun is CARRIED into the next period (K387), up to
 * one budget: the next period starts with it already used. Measured
 * over a second, before K387 a 300 permille cap on 4 processors gave
 * 304-315 permille (a tick's overrun in every period, more under host
 * load); with the carry the share over any run of periods is the cap,
 * give or take one period's overrun. More than a whole budget of overrun
 * (a processor held back for longer than the budget) is not carried:
 * one period without running pays at most one budget. A period that
 * ended a whole period ago without anyone charging (the group ran
 * nothing for that long) owes nothing.
 */
#include "sched/rgroup.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/bits.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "proc/object.h"            /* HANDLE_TABLE_SIZE */

#define RGROUP_MAGIC      0x5052554f52474b52ull   /* "RKGROUP" */
#define RGROUP_DEAD_MAGIC 0x444145444752474bull

static uint64_t next_id = 1;            /* atomic */

static void check(const struct rgroup *g)
{
    if (g == NULL || g->magic != RGROUP_MAGIC)
        panic("rgroup: %p is not a live resource group", (const void *)g);
}

struct rgroup *rgroup_create(const char *name)
{
    struct rgroup *g = kzalloc(sizeof *g);
    if (g == NULL)
        return NULL;
    g->magic = RGROUP_MAGIC;
    g->references = 1;
    g->id = __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
    strlcpy(g->name, name != NULL ? name : "(unnamed)", sizeof g->name);
    g->lock = (struct spinlock)SPINLOCK_INIT("resource group");
    return g;
}

void rgroup_hold(struct rgroup *g)
{
    check(g);
    uint32_t before = __atomic_fetch_add(&g->references, 1, __ATOMIC_RELAXED);
    KASSERT(before > 0 && before < UINT32_MAX);
}

void rgroup_put(struct rgroup *g)
{
    if (g == NULL)
        return;
    check(g);
    uint32_t left = __atomic_sub_fetch(&g->references, 1, __ATOMIC_ACQ_REL);
    if (left == UINT32_MAX)
        panic("rgroup '%s': reference count underflow", g->name);
    if (left != 0)
        return;
    /* Nobody can reach it now: every member held a reference. */
    KASSERT(__atomic_load_n(&g->members, __ATOMIC_RELAXED) == 0);
    KASSERT(__atomic_load_n(&g->committed_pages, __ATOMIC_RELAXED) == 0);
    g->magic = RGROUP_DEAD_MAGIC;
    kfree(g);
}

int rgroup_set_memory_limit(struct rgroup *g, uint64_t pages)
{
    check(g);
    __atomic_store_n(&g->memory_limit_pages, pages, __ATOMIC_RELEASE);
    return 0;
}

int rgroup_set_cpu_cap(struct rgroup *g, uint32_t permille)
{
    check(g);
    if (permille > RGROUP_CPU_CAP_MAX)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g->lock);
    __atomic_store_n(&g->cpu_cap_permille, permille, __ATOMIC_RELEASE);
    /* A new cap starts a new period: nothing used under the old one
     * counts against it (and lifting it frees the members at once). */
    g->period_start_ns = timer_uptime_ns();
    g->period_used_ns = 0;
    __atomic_store_n(&g->throttled, false, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g->lock, flags);
    return 0;
}

int rgroup_set_process_limit(struct rgroup *g, uint32_t processes)
{
    check(g);
    __atomic_store_n(&g->process_limit, processes, __ATOMIC_RELEASE);
    return 0;
}

int rgroup_set_handle_limit(struct rgroup *g, uint32_t handles)
{
    check(g);
    if (handles != 0 && (handles < 3 || handles > HANDLE_TABLE_SIZE))
        return -EINVAL;
    __atomic_store_n(&g->handle_limit, handles, __ATOMIC_RELEASE);
    return 0;
}

int rgroup_set_end_on_limit(struct rgroup *g, bool end)
{
    check(g);
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&g->lock);
    if (end && g->holds_unkillable)
        err = -EBUSY;                   /* a member the kernel won't kill */
    else
        __atomic_store_n(&g->end_on_limit, end, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g->lock, flags);
    return err;
}

int rgroup_join_unkillable(struct rgroup *g)
{
    check(g);
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&g->lock);
    if (__atomic_load_n(&g->end_on_limit, __ATOMIC_ACQUIRE))
        err = -EBUSY;
    else
        g->holds_unkillable = true;
    spin_unlock_irqrestore(&g->lock, flags);
    return err;
}

void rgroup_note_passed(struct rgroup *g, uint32_t which)
{
    check(g);
    __atomic_fetch_or(&g->passed, which, __ATOMIC_RELEASE);
    if (__atomic_load_n(&g->end_on_limit, __ATOMIC_ACQUIRE)) {
        uint32_t none = RGROUP_END_NONE;
        __atomic_compare_exchange_n(&g->end_state, &none, RGROUP_END_PENDING, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

uint32_t rgroup_passed(const struct rgroup *g)
{
    check(g);
    return __atomic_load_n(&g->passed, __ATOMIC_ACQUIRE);
}

bool rgroup_take_end(struct rgroup *g)
{
    check(g);
    uint32_t pending = RGROUP_END_PENDING;
    return __atomic_compare_exchange_n(&g->end_state, &pending, RGROUP_END_DONE, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* --------------------------------------------------------------- memory -- */

int rgroup_commit(struct rgroup *g, uint64_t pages)
{
    check(g);
    if (pages == 0)
        return 0;
    /* One step, as in user_memory_commit: two members asking at once on
     * two CPUs can't both pass a check with room for one. The limit is
     * read again on every try (G2b, from an outside review): a commit
     * that had to retry checks the limit as it is then, not as it was
     * when it began. Which commits a new limit binds: every one that
     * reads it - all that start after rgroup_set_memory_limit returned,
     * and any retry after it. One whose last check came just before can
     * still land just after; harmless, as a lower limit never takes
     * pages back anyway (rgroup.h). */
    uint64_t now = __atomic_load_n(&g->committed_pages, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t limit = __atomic_load_n(&g->memory_limit_pages, __ATOMIC_ACQUIRE);
        if (now > UINT64_MAX - pages)
            return -ENOMEM;
        if (limit != 0 && now + pages > limit) {
            rgroup_note_passed(g, RGROUP_PASSED_MEMORY);
            return -ENOMEM;
        }
        if (__atomic_compare_exchange_n(&g->committed_pages, &now, now + pages, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return 0;
    }
}

void rgroup_uncommit(struct rgroup *g, uint64_t pages)
{
    check(g);
    uint64_t before = __atomic_fetch_sub(&g->committed_pages, pages, __ATOMIC_RELAXED);
    KASSERT(before >= pages);
}

int rgroup_member_join(struct rgroup *g)
{
    check(g);
    /* One step, as rgroup_commit: two spawns at once can't both pass a
     * check with room for one. */
    uint32_t now = __atomic_load_n(&g->members, __ATOMIC_RELAXED);
    for (;;) {
        if (__atomic_load_n(&g->end_state, __ATOMIC_ACQUIRE) != RGROUP_END_NONE)
            return -ESRCH;
        uint32_t limit = __atomic_load_n(&g->process_limit, __ATOMIC_ACQUIRE);
        if (limit != 0 && now >= limit) {
            rgroup_note_passed(g, RGROUP_PASSED_PROCESSES);
            return -EAGAIN;
        }
        KASSERT(now < UINT32_MAX);
        if (__atomic_compare_exchange_n(&g->members, &now, now + 1, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return 0;
    }
}

void rgroup_member_leave(struct rgroup *g)
{
    check(g);
    uint32_t before = __atomic_fetch_sub(&g->members, 1, __ATOMIC_RELAXED);
    KASSERT(before > 0);
}

/* ------------------------------------------------------------- the cap -- */

/* This period's budget in ns (g->lock held; cap > 0). */
static uint64_t budget_ns(uint32_t cap)
{
    uint64_t cpus = (uint64_t)popcount64(smp_online_cpus());
    if (cpus == 0)
        cpus = 1;
    return RGROUP_PERIOD_NS * cpus * cap / RGROUP_CPU_CAP_MAX;
}

/* Has the period's budget run out with `extra` ns more? Marks it (lock). */
static bool use_up(struct rgroup *g, uint32_t cap, uint64_t extra)
{
    uint64_t used = g->period_used_ns + extra;
    if (used < budget_ns(cap))
        return false;
    if (!g->throttled) {
        __atomic_store_n(&g->throttled, true, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g->capped_periods, 1, __ATOMIC_RELAXED);
    }
    return true;
}

/* Start a new period if this one is over (g->lock held; `cap` > 0, read
 * under the lock). A `now` from before the period's start (another CPU
 * read the clock just before this period began, then took the lock after)
 * belongs to this period: once it started a new one, dropping what was
 * charged and lifting the throttle (K868). What the period ran past its
 * budget is carried into the next, up to one budget (K387, see the top):
 * a carried whole budget keeps the group throttled for the new period. */
static void roll_period(struct rgroup *g, uint64_t now, uint32_t cap)
{
    if (now < g->period_start_ns || now - g->period_start_ns < RGROUP_PERIOD_NS)
        return;
    uint64_t budget = budget_ns(cap), owed = 0;
    if (now - g->period_start_ns < 2 * RGROUP_PERIOD_NS && g->period_used_ns > budget) {
        owed = g->period_used_ns - budget;
        if (owed > budget)
            owed = budget;
    }
    g->period_start_ns = now;
    g->period_used_ns = owed;
    __atomic_store_n(&g->throttled, false, __ATOMIC_RELEASE);
    use_up(g, cap, 0);
}

void rgroup_charge(struct rgroup *g, uint64_t ns, uint64_t now)
{
    __atomic_add_fetch(&g->cpu_ns, ns, __ATOMIC_RELAXED);
    /* A plain look first: an uncapped group costs one atomic add. */
    if (__atomic_load_n(&g->cpu_cap_permille, __ATOMIC_ACQUIRE) == 0)
        return;
    uint64_t flags = irq_save();
    raw_spin_lock(&g->lock);
    /* The cap again, under the lock (G2b, from an outside review): it may
     * have been changed since the look - lifted, or set to another value
     * with a new period. rgroup_set_cpu_cap changes it under this lock,
     * so what is read here is the cap of the period charged; with the
     * one from before the lock, a charge that raced with lifting the cap
     * marked the group throttled after the lift, holding its members up
     * to a period for a cap that no longer existed. */
    uint32_t cap = __atomic_load_n(&g->cpu_cap_permille, __ATOMIC_RELAXED);
    if (cap != 0) {
        roll_period(g, now, cap);
        g->period_used_ns += ns;
        use_up(g, cap, 0);
    }
    raw_spin_unlock(&g->lock);
    irq_restore(flags);
}

void rgroup_wait_for_period(struct rgroup *g)
{
    check(g);
    sched_assert_may_block();
    struct thread *self = thread_current();
    for (;;) {
        uint64_t now = timer_uptime_ns();
        uint64_t flags = irq_save();
        raw_spin_lock(&g->lock);
        /* The cap under the lock: lifted (0), nothing holds the group
         * (rgroup_set_cpu_cap clears the mark under this lock). */
        uint32_t cap = __atomic_load_n(&g->cpu_cap_permille, __ATOMIC_RELAXED);
        if (cap != 0)
            roll_period(g, now, cap);
        bool throttled = cap != 0 && g->throttled;
        uint64_t end = g->period_start_ns + RGROUP_PERIOD_NS;
        raw_spin_unlock(&g->lock);
        if (!throttled || self->stop_requested) {
            irq_restore(flags);
            return;
        }
        /* Nobody wakes this wait: it ends at the period's end, or with a
         * kill (killable). The deadline is in ticks (milliseconds),
         * rounded up so the period is surely over. */
        uint64_t ms = end > now ? (end - now + 999999) / 1000000 : 1;
        int result = wait_queue_wait_killable(NULL, NULL, timer_deadline_ms(ms));
        irq_restore(flags);
        if (result == -EINTR)
            return;                     /* killed: the caller ends it */
    }
}

void rgroup_charge_io(struct rgroup *g, uint64_t read_bytes, uint64_t written_bytes)
{
    check(g);
    if (read_bytes != 0)
        __atomic_add_fetch(&g->disk_read_bytes, read_bytes, __ATOMIC_RELAXED);
    if (written_bytes != 0)
        __atomic_add_fetch(&g->disk_written_bytes, written_bytes, __ATOMIC_RELAXED);
}

void rgroup_charge_energy(struct rgroup *g, uint64_t energy_uj)
{
    check(g);
    if (energy_uj != 0)
        __atomic_add_fetch(&g->energy_uj, energy_uj, __ATOMIC_RELAXED);
}

void rgroup_get_stats(struct rgroup *g, struct rgroup_stats *out)
{
    check(g);
    memset(out, 0, sizeof *out);
    out->id = g->id;
    out->memory_limit_pages = __atomic_load_n(&g->memory_limit_pages, __ATOMIC_ACQUIRE);
    out->committed_pages = __atomic_load_n(&g->committed_pages, __ATOMIC_RELAXED);
    out->cpu_cap_permille = __atomic_load_n(&g->cpu_cap_permille, __ATOMIC_ACQUIRE);
    out->members = __atomic_load_n(&g->members, __ATOMIC_RELAXED);
    out->process_limit = __atomic_load_n(&g->process_limit, __ATOMIC_ACQUIRE);
    out->handle_limit = __atomic_load_n(&g->handle_limit, __ATOMIC_ACQUIRE);
    out->end_on_limit = __atomic_load_n(&g->end_on_limit, __ATOMIC_ACQUIRE);
    out->passed = __atomic_load_n(&g->passed, __ATOMIC_ACQUIRE);
    out->cpu_ns = __atomic_load_n(&g->cpu_ns, __ATOMIC_RELAXED);
    out->capped_periods = __atomic_load_n(&g->capped_periods, __ATOMIC_RELAXED);
    out->disk_read_bytes = __atomic_load_n(&g->disk_read_bytes, __ATOMIC_RELAXED);
    out->disk_written_bytes = __atomic_load_n(&g->disk_written_bytes, __ATOMIC_RELAXED);
    out->energy_uj = __atomic_load_n(&g->energy_uj, __ATOMIC_RELAXED);
}
