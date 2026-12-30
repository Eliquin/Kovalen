/*
 * shm.c - shared memory objects. See shm.h.
 */
#include "proc/shm.h"
#include "proc/process.h"     /* USER_MEMORY_RESERVE_PAGES */
#include "proc/account_limits.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "mm/user_memory.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include <stdint.h>
#include "sync/futex.h"              /* futex_object_serial */
#include "sync/spinlock.h"

/*
 * Pages held by all shared memory objects together. Objects outlive the
 * process that made them (any holder of a handle keeps one alive), so
 * they are not charged to a process; instead their total is capped, so
 * that programs creating shared memory in a loop cannot take all of RAM
 * from everyone else. Half of RAM leaves room for every window of a busy
 * desktop (a full-HD window is 8 MiB). Each object is also counted
 * against the account that made it (K153, proc/account_limits.h: a
 * quarter of RAM for an account other than root), until it is freed.
 */
static size_t total_shm_pages;

size_t shm_total_pages(void)
{
    /* The cap's own counter: every page of every object, touched or not
     * (reserved in shm_create before anything else). */
    return __atomic_load_n(&total_shm_pages, __ATOMIC_RELAXED);
}

/* Pages of all objects really in RAM (touched): the memory breakdown's
 * "shared" line (SYS_STATS). */
static size_t resident_shm_pages;

size_t shm_resident_pages(void)
{
    return __atomic_load_n(&resident_shm_pages, __ATOMIC_RELAXED);
}

/*
 * K972: shared memory per agent. A short table (as pipe.c's): an agent
 * with nothing has no entry; when more agents hold some at once than it
 * has places, the next is refused (-ENOMEM, the error of a full share).
 */
#define SHM_AGENTS 32
static struct { uint32_t agent; size_t pages; } agent_shm[SHM_AGENTS];
static struct spinlock agent_shm_lock = SPINLOCK_INIT("shm agents");

static bool agent_take(uint32_t agent, size_t pages, size_t limit)
{
    bool ok = false;
    uint64_t flags = spin_lock_irqsave(&agent_shm_lock);
    int slot = -1;
    for (int i = 0; i < SHM_AGENTS; i++) {
        if (agent_shm[i].pages > 0 && agent_shm[i].agent == agent) {
            slot = i;
            break;
        }
        if (agent_shm[i].pages == 0 && slot < 0)
            slot = i;
    }
    /* `slot` is the agent's entry, or a free one (pages 0). */
    if (slot >= 0 && pages <= limit && agent_shm[slot].pages <= limit - pages) {
        if (agent_shm[slot].pages == 0)
            agent_shm[slot].agent = agent;
        agent_shm[slot].pages += pages;
        ok = true;
    }
    spin_unlock_irqrestore(&agent_shm_lock, flags);
    return ok;
}

static void agent_give(uint32_t agent, size_t pages)
{
    uint64_t flags = spin_lock_irqsave(&agent_shm_lock);
    for (int i = 0; i < SHM_AGENTS; i++)
        if (agent_shm[i].pages > 0 && agent_shm[i].agent == agent) {
            KASSERT(agent_shm[i].pages >= pages);
            agent_shm[i].pages -= pages;
            break;
        }
    spin_unlock_irqrestore(&agent_shm_lock, flags);
}

size_t shm_agent_pages(uint32_t agent)
{
    size_t pages = 0;
    uint64_t flags = spin_lock_irqsave(&agent_shm_lock);
    for (int i = 0; i < SHM_AGENTS; i++)
        if (agent_shm[i].pages > 0 && agent_shm[i].agent == agent)
            pages = agent_shm[i].pages;
    spin_unlock_irqrestore(&agent_shm_lock, flags);
    return pages;
}

static void shm_destroy(struct kobject *object)
{
    struct shm *shm = shm_from_object(object);
    size_t resident = 0;
    for (size_t i = 0; i < shm->pages; i++) {
        if (shm->frames[i] != PHYS_NULL) {
            pmm_free_page(shm->frames[i]);
            resident++;
        }
    }
    KASSERT(resident == __atomic_load_n(&shm->resident, __ATOMIC_RELAXED));
    __atomic_fetch_sub(&resident_shm_pages, resident, __ATOMIC_RELAXED);
    user_memory_backed(-(int64_t)resident);
    user_memory_uncommit(NULL, &shm->committed, shm->committed);
    __atomic_fetch_sub(&total_shm_pages, shm->pages, __ATOMIC_RELAXED);
    account_release(shm->owner, ACCOUNT_SHM_PAGES, shm->pages);
    if (shm->agent != 0)
        agent_give(shm->agent, shm->pages);
    kfree(shm->frames);
    kfree(shm);
}

static const struct kobject_ops shm_ops = {
    .destroy = shm_destroy,
};

/*
 * PAGES ON FIRST TOUCH (K837)
 * An object takes no RAM when it is made, only a PROMISE of its pages
 * (mm/user_memory.h, the machine's: it is nobody's process memory), so a
 * 64 MiB buffer of which a program draws into a corner costs that corner.
 * The promise is what keeps a later touch from being refused for want of
 * one: the machine keeps room for every promised page, as for private
 * memory. Each page is taken when first needed (shm_page), by whichever
 * mapping or kernel writer gets there first; two at once race with a
 * compare-and-swap, and the loser gives its page back.
 */
struct shm *shm_create(size_t bytes, int *error)
{
    if (bytes == 0 || bytes > SHM_MAX_BYTES) {
        *error = -EINVAL;
        return NULL;
    }
    size_t pages = ALIGN_UP(bytes, PAGE_SIZE) / PAGE_SIZE;

    /* Reserve our share of the global cap up front (atomically: two
     * creators must not both squeeze under it); given back on failure. */
    size_t before = __atomic_fetch_add(&total_shm_pages, pages, __ATOMIC_RELAXED);
    if (before + pages > pmm_total_pages() / 2) {
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        *error = -ENOMEM;
        return NULL;
    }
    /* And the maker's share of it (K153), the same error. */
    struct cred maker = cred_current();
    uint32_t owner = maker.uid;
    if (!account_charge(owner, ACCOUNT_SHM_PAGES, pages)) {
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        *error = -ENOMEM;
        return NULL;
    }
    /* An agent: its own part of its person's share (K972). */
    uint64_t share = account_limit(owner, ACCOUNT_SHM_PAGES);
    if (maker.agent != 0 &&
        !agent_take(maker.agent, pages, (size_t)(share / SHM_AGENT_SHARE_DIVISOR))) {
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        account_release(owner, ACCOUNT_SHM_PAGES, pages);
        *error = -ENOMEM;
        return NULL;
    }

    struct shm *shm = kzalloc(sizeof *shm);
    phys_addr_t *frames = kcalloc(pages, sizeof *frames);   /* all PHYS_NULL */
    /* Like private memory, shared memory may never eat into the RAM the
     * kernel keeps for itself, nor into what programs were promised: the
     * machine's promise of every page, now (one atomic step against the
     * others, mm/user_memory.c). */
    int err = shm == NULL || frames == NULL ? -ENOMEM
            : user_memory_commit(NULL, &shm->committed, SIZE_MAX, pages);
    if (err < 0) {
        kfree(shm);
        kfree(frames);
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        account_release(owner, ACCOUNT_SHM_PAGES, pages);
        if (maker.agent != 0)
            agent_give(maker.agent, pages);
        *error = -ENOMEM;
        return NULL;
    }
    kobject_init(&shm->object, KOBJECT_SHM, &shm_ops);
    shm->agent = maker.agent;
    shm->pages = pages;
    shm->frames = frames;
    shm->owner = owner;
    shm->serial = futex_object_serial();
    return shm;
}

struct shm *shm_create_resident(size_t bytes, int *error)
{
    struct shm *shm = shm_create(bytes, error);
    for (size_t i = 0; shm != NULL && i < shm->pages; i++) {
        if (shm_page(shm, i) == PHYS_NULL) {
            kobject_put(&shm->object);      /* frees what it got */
            *error = -ENOMEM;
            return NULL;
        }
    }
    return shm;
}

phys_addr_t shm_page(struct shm *shm, size_t index)
{
    KASSERT(index < shm->pages);
    phys_addr_t frame = __atomic_load_n(&shm->frames[index], __ATOMIC_ACQUIRE);
    if (frame != PHYS_NULL)
        return frame;
    phys_addr_t fresh = user_page_alloc();      /* zeroed */
    if (fresh == PHYS_NULL)
        return PHYS_NULL;
    phys_addr_t expected = PHYS_NULL;
    /* Release: the zeroes are visible before the frame is. */
    if (!__atomic_compare_exchange_n(&shm->frames[index], &expected, fresh, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pmm_free_page(fresh);                   /* another got there first */
        return expected;
    }
    __atomic_fetch_add(&shm->resident, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&resident_shm_pages, 1, __ATOMIC_RELAXED);
    user_memory_backed(1);                      /* a promised page, now RAM */
    return fresh;
}

phys_addr_t shm_page_if_present(const struct shm *shm, size_t index)
{
    KASSERT(index < shm->pages);
    return __atomic_load_n(&shm->frames[index], __ATOMIC_ACQUIRE);
}
