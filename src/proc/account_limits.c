/*
 * account_limits.c - per-account shares of the system-wide caps. See
 * account_limits.h.
 *
 * A short table of (uid, what it holds), one spinlock (the counts are
 * given back from object destructors, which may run with interrupts off).
 * A slot is free again when everything in it is back to 0.
 */
#include "proc/account_limits.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "sync/spinlock.h"
#include "lib/panic.h"

static struct {
    uint32_t uid;
    uint64_t used[ACCOUNT_RESOURCES];
} slots[ACCOUNT_LIMIT_SLOTS];
static struct spinlock lock = SPINLOCK_INIT("account limits");

static bool slot_empty(unsigned i)
{
    for (unsigned r = 0; r < ACCOUNT_RESOURCES; r++)
        if (slots[i].used[r] != 0)
            return false;
    return true;
}

uint64_t account_limit(uint32_t uid, enum account_resource r)
{
    if (uid == UID_ROOT)
        return UINT64_MAX;
    switch (r) {
    case ACCOUNT_SHM_PAGES: {
        struct pmm_stats stats;
        pmm_get_stats(&stats);
        return stats.total_pages / ACCOUNT_SHM_RAM_DIVISOR;
    }
    case ACCOUNT_TERMINALS:
        return ACCOUNT_TERMINALS_MAX;
    case ACCOUNT_AUDIO_STREAMS:
        return ACCOUNT_AUDIO_STREAMS_MAX;
    default:
        return 0;
    }
}

bool account_charge(uint32_t uid, enum account_resource r, uint64_t amount)
{
    KASSERT(r < ACCOUNT_RESOURCES);
    if (uid == UID_ROOT)
        return true;
    uint64_t limit = account_limit(uid, r);     /* (pmm_get_stats: not under our lock) */
    uint64_t flags = spin_lock_irqsave(&lock);
    int found = -1, free_slot = -1;
    for (unsigned i = 0; i < ACCOUNT_LIMIT_SLOTS && found < 0; i++) {
        if (slot_empty(i)) {
            if (free_slot < 0)
                free_slot = (int)i;
        } else if (slots[i].uid == uid) {
            found = (int)i;
        }
    }
    bool ok = false;
    if (found < 0 && free_slot >= 0) {
        found = free_slot;
        slots[found].uid = uid;
    }
    if (found >= 0 && amount <= limit && slots[found].used[r] <= limit - amount) {
        slots[found].used[r] += amount;
        ok = true;
    }
    spin_unlock_irqrestore(&lock, flags);
    return ok;
}

void account_release(uint32_t uid, enum account_resource r, uint64_t amount)
{
    KASSERT(r < ACCOUNT_RESOURCES);
    if (uid == UID_ROOT || amount == 0)
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    bool done = false;
    for (unsigned i = 0; i < ACCOUNT_LIMIT_SLOTS && !done; i++)
        if (!slot_empty(i) && slots[i].uid == uid) {
            KASSERT(slots[i].used[r] >= amount);
            slots[i].used[r] -= amount;
            done = true;
        }
    spin_unlock_irqrestore(&lock, flags);
    KASSERT(done);
}

uint64_t account_usage(uint32_t uid, enum account_resource r)
{
    if (uid == UID_ROOT || r >= ACCOUNT_RESOURCES)
        return 0;
    uint64_t flags = spin_lock_irqsave(&lock);
    uint64_t n = 0;
    for (unsigned i = 0; i < ACCOUNT_LIMIT_SLOTS; i++)
        if (!slot_empty(i) && slots[i].uid == uid)
            n = slots[i].used[r];
    spin_unlock_irqrestore(&lock, flags);
    return n;
}
