/*
 * process_memory.c - the memory regions of a user process, and memory on
 * demand.
 *
 * Every piece of a process's memory is a REGION: a range of pages with one
 * protection and one source for its contents. The list of regions is the
 * kernel's record of what the process owns, kept sorted by address, and
 * indexed by address in a tree (proc/region_tree.h, K373): a lookup, an
 * overlap check and the search for a free range cost O(log n), and a
 * range operation walks the list only from the first region it touches.
 * The two always hold the same regions: they change together, in
 * link_region / unlink_region and on a split or merge. They are used to:
 *   - find free address ranges for new memory
 *   - decide what a page fault means (and whether the access is allowed)
 *   - unmap, protect, sync and advise ranges (SYS_MEMORY, abi/memory.h)
 *   - free everything when the process ends
 *
 * MEMORY ON DEMAND
 * Mapping only creates the region. No RAM is taken and no page table is
 * touched until the program touches a page; then the CPU raises a page
 * fault, mm/fault.c checks it is safe to handle and calls
 * process_handle_fault, and the page gets what its region says:
 *
 *   REGION_ANONYMOUS, REGION_STACK, REGION_IMAGE   a fresh zeroed page
 *                                     (the image's file bytes are copied
 *                                     in at load time, process_write_memory)
 *   REGION_SHARED                     the shared memory object's page
 *   REGION_FILE                       the file's page in its page cache
 *                                     (mm/page_cache.c), or for a write to a
 *                                     private mapping, a private copy
 *
 * The RAM a region may need later is promised when it is mapped
 * (mm/user_memory.h): a request the machine could not honour is refused
 * then, with -ENOMEM, instead of failing at the first touch.
 *
 * RESERVED, NOT YET USABLE (K640, TK10)
 * A private anonymous mapping made with no access at all (MEMORY_NONE:
 * neither read nor write) can't be touched, so it can never need RAM: it
 * is not promised when it is made, only its address space is set aside
 * (reserved_pages, under the 8x mapped limit). When the program makes
 * pages of it usable (SYS_MEMORY_PROTECT with read or write), exactly
 * those pages are promised then, whole, before the protection changes -
 * or the call fails with -ENOMEM and nothing changes; this is still no
 * overcommit (every usable page is promised before it can be touched).
 * Made inaccessible again, the pages keep their promise (their contents
 * stay); unmapping or mapping over them gives it back. This is how a
 * garbage-collected runtime reserves its heap's address range up front
 * and commits it piece by piece (.NET's GC; docs/CSHARP.md section 4),
 * as Linux's strict accounting (overcommit_memory=2) treats such
 * mappings too.
 *
 * PROMISED ON TOUCH (MEMORY_ON_TOUCH, K586)
 * The one exception, asked for by the program: a private anonymous
 * mapping whose pages are promised one by one in populate(), as they get
 * RAM, and whose promises go back with the RAM in release_pages() (and in
 * one sum, touch_committed_pages, when the process ends). It is for
 * thread stacks: musl gives every thread 128 KiB and Rust's std 2 MiB,
 * of which a thread touches a few pages, and promising all of it held
 * Rust programs to about 80 threads on a 256 MiB machine. The limits
 * hold page by page (the program's and its resource group's, in
 * user_memory_commit); a page that cannot be promised fails its fault
 * with -EDQUOT, and mm/fault.c ends only the program that touched it.
 * Two threads touching one page at once (faults run side by side, K831)
 * both promise it under touch_lock; the one whose map finds it present
 * already gives its promise and frame back (populate).
 *
 * FAULTS SIDE BY SIDE (K831)
 * memory_lock is a reader-writer lock (sync/rwsem.h): every fault READS
 * it, so the threads of one program fault at the same time; whatever
 * changes the regions - map, unmap, protect, the end of the process -
 * WRITES it. What a fault changes is safe side by side: the page tables
 * under their own spinlock (a second map of one page is -EEXIST, and the
 * loser gives its frame back), the counts by atomics or touch_lock, a
 * file's pages under their cache's lock, a shared object's pages by a
 * compare-and-swap (shm.c). A fault that needs a file page read from
 * disk lets go of memory_lock for the read (process_handle_fault), so an
 * unmap or a map in another thread need not wait for the disk.
 *
 * SPLITTING
 * SYS_MEMORY works on any page range, so a region may have to be cut in
 * two (or three) first: unmapping the middle of a mapping leaves two
 * regions, protecting the middle leaves three. Pieces of one mapping keep
 * its `mapping_id`, so SYS_MEMORY_UNMAP of the mapping's start address
 * still removes all of it. Neighbours that end up alike again are merged.
 *
 * COUNTS
 * private_pages and mapped_pages count pages with RAM right now
 * (resident); committed_pages what was promised; reserved_pages the
 * address space set aside. All are changed with atomics, because the page
 * cache evicts pages from mappings of any process under its own lock.
 */
#include "proc/process.h"
#include "security/security.h"
#include "proc/shm.h"
#include "abi/memory.h"
#include "fs/vfs.h"
#include "sched/rgroup.h"
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "mm/user_memory.h"
#include "mm/page_cache.h"
#include "mm/compressed.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* ------------------------------------------------------------ helpers -- */

static uintptr_t region_end(const struct vm_region *r)
{
    return r->start + r->pages * PAGE_SIZE;
}

/* The VMM_ flags of a page mapped with protection `prot`. Without
 * MEMORY_READ there is no VMM_USER: no program access at all. */
static unsigned vmm_flags_of(uint32_t prot)
{
    if (!(prot & MEMORY_PROT_ALL))
        return 0;
    return VMM_USER | ((prot & MEMORY_WRITE) ? VMM_WRITE : 0) |
           ((prot & MEMORY_EXEC) ? VMM_EXEC : 0);
}

/* MEMORY_WRITE and MEMORY_EXEC imply MEMORY_READ on x86. */
static uint32_t normalize_prot(uint32_t prot)
{
    return (prot & (MEMORY_WRITE | MEMORY_EXEC)) ? (prot | MEMORY_READ) : prot;
}

static uint32_t prot_of_vmm(unsigned vmm_flags)
{
    return MEMORY_READ | ((vmm_flags & VMM_WRITE) ? MEMORY_WRITE : 0) |
           ((vmm_flags & VMM_EXEC) ? MEMORY_EXEC : 0);
}

static void add_size(size_t *counter, int64_t delta)
{
    if (delta >= 0)
        __atomic_add_fetch(counter, (size_t)delta, __ATOMIC_RELAXED);
    else
        __atomic_sub_fetch(counter, (size_t)-delta, __ATOMIC_RELAXED);
}

void process_memory_account(struct process *p, int64_t private_delta, int64_t mapped_delta)
{
    if (private_delta != 0)
        add_size(&p->private_pages, private_delta);
    if (mapped_delta != 0)
        add_size(&p->mapped_pages, mapped_delta);
}

/* Regions SYS_MEMORY may unmap, protect and advise: not the program's own
 * image (copied or mapped from its file) and main stack. */
static bool changeable(const struct vm_region *r)
{
    return r->kind != REGION_IMAGE && r->kind != REGION_STACK && !r->image;
}

/* The first region ending above `address` (holding it, or the first one
 * after it), as a position in the list: the list head if there is none.
 * A walk over [address, ...) starts here instead of at the lowest
 * region: those before it all end at or below `address`. */
static struct list_node *first_from(struct process *p, uintptr_t address)
{
    struct vm_region *r = region_tree_first_ending_after(&p->region_tree, address);
    return r != NULL ? &r->node : &p->regions;
}

/* Walk the regions from the first one ending above `from`, in address
 * order (`node` may be destroyed in the body: the next is read first). */
#define for_regions_from(p, from, r)                                         \
    for (struct list_node *node_ = first_from((p), (from)), *next_ = node_->next; \
         node_ != &(p)->regions &&                                           \
         ((r) = list_entry(node_, struct vm_region, node), true);            \
         node_ = next_, next_ = node_->next)

/* Put a new region on the list (sorted by start) and in the tree. */
static void link_region(struct process *p, struct vm_region *region)
{
    /* No overlap, so the first region ending above our start begins
     * above it too: we go just before it. */
    list_insert_before(first_from(p, region->start), &region->node);
    region_tree_insert(&p->region_tree, region);
}

static void unlink_region(struct process *p, struct vm_region *region)
{
    region_tree_remove(&p->region_tree, region);
    list_remove(&region->node);
}

/* The region holding `address`, or NULL. */
static struct vm_region *find_region(struct process *p, uintptr_t address)
{
    return region_tree_find(&p->region_tree, address);
}

/* Do [start, start + pages) and an existing region overlap? */
static bool overlaps_existing(struct process *p, uintptr_t start, size_t pages)
{
    struct vm_region *r = region_tree_first_ending_after(&p->region_tree, start);
    return r != NULL && r->start < start + pages * PAGE_SIZE;
}

/* Does [start, end) touch the image or the stack? */
static bool touches_fixed_regions(struct process *p, uintptr_t start, uintptr_t end)
{
    struct vm_region *r;
    for_regions_from(p, start, r) {
        if (r->start >= end)
            break;
        if (!changeable(r))
            return true;
    }
    return false;
}

/* Is [start, end) completely covered by regions? */
static bool fully_mapped(struct process *p, uintptr_t start, uintptr_t end)
{
    uintptr_t covered = start;
    struct vm_region *r;
    for_regions_from(p, start, r) {
        if (region_end(r) <= covered)
            continue;
        if (r->start > covered)
            return false;
        covered = region_end(r);
        if (covered >= end)
            return true;
    }
    return covered >= end;
}

/* A user range from SYS_MEMORY: page-aligned start, length rounded up to
 * pages, inside user space. 0 or -EINVAL. */
static int user_pages(uintptr_t address, size_t length, uintptr_t *end_out, size_t *pages_out)
{
    if (length == 0 || !IS_ALIGNED(address, PAGE_SIZE) || address >= USER_SPACE_END ||
        length > USER_SPACE_END - address)
        return -EINVAL;
    size_t pages = ALIGN_UP(length, PAGE_SIZE) / PAGE_SIZE;
    if (pages > (USER_SPACE_END - address) / PAGE_SIZE)
        return -EINVAL;
    *pages_out = pages;
    *end_out = address + pages * PAGE_SIZE;
    return 0;
}

/* ---------------------------------------------- giving and taking RAM -- */

static void free_frame(phys_addr_t frame, void *context)
{
    size_t *count = context;
    pmm_free_page(frame);
    (*count)++;
}

static void count_frame(phys_addr_t frame, void *context)
{
    (void)frame;
    size_t *count = context;
    (*count)++;
}

/* Take away the RAM of r's pages in [va, va + pages): unmap them; free
 * private frames; shared ones stay with their object or cache. Caller
 * holds memory_lock. */
static void release_pages(struct process *p, struct vm_region *r, uintptr_t va, size_t pages)
{
    if (pages == 0)
        return;
    size_t count = 0;
    switch (r->kind) {
    case REGION_FILE:
        page_cache_unmap_range(r->cache, r, va, pages);  /* (logs a failed write) */
        return;
    case REGION_SHARED:
        vmm_unmap_range(r->space, va, pages, count_frame, &count);
        process_memory_account(p, 0, -(int64_t)count);
        return;
    case REGION_ANONYMOUS:
    case REGION_STACK:
    case REGION_IMAGE: {
        size_t compressed = 0;          /* K851: their handles go back too */
        vmm_unmap_range_counted(r->space, va, pages, free_frame, &count, &compressed);
        process_memory_account(p, -(int64_t)count, -(int64_t)count);
        user_memory_backed(-(int64_t)count);
        if (compressed > 0) {
            size_t was = __atomic_fetch_sub(&p->compressed_pages, compressed, __ATOMIC_RELAXED);
            KASSERT(was >= compressed);
        }
        if (r->on_touch && count + compressed > 0) {
            /* Exactly the pages that had RAM or were compressed were
             * promised. */
            KASSERT(p->touch_committed_pages >= count + compressed);
            p->touch_committed_pages -= count + compressed;
            user_memory_uncommit(p->rgroup, &p->committed_pages, count + compressed);
        }
        return;
    }
    }
}

/* ------------------------------------------- compressed memory (K851) -- */

/* Pages looked at per process_compress_cold call at most, and parked per
 * step: bounds how long memory_lock is held for reading (a mapping change
 * waits behind it) and the stack. */
#define COMPRESS_LOOK_MAX  8192
#define COMPRESS_STEP      32

/* Private memory the compressor may take: the program's heap, its
 * stacks and its other anonymous memory that is promised (not a K640
 * reservation, which has no pages). Never shared memory, file pages or
 * the image. */
static bool compressible(const struct vm_region *r)
{
    return (r->kind == REGION_ANONYMOUS || r->kind == REGION_STACK) &&
           (r->charged || r->on_touch) && r->prot != MEMORY_NONE;
}

/* Tests only: bring each page back the moment it is compressed, as a
 * thread of the program racing the compressor would (review K851-1). */
static bool bring_back_at_once_for_tests;
static int bring_back(struct process *p, struct vm_region *r, uintptr_t va);

void process_compress_race_for_tests(bool on)
{
    __atomic_store_n(&bring_back_at_once_for_tests, on, __ATOMIC_RELEASE);
}

/* Compress what vmm_park_scan parked: each page whose copy is stored
 * gives its frame back; the others are mapped again. *stop is set when
 * the pool is full (or has no page): the rest are mapped again too. */
static size_t compress_parked(struct process *p, struct vm_region *r,
                              const struct vmm_parked_page *list, size_t count, bool *stop)
{
    size_t freed = 0;
    unsigned flags = vmm_flags_of(r->prot);
    for (size_t i = 0; i < count; i++) {
        uint64_t handle = 0;
        int err = *stop ? -ENOSPC : compressed_store(phys_to_virt(list[i].frame), &handle);
        if (err == 0) {
            /* Counted as compressed BEFORE the entry says so: a thread of
             * p may bring it back the moment finish returns (both hold
             * memory_lock for reading), and its -1 must never find the
             * +1 missing (review K851-1: the count wrapped). */
            add_size(&p->compressed_pages, 1);
            process_memory_account(p, -1, -1);
            user_memory_backed(-1);
            if (vmm_park_finish(r->space, list[i].va, list[i].frame, handle) == 0) {
                if (__atomic_load_n(&bring_back_at_once_for_tests, __ATOMIC_ACQUIRE))
                    (void)bring_back(p, r, list[i].va);
                pmm_free_page(list[i].frame);
                freed++;
            } else {
                /* A fault took the frame back: undo. */
                add_size(&p->compressed_pages, -1);
                process_memory_account(p, 1, 1);
                user_memory_backed(1);
                compressed_free(handle);
            }
            continue;
        }
        if (err == -ENOSPC || err == -ENOMEM)
            *stop = true;
        /* Not stored: map it again (a fault may have done so already). A
         * page that didn't compress is not tried again until it is used. */
        (void)vmm_park_restore(r->space, list[i].va, list[i].frame, flags, err == -E2BIG);
    }
    return freed;
}

size_t process_compress_cold_locked(struct process *p, size_t want, bool hard)
{
    /* securityk and the account service hold the secrets: never
     * compressed, so their pages' compressibility can't be measured
     * (review K851-3). */
    if (want == 0 || security_process_protected(p) || !rwsem_try_read_lock(&p->memory_lock))
        return 0;
    size_t freed = 0, looked = 0;
    uint64_t pool_before = compressed_pool_pages();
    if (p->space == NULL)
        goto out;
    uint64_t now = timer_uptime_ms() + 1;
    /* Cold: not used since the last whole walk cleared the bits, and that
     * long enough ago that "not used" means something (review K845-1). */
    bool park = hard || (p->compress_pass_ms != 0 && now - p->compress_pass_ms >= PROCESS_COLD_MS);
    bool stop = false;
    uintptr_t cursor = p->compress_cursor;
    struct vm_region *r;
    bool wrapped = true;
    for_regions_from(p, cursor, r) {
        if (!compressible(r))
            continue;
        uintptr_t va = r->start > cursor ? r->start : cursor;
        uintptr_t end = r->start + r->pages * PAGE_SIZE;
        while (va < end) {
            if (freed >= want || stop || looked >= COMPRESS_LOOK_MAX) {
                wrapped = false;
                break;
            }
            size_t pages = (end - va) / PAGE_SIZE;
            if (pages > 512)
                pages = 512;
            struct vmm_parked_page list[COMPRESS_STEP];
            struct vmm_unmap_batch batch = { 0 };
            uintptr_t next = va;
            int64_t parked = vmm_park_scan(r->space, va, pages, park, &batch, list,
                                           COMPRESS_STEP, &next);
            /* Every CPU forgets the old entries before a parked frame is
             * read: a stale translation could still write it. */
            vmm_unmap_batch_flush(&batch);
            if (parked > 0)
                freed += compress_parked(p, r, list, (size_t)parked, &stop);
            looked += (next - va) / PAGE_SIZE;
            KASSERT(next > va);
            va = next;
        }
        cursor = va;
        if (!wrapped)
            break;
    }
    if (wrapped) {
        /* A whole walk ended: every page's bit was cleared or looked at. */
        p->compress_cursor = 0;
        p->compress_pass_ms = now;
    } else {
        p->compress_cursor = cursor;
    }
out:
    rwsem_read_unlock(&p->memory_lock);
    /* RAM given back: the frames freed less the pool pages taken for
     * them (review K851-2; bring-backs meanwhile only make this lower). */
    uint64_t pool_after = compressed_pool_pages();
    size_t grown = pool_after > pool_before ? (size_t)(pool_after - pool_before) : 0;
    return freed > grown ? freed - grown : 0;
}

/* K640's invariant: an anonymous region promised neither whole nor page by
 * page is a reservation, and has no access - process_protect promises it
 * before it gets any. */
static bool reserved_only_unusable(const struct vm_region *r)
{
    return r->kind != REGION_ANONYMOUS || r->charged || r->on_touch || r->prot == MEMORY_NONE;
}

/* Give the not-present page `va` of r what it should hold, whatever r's
 * protection (process_write_memory fills read-only image pages). Caller
 * holds memory_lock. Not for file regions (page_cache_fault). */
static int populate(struct process *p, struct vm_region *r, uintptr_t va)
{
    unsigned flags = vmm_flags_of(r->prot);
    if (flags == 0)
        flags = VMM_USER;           /* (only process_write_memory gets here) */
    if (r->kind == REGION_SHARED) {
        size_t index = r->offset + (va - r->start) / PAGE_SIZE;
        KASSERT(index < r->shm->pages);
        phys_addr_t frame = shm_page(r->shm, index);       /* taken now if new */
        int err = frame != PHYS_NULL ? vmm_map_page(r->space, va, frame, flags | VMM_SHARED)
                                     : -ENOMEM;
        if (err == -EEXIST)
            return 0;                   /* another thread mapped it first */
        if (err == 0) {
            process_memory_account(p, 0, 1);
            user_memory_count_fault();
        }
        return err;
    }
    /* No RAM without a promise: an anonymous region made with no access
     * (K640) is promised when it becomes usable, so nothing may give it
     * a page before that (only process_write_memory could try). */
    if (r->kind == REGION_ANONYMOUS && !r->charged && !r->on_touch) {
        KASSERT(reserved_only_unusable(r));
        return -EFAULT;
    }
    /* Promised on touch: this page's promise first, as a mapping's would
     * be (the program's limit, its group's, the machine's). */
    if (r->on_touch) {
        uint64_t lock_flags = spin_lock_irqsave(&p->touch_lock);
        int promised = user_memory_commit(p->rgroup, &p->committed_pages,
                                          process_memory_limit_pages(), 1);
        spin_unlock_irqrestore(&p->touch_lock, lock_flags);
        if (promised < 0)
            return -EDQUOT;
    }
    phys_addr_t frame = user_page_alloc();
    int err = frame != PHYS_NULL ? vmm_map_page(r->space, va, frame, flags) : -ENOMEM;
    if (err < 0) {
        if (frame != PHYS_NULL)
            pmm_free_page(frame);
        if (r->on_touch) {
            uint64_t lock_flags = spin_lock_irqsave(&p->touch_lock);
            user_memory_uncommit(p->rgroup, &p->committed_pages, 1);
            spin_unlock_irqrestore(&p->touch_lock, lock_flags);
        }
        /* -EEXIST: another thread's fault mapped it first - done. */
        return err == -EEXIST ? 0 : err;
    }
    if (r->on_touch) {
        uint64_t lock_flags = spin_lock_irqsave(&p->touch_lock);
        p->touch_committed_pages++;
        spin_unlock_irqrestore(&p->touch_lock, lock_flags);
    }
    process_memory_account(p, 1, 1);
    user_memory_backed(1);
    user_memory_count_fault();
    return 0;
}

/* K851: fill a fresh page from a pool handle (vmm_unpark_compressed). */
static int fill_from_pool(uint64_t handle, void *page)
{
    return compressed_load(handle, page);
}

/*
 * The not-present page `va` of r (private memory) may be parked - being
 * compressed, or compressed (K851). Bring it back: 1 (mapped again), 0
 * (not parked: give it a fresh page), -ENOMEM (no RAM for it now: the
 * fault path frees some and asks again), -EIO (its stored copy is
 * damaged: that program alone ends). Caller holds memory_lock.
 */
static int bring_back(struct process *p, struct vm_region *r, uintptr_t va)
{
    unsigned flags = vmm_flags_of(r->prot);
    if (flags == 0)
        flags = VMM_USER;           /* (only process_write_memory gets here) */
    /* Each round sees the entry move on (pending -> compressed, or back
     * to present); a handful of rounds is plenty, and then the access
     * simply runs again. */
    for (int round = 0; round < 8; round++) {
        uint64_t value;
        enum vmm_park_state state = vmm_park_state(r->space, va, &value);
        if (state == VMM_NOT_PARKED)
            return 0;
        if (state == VMM_PARKED_PENDING) {
            /* The compressor hasn't finished: take the frame back - it
             * still holds the page, and it is still counted as RAM. */
            if (vmm_park_restore(r->space, va, value, flags, false) == 0)
                return 1;
            continue;
        }
        phys_addr_t fresh = user_page_alloc();
        if (fresh == PHYS_NULL)
            return -ENOMEM;
        int err = vmm_unpark_compressed(r->space, va, value, fresh, flags, fill_from_pool);
        if (err == 0) {
            compressed_free(value);
            /* It was counted before its entry said "compressed"
             * (compress_parked): never below 0. */
            size_t was = __atomic_fetch_sub(&p->compressed_pages, 1, __ATOMIC_RELAXED);
            KASSERT(was > 0);
            process_memory_account(p, 1, 1);
            user_memory_backed(1);
            user_memory_count_fault();
            return 1;
        }
        pmm_free_page(fresh);
        if (err == -EIO) {
            /* The program ends, whoever touched the page - itself, or a
             * system call's copy (review K851-4); said once. */
            if (process_kill_because(p, EXIT_CRASHED(14)) == 0)
                klog(KLOG_FAIL, "memory: process %ld (%s): a compressed page at %lx is "
                     "damaged; the program is ended", (long)p->pid, p->name,
                     (unsigned long)va);
            return -EIO;
        }
        /* -ENOENT: it changed meanwhile - look again. */
    }
    return -EAGAIN;     /* still moving: the caller tries again */
}

/* A fault at page `va` of r, the access already allowed by r->prot. */
static int resolve(struct process *p, struct vm_region *r, uintptr_t va, bool write, bool exec)
{
    if (r->kind == REGION_FILE)
        return page_cache_fault(r->cache, r, va, write);
    phys_addr_t present;
    unsigned flags;
    if (vmm_query(r->space, va, &present, &flags)) {
        /* Already there: allowed now (the TLB was out of date, or another
         * thread was first)? Then the access just runs again. */
        bool allowed = (flags & VMM_USER) && (!write || (flags & VMM_WRITE)) &&
                       (!exec || (flags & VMM_EXEC));
        return allowed ? 0 : -EFAULT;
    }
    if (r->kind != REGION_SHARED) {
        int back = bring_back(p, r, va);
        if (back == -EAGAIN)
            return 0;       /* the access runs again */
        if (back != 0)
            return back < 0 ? back : 0;
    }
    return populate(p, r, va);
}

/* How many times a fault lets go of memory_lock to read a file page and
 * looks again; after that it reads under the lock (the page could be
 * dropped again each time memory is short: this bounds the loop). */
#define FAULT_READ_ROUNDS 2

/* Test hook: called with memory_lock let go, before a file page is read
 * (K831's test holds the read there while another thread unmaps). */
static void (*unlocked_read_hook)(struct process *p);

void process_memory_set_unlocked_read_hook_for_tests(void (*hook)(struct process *p))
{
    __atomic_store_n(&unlocked_read_hook, hook, __ATOMIC_RELEASE);
}

int process_handle_fault(struct process *p, uintptr_t address, bool write, bool exec)
{
    /* Our own code touching program memory while it holds this lock
     * would wait for itself forever: refuse (the copy fails cleanly). */
    if (rwsem_held_by_me(&p->memory_lock))
        return -EFAULT;
    uintptr_t va = ALIGN_DOWN(address, PAGE_SIZE);
    for (int round = 0;; round++) {
        rwsem_read_lock(&p->memory_lock);       /* FAULTS SIDE BY SIDE */
        int err = -EFAULT;
        struct vm_region *r = p->space != NULL ? find_region(p, address) : NULL;
        if (r != NULL) {
            uint32_t need = write ? MEMORY_WRITE : exec ? MEMORY_EXEC : MEMORY_READ;
            if (!(r->prot & need)) {
                err = -EACCES;
            } else if (r->kind == REGION_FILE && round < FAULT_READ_ROUNDS &&
                       !vmm_query(r->space, va, NULL, NULL) &&
                       !page_cache_has(r->cache, r->offset + (va - r->start) / PAGE_SIZE)) {
                /* The page must come from the disk: read it into the cache
                 * with memory_lock let go - the cache held, so it can't
                 * go - then look again from the start (the region may
                 * have changed or gone meanwhile). */
                struct page_cache *pc = r->cache;
                uint64_t index = r->offset + (va - r->start) / PAGE_SIZE;
                page_cache_hold(pc);
                rwsem_read_unlock(&p->memory_lock);
                void (*hook)(struct process *) =
                    __atomic_load_n(&unlocked_read_hook, __ATOMIC_ACQUIRE);
                if (hook != NULL)
                    hook(p);
                int filled = page_cache_fill(pc, index);
                page_cache_put(pc);
                /* A failed read (-EIO, -ENOMEM; -EFAULT past the end) is
                 * the fault's answer: the page is not read again. */
                if (filled < 0)
                    return filled;
                continue;
            } else {
                err = resolve(p, r, va, write, exec);
            }
        }
        rwsem_read_unlock(&p->memory_lock);
        return err;
    }
}

/* K1243: does a region cover `address` whose protection refuses this
 * access (SIGNAL_FAULT_PROTECTION: SEGV_ACCERR), as process_handle_fault's
 * -EACCES decides? False with no region there (SEGV_MAPERR). */
bool process_fault_refused_by_protection(struct process *p, uintptr_t address, bool write,
                                         bool exec)
{
    if (rwsem_held_by_me(&p->memory_lock))
        return false;
    rwsem_read_lock(&p->memory_lock);
    struct vm_region *r = p->space != NULL ? find_region(p, address) : NULL;
    uint32_t need = write ? MEMORY_WRITE : exec ? MEMORY_EXEC : MEMORY_READ;
    bool refused = r != NULL && !(r->prot & need);
    rwsem_read_unlock(&p->memory_lock);
    return refused;
}

/* ---------------------------------------------------- making regions -- */

struct region_spec {
    uintptr_t          start;
    size_t             pages;
    uint32_t           prot;
    uint32_t           max_prot;
    enum region_kind   kind;
    bool               shared;
    bool               charged;
    bool               on_touch;   /* MEMORY_ON_TOUCH (not charged)  */
    uint64_t           offset;
    struct shm        *shm;        /* a reference is taken */
    struct page_cache *cache;      /* the caller's reference moves here */
};

/* proc/process.h: half the RAM, between 256 MiB and 8 GiB. Worked out
 * once (the RAM doesn't change). */
size_t process_memory_limit_pages(void)
{
    static size_t limit;
    size_t l = __atomic_load_n(&limit, __ATOMIC_RELAXED);
    if (l == 0) {
        uint64_t half = pmm_total_pages() / 2;
        l = half < PROCESS_MEMORY_LIMIT_PAGES ? PROCESS_MEMORY_LIMIT_PAGES
          : half > PROCESS_MEMORY_LIMIT_MAX_PAGES ? PROCESS_MEMORY_LIMIT_MAX_PAGES
          : (size_t)half;
        __atomic_store_n(&limit, l, __ATOMIC_RELAXED);
    }
    return l;
}

/*
 * Promise `pages` more to p (K851). When the machine's promise room is
 * what refuses, and promises aren't strict, compress cold program pages
 * - half of what that saves becomes room - and ask again, step by step,
 * until it fits, nothing more compresses, or COMMIT_COMPRESS_MAX pages
 * were compressed for it. The program's own limit and its group's are not helped by
 * compressing, so those refusals stand. Caller holds p->memory_lock for
 * writing; the compressor only TRIES other programs' locks and never
 * takes p's, so this cannot deadlock. 0 or -ENOMEM.
 */
#define COMMIT_COMPRESS_MAX 16384u      /* pages compressed per refusal, at most */
static int commit_or_compress(struct process *p, size_t pages)
{
    size_t limit = process_memory_limit_pages();
    int err = user_memory_commit(p->rgroup, &p->committed_pages, limit, pages);
    if (err == 0 || compressed_strict() || pages > limit || p->committed_pages > limit - pages)
        return err;
    size_t done = 0;
    bool hard = false;
    while (done < COMMIT_COMPRESS_MAX) {
        size_t want = pages > (COMMIT_COMPRESS_MAX - done) / 2 ? COMMIT_COMPRESS_MAX - done
                                                                : pages * 2;
        size_t compressed = process_compress_memory(want, hard);
        if (compressed == 0) {
            /* A first look only clears the accessed bits (the soak found
             * a promise refused for that): before refusing, take what
             * wasn't used since - once. */
            if (hard)
                break;
            hard = true;
            continue;
        }
        done += compressed;
        err = user_memory_commit(p->rgroup, &p->committed_pages, limit, pages);
        if (err == 0)
            break;
    }
    return err;
}

int process_commit_for_tests(struct process *p, size_t pages)
{
    rwsem_write_lock(&p->memory_lock);
    int err = commit_or_compress(p, pages);
    if (err == 0)
        user_memory_uncommit(p->rgroup, &p->committed_pages, pages);
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

/*
 * Create a region (no RAM, no page tables: those come at first touch).
 * Caller holds memory_lock. 0, or -EINVAL / -EEXIST / -ENOMEM with
 * nothing changed (the cache reference stays the caller's on failure).
 */
static int add_region(struct process *p, const struct region_spec *spec, uint64_t mapping_id,
                      struct vm_region **out)
{
    KASSERT(rwsem_write_held_by_me(&p->memory_lock));
    KASSERT(p->space != NULL);
    KASSERT(!spec->on_touch || (spec->kind == REGION_ANONYMOUS && !spec->charged));
    uintptr_t start = spec->start;
    size_t pages = spec->pages;
    if (pages == 0 || !IS_ALIGNED(start, PAGE_SIZE) ||
        start < USER_IMAGE_START || start >= USER_SPACE_END ||
        pages > (USER_SPACE_END - start) / PAGE_SIZE)
        return -EINVAL;
    if (overlaps_existing(p, start, pages))
        return -EEXIST;
    if (p->region_count >= PROCESS_MAX_REGIONS ||
        p->reserved_pages + pages > PROCESS_MAPPED_LIMIT_PAGES)
        return -ENOMEM;
    struct vm_region *region = kzalloc(sizeof *region);
    if (region == NULL)
        return -ENOMEM;
    if (spec->charged && commit_or_compress(p, pages) < 0) {
        kfree(region);
        return -ENOMEM;
    }
    list_node_init(&region->node);
    list_node_init(&region->cache_node);
    region->start = start;
    region->pages = pages;
    region->prot = spec->prot;
    region->max_prot = spec->max_prot;
    region->kind = spec->kind;
    region->shared = spec->shared;
    region->charged = spec->charged;
    region->on_touch = spec->on_touch;
    region->mapping_id = mapping_id != 0 ? mapping_id : ++p->next_mapping_id;
    region->mapping_start = start;
    region->mapping_end = start + pages * PAGE_SIZE;
    region->offset = spec->offset;
    region->shm = spec->shm;
    region->cache = spec->cache;
    region->owner = p;
    region->space = p->space;
    if (region->shm != NULL)
        kobject_get(&region->shm->object);
    /* Before the region can be found: from here a futex key looks at the
     * regions (process_futex_key, K865). A split copies a region that
     * was added here, so this is the only place a shared one appears. */
    if (region->kind == REGION_SHARED || (region->kind == REGION_FILE && region->shared))
        __atomic_store_n(&p->had_shared_memory, true, __ATOMIC_RELEASE);
    p->reserved_pages += pages;
    p->region_count++;
    link_region(p, region);
    if (out != NULL)
        *out = region;
    return 0;
}

/* Remove a whole region: its RAM, its promise, its references. */
static void destroy_region(struct process *p, struct vm_region *r)
{
    release_pages(p, r, r->start, r->pages);
    if (r->charged)
        user_memory_uncommit(p->rgroup, &p->committed_pages, r->pages);
    if (r->kind == REGION_FILE) {
        page_cache_detach(r->cache, r);
        page_cache_put(r->cache);
    }
    if (r->kind == REGION_SHARED)
        kobject_put(&r->shm->object);
    unlink_region(p, r);
    p->reserved_pages -= r->pages;
    p->region_count--;
    kfree(r);
}

/* ------------------------------------------------- page tables (MM-3) -- */

/*
 * A page table for this process: promised as its memory is (its group's
 * limit and the machine's total, mm/user_memory.h), backed at once (its
 * frame is taken right after), never from the kernel's reserve, and at
 * most the process's memory limit in all. This runs with the space's lock
 * held and interrupts off, so nothing can be reclaimed here. The two
 * refusals differ (review of MM-3): the process's own limit or its
 * group's is -EDQUOT - ending another program would not help, so the
 * fault ends only this one, as for a refused promise on touch; the
 * machine short of RAM or of promise room is -ENOMEM, and the fault's
 * out-of-memory handling takes over, as for a page of memory.
 */
static int charge_table(struct vmm_table_account *account)
{
    struct process *p = (struct process *)((char *)account -
                                          offsetof(struct process, table_account));
    if (pmm_free_pages_now() <= USER_MEMORY_RESERVE_PAGES)
        return -ENOMEM;
    size_t limit = process_memory_limit_pages();
    if (__atomic_add_fetch(&p->table_pages, 1, __ATOMIC_RELAXED) > limit) {
        __atomic_sub_fetch(&p->table_pages, 1, __ATOMIC_RELAXED);
        return -EDQUOT;
    }
    if (p->rgroup != NULL && rgroup_commit(p->rgroup, 1) < 0) {
        __atomic_sub_fetch(&p->table_pages, 1, __ATOMIC_RELAXED);
        return -EDQUOT;
    }
    size_t one = 0;                     /* the process's count is ours, above */
    if (user_memory_commit(NULL, &one, limit, 1) < 0) {
        if (p->rgroup != NULL)
            rgroup_uncommit(p->rgroup, 1);
        __atomic_sub_fetch(&p->table_pages, 1, __ATOMIC_RELAXED);
        return -ENOMEM;
    }
    /* Promised and held: not an unbacked promise (a page of memory is
     * marked backed the same way when its frame is taken). If the frame
     * can't be had, uncharge undoes this too. */
    user_memory_backed(1);
    return 0;
}

static void uncharge_table(struct vmm_table_account *account, size_t tables)
{
    struct process *p = (struct process *)((char *)account -
                                          offsetof(struct process, table_account));
    size_t before = __atomic_fetch_sub(&p->table_pages, tables, __ATOMIC_RELAXED);
    KASSERT(before >= tables);
    user_memory_backed(-(int64_t)tables);
    size_t count = tables;
    user_memory_uncommit(p->rgroup, &count, tables);
}

void process_memory_charge_tables(struct process *p)
{
    p->table_account.charge = charge_table;
    p->table_account.uncharge = uncharge_table;
    vmm_space_set_account(p->space, &p->table_account);
}

/* Tests only (audit MM-2): run while a file region is being cut, with
 * the process's memory lock held and the cache's not, where another CPU's
 * truncation or reclaim could walk the cache's mappings. */
static void (*split_hook_for_tests)(struct page_cache *pc);

void process_memory_set_split_hook_for_tests(void (*hook)(struct page_cache *pc))
{
    split_hook_for_tests = hook;
}

/*
 * Cut r in two at `at` (strictly inside it), using the preallocated
 * `piece` for the upper part, which is returned. Promises, references and
 * the cache's list of mappings follow the pieces.
 */
static struct vm_region *split_region(struct process *p, struct vm_region *r, uintptr_t at,
                                      struct vm_region *piece)
{
    KASSERT(at > r->start && at < region_end(r) && IS_ALIGNED(at, PAGE_SIZE));
    size_t lower = (at - r->start) / PAGE_SIZE;
    *piece = *r;
    list_node_init(&piece->node);
    list_node_init(&piece->cache_node);
    piece->start = at;
    piece->pages = r->pages - lower;
    piece->offset = r->offset + lower;
    if (piece->kind == REGION_FILE) {
        /* The cache's walkers read r's extent under the cache's lock
         * only: the cut and the new piece reach them together. */
        page_cache_hold(piece->cache);
        if (split_hook_for_tests != NULL)
            split_hook_for_tests(piece->cache);     /* "another CPU runs now" */
        page_cache_split_region(piece->cache, r, lower, piece);
    } else {
        r->pages = lower;
    }
    region_tree_resized(&p->region_tree, r);
    if (piece->shm != NULL)
        kobject_get(&piece->shm->object);
    link_region(p, piece);                              /* just after r */
    p->region_count++;
    return piece;
}

/* Can a and b (a just below b) be one region again? */
static bool mergeable(const struct vm_region *a, const struct vm_region *b)
{
    return region_end(a) == b->start && a->kind == b->kind && a->prot == b->prot &&
           a->max_prot == b->max_prot && a->shared == b->shared &&
           a->charged == b->charged && a->on_touch == b->on_touch &&
           a->mapping_id == b->mapping_id &&
           a->shm == b->shm && a->cache == b->cache && a->offset + a->pages == b->offset &&
           a->image == b->image && changeable(a);
}

/* Merge r with the region after it if they are alike. */
static void merge_with_next(struct process *p, struct vm_region *r)
{
    if (r->node.next == &p->regions)
        return;
    struct vm_region *next = list_entry(r->node.next, struct vm_region, node);
    if (!mergeable(r, next))
        return;
    unlink_region(p, next);
    if (next->kind == REGION_FILE) {
        /* As for a cut: growth and next leaving the list in one step. */
        page_cache_merge_regions(next->cache, r, next);
        page_cache_put(next->cache);
    } else {
        r->pages += next->pages;
    }
    region_tree_resized(&p->region_tree, r);
    if (next->kind == REGION_SHARED)
        kobject_put(&next->shm->object);
    p->region_count--;
    kfree(next);
}

/* Spare region structures, taken before a change that may split, so it
 * can't fail half-way. */
struct spares {
    struct vm_region *item[2];
};

static void spares_drop(struct spares *s)
{
    kfree(s->item[0]);
    kfree(s->item[1]);
}

/* How many regions split_at_edges(start, end) will cut: 0, 1 or 2. */
static int splits_needed(struct process *p, uintptr_t start, uintptr_t end)
{
    int n = 0;
    struct vm_region *r = find_region(p, start);
    if (r != NULL && r->start < start)
        n++;
    r = find_region(p, end - 1);
    if (r != NULL && region_end(r) > end)
        n++;
    return n;
}

/* The spare structures a change of [start, end) needs. Each split adds a
 * region, so the cap must leave room for exactly those - a change that
 * cuts nothing (unmapping whole regions) works at the cap too. */
static int spares_take(struct process *p, struct spares *s, uintptr_t start, uintptr_t end)
{
    int needed = splits_needed(p, start, end);
    s->item[0] = s->item[1] = NULL;
    if (p->region_count + (size_t)needed > PROCESS_MAX_REGIONS)
        return -ENOMEM;
    for (int i = 0; i < needed; i++) {
        s->item[i] = kmalloc(sizeof(struct vm_region));
        if (s->item[i] == NULL) {
            spares_drop(s);
            return -ENOMEM;
        }
    }
    return 0;
}

static struct vm_region *spare(struct spares *s)
{
    for (int i = 0; i < 2; i++) {
        if (s->item[i] != NULL) {
            struct vm_region *r = s->item[i];
            s->item[i] = NULL;
            return r;
        }
    }
    panic("process_memory: more than two splits in one change");
}

/* Make region boundaries fall exactly at `start` and `end`. */
static void split_at_edges(struct process *p, uintptr_t start, uintptr_t end, struct spares *s)
{
    /* (Not for_regions_from: the upper piece of a split must be the next
     * region looked at, so the next one is read after the body.) */
    for (struct list_node *node = first_from(p, start); node != &p->regions;
         node = node->next) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        if (r->start >= end)
            break;
        if (r->start < start && start < region_end(r)) {
            split_region(p, r, start, spare(s));
            continue;                   /* the upper piece comes next */
        }
        if (r->start < end && end < region_end(r)) {
            split_region(p, r, end, spare(s));
            break;
        }
    }
}

/* Remove every region part in [start, end) (all changeable: checked).
 * Caller holds memory_lock. */
static int remove_range(struct process *p, uintptr_t start, uintptr_t end)
{
    struct spares s;
    int err = spares_take(p, &s, start, end);
    if (err < 0)
        return err;
    split_at_edges(p, start, end, &s);
    struct vm_region *r;
    for_regions_from(p, start, r) {
        if (r->start >= end)
            break;
        if (r->start >= start)
            destroy_region(p, r);
    }
    spares_drop(&s);
    return 0;
}

/*
 * First fit: the lowest free range in the map area from the process's
 * random base (ASLR, process.h) up, with an unmapped guard page after the
 * previous region and before the next, so running off the end of one
 * mapping faults instead of silently entering the next.
 *
 * In O(log n), with the tree's gaps (region_tree.h): `first` is the
 * lowest region that ends less than a guard page below the base. The
 * range starts at the base if it fits before `first`; otherwise at a
 * guard page past the end of the predecessor of the lowest region above
 * `first` whose gap (with both guard pages) fits it; otherwise past the
 * last region. (Regions don't overlap, so the region before any region
 * above `first` ends above the base: a gap there is all inside the area
 * we look in.)
 */
static int find_free_range(struct process *p, size_t pages, uintptr_t *start_out)
{
    if (pages == 0)
        return -EINVAL;
    if (pages > (USER_MAP_END - USER_MAP_START) / PAGE_SIZE)
        return -ENOMEM;
    uintptr_t base = p->map_base >= USER_MAP_START && p->map_base < USER_MAP_END
                   ? p->map_base : USER_MAP_START;
    uintptr_t candidate = base;
    struct vm_region *first = region_tree_first_ending_after(&p->region_tree, base - PAGE_SIZE);
    if (first != NULL && first->start < base + (pages + 1) * PAGE_SIZE) {
        struct vm_region *fits = region_tree_first_gap_after(&p->region_tree, first->start, pages);
        struct vm_region *before = fits != NULL ? region_tree_prev(fits)
                                                : region_tree_last(&p->region_tree);
        KASSERT(before != NULL);
        candidate = region_end(before) + PAGE_SIZE;
    }
    if (candidate + pages * PAGE_SIZE > USER_MAP_END)
        return -ENOMEM;
    *start_out = candidate;
    return 0;
}

int process_memory_free_range_locked(struct process *p, size_t pages, uintptr_t *start_out)
{
    KASSERT(rwsem_write_held_by_me(&p->memory_lock));
    return find_free_range(p, pages, start_out);
}

/* --------------------------------------------- the older system calls -- */

int process_map_fixed(struct process *p, uintptr_t start, size_t pages,
                      unsigned vmm_flags, enum region_kind kind)
{
    KASSERT(kind == REGION_IMAGE || kind == REGION_STACK);
    uint32_t prot = prot_of_vmm(vmm_flags);
    struct region_spec spec = {
        .start = start, .pages = pages, .prot = prot, .max_prot = prot,
        .kind = kind, .charged = true,
    };
    rwsem_write_lock(&p->memory_lock);
    int err = add_region(p, &spec, 0, NULL);
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

int process_map_image_file(struct process *p, uintptr_t start, size_t pages,
                           unsigned vmm_flags, struct vfs_file *file, uint64_t file_page)
{
    uint32_t prot = prot_of_vmm(vmm_flags);
    struct region_spec spec = {
        .start = start, .pages = pages, .prot = prot, .max_prot = prot,
        .kind = REGION_FILE, .shared = false, .offset = file_page,
        /* Writable data is copied on its first write: those pages are
         * the program's own, promised like any other. */
        .charged = (prot & MEMORY_WRITE) != 0,
    };
    int err = page_cache_get(file, &spec.cache);
    if (err < 0)
        return err;
    rwsem_write_lock(&p->memory_lock);
    struct vm_region *region = NULL;
    err = p->space != NULL ? add_region(p, &spec, 0, &region) : -EINVAL;
    if (err == 0) {
        region->image = true;
        page_cache_attach(spec.cache, region, NULL);
    }
    rwsem_write_unlock(&p->memory_lock);
    if (err < 0)
        page_cache_put(spec.cache);
    return err;
}

/* The largest single request of SYS_MEMORY_MAP, to keep page counts far
 * from overflowing. */
#define MAP_MAX_BYTES (1ull << 30)

int process_map_anonymous(struct process *p, size_t bytes, uintptr_t *address_out)
{
    if (bytes == 0 || bytes > MAP_MAX_BYTES)
        return -EINVAL;
    size_t pages = ALIGN_UP(bytes, PAGE_SIZE) / PAGE_SIZE;
    rwsem_write_lock(&p->memory_lock);
    struct region_spec spec = {
        .pages = pages, .prot = MEMORY_READ | MEMORY_WRITE,
        .max_prot = MEMORY_READ | MEMORY_WRITE, .kind = REGION_ANONYMOUS, .charged = true,
    };
    int err = p->space ? find_free_range(p, pages, &spec.start) : -EINVAL;
    if (err == 0)
        err = add_region(p, &spec, 0, NULL);
    rwsem_write_unlock(&p->memory_lock);
    if (err == 0)
        *address_out = spec.start;
    return err;
}

int process_map_shared(struct process *p, struct shm *shm, bool writable,
                       uintptr_t *address_out)
{
    uint32_t prot = MEMORY_READ | (writable ? MEMORY_WRITE : 0);
    struct region_spec spec = {
        .pages = shm->pages, .prot = prot, .max_prot = prot,
        .kind = REGION_SHARED, .shm = shm,
    };
    rwsem_write_lock(&p->memory_lock);
    int err = p->space ? find_free_range(p, shm->pages, &spec.start) : -EINVAL;
    if (err == 0)
        err = add_region(p, &spec, 0, NULL);
    rwsem_write_unlock(&p->memory_lock);
    if (err == 0)
        *address_out = spec.start;
    return err;
}

int process_unmap(struct process *p, uintptr_t address)
{
    rwsem_write_lock(&p->memory_lock);
    int err = -EINVAL;
    struct vm_region *first = find_region(p, address);
    /* The program's own image and stack can't be unmapped. */
    if (first != NULL && first->start == address && changeable(first)) {
        /* Every piece of the mapping lies in the range it was made with
         * (pieces only shrink, and only pieces of one mapping merge). */
        uint64_t id = first->mapping_id;
        uintptr_t end = first->mapping_end;
        struct vm_region *r;
        for_regions_from(p, first->mapping_start, r) {
            if (r->start >= end)
                break;
            if (r->mapping_id == id)
                destroy_region(p, r);
        }
        err = 0;
    }
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

/* ------------------------------------- file mappings, for revocation -- */

size_t process_file_mappings(struct process *p, uintptr_t from,
                             struct process_file_mapping *out, size_t max)
{
    size_t count = 0;
    rwsem_read_lock(&p->memory_lock);
    struct vm_region *r;
    for_regions_from(p, from, r) {
        if (count == max)
            break;
        if (r->start < from || r->kind != REGION_FILE || r->image)
            continue;
        page_cache_hold(r->cache);
        out[count++] = (struct process_file_mapping){
            .mapping_id = r->mapping_id, .cache = r->cache, .start = r->start,
            .writes_file = r->shared && (r->max_prot & MEMORY_WRITE),
        };
    }
    rwsem_read_unlock(&p->memory_lock);
    return count;
}

bool process_end_mapping(struct process *p, uint64_t mapping_id, struct page_cache *cache)
{
    bool removed = false;
    rwsem_write_lock(&p->memory_lock);
    struct vm_region *r;
    for_regions_from(p, 0, r) {
        if (r->kind == REGION_FILE && !r->image && r->mapping_id == mapping_id &&
            r->cache == cache) {
            destroy_region(p, r);
            removed = true;
        }
    }
    rwsem_write_unlock(&p->memory_lock);
    return removed;
}

/* ---------------------------------------------------------- SYS_MEMORY -- */

int process_map(struct process *p, const struct memory_map_request *request,
                struct vfs_file *file, uint32_t file_rights, uintptr_t *address_out)
{
    uint32_t prot = normalize_prot(request->protection);
    bool shared = (request->flags & MEMORY_SHARED) != 0;
    bool fixed = (request->flags & (MEMORY_FIXED | MEMORY_FIXED_NOREPLACE)) != 0;
    if (request->length == 0 || request->length > MEMORY_MAP_MAX_BYTES ||
        (prot & ~MEMORY_PROT_ALL))
        return -EINVAL;
    if (prot & MEMORY_EXEC)
        return -EPERM;                  /* debt K92: execution control */
    size_t pages = ALIGN_UP(request->length, PAGE_SIZE) / PAGE_SIZE;

    struct region_spec spec = { .pages = pages, .prot = prot };
    struct shm *own_shm = NULL;
    if (file == NULL && shared) {
        /* Shared anonymous memory: a fresh object only this mapping holds
         * (it would be shared with children made by fork, which Kovalen
         * doesn't have; kept for the C library's sake). */
        int err;
        own_shm = shm_create(request->length, &err);
        if (own_shm == NULL)
            return err == -EINVAL ? -ENOMEM : err;
        spec.kind = REGION_SHARED;
        spec.shm = own_shm;
        spec.max_prot = MEMORY_READ | MEMORY_WRITE;
    } else if (file == NULL) {
        spec.kind = REGION_ANONYMOUS;
        spec.max_prot = MEMORY_READ | MEMORY_WRITE;
        /* Promised now, or page by page as touched (K586; the system
         * call allows MEMORY_ON_TOUCH only here). */
        spec.on_touch = (request->flags & MEMORY_ON_TOUCH) != 0;
        /* ... and with no access at all, when it becomes usable (K640). */
        spec.charged = !spec.on_touch && (prot & (MEMORY_READ | MEMORY_WRITE)) != 0;
    } else {
        if (file->type != FILE_TYPE_FILE)
            return -EINVAL;
        if (!(file->flags & FILE_READ) || !(file_rights & RIGHT_READ))
            return -EACCES;
        if (!IS_ALIGNED(request->offset, PAGE_SIZE) ||
            request->offset > (uint64_t)INT64_MAX - pages * PAGE_SIZE)  /* file offsets are signed */
            return -EINVAL;
        bool may_write = (file->flags & FILE_WRITE) && (file_rights & RIGHT_WRITE);
        spec.kind = REGION_FILE;
        spec.shared = shared;
        spec.offset = request->offset / PAGE_SIZE;
        /* A private mapping may always be written: the writes are its own. */
        spec.max_prot = MEMORY_READ | (!shared || may_write ? MEMORY_WRITE : 0);
        spec.charged = !shared && (prot & MEMORY_WRITE);
    }
    if (prot & ~spec.max_prot) {
        if (own_shm != NULL)
            kobject_put(&own_shm->object);
        return -EACCES;
    }
    if (spec.kind == REGION_FILE) {
        int err = page_cache_get(file, &spec.cache);
        if (err < 0)
            return err;
    }

    rwsem_write_lock(&p->memory_lock);
    int err = p->space != NULL ? 0 : -EINVAL;
    uintptr_t hint = request->address;
    if (err == 0 && fixed) {
        uintptr_t end;
        size_t count;
        if (user_pages(hint, request->length, &end, &count) < 0 || hint < USER_IMAGE_START)
            err = -EINVAL;
        else if (touches_fixed_regions(p, hint, end))
            err = -EINVAL;
        else if (overlaps_existing(p, hint, pages) && (request->flags & MEMORY_FIXED_NOREPLACE))
            err = -EEXIST;
        else
            err = remove_range(p, hint, end);   /* MEMORY_FIXED replaces */
        spec.start = hint;
    } else if (err == 0) {
        /* A hint is taken if that range is free (and leaves the guard gap
         * to its neighbours); otherwise anywhere. */
        if (hint != 0 && IS_ALIGNED(hint, PAGE_SIZE) && hint >= USER_MAP_START &&
            hint < USER_MAP_END && pages <= (USER_MAP_END - hint) / PAGE_SIZE - 1 &&
            !overlaps_existing(p, hint - PAGE_SIZE, pages + 2))
            spec.start = hint;
        else
            err = find_free_range(p, pages, &spec.start);
    }
    struct vm_region *region = NULL;
    if (err == 0)
        err = add_region(p, &spec, 0, &region);
    if (err == 0 && spec.kind == REGION_FILE)
        page_cache_attach(spec.cache, region,
                          shared && (spec.max_prot & MEMORY_WRITE) ? file : NULL);
    rwsem_write_unlock(&p->memory_lock);

    if (own_shm != NULL)
        kobject_put(&own_shm->object);  /* the region holds its own */
    if (err < 0) {
        if (spec.cache != NULL)
            page_cache_put(spec.cache);
        return err;
    }
    *address_out = spec.start;
    return 0;
}

int process_unmap_range(struct process *p, uintptr_t address, size_t length)
{
    uintptr_t end;
    size_t pages;
    int err = user_pages(address, length, &end, &pages);
    if (err < 0)
        return err;
    rwsem_write_lock(&p->memory_lock);
    if (touches_fixed_regions(p, address, end))
        err = -EINVAL;
    else
        err = remove_range(p, address, end);
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

/* The checks shared by protect, sync and advise. Caller holds the lock. */
static int check_range_locked(struct process *p, uintptr_t address, uintptr_t end)
{
    if (touches_fixed_regions(p, address, end))
        return -EINVAL;
    if (!fully_mapped(p, address, end))
        return -ENOMEM;
    return 0;
}

int process_check_range(struct process *p, uintptr_t address, size_t length)
{
    uintptr_t end;
    size_t pages;
    int err = user_pages(address, length, &end, &pages);
    if (err < 0)
        return err;
    rwsem_read_lock(&p->memory_lock);
    err = check_range_locked(p, address, end);
    rwsem_read_unlock(&p->memory_lock);
    return err;
}

/* The pages of r inside [start, end). */
static void clip(const struct vm_region *r, uintptr_t start, uintptr_t end, uintptr_t *from,
                 size_t *pages)
{
    uintptr_t a = r->start > start ? r->start : start;
    uintptr_t b = region_end(r) < end ? region_end(r) : end;
    *from = a;
    *pages = b > a ? (b - a) / PAGE_SIZE : 0;
}

/* Pages of r that must be promised before r gets protection `prot`: a
 * private file mapping's when it becomes writable (its copies will need
 * RAM), and an anonymous region made with no access (K640) when it
 * becomes usable at all. */
static bool promise_first(const struct vm_region *r, uint32_t prot)
{
    if (r->charged || r->on_touch || r->shared)
        return false;
    if (r->kind == REGION_FILE)
        return (prot & MEMORY_WRITE) != 0;
    return r->kind == REGION_ANONYMOUS && (prot & (MEMORY_READ | MEMORY_WRITE)) != 0;
}

int process_protect(struct process *p, uintptr_t address, size_t length, uint32_t prot)
{
    if (prot & ~MEMORY_PROT_ALL)
        return -EINVAL;
    prot = normalize_prot(prot);
    if (prot & MEMORY_EXEC)
        return -EPERM;                  /* debt K92 */
    uintptr_t end;
    size_t pages;
    int err = user_pages(address, length, &end, &pages);
    if (err < 0)
        return err;

    rwsem_write_lock(&p->memory_lock);
    err = check_range_locked(p, address, end);
    /* Every region must allow it; what promise_first names is committed
     * first, all of it or nothing. */
    size_t to_charge = 0;
    struct vm_region *r;
    if (err == 0) {
        for_regions_from(p, address, r) {
            if (r->start >= end)
                break;
            uintptr_t from;
            size_t count;
            clip(r, address, end, &from, &count);
            if (count == 0)
                continue;
            if (prot & ~r->max_prot)
                err = -EACCES;
            if (promise_first(r, prot))
                to_charge += count;
        }
    }
    struct spares s = { { NULL, NULL } };
    if (err == 0)
        err = spares_take(p, &s, address, end);
    if (err == 0 && to_charge > 0)
        err = commit_or_compress(p, to_charge);
    if (err < 0) {
        spares_drop(&s);
        rwsem_write_unlock(&p->memory_lock);
        return err;
    }
    split_at_edges(p, address, end, &s);
    spares_drop(&s);
    unsigned own = vmm_flags_of(prot);
    for_regions_from(p, address, r) {
        if (r->start >= end)
            break;
        if (r->start < address)
            continue;
        if (promise_first(r, prot))
            r->charged = true;          /* (committed above) */
        r->prot = prot;
        KASSERT(reserved_only_unusable(r));
        /* A private file mapping keeps the cache's pages read-only even
         * when writable: a write must fault, to make the copy. */
        unsigned shared_flags = r->kind == REGION_FILE && !r->shared ? own & ~VMM_WRITE : own;
        vmm_protect_range(r->space, r->start, r->pages, own, shared_flags);
    }
    /* Merge what became alike again (both edges and inside): from the
     * region ending at `address` (or holding it) on. (Not
     * for_regions_from: merging frees the next region, so the next one is
     * read after the body.) */
    for (struct list_node *node = first_from(p, address - 1); node != &p->regions;
         node = node->next) {
        r = list_entry(node, struct vm_region, node);
        if (r->start > end)
            break;
        while (r->node.next != &p->regions &&
               mergeable(r, list_entry(r->node.next, struct vm_region, node)))
            merge_with_next(p, r);
    }
    rwsem_write_unlock(&p->memory_lock);
    return 0;
}

int process_sync(struct process *p, uintptr_t address, size_t length)
{
    uintptr_t end;
    size_t pages;
    int err = user_pages(address, length, &end, &pages);
    if (err < 0)
        return err;
    rwsem_write_lock(&p->memory_lock);
    /* msync may name the image or stack (nothing to write there). */
    if (!fully_mapped(p, address, end))
        err = -ENOMEM;
    if (err == 0) {
        struct vm_region *r;
        for_regions_from(p, address, r) {
            if (r->start >= end)
                break;
            uintptr_t from;
            size_t count;
            clip(r, address, end, &from, &count);
            if (count > 0 && r->kind == REGION_FILE && r->shared &&
                page_cache_sync_range(r->cache, r, from, count) < 0)
                err = -EIO;
        }
    }
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

int process_advise_dont_need(struct process *p, uintptr_t address, size_t length)
{
    uintptr_t end;
    size_t pages;
    int err = user_pages(address, length, &end, &pages);
    if (err < 0)
        return err;
    rwsem_write_lock(&p->memory_lock);
    err = check_range_locked(p, address, end);
    if (err == 0) {
        struct vm_region *r;
        for_regions_from(p, address, r) {
            if (r->start >= end)
                break;
            uintptr_t from;
            size_t count;
            clip(r, address, end, &from, &count);
            release_pages(p, r, from, count);   /* the next touch starts afresh */
        }
    }
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

/* ------------------------------------------------------------- futexes -- */

enum futex_key_kind process_futex_key(struct process *p, uintptr_t address,
                                      void **key_object, uint64_t *key_offset)
{
    enum futex_key_kind kind = FUTEX_KEY_PRIVATE;
    *key_object = NULL;
    *key_offset = 0;
    /* Never a shared region in it: private, without the lock (K865). A
     * thread racing an mmap that puts shared memory at this very address
     * gets either key - the program's own race; one that learned of the
     * mapping after it returned sees the flag (release/acquire). */
    if (!__atomic_load_n(&p->had_shared_memory, __ATOMIC_ACQUIRE))
        return kind;
    if (rwsem_held_by_me(&p->memory_lock))
        return kind;
    rwsem_read_lock(&p->memory_lock);
    struct vm_region *r = find_region(p, address);
    if (r != NULL && r->kind == REGION_SHARED) {
        kobject_get(&r->shm->object);
        *key_object = r->shm;
        kind = FUTEX_KEY_SHM;
    } else if (r != NULL && r->kind == REGION_FILE && r->shared) {
        page_cache_hold(r->cache);
        *key_object = r->cache;
        kind = FUTEX_KEY_FILE;
    }
    if (kind != FUTEX_KEY_PRIVATE)
        *key_offset = r->offset * PAGE_SIZE + (address - r->start);
    rwsem_read_unlock(&p->memory_lock);
    return kind;
}

uint64_t process_futex_key_serial(enum futex_key_kind kind, const void *key_object)
{
    if (kind == FUTEX_KEY_SHM)
        return ((const struct shm *)key_object)->serial;
    if (kind == FUTEX_KEY_FILE)
        return page_cache_serial(key_object);
    return 0;
}

void process_futex_key_put(enum futex_key_kind kind, void *key_object)
{
    if (kind == FUTEX_KEY_SHM)
        kobject_put(&((struct shm *)key_object)->object);
    else if (kind == FUTEX_KEY_FILE)
        page_cache_put(key_object);
}

/* ---------------------------------------------------------- the kernel -- */

int process_write_memory(struct process *p, uintptr_t address, const void *data,
                         size_t size)
{
    const uint8_t *source = data;
    int err = 0;
    rwsem_write_lock(&p->memory_lock);
    while (size > 0 && err == 0) {
        size_t in_page = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        size_t chunk = size < in_page ? size : in_page;
        phys_addr_t frame;
        if (!vmm_query(p->space, address, &frame, NULL)) {
            /* Not touched yet: give it its page first. */
            struct vm_region *r = find_region(p, address);
            if (r == NULL || r->kind == REGION_FILE) {
                err = -EFAULT;
            } else {
                /* A compressed page comes back first (K851); one still
                 * moving is asked again a few times. */
                int back = 0;
                for (int tries = 0; tries < 16 && r->kind != REGION_SHARED; tries++) {
                    back = bring_back(p, r, ALIGN_DOWN(address, PAGE_SIZE));
                    if (back != -EAGAIN)
                        break;
                    thread_yield();
                }
                if (back == -EAGAIN)
                    back = -EBUSY;
                err = back < 0 ? back
                    : back > 0 ? 0 : populate(p, r, ALIGN_DOWN(address, PAGE_SIZE));
            }
            if (err == 0 && !vmm_query(p->space, address, &frame, NULL))
                err = -EFAULT;
            if (err < 0)
                break;
        }
        /* Write through the direct map: it works even when this process's
         * page tables aren't the active ones, and even for pages the
         * program itself may only read or execute. */
        memcpy(phys_to_virt(frame), source, chunk);
        address += chunk;
        source += chunk;
        size -= chunk;
    }
    rwsem_write_unlock(&p->memory_lock);
    return err;
}

void process_free_all_memory(struct process *p)
{
    rwsem_write_lock(&p->memory_lock);
    /* File and shared regions are taken apart properly: the page cache
     * must hear about every mapping that goes (and write back what a
     * shared one changed); shared memory objects lose a reference. The
     * private pages are freed in one sweep by vmm_space_destroy(), which
     * is faster than unmapping region by region - so here they are only
     * counted out. (p->space may be NULL already: each region keeps its
     * space.) */
    list_for_each_safe(node, &p->regions) {
        struct vm_region *r = list_entry(node, struct vm_region, node);
        if (r->kind == REGION_FILE) {
            destroy_region(p, r);
            continue;
        }
        if (r->charged)
            user_memory_uncommit(p->rgroup, &p->committed_pages, r->pages);
        if (r->kind == REGION_SHARED)
            kobject_put(&r->shm->object);
        unlink_region(p, r);
        p->reserved_pages -= r->pages;
        p->region_count--;
        kfree(r);
    }
    /* The pages of MEMORY_ON_TOUCH mappings that had RAM were promised
     * one by one: their promises go back with it (vmm_space_destroy
     * frees the frames). */
    if (p->touch_committed_pages > 0) {
        user_memory_uncommit(p->rgroup, &p->committed_pages, p->touch_committed_pages);
        p->touch_committed_pages = 0;
    }
    user_memory_backed(-(int64_t)__atomic_load_n(&p->private_pages, __ATOMIC_RELAXED));
    __atomic_store_n(&p->private_pages, 0, __ATOMIC_RELAXED);
    /* Its compressed pages go back to the pool with the page tables
     * (vmm_space_destroy). */
    __atomic_store_n(&p->compressed_pages, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&p->mapped_pages, 0, __ATOMIC_RELAXED);
    KASSERT(p->committed_pages == 0 && p->region_count == 0 && p->reserved_pages == 0 &&
            p->region_tree.count == 0);
    struct vfs_file *image = p->image_file;
    p->image_file = NULL;
    rwsem_write_unlock(&p->memory_lock);
    /* Nothing maps the program file any more: it may be written again. */
    if (image != NULL)
        exec_policy_close_image(image);
}
