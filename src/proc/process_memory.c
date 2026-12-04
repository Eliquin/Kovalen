/*
 * process_memory.c - the memory regions of a user process.
 *
 * Every piece of a process's memory is a REGION: a range of pages with one
 * set of permissions. The list of regions is the kernel's record of what
 * the process owns, kept sorted by address. It is used to:
 *   - find free address ranges for new memory
 *   - check that SYS_MEMORY_UNMAP names a real mapping
 *   - free everything when the process ends
 *
 * All memory is allocated EAGERLY: the physical pages are taken and
 * mapped immediately, not on first use ("demand paging"). Simpler, and a
 * program can never be surprised by running out of memory later, in the
 * middle of an ordinary memory access - it finds out right away, from the
 * system call's return value.
 */
#include "proc/process.h"
#include "proc/shm.h"
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* Is there enough RAM to give `pages` more to a program? */
static bool memory_available(const struct process *p, size_t pages)
{
    if (p->private_pages + pages > PROCESS_MEMORY_LIMIT_PAGES)
        return false;
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages >= USER_MEMORY_RESERVE_PAGES + pages;
}

/* Insert keeping the list sorted by start address. */
static void insert_region(struct process *p, struct vm_region *region)
{
    struct list_node *position = &p->regions;
    list_for_each(node, &p->regions) {
        if (list_entry(node, struct vm_region, node)->start > region->start) {
            position = node;
            break;
        }
    }
    list_insert_before(position, &region->node);
}

/* Do [start, start + pages) and an existing region overlap? */
static bool overlaps_existing(struct process *p, uintptr_t start, size_t pages)
{
    uintptr_t end = start + pages * PAGE_SIZE;
    list_for_each(node, &p->regions) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        uintptr_t r_end = r->start + r->pages * PAGE_SIZE;
        if (start < r_end && r->start < end)
            return true;
    }
    return false;
}

static void free_frame(phys_addr_t frame, void *context)
{
    (void)context;
    pmm_free_page(frame);
}

/* Undo the first `count` pages of a mapping: unmap, and free the physical
 * pages unless they belong to a shared memory object. One TLB invalidation
 * per batch of pages (vmm_unmap_range), not one per page: with several
 * CPUs each invalidation may mean interrupting other CPUs. */
static void unmap_pages(struct process *p, uintptr_t start, size_t count, bool shared)
{
    if (count > 0)
        vmm_unmap_range(p->space, start, count, shared ? NULL : free_frame, NULL);
}

/*
 * The one function that creates mappings. For private memory, fresh zeroed
 * pages are allocated; for shared memory, the object's pages are used.
 * Called with memory_lock held. On failure nothing is left behind.
 */
static int map_region(struct process *p, uintptr_t start, size_t pages, unsigned flags,
                      enum region_kind kind, struct shm *shm)
{
    bool shared = kind == REGION_SHARED;
    KASSERT(mutex_is_held_by_me(&p->memory_lock));
    KASSERT(p->space != NULL);
    if (pages == 0 || !IS_ALIGNED(start, PAGE_SIZE) ||
        start < USER_IMAGE_START || pages > (USER_SPACE_END - start) / PAGE_SIZE)
        return -EINVAL;
    if (overlaps_existing(p, start, pages))
        return -EEXIST;
    if (!shared && !memory_available(p, pages))
        return -ENOMEM;
    if (p->region_count >= PROCESS_MAX_REGIONS ||
        p->mapped_pages + pages > PROCESS_MAPPED_LIMIT_PAGES)
        return -ENOMEM;

    struct vm_region *region = kmalloc(sizeof *region);
    if (region == NULL)
        return -ENOMEM;

    unsigned map_flags = flags | VMM_USER | (shared ? VMM_SHARED : 0);
    for (size_t i = 0; i < pages; i++) {
        phys_addr_t frame = shared ? shm->frames[i] : pmm_alloc_page_zeroed();
        int err = frame == PHYS_NULL ? -ENOMEM
                : vmm_map_page(p->space, start + i * PAGE_SIZE, frame, map_flags);
        if (err < 0) {
            if (!shared && frame != PHYS_NULL)
                pmm_free_page(frame);
            unmap_pages(p, start, i, shared);
            kfree(region);
            return err;
        }
    }

    list_node_init(&region->node);
    region->start = start;
    region->pages = pages;
    region->flags = flags;
    region->kind = kind;
    region->shm = shm;
    if (shared)
        kobject_get(&shm->object);
    else
        p->private_pages += pages;
    p->mapped_pages += pages;
    p->region_count++;
    insert_region(p, region);
    return 0;
}

static void remove_region(struct process *p, struct vm_region *region)
{
    bool shared = region->kind == REGION_SHARED;
    unmap_pages(p, region->start, region->pages, shared);
    list_remove(&region->node);
    if (shared)
        kobject_put(&region->shm->object);
    else
        p->private_pages -= region->pages;
    p->mapped_pages -= region->pages;
    p->region_count--;
    kfree(region);
}

/*
 * First fit: the lowest free range in the map area from the process's
 * random base (ASLR, process.h) up, with an unmapped
 * guard page after the previous region, so running off the end of one
 * mapping faults instead of silently entering the next.
 */
static int find_free_range(struct process *p, size_t pages, uintptr_t *start_out)
{
    uintptr_t base = p->map_base >= USER_MAP_START && p->map_base < USER_MAP_END
                   ? p->map_base : USER_MAP_START;
    uintptr_t candidate = base;
    list_for_each(node, &p->regions) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        uintptr_t r_end = r->start + r->pages * PAGE_SIZE;
        if (r_end + PAGE_SIZE <= base)
            continue;                         /* below where we look */
        if (r->start >= candidate + (pages + 1) * PAGE_SIZE)
            break;                            /* the gap before r is big enough */
        if (r_end + PAGE_SIZE > candidate)
            candidate = r_end + PAGE_SIZE;
    }
    if (candidate + pages * PAGE_SIZE > USER_MAP_END)
        return -ENOMEM;
    *start_out = candidate;
    return 0;
}

int process_map_fixed(struct process *p, uintptr_t start, size_t pages,
                      unsigned vmm_flags, enum region_kind kind)
{
    KASSERT(kind == REGION_IMAGE || kind == REGION_STACK);
    mutex_lock(&p->memory_lock);
    int err = map_region(p, start, pages, vmm_flags, kind, NULL);
    mutex_unlock(&p->memory_lock);
    return err;
}

/* The largest single request, to keep page counts far from overflowing. */
#define MAP_MAX_BYTES (1ull << 30)

int process_map_anonymous(struct process *p, size_t bytes, uintptr_t *address_out)
{
    if (bytes == 0 || bytes > MAP_MAX_BYTES)
        return -EINVAL;
    size_t pages = ALIGN_UP(bytes, PAGE_SIZE) / PAGE_SIZE;

    mutex_lock(&p->memory_lock);
    uintptr_t start;
    int err = p->space ? find_free_range(p, pages, &start) : -EINVAL;
    if (err == 0)
        err = map_region(p, start, pages, VMM_WRITE, REGION_ANONYMOUS, NULL);
    mutex_unlock(&p->memory_lock);
    if (err == 0)
        *address_out = start;
    return err;
}

int process_map_shared(struct process *p, struct shm *shm, bool writable,
                       uintptr_t *address_out)
{
    mutex_lock(&p->memory_lock);
    uintptr_t start;
    int err = p->space ? find_free_range(p, shm->pages, &start) : -EINVAL;
    if (err == 0)
        err = map_region(p, start, shm->pages, writable ? VMM_WRITE : 0,
                         REGION_SHARED, shm);
    mutex_unlock(&p->memory_lock);
    if (err == 0)
        *address_out = start;
    return err;
}

int process_unmap(struct process *p, uintptr_t address)
{
    mutex_lock(&p->memory_lock);
    int err = -EINVAL;
    list_for_each(node, &p->regions) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        if (r->start != address)
            continue;
        /* The program's own image and stack can't be unmapped. */
        if (r->kind == REGION_ANONYMOUS || r->kind == REGION_SHARED) {
            remove_region(p, r);
            err = 0;
        }
        break;
    }
    mutex_unlock(&p->memory_lock);
    return err;
}

int process_write_memory(struct process *p, uintptr_t address, const void *data,
                         size_t size)
{
    const uint8_t *source = data;
    while (size > 0) {
        size_t in_page = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        size_t chunk = size < in_page ? size : in_page;
        phys_addr_t frame;
        if (!vmm_query(p->space, address, &frame, NULL))
            return -EFAULT;
        /* Write through the direct map: it works even when this process's
         * page tables aren't the active ones, and even for pages the
         * program itself may only read or execute. */
        memcpy(phys_to_virt(frame), source, chunk);
        address += chunk;
        source += chunk;
        size -= chunk;
    }
    return 0;
}

void process_free_all_memory(struct process *p)
{
    mutex_lock(&p->memory_lock);
    /* Shared mappings first: they hold references to their objects. The
     * private pages are freed in one sweep by vmm_space_destroy(), which
     * is faster than unmapping region by region. */
    list_for_each_safe(node, &p->regions) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        list_remove(&r->node);
        if (r->kind == REGION_SHARED)
            kobject_put(&r->shm->object);
        kfree(r);
    }
    p->private_pages = 0;
    p->mapped_pages = 0;
    p->region_count = 0;
    mutex_unlock(&p->memory_lock);
}
