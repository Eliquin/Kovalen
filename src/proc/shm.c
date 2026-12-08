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
    /* The cap's own counter: reserved in shm_create BEFORE the pages are
     * taken, so for a moment it can be a few pages ahead of the RAM really
     * in use - never behind it. */
    return __atomic_load_n(&total_shm_pages, __ATOMIC_RELAXED);
}

static void shm_destroy(struct kobject *object)
{
    struct shm *shm = shm_from_object(object);
    __atomic_fetch_sub(&total_shm_pages, shm->pages, __ATOMIC_RELAXED);
    account_release(shm->owner, ACCOUNT_SHM_PAGES, shm->pages);
    for (size_t i = 0; i < shm->pages; i++)
        pmm_free_page(shm->frames[i]);
    kfree(shm->frames);
    kfree(shm);
}

static const struct kobject_ops shm_ops = {
    .destroy = shm_destroy,
};

struct shm *shm_create(size_t bytes, int *error)
{
    if (bytes == 0 || bytes > SHM_MAX_BYTES) {
        *error = -EINVAL;
        return NULL;
    }
    size_t pages = ALIGN_UP(bytes, PAGE_SIZE) / PAGE_SIZE;

    /* Like private memory, shared memory may never eat into the RAM the
     * kernel keeps for itself, nor into what programs were promised
     * (mm/user_memory.h). (A rough check - another allocation may race
     * with it - but the allocations below fail cleanly anyway.) */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    if (!user_memory_can_take(pages)) {
        *error = -ENOMEM;
        return NULL;
    }
    /* Reserve our share of the global cap up front (atomically: two
     * creators must not both squeeze under it); given back on failure. */
    size_t before = __atomic_fetch_add(&total_shm_pages, pages, __ATOMIC_RELAXED);
    if (before + pages > stats.total_pages / 2) {
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        *error = -ENOMEM;
        return NULL;
    }
    /* And the maker's share of it (K153), the same error. */
    uint32_t owner = cred_current().uid;
    if (!account_charge(owner, ACCOUNT_SHM_PAGES, pages)) {
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        *error = -ENOMEM;
        return NULL;
    }

    struct shm *shm = kzalloc(sizeof *shm);
    phys_addr_t *frames = kcalloc(pages, sizeof *frames);
    if (shm == NULL || frames == NULL) {
        kfree(shm);
        kfree(frames);
        __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
        account_release(owner, ACCOUNT_SHM_PAGES, pages);
        *error = -ENOMEM;
        return NULL;
    }
    for (size_t i = 0; i < pages; i++) {
        frames[i] = pmm_alloc_page_zeroed();
        if (frames[i] == PHYS_NULL) {
            /* Give back what we got so far. */
            while (i-- > 0)
                pmm_free_page(frames[i]);
            kfree(frames);
            kfree(shm);
            __atomic_fetch_sub(&total_shm_pages, pages, __ATOMIC_RELAXED);
            account_release(owner, ACCOUNT_SHM_PAGES, pages);
            *error = -ENOMEM;
            return NULL;
        }
    }
    kobject_init(&shm->object, KOBJECT_SHM, &shm_ops);
    shm->pages = pages;
    shm->frames = frames;
    shm->owner = owner;
    return shm;
}
