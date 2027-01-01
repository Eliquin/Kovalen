/*
 * page_cache.c - see page_cache.h.
 *
 * THE PIECES
 *   struct page_cache   one per file in use: its pages (a small hash
 *                       table by page index, and an LRU list, oldest
 *                       first), the regions mapping it, the opens of the
 *                       file it reads from and writes back through.
 *   struct cache_page   one page of the file: the physical frame, how many
 *                       page-table entries point at it (`mapcount`), and
 *                       whether it holds changes the file doesn't have yet.
 *   the registry        every cache, found by (file system, identity);
 *                       one mutex for it, the counts and the idle list.
 *   the idle list       caches nobody uses (debt K91), least recently
 *                       used first: kept for the next read, within a
 *                       budget; their pages are the first to go.
 *   the kept list       caches nobody uses that hold changes the file
 *                       system refused (K372), oldest failure first:
 *                       kept until a sync gets them written, within a
 *                       budget of their own.
 *   the age lists       every cached page of every file, in two lists:
 *                       INACTIVE and ACTIVE (K833, below).
 *
 * AGING ACROSS FILES (K833)
 * Reclaim used to walk the caches one after another, each from its own
 * oldest page: a busy file's cold pages and a quiet file's hot ones were
 * taken in whatever order the caches lay in the registry. Now every page
 * is on one of two global lists, under one spinlock (age_lock):
 *   - a new page goes to the INACTIVE list's tail;
 *   - a hit (a read or a fault that finds it) only sets its `referenced`
 *     flag - one atomic store, no list lock on the hot path;
 *   - reclaim takes the inactive list from its head: a page referenced
 *     since it was last looked at moves to the ACTIVE list instead of
 *     going (a second chance); the others are taken;
 *   - whenever the active list is the longer, its head pages move back
 *     to the inactive tail (a referenced one goes round once more).
 * A file read once from end to end so fills only the inactive list and
 * leaves the pages read again and again - in the active list - alone:
 * Linux's two-list LRU (mm/vmscan.c, mm/swap.c; read, not copied) works
 * the same way. Mapped pages are not seen being used (that would need
 * the page tables' accessed bits): they are skipped unless reclaim may
 * take mapped pages, as before. The per-file LRU (pc->lru) stays for the
 * per-file limit (make_room) and for walking one file's pages.
 * Lock order: pc->lock, then age_lock. Reclaim, holding age_lock, only
 * TRIES a cache's lock - and a page on a list proves its cache is alive:
 * a page leaves the lists (page_unlist, under age_lock) before its cache
 * can be freed.
 *
 * DIRTY PAGES
 * A shared writable mapping maps a cache page writable. The program then
 * writes with no kernel involvement at all; the CPU sets the DIRTY bit of
 * the page-table entry. Whenever the cache must know what changed (a
 * sync, an unmap, an eviction), it HARVESTS those bits - clears them
 * (atomically, then invalidating every CPU's TLB, so the next write sets
 * them again) - and marks the cache page dirty. Writing back is the file
 * system's normal write of that range (never past the end of the file).
 *
 * EVICTING A PAGE
 * A page that is mapped can still be evicted: walk the regions in
 * `mappings`, remove each entry that points at this frame (collecting its
 * dirty bit), and the page is no longer reachable - a later access just
 * faults it in again. Only a page that turned out dirty needs writing
 * first; reclaiming for RAM skips those (it must not wait for a disk).
 * Mapped pages (K845): the CPU marks a page-table entry "accessed" when a
 * program uses the page, without the kernel seeing it. Reclaim that may
 * take mapped pages reads and clears that bit in every mapping of a page
 * it meets (used_through_mappings): a page used since the last look
 * counts as two uses and is kept - a running program's code and data
 * stay, the mapped pages nobody touches go. A page is asked once a call
 * (met again after the balancing moved it back, it is still "used"). The
 * cleared entries join the walk's TLB batch, so a CPU that cached one
 * looks it up afresh and marks it on its next use. If every mapped page
 * left was used, the fault path's last step before a program is warned
 * or ended takes them anyway (page_cache_reclaim_hard: a page read back
 * beats a program ended). Only page_cache_reclaim asks: the memory keeper's
 * reclaim takes no mapped pages and touches no page tables, nor does
 * page_cache_shrink (its caller may hold a page-table lock). Pages on the
 * active list are not asked: a demoted hot page is asked when it comes
 * round on the inactive list.
 */
#include <limits.h>
#include "mm/page_cache.h"
#include "mm/user_memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "fs/vfs.h"
#include "fs/lock.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "abi/memory.h"
#include "sync/mutex.h"
#include "sync/futex.h"              /* futex_object_serial */
#include "lib/list.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/sha256.h"

#define CACHE_BUCKETS 256           /* per cache: pages by index         */
#define REGISTRY_BUCKETS 64         /* caches by file                    */

struct page_cache;

struct cache_page {
    struct cache_page *hash_next;
    struct list_node   lru_node;    /* in pc->lru, oldest first          */
    struct list_node   age_node;    /* in an age list (age_lock)         */
    struct page_cache *owner;       /* the cache it belongs to           */
    uint8_t            referenced;  /* hit since reclaim last looked
                                     * (atomic: set under pc->lock,
                                     * tested under age_lock)            */
    bool               active;      /* on the active list (age_lock)     */
    uint32_t           asked;       /* the reclaim call that last found it
                                     * used through a mapping (K845;
                                     * pc->lock; 0 never)                */
    uint64_t           index;       /* page number in the file           */
    phys_addr_t        frame;
    uint32_t           mapcount;    /* page-table entries pointing at it */
    bool               dirty;       /* changes the file doesn't have yet */
};

struct page_cache {
    uint64_t           serial;      /* its futexes' name (sync/futex.h)  */
    struct list_node   registry_node;
    struct list_node   idle_node;   /* in idle_list while idle           */
    struct filesystem *fs;          /* the identity: (fs, id)            */
    uint64_t           id;          /* vfs_file_identity                 */
    char              *relative;    /* where the reader was opened, in fs
                                     * (NULL: not known)                 */
    bool               own_reader;  /* the reader is the cache's own open:
                                     * it may be kept idle               */
    bool               idle;        /* under registry_lock               */
    uint32_t           references;  /* under registry_lock               */
    /* KEPT (K372), all under registry_lock: on kept_list (no references,
     * changed pages the file system refused); the dirty pages counted
     * for it in kept_pages_total; its place in the order of failures
     * (0: none yet; kept across being used again meanwhile); a put that
     * tried once more before keeping (so the next put keeps). */
    bool               kept;
    size_t             kept_pages;
    uint64_t           kept_order;
    bool               put_retried;
    bool               swap_tried;  /* tried to get its own writer      */
    struct mutex       lock;        /* everything below                  */
    struct vfs_file   *reader;      /* a reference: fills come from it   */
    struct vfs_file   *writer;      /* a reference, or NULL              */
    bool               own_writer;  /* the writer is the cache's own open
                                     * (vfs_open_for_cache), not a
                                     * program's: kept caches take one,
                                     * so a program's open - and the
                                     * file locks it holds - can close */
    uint64_t           size;        /* the file's size in bytes          */
    /* Its size could not be read when it was made (K825): taken off the
     * registry at once; whoever took it in that moment gets this error
     * (negative) from every read and fault instead of an empty file. */
    int                broken;
    struct cache_page *buckets[CACHE_BUCKETS];
    struct list_node   lru;
    size_t             pages;
    size_t             dirty_pages;
    /* A write-back failed since the last sync reported one (-EIO): the
     * next page_cache_sync / _sync_range says so, once - an unmap, which
     * can't fail, must not swallow it (abi/memory.h, G4). Only those two,
     * a program's file sync or MEMORY_SYNC, take it: a write-back nobody
     * answers to (page_cache_flush - the background flush, `sync`, a
     * handle's close, the last put) leaves it for them (K1711). */
    int                write_error;
    /* A write-back has failed and none has worked since: said once in the
     * log when it starts, once when it ends - not at every retry. */
    bool               failing;
    /* Why its changed pages are dropped, if it is destroyed with any
     * (the log says it): set under registry_lock with the decision. */
    const char        *lost_reason;
    struct list_node   mappings;    /* struct vm_region, cache_node      */
    /* Read-ahead for faults (K832, page_cache_fill): the page a fault in
     * order would want next, and the window the last read took. */
    uint64_t           ahead_next;
    uint32_t           ahead_window;
    /* Where the last read() stopped (K833, page_used): UINT64_MAX none. */
    uint64_t           last_read_end;
};

static struct mutex registry_lock = MUTEX_INIT(registry_lock, "page caches");
static struct list_node registry[REGISTRY_BUCKETS];
static bool registry_ready;
/* Changed under registry_lock, always with an atomic add: page_cache_find
 * peeks at it without the lock (C11: a plain write racing an atomic read
 * is undefined, so every write is atomic too; G1). */
static size_t cache_count;
static struct list_node idle_list = LIST_INIT(idle_list);   /* oldest first */
static size_t idle_count;                   /* under registry_lock */
static size_t idle_budget_override;         /* pages; 0 = the default   */
/* Kept caches (K372), oldest failure first, and their dirty pages. */
static struct list_node kept_list = LIST_INIT(kept_list);
static size_t kept_pages_total;             /* under registry_lock */
/* The age lists (K833): every cached page, oldest at the head. */
static struct spinlock age_lock = SPINLOCK_INIT("page cache ages");
static struct list_node inactive_list = LIST_INIT(inactive_list);
static struct list_node active_list = LIST_INIT(active_list);
static size_t inactive_count, active_count;         /* under age_lock */
static size_t kept_budget_override;         /* pages; 0 = the default   */
static uint64_t kept_order_next;            /* under registry_lock */
/* All caches together; atomics (read by user_memory.c without a lock). */
static size_t total_pages;
static size_t total_dirty;
static size_t file_limit = PAGE_CACHE_FILE_MAX_PAGES;

static void registry_init_locked(void)
{
    if (registry_ready)
        return;
    for (int i = 0; i < REGISTRY_BUCKETS; i++)
        list_init(&registry[i]);
    registry_ready = true;
}

static struct list_node *registry_bucket(const struct filesystem *fs, uint64_t id)
{
    uint64_t h = ((uintptr_t)fs >> 4) ^ (id * 0x9e3779b97f4a7c15ull);
    return &registry[(h >> 32) % REGISTRY_BUCKETS];
}

static struct page_cache *registry_find_locked(const struct filesystem *fs, uint64_t id)
{
    struct list_node *bucket = registry_bucket(fs, id);
    list_for_each(link, bucket) {
        struct page_cache *pc = list_entry(link, struct page_cache, registry_node);
        if (pc->fs == fs && pc->id == id)
            return pc;
    }
    return NULL;
}

/* Off the kept list (registry_lock held). Its place in the order of
 * failures stays: kept again, it goes back where it was. */
static void unkeep_locked(struct page_cache *pc)
{
    if (!pc->kept)
        return;
    list_remove(&pc->idle_node);
    pc->kept = false;
    kept_pages_total -= pc->kept_pages;
    pc->kept_pages = 0;
}

/* A new reference (registry_lock held): an idle or kept cache is in use
 * again. */
static void take_locked(struct page_cache *pc)
{
    if (pc->references++ == 0) {
        if (pc->idle) {
            list_remove(&pc->idle_node);
            pc->idle = false;
            idle_count--;
        }
        unkeep_locked(pc);
    }
}

/* Off the registry (and the idle list): nobody can find it any more, so
 * it is the caller's alone. registry_lock held. */
static void unregister_locked(struct page_cache *pc)
{
    /* (Taken off already: a cache whose size could not be read, K825.) */
    if (pc->registry_node.next != &pc->registry_node) {
        list_remove(&pc->registry_node);
        __atomic_sub_fetch(&cache_count, 1, __ATOMIC_RELAXED);
    }
    if (pc->idle) {
        list_remove(&pc->idle_node);
        pc->idle = false;
        idle_count--;
    }
    unkeep_locked(pc);
}

/* The idle caches' budget in pages: an eighth of RAM. */
static size_t idle_budget(void)
{
    if (idle_budget_override != 0)
        return idle_budget_override;
    return pmm_total_pages() / 8;
}

/* The kept caches' budget in dirty pages (K372). */
static size_t kept_budget(void)
{
    return kept_budget_override != 0 ? kept_budget_override : PAGE_CACHE_KEPT_MAX_PAGES;
}

/* The file a cache is of, for the log: the absolute path it was opened
 * at (links resolved), or "?" if not known. */
static const char *cache_path(const struct page_cache *pc)
{
    return pc->reader != NULL && pc->reader->path != NULL ? pc->reader->path : "?";
}

/* ------------------------------------------------------------- pages -- */

static struct cache_page **slot_of(struct page_cache *pc, uint64_t index)
{
    return &pc->buckets[(index * 0x9e3779b97f4a7c15ull) >> 56];
}

static struct cache_page *page_find(struct page_cache *pc, uint64_t index)
{
    for (struct cache_page *cp = *slot_of(pc, index); cp != NULL; cp = cp->hash_next)
        if (cp->index == index)
            return cp;
    return NULL;
}

static void set_dirty(struct page_cache *pc, struct cache_page *cp, bool dirty)
{
    if (cp->dirty == dirty)
        return;
    cp->dirty = dirty;
    if (dirty) {
        pc->dirty_pages++;
        __atomic_add_fetch(&total_dirty, 1, __ATOMIC_RELAXED);
    } else {
        pc->dirty_pages--;
        __atomic_sub_fetch(&total_dirty, 1, __ATOMIC_RELAXED);
    }
}

/* Take a page out of the cache and free it (no mappings left). */
/* Take cp out of pc and free its record; its frame is the caller's. */
static phys_addr_t page_unlist(struct page_cache *pc, struct cache_page *cp)
{
    KASSERT(cp->mapcount == 0);
    set_dirty(pc, cp, false);
    struct cache_page **link = slot_of(pc, cp->index);
    while (*link != cp)
        link = &(*link)->hash_next;
    *link = cp->hash_next;
    list_remove(&cp->lru_node);
    spin_lock(&age_lock);
    list_remove(&cp->age_node);
    if (cp->active)
        active_count--;
    else
        inactive_count--;
    spin_unlock(&age_lock);
    pc->pages--;
    __atomic_sub_fetch(&total_pages, 1, __ATOMIC_RELAXED);
    phys_addr_t frame = cp->frame;
    kfree(cp);
    return frame;
}

static void page_free(struct page_cache *pc, struct cache_page *cp, bool wipe)
{
    phys_addr_t frame = page_unlist(pc, cp);
    if (wipe)
        secure_zero(phys_to_virt(frame), PAGE_SIZE);
    pmm_free_page(frame);
}

/*
 * A program used page cp (K833): a fault mapped it, or a read copied from
 * it. The first use since reclaim last looked makes `referenced` 1, the
 * second 2 - and only a page used TWICE goes to the active list: a file
 * read once from end to end must not push out the pages used again and
 * again. (Pages read ahead start at 0: being read ahead is no use.) Under
 * pc->lock; reclaim clears it under age_lock (a lost step either way only
 * moves one page one step).
 */
static void page_used(struct cache_page *cp)
{
    uint8_t now = __atomic_load_n(&cp->referenced, __ATOMIC_RELAXED);
    if (now < 2)
        __atomic_store_n(&cp->referenced, (uint8_t)(now + 1), __ATOMIC_RELAXED);
}

static void lru_touch(struct page_cache *pc, struct cache_page *cp)
{
    list_remove(&cp->lru_node);
    list_push_back(&pc->lru, &cp->lru_node);
}

/* Where page `index` lies in region r (r must cover it). */
static uintptr_t region_va(const struct vm_region *r, uint64_t index)
{
    return r->start + (index - r->offset) * PAGE_SIZE;
}

static bool region_covers(const struct vm_region *r, uint64_t index)
{
    return index >= r->offset && index - r->offset < r->pages;
}

/* Remove every page-table entry pointing at cp, noting dirty bits. With
 * `batch`, the TLBs are left to vmm_unmap_batch_flush (K830, vmm.h). */
static void unmap_everywhere(struct page_cache *pc, struct cache_page *cp,
                             struct vmm_unmap_batch *batch)
{
    list_for_each(link, &pc->mappings) {
        if (cp->mapcount == 0)
            break;
        struct vm_region *r = list_entry(link, struct vm_region, cache_node);
        if (!region_covers(r, cp->index))
            continue;
        bool dirty = false;
        uintptr_t va = region_va(r, cp->index);
        int err = batch != NULL ? vmm_unmap_if_batched(r->space, va, cp->frame, &dirty, batch)
                                : vmm_unmap_if(r->space, va, cp->frame, &dirty);
        if (err == 0) {
            cp->mapcount--;
            process_memory_account(r->owner, 0, -1);
            if (dirty && r->shared)
                set_dirty(pc, cp, true);
        }
    }
    KASSERT(cp->mapcount == 0);
}

/*
 * K845: did a program use cp through one of its mappings since reclaim
 * last looked? Reads and clears the accessed bit of every entry mapping
 * it (each mapping is asked, so every bit is cleared for the next look);
 * the entries whose bit was set join `batch`'s flush. pc->lock held.
 */
static bool used_through_mappings(struct page_cache *pc, struct cache_page *cp,
                                  struct vmm_unmap_batch *batch)
{
    bool used = false;
    size_t left = cp->mapcount;
    list_for_each(link, &pc->mappings) {
        if (left == 0)
            break;
        struct vm_region *r = list_entry(link, struct vm_region, cache_node);
        if (!region_covers(r, cp->index))
            continue;
        int got = vmm_test_clear_accessed(r->space, region_va(r, cp->index), cp->frame, batch);
        if (got >= 0)
            left--;
        if (got == 1)
            used = true;
    }
    return used;
}

/* Write a dirty page to the file: 0 or -EIO (it stays dirty). */
static int write_back(struct page_cache *pc, struct cache_page *cp)
{
    if (!cp->dirty)
        return 0;
    uint64_t at = cp->index * PAGE_SIZE;
    if (at >= pc->size) {               /* all past the end now: nothing */
        set_dirty(pc, cp, false);
        return 0;
    }
    if (pc->writer == NULL) {
        /* Can't happen: only writable shared mappings make pages dirty,
         * and attaching one sets the writer. */
        kprintf("page cache: a changed page with no file to write it to - dropped\n");
        set_dirty(pc, cp, false);
        return -EIO;
    }
    size_t length = pc->size - at < PAGE_SIZE ? (size_t)(pc->size - at) : PAGE_SIZE;
    long n = vfs_pwrite_direct(pc->writer, at, phys_to_virt(cp->frame), length);
    if (n != (long)length) {
        /* Said once when it starts failing, not at every retry: a disk
         * the block layer made read-only refuses each sync (K372). */
        if (!pc->failing)
            klog_warn("page cache: %s: changes made through a mapping could not be written "
                      "(%s, %lu bytes at %lu); they are kept in memory and tried again at "
                      "every sync", cache_path(pc), n < 0 ? error_name((int)n) : "short write",
                      (unsigned long)length, (unsigned long)at);
        pc->failing = true;
        return -EIO;
    }
    set_dirty(pc, cp, false);
    return 0;
}

/*
 * Evict one page: unmap it everywhere, write it if it turned out dirty
 * (only if `may_write`), free it. 0, -EBUSY (dirty and may not write: it
 * stays, unmapped), -EIO.
 */
static int evict(struct page_cache *pc, struct cache_page *cp, bool may_write)
{
    unmap_everywhere(pc, cp, NULL);
    if (cp->dirty) {
        if (!may_write)
            return -EBUSY;
        int err = write_back(pc, cp);
        if (err < 0)
            return err;
    }
    /* Wiped, as destroy and truncation do: an encrypted volume's page is
     * its plain text, and eviction runs on every shortage now (K654). */
    page_free(pc, cp, true);
    return 0;
}

/* Make room for one more page in pc (its own limit): evict the oldest
 * clean page, else write back and evict the oldest dirty one. Never
 * `keep`: the page a caller holds and is about to read (a copy-on-write
 * source - evicting it would free the very record and frame the caller
 * then copies from; audit MM-1). NULL keeps nothing. */
static int make_room(struct page_cache *pc, const struct cache_page *keep)
{
    struct cache_page *oldest_dirty = NULL;
    list_for_each(link, &pc->lru) {
        struct cache_page *cp = list_entry(link, struct cache_page, lru_node);
        if (cp == keep)
            continue;
        if (!cp->dirty) {
            /* -EBUSY: clean here but written through a mapping (evict
             * found it dirty while unmapping it) - a candidate for the
             * write-back below, as the old code's oldest page was
             * (review of MM-1). */
            if (evict(pc, cp, false) == 0)
                return 0;
            if (cp->dirty && oldest_dirty == NULL)
                oldest_dirty = cp;
        } else if (oldest_dirty == NULL) {
            oldest_dirty = cp;
        }
    }
    if (oldest_dirty == NULL)
        return -ENOMEM;
    return evict(pc, oldest_dirty, true);
}

/* A frame for a new page: RAM for programs (above the reserve), else give
 * up one of our own pages but `keep` (other caches are tried by
 * user_page_alloc). */
static phys_addr_t take_frame(struct page_cache *pc, const struct cache_page *keep)
{
    phys_addr_t frame = user_page_alloc();
    if (frame == PHYS_NULL && make_room(pc, keep) == 0)
        frame = user_page_alloc();
    return frame;
}

/*
 * Add page `index` of the file (not here yet): its bytes are `data`
 * (`length` of them, the rest of the page zero) when the caller read them
 * already, else they are read from the file system now. NULL with *error
 * set (-ENOMEM, or the file system's error).
 */
/* Tests: a page read from the file system returns this instead (the
 * bytes it read stay in the frame): a read that fails half way. */
static long (*page_read_hook)(void *frame_bytes, long read);

void page_cache_set_read_hook_for_tests(long (*hook)(void *frame_bytes, long read))
{
    __atomic_store_n(&page_read_hook, hook, __ATOMIC_RELEASE);
}

static struct cache_page *page_add(struct page_cache *pc, uint64_t index, const void *data,
                                   size_t length, int *error)
{
    if (pc->pages >= file_limit && make_room(pc, NULL) < 0) {
        *error = -ENOMEM;
        return NULL;
    }
    size_t share = pmm_total_pages() / 4;   /* fixed: no locks (audit MM-5) */
    if (__atomic_load_n(&total_pages, __ATOMIC_RELAXED) >= share &&
        page_cache_reclaim(8) == 0 && make_room(pc, NULL) < 0) {
        *error = -ENOMEM;
        return NULL;
    }
    struct cache_page *cp = kzalloc(sizeof *cp);
    phys_addr_t frame = cp != NULL ? take_frame(pc, NULL) : PHYS_NULL;
    if (frame == PHYS_NULL) {
        kfree(cp);
        *error = -ENOMEM;
        return NULL;
    }
    /* The frame is zeroed: a short read near the end of the file leaves
     * the rest of the page zero, as mappings must see it. */
    uint64_t at = index * PAGE_SIZE;
    if (data != NULL) {
        memcpy(phys_to_virt(frame), data, length);
    } else if (at < pc->size) {
        size_t want = pc->size - at < PAGE_SIZE ? (size_t)(pc->size - at) : PAGE_SIZE;
        long n = vfs_pread_direct(pc->reader, at, phys_to_virt(frame), want);
        long (*hook)(void *, long) = __atomic_load_n(&page_read_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            n = hook(phys_to_virt(frame), n);
        if (n < 0) {
            secure_zero(phys_to_virt(frame), want);   /* a part may be read (K826) */
            pmm_free_page(frame);
            kfree(cp);
            *error = (int)n;            /* (a fault makes it -EIO) */
            return NULL;
        }
    }
    cp->index = index;
    cp->frame = frame;
    struct cache_page **slot = slot_of(pc, index);
    cp->hash_next = *slot;
    *slot = cp;
    list_push_back(&pc->lru, &cp->lru_node);
    cp->owner = pc;
    spin_lock(&age_lock);               /* new: the inactive tail (K833) */
    list_push_back(&inactive_list, &cp->age_node);
    inactive_count++;
    spin_unlock(&age_lock);
    pc->pages++;
    __atomic_add_fetch(&total_pages, 1, __ATOMIC_RELAXED);
    return cp;
}

/* Page `index` of the file, read from the file system if it isn't here
 * yet. NULL with *error set (-ENOMEM, -EIO, a file system error). */
static struct cache_page *page_get(struct page_cache *pc, uint64_t index, int *error)
{
    struct cache_page *cp = page_find(pc, index);
    if (cp != NULL) {
        lru_touch(pc, cp);
        return cp;
    }
    return page_add(pc, index, NULL, 0, error);
}

/* At most this many pages are read from the file system at once for a
 * read() that misses (a file read in 4 KiB steps would be slow). */
#define FILL_RUN_PAGES 32

/*
 * A read() needs page `index`, not here: read it - and the pages after it
 * the read also needs (up to `last`), as long as none of them is here
 * either - with ONE read of the file system, then add them. A page that
 * can't be added is simply not cached now (page_get tries it again). 0,
 * or the file system's error: the read fails as a read of the file
 * system would have.
 */
static int fill_run(struct page_cache *pc, uint64_t index, uint64_t last)
{
    uint64_t file_pages = ALIGN_UP(pc->size, PAGE_SIZE) / PAGE_SIZE;
    if (file_pages == 0)
        return 0;
    if (last >= file_pages)
        last = file_pages - 1;          /* nothing past the file's end */
    size_t count = 1;
    while (count < FILL_RUN_PAGES && index + count <= last && page_find(pc, index + count) == NULL)
        count++;
    uint64_t at = index * PAGE_SIZE;
    if (count == 1 || at >= pc->size)
        return 0;                       /* page_get reads the one page */
    size_t bytes = count * PAGE_SIZE;
    if (bytes > pc->size - at)
        bytes = (size_t)(pc->size - at);
    uint8_t *buffer = kmalloc(bytes);
    if (buffer == NULL)
        return 0;                       /* (then page by page) */
    long n = vfs_pread_direct(pc->reader, at, buffer, bytes);
    long (*hook)(void *, long) = __atomic_load_n(&page_read_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL)
        n = hook(buffer, n);
    int err = 0;
    for (size_t i = 0; n > 0 && i < count; i++) {
        size_t from = i * PAGE_SIZE;
        if (from >= (size_t)n)
            break;                      /* (short: the file ends there) */
        size_t length = (size_t)n - from < PAGE_SIZE ? (size_t)n - from : PAGE_SIZE;
        if (page_add(pc, index + i, buffer + from, length, &err) == NULL)
            break;
    }
    secure_zero(buffer, bytes);         /* file bytes, perhaps plain text (K826) */
    kfree(buffer);
    return n < 0 ? (int)n : 0;
}

/* ---------------------------------------------------------- lifetime -- */

/* Close a cache's opens and free it: everything written back that can
 * be, every page cleared and freed. No locks held; nobody else can reach
 * it (off the registry). */
static void destroy(struct page_cache *pc)
{
    mutex_lock(&pc->lock);
    KASSERT(list_empty(&pc->mappings));
    /* Only a kept cache dropped on purpose (over the budget, a disk
     * gone, a forced unmount, power-off) comes here with changed pages:
     * every other one is kept instead (K372). They are tried once more. */
    size_t lost = 0;
    while (!list_empty(&pc->lru)) {
        struct cache_page *cp = list_entry(pc->lru.next, struct cache_page, lru_node);
        if (write_back(pc, cp) < 0)
            lost++;
        page_free(pc, cp, true);
    }
    mutex_unlock(&pc->lock);
    if (lost > 0)
        klog_fail("page cache: %s: %lu KiB of changes made through a mapping could not be "
                  "written - that data is lost (%s)", cache_path(pc),
                  (unsigned long)(lost * (PAGE_SIZE / 1024)),
                  pc->lost_reason != NULL ? pc->lost_reason : "dropped");
    else if (pc->failing)
        klog_info("page cache: %s: the kept changes were written after all", cache_path(pc));
    vfs_close(pc->reader);
    if (pc->writer != NULL)
        vfs_close(pc->writer);
    kfree(pc->relative);
    kfree(pc);
}

/* Destroy every cache on `gone` (linked by idle_node). No locks held. */
static void destroy_all(struct list_node *gone)
{
    while (!list_empty(gone)) {
        struct page_cache *pc = list_entry(gone->next, struct page_cache, idle_node);
        list_remove(&pc->idle_node);
        destroy(pc);
    }
}

/* Keep the idle caches within their budget: the least recently used go
 * first (onto `gone`), and any that reclaiming emptied. registry_lock
 * held. */
static void trim_idle_locked(struct list_node *gone)
{
    size_t pages = 0;
    list_for_each_safe(link, &idle_list) {
        struct page_cache *pc = list_entry(link, struct page_cache, idle_node);
        if (pc->pages == 0) {
            unregister_locked(pc);
            list_push_back(gone, &pc->idle_node);
        } else {
            pages += pc->pages;
        }
    }
    size_t budget = idle_budget();
    while (!list_empty(&idle_list) && (idle_count > PAGE_CACHE_IDLE_FILES || pages > budget)) {
        struct page_cache *oldest = list_entry(idle_list.next, struct page_cache, idle_node);
        pages -= oldest->pages;
        unregister_locked(oldest);
        list_push_back(gone, &oldest->idle_node);
    }
}

/* Keep the kept caches within their budget: the oldest failures go
 * (onto `gone`, to be destroyed - their changes lost, loudly). Only
 * caches on the kept list: nobody uses them. registry_lock held. */
static void trim_kept_locked(struct list_node *gone)
{
    size_t budget = kept_budget();
    while (kept_pages_total > budget && !list_empty(&kept_list)) {
        struct page_cache *oldest = list_entry(kept_list.next, struct page_cache, idle_node);
        oldest->lost_reason = "over the memory kept for writes that failed";
        unregister_locked(oldest);
        list_push_back(gone, &oldest->idle_node);
    }
}

/* Put pc (no references, dirty) on the kept list, in the order of its
 * first failure. registry_lock held. */
static void keep_locked(struct page_cache *pc)
{
    KASSERT(pc->references == 0 && !pc->kept && !pc->idle);
    if (pc->kept_order == 0)
        pc->kept_order = ++kept_order_next;
    struct list_node *before = &kept_list;      /* insert before this */
    list_for_each(link, &kept_list) {
        if (list_entry(link, struct page_cache, idle_node)->kept_order > pc->kept_order) {
            before = link;
            break;
        }
    }
    list_insert_before(before, &pc->idle_node);    /* (the head: at the end) */
    pc->kept = true;
    pc->kept_pages = pc->dirty_pages;
    kept_pages_total += pc->kept_pages;
}

/* Tests only (K825): an error in place of reading a new cache's size. */
static int (*fresh_size_hook)(void);

void page_cache_set_size_hook_for_tests(int (*hook)(void))
{
    fresh_size_hook = hook;
}

/* A cache found registered, for page_cache_get: once its maker has read
 * its size (its lock), usable - or broken (K825), then given back. */
static int usable(struct page_cache *pc, struct page_cache **out)
{
    mutex_lock(&pc->lock);
    int broken = pc->broken;
    mutex_unlock(&pc->lock);
    if (broken < 0) {
        page_cache_put(pc);
        return broken;
    }
    *out = pc;
    return 0;
}

int page_cache_get(struct vfs_file *file, struct page_cache **out)
{
    if (file->type != FILE_TYPE_FILE)
        return -EINVAL;
    /* FILE_FROM_MEDIA (K4) promises the disk's bytes: a mapping would give
     * the cache's (and fill the cache from this open) - refused. */
    if (file->flags & FILE_FROM_MEDIA)
        return -EINVAL;
    struct page_cache *pc = page_cache_find(file);
    if (pc != NULL)
        return usable(pc, out);
    /* Make one outside the registry lock (its own open of the file needs
     * the file system), then insert it - unless another thread was
     * quicker. */
    struct page_cache *fresh = kzalloc(sizeof *fresh);
    if (fresh == NULL)
        return -ENOMEM;
    struct vfs_file *reader = NULL;
    if (vfs_open_for_cache(file, false, &reader, &fresh->relative) < 0) {
        /* (A file renamed or deleted while open, where the driver allows
         * that: the cache reads through this open then, and is never kept
         * idle - the open is the caller's.) */
        kobject_get(&file->object);
        reader = file;
        fresh->relative = NULL;
    }
    fresh->own_reader = reader != file;
    fresh->reader = reader;
    fresh->fs = file->fs;
    fresh->id = vfs_file_identity(file);
    fresh->references = 1;
    fresh->serial = futex_object_serial();
    mutex_init(&fresh->lock, "page cache");
    list_init(&fresh->lru);
    fresh->last_read_end = UINT64_MAX;
    list_init(&fresh->mappings);
    list_node_init(&fresh->registry_node);
    list_node_init(&fresh->idle_node);

    /* Locked before anyone can find it: its size is read first. */
    mutex_lock(&fresh->lock);
    mutex_lock(&registry_lock);
    registry_init_locked();
    pc = registry_find_locked(fresh->fs, fresh->id);
    if (pc != NULL) {
        take_locked(pc);
    } else {
        list_push_back(registry_bucket(fresh->fs, fresh->id), &fresh->registry_node);
        __atomic_add_fetch(&cache_count, 1, __ATOMIC_RELAXED);
    }
    mutex_unlock(&registry_lock);
    if (pc != NULL) {
        mutex_unlock(&fresh->lock);
        vfs_close(fresh->reader);
        kfree(fresh->relative);
        kfree(fresh);
        return usable(pc, out);
    }
    /* The size, now that it is registered: every write and truncate of
     * the file from now on finds the cache (and waits for this lock), and
     * every one before shows in this size. */
    struct file_info info;
    int err = fresh_size_hook != NULL ? fresh_size_hook() : 0;
    if (err == 0)
        err = vfs_fstat(fresh->reader, &info);
    if (err == 0) {
        fresh->size = info.size;
    } else {
        /* Size 0 would read as an empty file to anyone who found the
         * cache meanwhile (K825): off the registry, so no one else finds
         * it, and broken for those who did. */
        fresh->broken = err < 0 ? err : -EIO;
        mutex_lock(&registry_lock);
        unregister_locked(fresh);
        mutex_unlock(&registry_lock);
    }
    mutex_unlock(&fresh->lock);
    if (err < 0) {
        page_cache_put(fresh);          /* (no pages: never kept idle) */
        return err;
    }
    *out = fresh;
    return 0;
}

struct page_cache *page_cache_find(struct vfs_file *file)
{
    /* No cache at all yet: a racy peek is fine - a cache made a moment
     * from now reads the file's size after it is registered. */
    if (__atomic_load_n(&cache_count, __ATOMIC_RELAXED) == 0)
        return NULL;
    uint64_t id = vfs_file_identity(file);
    mutex_lock(&registry_lock);
    struct page_cache *pc = NULL;
    if (registry_ready) {
        pc = registry_find_locked(file->fs, id);
        if (pc != NULL)
            take_locked(pc);
    }
    mutex_unlock(&registry_lock);
    return pc;
}

struct filesystem *page_cache_place(const struct page_cache *pc, const char **relative_out)
{
    *relative_out = pc->relative;
    return pc->fs;
}

uint64_t page_cache_serial(const struct page_cache *pc)
{
    return pc->serial;              /* fixed from its making on */
}

void page_cache_hold(struct page_cache *pc)
{
    mutex_lock(&registry_lock);
    KASSERT(pc->references > 0);
    pc->references++;
    mutex_unlock(&registry_lock);
}

/* May a cache nobody uses any more be kept? Only one of a file on a disk
 * (a RAM file system's files are in memory already), with its own read-
 * only open, nothing to write back and something to keep. (registry_lock
 * held and no references: only reclaiming, under that lock, touches it.) */
static bool may_idle(const struct page_cache *pc)
{
    return pc->own_reader && pc->fs->device != NULL && pc->writer == NULL &&
           pc->dirty_pages == 0 && pc->pages > 0 && list_empty(&pc->mappings);
}

/*
 * A cache about to be kept (K372) writes back through an open of a
 * program's - which would keep that open, and the file locks it holds,
 * alive for as long as the cache is kept. So it takes an open of its own
 * for writing (the kernel's, as its reader is) and lets the program's go.
 * Called with a reference held and no lock. If the file can't be opened
 * again (renamed or deleted while open, where the driver allows that),
 * the program's open stays.
 */
static void take_own_writer(struct page_cache *pc)
{
    mutex_lock(&pc->lock);
    struct vfs_file *program_writer = pc->own_writer ? NULL : pc->writer;
    if (program_writer != NULL)
        kobject_get(&program_writer->object);
    mutex_unlock(&pc->lock);
    if (program_writer == NULL)
        return;
    struct vfs_file *own = NULL;
    int err = vfs_open_for_cache(program_writer, true, &own, NULL);
    struct vfs_file *drop = NULL;
    mutex_lock(&pc->lock);
    if (err == 0 && pc->writer == program_writer && !pc->own_writer) {
        drop = pc->writer;              /* the cache's reference to it */
        pc->writer = own;
        pc->own_writer = true;
        own = NULL;
    }
    mutex_unlock(&pc->lock);
    if (err < 0)
        klog_warn("page cache: %s: can't open it again to keep its changes (%s); the "
                  "program's open of it stays open meanwhile", cache_path(pc), error_name(err));
    if (own != NULL)
        vfs_close(own);
    if (drop != NULL)
        vfs_close(drop);                /* (the last: its close syncs this cache) */
    vfs_close(program_writer);
}

void page_cache_put(struct page_cache *pc)
{
    struct list_node gone = LIST_INIT(gone);
    bool retry = false;
    mutex_lock(&registry_lock);
    KASSERT(pc->references > 0);
    if (--pc->references == 0) {
        KASSERT(!pc->idle && !pc->kept);
        if (pc->dirty_pages == 0) {
            pc->kept_order = 0;         /* (a failure after this is new) */
            pc->put_retried = false;
        }
        if (may_idle(pc)) {
            pc->idle = true;
            list_push_back(&idle_list, &pc->idle_node);     /* the newest */
            idle_count++;
        } else if (pc->dirty_pages > 0 && !pc->put_retried &&
                   (!pc->swap_tried || !pc->failing)) {
            /*
             * Changes still to write and nobody left to sync them. Never
             * drop them (K372): first take an open of the cache's own to
             * write through and try once more - outside this lock, with
             * a reference again, so the decision below is made again.
             */
            pc->references = 1;
            pc->put_retried = true;
            retry = true;
        } else if (pc->dirty_pages > 0) {
            /* Tried, and the file system still refuses them: KEPT, found
             * again by the next open, retried by every sync, within the
             * budget (the oldest failures beyond it are lost, loudly). */
            pc->put_retried = false;
            keep_locked(pc);
            trim_kept_locked(&gone);
        } else {
            unregister_locked(pc);
            list_push_back(&gone, &pc->idle_node);
        }
        trim_idle_locked(&gone);
    }
    mutex_unlock(&registry_lock);
    /* Off the registry: nobody can find them any more, so they are ours
     * alone - but for reclaim, which reaches their pages through the age
     * lists and only ever TRIES their lock: destroy takes it before it
     * frees a page, and frees the cache only once every page is off the
     * lists (AGING ACROSS FILES). */
    destroy_all(&gone);
    if (retry) {
        if (!pc->swap_tried) {
            pc->swap_tried = true;      /* (ours alone: the only reference) */
            take_own_writer(pc);
        }
        page_cache_flush(pc);           /* (a failure is kept in write_error) */
        page_cache_put(pc);
    }
}

size_t page_cache_drop_idle(struct filesystem *fs,
                            bool (*match)(const char *relative, void *arg), void *arg)
{
    struct list_node gone = LIST_INIT(gone);
    size_t dropped = 0;
    mutex_lock(&registry_lock);
    list_for_each_safe(link, &idle_list) {
        struct page_cache *pc = list_entry(link, struct page_cache, idle_node);
        if ((fs != NULL && pc->fs != fs) ||
            (match != NULL && (pc->relative == NULL || !match(pc->relative, arg))))
            continue;
        unregister_locked(pc);
        list_push_back(&gone, &pc->idle_node);
        dropped++;
    }
    mutex_unlock(&registry_lock);
    destroy_all(&gone);
    return dropped;
}

size_t page_cache_discard_kept(struct filesystem *fs, const char *reason)
{
    struct list_node gone = LIST_INIT(gone);
    size_t dropped = 0;
    mutex_lock(&registry_lock);
    list_for_each_safe(link, &kept_list) {
        struct page_cache *pc = list_entry(link, struct page_cache, idle_node);
        if (fs != NULL && pc->fs != fs)
            continue;
        pc->lost_reason = reason;
        unregister_locked(pc);
        list_push_back(&gone, &pc->idle_node);
        dropped++;
    }
    mutex_unlock(&registry_lock);
    destroy_all(&gone);                 /* (each says what it lost) */
    return dropped;
}

size_t page_cache_kept_pages(const struct filesystem *fs)
{
    mutex_lock(&registry_lock);
    size_t pages = 0;
    list_for_each(link, &kept_list) {
        struct page_cache *pc = list_entry(link, struct page_cache, idle_node);
        if (fs == NULL || pc->fs == fs)
            pages += pc->kept_pages;
    }
    mutex_unlock(&registry_lock);
    return pages;
}

/* ---------------------------------------------------------------- VFS -- */

long page_cache_read(struct page_cache *pc, uint64_t offset, void *buffer, size_t size)
{
    KASSERT(buffer != NULL || size == 0);
    mutex_lock(&pc->lock);
    if (pc->broken < 0) {
        int broken = pc->broken;
        mutex_unlock(&pc->lock);
        return broken;
    }
    /* Bounds first, by subtraction, so nothing below can wrap around or
     * overflow `done` (G1, from an outside review): nothing at or past
     * the end; never past the end of the file; never more than a long
     * can count. */
    if (offset >= pc->size) {
        mutex_unlock(&pc->lock);
        return 0;
    }
    if (size > pc->size - offset)
        size = (size_t)(pc->size - offset);
    if (size > (size_t)LONG_MAX)
        size = (size_t)LONG_MAX;
    long done = 0;
    int err = 0;
    /* The lock is held throughout (fills read under it; a truncation
     * needs it), so the size can't change; the second check stays as a
     * guard, and offset + done <= offset + size <= the size can't wrap. */
    while ((size_t)done < size && offset + (uint64_t)done < pc->size) {
        uint64_t at = offset + (uint64_t)done;
        uint64_t index = at / PAGE_SIZE;
        if (page_find(pc, index) == NULL) {
            /* offset + size <= pc->size (above): no wrap. */
            err = fill_run(pc, index, (offset + size - 1) / PAGE_SIZE);
            if (err < 0)
                break;
        }
        struct cache_page *cp = page_get(pc, index, &err);
        if (cp == NULL)
            break;
        /* One use per page however it is read: a read that only goes on
         * where the last one stopped, inside the same page, is the same
         * use (a program reading a page in small pieces would otherwise
         * "use" it again with each piece). A read that starts anywhere
         * else - a small file read whole again, from 0 - is a new use.
         * Linux keeps the previous read's position for the same reason
         * (mm/filemap.c). */
        if (!(at == pc->last_read_end && at % PAGE_SIZE != 0))
            page_used(cp);
        size_t in_page = PAGE_SIZE - (size_t)(at % PAGE_SIZE);
        size_t n = size - (size_t)done;
        if (n > in_page)
            n = in_page;
        if (n > pc->size - at)
            n = (size_t)(pc->size - at);
        memcpy((uint8_t *)buffer + done, (const uint8_t *)phys_to_virt(cp->frame) +
               at % PAGE_SIZE, n);
        done += (long)n;
        pc->last_read_end = at + n;
    }
    mutex_unlock(&pc->lock);
    return done > 0 || err == 0 ? done : err;
}

void page_cache_lock(struct page_cache *pc)
{
    mutex_lock(&pc->lock);
}

void page_cache_unlock(struct page_cache *pc)
{
    mutex_unlock(&pc->lock);
}

/*
 * The file grows past `old` bytes. A shared writable mapping may store
 * anywhere in the last page, past the end of the file too; those bytes
 * were never file content, and the disk has zeros there. Growing would
 * make them file content in the cache (and on disk at the next write-
 * back), so they are zeroed first, to the end of that page - as Linux's
 * pagecache_isize_extended does (audit MM-6). The bytes of the write that
 * grows the file are copied in after this.
 */
static void zero_past_old_end(struct page_cache *pc, uint64_t old, uint64_t size)
{
    if (size <= old || old % PAGE_SIZE == 0)
        return;
    struct cache_page *cp = page_find(pc, old / PAGE_SIZE);
    if (cp != NULL)
        memset((uint8_t *)phys_to_virt(cp->frame) + old % PAGE_SIZE, 0,
               PAGE_SIZE - old % PAGE_SIZE);
}

void page_cache_wrote_locked(struct page_cache *pc, uint64_t offset, const void *data,
                             size_t size)
{
    KASSERT(mutex_is_held_by_me(&pc->lock));
    zero_past_old_end(pc, pc->size, offset + size);
    /* The file system has the bytes; the pages we hold must too. Pages we
     * don't hold will be read from the file when needed. */
    for (size_t done = 0; done < size;) {
        uint64_t at = offset + done;
        size_t n = PAGE_SIZE - (size_t)(at % PAGE_SIZE);
        if (n > size - done)
            n = size - done;
        struct cache_page *cp = page_find(pc, at / PAGE_SIZE);
        if (cp != NULL)
            memcpy((uint8_t *)phys_to_virt(cp->frame) + at % PAGE_SIZE,
                   (const uint8_t *)data + done, n);
        done += n;
    }
    if (offset + size > pc->size)
        pc->size = offset + size;
}

void page_cache_truncated_locked(struct page_cache *pc, uint64_t size)
{
    KASSERT(mutex_is_held_by_me(&pc->lock));
    zero_past_old_end(pc, pc->size, size);
    uint64_t first_gone = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
    list_for_each_safe(link, &pc->lru) {
        struct cache_page *cp = list_entry(link, struct cache_page, lru_node);
        if (cp->index >= first_gone) {
            /* Past the new end: its mappings go (a later touch there
             * finds no file and fails), its changes with it. */
            unmap_everywhere(pc, cp, NULL);
            set_dirty(pc, cp, false);
            page_free(pc, cp, true);
        } else if (cp->index == size / PAGE_SIZE && size % PAGE_SIZE != 0) {
            /* The last page: what lies beyond the end reads as zeroes. */
            memset((uint8_t *)phys_to_virt(cp->frame) + size % PAGE_SIZE, 0,
                   PAGE_SIZE - size % PAGE_SIZE);
        }
    }
    pc->size = size;
}

/* For harvest callbacks: mark the cache page behind a dirty entry. */
struct harvest {
    struct page_cache *pc;
    struct vm_region  *r;
};

static void note_dirty(const struct vmm_page_info *info, void *context)
{
    struct harvest *h = context;
    if (!(info->flags & VMM_SHARED))
        return;                         /* (a shared region has no others) */
    uint64_t index = h->r->offset + (info->va - h->r->start) / PAGE_SIZE;
    struct cache_page *cp = page_find(h->pc, index);
    if (cp != NULL && cp->frame == info->pa)
        set_dirty(h->pc, cp, true);
}

/* Collect the dirty bits of r's pages in [va, va + pages). */
static void harvest_region(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                           size_t pages)
{
    if (!r->shared)
        return;
    struct harvest h = { pc, r };
    vmm_harvest_dirty(r->space, va, pages, note_dirty, &h);
}

/* Write back the dirty pages with index in [first, first + count). */
static int write_back_range(struct page_cache *pc, uint64_t first, uint64_t count)
{
    int result = 0;
    if (pc->dirty_pages == 0)
        return 0;
    list_for_each(link, &pc->lru) {
        struct cache_page *cp = list_entry(link, struct cache_page, lru_node);
        if (cp->dirty && cp->index >= first && cp->index - first < count &&
            write_back(pc, cp) < 0)
            result = -EIO;
    }
    if (result < 0)
        pc->write_error = result;       /* kept until a sync reports it */
    else if (pc->failing && pc->dirty_pages == 0) {
        pc->failing = false;
        klog_info("page cache: %s: the changes kept after a failed write are written now",
                  cache_path(pc));
    }
    return result;
}

/* A sync's answer: its own failure, or one an unmap left (then cleared:
 * reported once). Under pc->lock. */
static int sync_answer_locked(struct page_cache *pc, int result)
{
    if (result == 0)
        result = pc->write_error;
    pc->write_error = 0;
    return result;
}

/* Write back everything the mappings changed. With `answer`, the caller
 * is the file sync a failure left by an unmap is owed to: it gets it, and
 * it is cleared. Without, only this write-back's own result (K1711: the
 * background flush used to take the report, so the program's next
 * MEMORY_SYNC said 0 for a write that had failed). */
static int sync_cache(struct page_cache *pc, bool answer)
{
    mutex_lock(&pc->lock);
    list_for_each(link, &pc->mappings) {
        struct vm_region *r = list_entry(link, struct vm_region, cache_node);
        harvest_region(pc, r, r->start, r->pages);
    }
    int result = write_back_range(pc, 0, UINT64_MAX);
    if (answer)
        result = sync_answer_locked(pc, result);
    mutex_unlock(&pc->lock);
    return result;
}

int page_cache_sync(struct page_cache *pc)
{
    return sync_cache(pc, true);
}

int page_cache_flush(struct page_cache *pc)
{
    return sync_cache(pc, false);
}

/* For the tests (K451): called by page_cache_sync_all with the number of
 * caches of sync_hook_fs it holds, after it took them and before it syncs
 * any. Set while no sync runs the hook (the test's syncer is its own). */
static page_cache_sync_hook sync_all_hook;
static const struct filesystem *sync_hook_fs;

void page_cache_set_sync_all_hook_for_tests(page_cache_sync_hook hook,
                                            const struct filesystem *fs)
{
    __atomic_store_n(&sync_hook_fs, fs, __ATOMIC_RELEASE);
    __atomic_store_n(&sync_all_hook, hook, __ATOMIC_RELEASE);
}

int page_cache_sync_all(void)
{
    return page_cache_sync_except(NULL);
}

int page_cache_sync_except(bool (*skip)(const struct filesystem *fs))
{
    /* Hold a reference to every cache (under the registry lock), then
     * sync each without it: a sync waits for disks and for cache locks,
     * which a fault holding a cache lock may need the registry for. Idle
     * caches have nothing to write (only one with no changes is kept). */
    mutex_lock(&registry_lock);
    size_t count = registry_ready ? cache_count - idle_count : 0;
    struct page_cache **all = count > 0 ? kcalloc(count, sizeof *all) : NULL;
    size_t taken = 0;
    if (all != NULL) {
        for (int b = 0; b < REGISTRY_BUCKETS; b++) {
            list_for_each(link, &registry[b]) {
                struct page_cache *pc = list_entry(link, struct page_cache, registry_node);
                if (pc->idle || (skip != NULL && skip(pc->fs)))
                    continue;
                /* Kept ones too (K372): every sync tries their changes
                 * again; written, they go at the put. */
                take_locked(pc);
                all[taken++] = pc;
            }
        }
    }
    mutex_unlock(&registry_lock);
    if (count > 0 && all == NULL)
        return -ENOMEM;
    /* (A test may hold us here: every cache taken stays busy until we go
     * on - the window an unmount must answer -EBUSY in.) */
    page_cache_sync_hook hook = __atomic_load_n(&sync_all_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL) {
        const struct filesystem *watched = __atomic_load_n(&sync_hook_fs, __ATOMIC_ACQUIRE);
        size_t of_fs = 0;
        for (size_t i = 0; i < taken; i++)
            of_fs += all[i]->fs == watched;
        hook(of_fs);
    }
    int result = 0;
    for (size_t i = 0; i < taken; i++) {
        if (page_cache_flush(all[i]) < 0)
            result = -EIO;
        page_cache_put(all[i]);
    }
    kfree(all);
    return result;
}

/* ----------------------------------------------------------- mappings -- */

void page_cache_attach(struct page_cache *pc, struct vm_region *r, struct vfs_file *writer)
{
    mutex_lock(&pc->lock);
    list_push_back(&pc->mappings, &r->cache_node);
    if (writer != NULL && pc->writer == NULL) {
        kobject_get(&writer->object);
        pc->writer = writer;
    }
    mutex_unlock(&pc->lock);
}

/*
 * A region's extent is read under pc->lock alone by everything that walks
 * the mappings (unmap_everywhere for eviction, truncation and reclaim;
 * syncs). So a cut or a merge changes the extent and the list in ONE hold
 * of that lock: in between, a page of the cut-off part would be covered
 * by no region on the list, its mapping count would never reach zero, and
 * a still-mapped frame would be freed (audit MM-2).
 */
void page_cache_split_region(struct page_cache *pc, struct vm_region *r, size_t lower,
                             struct vm_region *piece)
{
    mutex_lock(&pc->lock);
    r->pages = lower;
    list_push_back(&pc->mappings, &piece->cache_node);
    mutex_unlock(&pc->lock);
}

void page_cache_merge_regions(struct page_cache *pc, struct vm_region *r,
                              struct vm_region *next)
{
    mutex_lock(&pc->lock);
    r->pages += next->pages;
    list_remove(&next->cache_node);
    mutex_unlock(&pc->lock);
}

void page_cache_detach(struct page_cache *pc, struct vm_region *r)
{
    mutex_lock(&pc->lock);
    list_remove(&r->cache_node);
    mutex_unlock(&pc->lock);
}

/* Map a fresh private copy of cp at va (not mapped there now). */
static int map_private_copy(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                            struct cache_page *cp)
{
    phys_addr_t frame = take_frame(pc, cp);
    if (frame == PHYS_NULL)
        return -ENOMEM;
    memcpy(phys_to_virt(frame), phys_to_virt(cp->frame), PAGE_SIZE);
    int err = vmm_map_page(r->space, va, frame, VMM_USER | VMM_WRITE);
    if (err < 0) {
        secure_zero(phys_to_virt(frame), PAGE_SIZE);    /* the file's bytes (K826) */
        pmm_free_page(frame);
        return err;
    }
    process_memory_account(r->owner, 1, 1);
    user_memory_backed(1);
    user_memory_count_copy();
    return 0;
}

bool page_cache_has(struct page_cache *pc, uint64_t index)
{
    mutex_lock(&pc->lock);
    bool here = page_find(pc, index) != NULL;
    mutex_unlock(&pc->lock);
    return here;
}

/*
 * READ-AHEAD FOR FAULTS (K832). A program that walks through a mapped
 * file faults page after page; reading each on its own costs one disk
 * request per 4 KiB. So a fault that finds its page missing reads a
 * window from it on, in ONE request (fill_run): FAULT_AHEAD_FIRST pages
 * for a fault anywhere, and when a fault comes where the last window
 * ended - the program reads in order - twice the last window, up to
 * FILL_RUN_PAGES (128 KiB). A fault out of order starts small again.
 * Linux grows its read-ahead window the same way (mm/readahead.c; read,
 * not copied); its 128 KiB default is the same size.
 *
 * Only for a file on a device: a RAM file system's "read" is a copy from
 * memory, with no request to save, and a window would only add a buffer
 * and a second copy (measured: a 64-page walk of a /tmp file 1.2 ms ->
 * 1.5 ms with windows).
 */
#define FAULT_AHEAD_FIRST 4

int page_cache_fill(struct page_cache *pc, uint64_t index)
{
    mutex_lock(&pc->lock);
    int err = 0;
    if (pc->broken < 0)
        err = -EIO;
    else if (index * PAGE_SIZE >= ALIGN_UP(pc->size, PAGE_SIZE))
        err = -EFAULT;
    if (err == 0 && pc->fs->device != NULL && page_find(pc, index) == NULL) {
        uint32_t window = FAULT_AHEAD_FIRST;
        if (index == pc->ahead_next && pc->ahead_window != 0)
            window = pc->ahead_window * 2 < FILL_RUN_PAGES ? pc->ahead_window * 2
                                                            : FILL_RUN_PAGES;
        pc->ahead_window = window;
        pc->ahead_next = index + window;
        /* The file system's error is the fault's answer (one read, not
         * a second try page by page); a window that was not read at all
         * (one page, or no memory for the buffer) leaves it to page_get. */
        int ahead = fill_run(pc, index, index + window - 1);
        if (ahead < 0)
            err = ahead == -ENOMEM ? -ENOMEM : -EIO;
    }
    if (err == 0 && page_get(pc, index, &err) == NULL)
        err = err == -ENOMEM ? -ENOMEM : -EIO;     /* as page_cache_fault says */
    mutex_unlock(&pc->lock);
    return err;
}

/*
 * FAULT-AROUND (K832). Once a fault has mapped its page, the cached pages
 * next to it - in the same aligned block of FAULT_AROUND_PAGES (64 KiB,
 * one page table), inside the region and the file - are mapped too, the
 * same way, so a program reading through a cached file faults once per
 * block, not once per page. Only pages already cached: nothing is read
 * for them. Nothing here can fail the fault: a neighbour that can't be
 * mapped (a page table can't be had) just stays for its own fault.
 * (Linux's fault-around, mm/filemap.c filemap_map_pages, maps 16 pages
 * the same way; read, not copied.) Called with pc->lock held.
 */
#define FAULT_AROUND_PAGES 16

static void map_around(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                       unsigned map_flags)
{
    uintptr_t block = ALIGN_DOWN(va, FAULT_AROUND_PAGES * PAGE_SIZE);
    uintptr_t region_end = r->start + r->pages * PAGE_SIZE;
    uint64_t file_pages = ALIGN_UP(pc->size, PAGE_SIZE) / PAGE_SIZE;
    for (size_t i = 0; i < FAULT_AROUND_PAGES; i++) {
        uintptr_t at = block + i * PAGE_SIZE;
        if (at == va || at < r->start || at >= region_end)
            continue;
        uint64_t index = r->offset + (at - r->start) / PAGE_SIZE;
        if (index >= file_pages)
            break;                      /* the rest is past the file's end */
        struct cache_page *cp = page_find(pc, index);
        if (cp == NULL || vmm_query(r->space, at, NULL, NULL))
            continue;                   /* not cached, or mapped already */
        if (vmm_map_page(r->space, at, cp->frame, map_flags) < 0)
            break;
        cp->mapcount++;
        process_memory_account(r->owner, 0, 1);
    }
}

int page_cache_fault(struct page_cache *pc, struct vm_region *r, uintptr_t va, bool write)
{
    uint64_t index = r->offset + (va - r->start) / PAGE_SIZE;
    mutex_lock(&pc->lock);
    if (pc->broken < 0) {
        mutex_unlock(&pc->lock);
        return -EIO;                    /* its size was never known (K825) */
    }
    int err = 0;
    phys_addr_t present;
    unsigned flags;
    if (vmm_query(r->space, va, &present, &flags)) {
        /* Mapped already. Allowed now (another thread got here first, or
         * the TLB was out of date)? Then just retry. */
        if (!write || (flags & VMM_WRITE)) {
            mutex_unlock(&pc->lock);
            return 0;
        }
        /* A write to a cache page in a private mapping: copy-on-write. */
        struct cache_page *cp = page_find(pc, index);
        if (r->shared || !(flags & VMM_SHARED) || cp == NULL || cp->frame != present) {
            mutex_unlock(&pc->lock);
            return -EFAULT;
        }
        phys_addr_t frame = take_frame(pc, cp);
        if (frame == PHYS_NULL) {
            mutex_unlock(&pc->lock);
            return -ENOMEM;
        }
        memcpy(phys_to_virt(frame), phys_to_virt(cp->frame), PAGE_SIZE);
        if (vmm_replace_page(r->space, va, cp->frame, frame, VMM_USER | VMM_WRITE, NULL) == 0) {
            cp->mapcount--;
            process_memory_account(r->owner, 1, 0);
            user_memory_backed(1);
            user_memory_count_copy();
        } else {
            secure_zero(phys_to_virt(frame), PAGE_SIZE);    /* the copy (K826) */
            pmm_free_page(frame);       /* (can't happen under our lock) */
        }
        mutex_unlock(&pc->lock);
        return 0;
    }

    if (index * PAGE_SIZE >= ALIGN_UP(pc->size, PAGE_SIZE)) {
        mutex_unlock(&pc->lock);
        return -EFAULT;                 /* wholly past the end of the file */
    }
    struct cache_page *cp = page_get(pc, index, &err);
    if (cp == NULL) {
        mutex_unlock(&pc->lock);
        return err == -ENOMEM ? -ENOMEM : -EIO;
    }
    page_used(cp);
    if (write && !r->shared) {
        err = map_private_copy(pc, r, va, cp);
    } else {
        /* Executable only for a program's own text (K90): SYS_MEMORY
         * never maps a file executable (K92). */
        unsigned map_flags = VMM_USER | VMM_SHARED |
                             (r->shared && (r->prot & MEMORY_WRITE) ? VMM_WRITE : 0) |
                             (r->image && (r->prot & MEMORY_EXEC) ? VMM_EXEC : 0);
        err = vmm_map_page(r->space, va, cp->frame, map_flags);
        if (err == 0) {
            cp->mapcount++;
            process_memory_account(r->owner, 0, 1);
            map_around(pc, r, va, map_flags);
        }
    }
    if (err == 0)
        user_memory_count_fault();
    mutex_unlock(&pc->lock);
    return err;
}

struct unmapping {
    struct page_cache *pc;
    struct vm_region  *r;
    int64_t            private_freed;
    int64_t            mapped_gone;
};

static void unmapped_page(const struct vmm_page_info *info, void *context)
{
    struct unmapping *u = context;
    u->mapped_gone++;
    if (!(info->flags & VMM_SHARED)) {
        /* A private copy of a file page: wiped like the cache's own pages
         * (K826: a file on an encrypted volume leaves no plain text in
         * free memory). */
        secure_zero(phys_to_virt(info->pa), PAGE_SIZE);
        pmm_free_page(info->pa);
        u->private_freed++;
        return;
    }
    uint64_t index = u->r->offset + (info->va - u->r->start) / PAGE_SIZE;
    struct cache_page *cp = page_find(u->pc, index);
    KASSERT(cp != NULL && cp->frame == info->pa && cp->mapcount > 0);
    cp->mapcount--;
    if (info->dirty && u->r->shared)
        set_dirty(u->pc, cp, true);
}

int page_cache_unmap_range(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                           size_t pages)
{
    struct unmapping u = { pc, r, 0, 0 };
    mutex_lock(&pc->lock);
    vmm_unmap_range_each(r->space, va, pages, unmapped_page, &u);
    int result = 0;
    if (r->shared)
        result = write_back_range(pc, r->offset + (va - r->start) / PAGE_SIZE, pages);
    mutex_unlock(&pc->lock);
    process_memory_account(r->owner, -u.private_freed, -u.mapped_gone);
    user_memory_backed(-u.private_freed);
    return result;
}

int page_cache_sync_range(struct page_cache *pc, struct vm_region *r, uintptr_t va,
                          size_t pages)
{
    if (!r->shared)
        return 0;
    mutex_lock(&pc->lock);
    harvest_region(pc, r, va, pages);
    int result = sync_answer_locked(pc, write_back_range(pc, r->offset +
                                                              (va - r->start) / PAGE_SIZE,
                                                         pages));
    mutex_unlock(&pc->lock);
    return result;
}

/* ----------------------------------------------------- memory pressure -- */

/*
 * MAPPED PAGES IN BATCHES (K830)
 * Taking a mapped page back means making every CPU that runs one of its
 * programs forget it - an interrupt to each and a wait. One per page made
 * reclaim hold its locks (the registry's among them) for as many
 * round-trips as pages. So mapped pages are unmapped without that
 * (vmm_unmap_if_batched), RECLAIM_BATCH of them, then one flush for all,
 * and only then are their frames wiped and freed. The flush comes before
 * pc->lock is let go: until it, a CPU may still read a page through a
 * stale entry, and nobody may map it again meanwhile (fault would give a
 * fresh frame that the stale reader would not see written).
 */
#define RECLAIM_BATCH 64

struct reclaim_batch {
    struct vmm_unmap_batch tlb;
    size_t                 count;
    phys_addr_t            frames[RECLAIM_BATCH];
};

/* The flush, then the frames wiped (an encrypted volume's plain text) and
 * freed. */
static void reclaim_batch_finish(struct reclaim_batch *b)
{
    vmm_unmap_batch_flush(&b->tlb);
    for (size_t i = 0; i < b->count; i++) {
        secure_zero(phys_to_virt(b->frames[i]), PAGE_SIZE);
        pmm_free_page(b->frames[i]);
    }
    b->count = 0;
}

/* How many list moves one hold of age_lock makes at most (balancing the
 * lists runs with preemption off). */
#define AGE_CHUNK 64

/* Move pages from the active list's head to the inactive tail - while the
 * active list is the longer, or (`refill`) while the inactive list is
 * empty - a referenced one goes round the active list once more instead.
 * At most AGE_CHUNK moves. age_lock held. */
static void age_balance_locked(bool refill)
{
    for (int moves = 0; moves < AGE_CHUNK && !list_empty(&active_list); moves++) {
        if (!(active_count > inactive_count || (refill && inactive_count == 0)))
            break;
        struct cache_page *cp = list_entry(active_list.next, struct cache_page, age_node);
        list_remove(&cp->age_node);
        if (__atomic_exchange_n(&cp->referenced, 0, __ATOMIC_RELAXED)) {
            list_push_back(&active_list, &cp->age_node);
            continue;
        }
        cp->active = false;
        active_count--;
        list_push_back(&inactive_list, &cp->age_node);
        inactive_count++;
    }
}

/* Pages one reclaim call looks at, at most, for each page it is asked for
 * (and AGE_CHUNK more). */
#define RECLAIM_LOOK 32

/* One reclaim walk's state: the cache whose lock it holds, and the mapped
 * pages of that cache waiting for their flush. */
struct reclaim_walk {
    struct page_cache  *held;
    struct reclaim_batch batch;
};

/* Done with the held cache: its batch flushed and freed, its lock let go.
 * (The flush comes first: until it, a stale entry may still read a page.) */
static void walk_let_go(struct reclaim_walk *w)
{
    if (w->held == NULL)
        return;
    reclaim_batch_finish(&w->batch);
    mutex_unlock(&w->held->lock);
    w->held = NULL;
}

/* What walk_next found. */
#define WALK_EMPTY ((struct cache_page *)NULL)          /* nothing left */
#define WALK_SKIP  ((struct cache_page *)(uintptr_t)1)  /* look again   */

/*
 * Look at the inactive list's oldest page. Referenced since last time: it
 * moves to the active list (WALK_SKIP). Its cache busy: WALK_SKIP. Else
 * the page, with its cache's lock held (w->held). A page looked at is
 * moved to the inactive tail first, so one that must stay (dirty, mapped,
 * its cache busy) is not met again before the others. WALK_EMPTY when
 * both lists are empty.
 */
static struct cache_page *walk_next(struct reclaim_walk *w)
{
    struct page_cache *prev = NULL;
    struct cache_page *found = WALK_EMPTY;
    spin_lock(&age_lock);
    age_balance_locked(true);
    if (!list_empty(&inactive_list)) {
        struct cache_page *cp = list_entry(inactive_list.next, struct cache_page, age_node);
        list_remove(&cp->age_node);
        found = WALK_SKIP;
        uint8_t uses = __atomic_exchange_n(&cp->referenced, 0, __ATOMIC_RELAXED);
        if (uses >= 2) {
            cp->active = true;          /* a second chance */
            inactive_count--;
            active_count++;
            list_push_back(&active_list, &cp->age_node);
        } else {
            list_push_back(&inactive_list, &cp->age_node);
            /* The page is on a list, so its cache is alive. Only TRY its
             * lock: the order is pc->lock, then age_lock. */
            if (cp->owner == w->held) {
                found = cp;
            } else if (mutex_trylock(&cp->owner->lock)) {
                prev = w->held;
                w->held = cp->owner;
                found = cp;
            } else if (uses > 0) {
                /* Its cache is busy: it keeps the use it had (a lock taken
                 * elsewhere is no reason to age the page). */
                __atomic_store_n(&cp->referenced, uses, __ATOMIC_RELAXED);
            }
        }
    }
    spin_unlock(&age_lock);
    if (prev != NULL) {
        reclaim_batch_finish(&w->batch);
        mutex_unlock(&prev->lock);
    }
    return found;
}

/* Reclaim calls so far (K845: a page found used is asked once a call).
 * registry_lock. */
static uint32_t reclaim_calls;

/*
 * Give back up to `want` clean pages, oldest first across every file
 * (AGING ACROSS FILES): pages nobody maps first; then, if `mapped`, the
 * mapped ones too (a running program's code, K90 - taking those means it
 * reads them back at once), except those a program used since the last
 * look (their entries' accessed bits, K845), each asked at most once a
 * call - unless `hard`: the last step before a program is warned or ended
 * takes mapped pages used or not (better a page read back). Only the
 * mapped pass touches page tables, and only `mapped` callers have it
 * (never page_cache_shrink, whose caller may hold a page-table lock).
 * registry_lock held (one reclaimer at a time).
 */
static size_t reclaim_locked(size_t want, bool mapped, bool hard)
{
    size_t freed = 0;
    struct reclaim_walk w = { .held = NULL, .batch = { .count = 0 } };
    uint32_t call = ++reclaim_calls;
    if (call == 0)
        call = ++reclaim_calls;         /* 0 means "never" */
    for (int pass = 0; pass < (mapped ? 2 : 1) && freed < want; pass++) {
        /* Each page can be looked at twice: once moved to the active list,
         * once more when it comes back - but never more than RECLAIM_LOOK
         * pages for each one asked for: registry_lock is held throughout,
         * and with most pages mapped or dirty a full walk would be every
         * cached page twice (the caller asks again for more). */
        spin_lock(&age_lock);
        size_t budget = 2 * (inactive_count + active_count);
        spin_unlock(&age_lock);
        if (want <= SIZE_MAX / RECLAIM_LOOK && budget > want * RECLAIM_LOOK + AGE_CHUNK)
            budget = want * RECLAIM_LOOK + AGE_CHUNK;
        while (freed < want && budget-- > 0) {
            struct cache_page *cp = walk_next(&w);
            if (cp == WALK_EMPTY)
                break;
            if (cp == WALK_SKIP)
                continue;
            struct page_cache *pc = w.held;
            if (pass == 1 && !hard && cp->mapcount > 0 &&
                (cp->asked == call || used_through_mappings(pc, cp, &w.batch.tlb))) {
                /* K845: a program used it since the last look - the CPU
                 * marked its entry. Two uses' worth: the next look moves
                 * it to the active list (a running program's code and
                 * data stay; walk_next rotated it to the inactive tail).
                 * Met again in this call (moved back by the balancing),
                 * it is not asked again: its bit was just cleared, and
                 * "not used in the last microseconds" is no evidence. */
                cp->asked = call;
                __atomic_store_n(&cp->referenced, 2, __ATOMIC_RELAXED);
                continue;
            }
            if (cp->dirty || (pass == 0 && cp->mapcount > 0))
                continue;
            if (cp->mapcount == 0) {
                if (evict(pc, cp, false) == 0)
                    freed++;
                continue;
            }
            if (w.batch.count == RECLAIM_BATCH)
                reclaim_batch_finish(&w.batch);
            unmap_everywhere(pc, cp, &w.batch.tlb);
            if (cp->dirty)
                continue;       /* written through a mapping: kept, unmapped */
            w.batch.frames[w.batch.count++] = page_unlist(pc, cp);
            freed++;
        }
    }
    walk_let_go(&w);
    return freed;
}

size_t page_cache_reclaim(size_t want)
{
    mutex_lock(&registry_lock);
    size_t freed = reclaim_locked(want, true, false);
    mutex_unlock(&registry_lock);
    return freed;
}

size_t page_cache_reclaim_hard(size_t want)
{
    mutex_lock(&registry_lock);
    size_t freed = reclaim_locked(want, true, true);
    mutex_unlock(&registry_lock);
    return freed;
}

size_t page_cache_reclaim_unmapped(size_t want)
{
    mutex_lock(&registry_lock);
    size_t freed = reclaim_locked(want, false, false);
    mutex_unlock(&registry_lock);
    return freed;
}

/*
 * RAM is short and the caller may hold any lock (mm/reclaim.c: the page
 * allocator's shortage handler, a ramfs write): give back clean pages
 * nobody maps - never mapped ones (that would mean changing page tables
 * from inside any allocation). Only where this thread may take a mutex,
 * and only TRYING the locks: the thread may hold any of them.
 */
size_t page_cache_shrink(size_t want)
{
    if (!sched_started() || !interrupts_enabled() || this_cpu_preempt_count() != 0)
        return 0;
    if (!mutex_trylock(&registry_lock))
        return 0;
    size_t freed = reclaim_locked(want, false, false);
    mutex_unlock(&registry_lock);
    return freed;
}

size_t page_cache_pages(void)
{
    return __atomic_load_n(&total_pages, __ATOMIC_RELAXED);
}

size_t page_cache_clean_pages(void)
{
    size_t all = __atomic_load_n(&total_pages, __ATOMIC_RELAXED);
    size_t dirty = __atomic_load_n(&total_dirty, __ATOMIC_RELAXED);
    return all > dirty ? all - dirty : 0;
}

size_t page_cache_resident(struct page_cache *pc)
{
    mutex_lock(&pc->lock);
    size_t pages = pc->pages;
    mutex_unlock(&pc->lock);
    return pages;
}

size_t page_cache_count(void)
{
    mutex_lock(&registry_lock);
    size_t count = cache_count - idle_count;
    mutex_unlock(&registry_lock);
    return count;
}

size_t page_cache_idle_count(const struct filesystem *fs)
{
    mutex_lock(&registry_lock);
    size_t count = 0;
    list_for_each(link, &idle_list)
        count += fs == NULL || list_entry(link, struct page_cache, idle_node)->fs == fs;
    mutex_unlock(&registry_lock);
    return count;
}

size_t page_cache_idle_pages(const struct filesystem *fs)
{
    mutex_lock(&registry_lock);
    size_t pages = 0;
    list_for_each(link, &idle_list) {
        struct page_cache *pc = list_entry(link, struct page_cache, idle_node);
        if (fs == NULL || pc->fs == fs)
            pages += pc->pages;
    }
    mutex_unlock(&registry_lock);
    return pages;
}

void page_cache_set_idle_budget_for_tests(size_t pages)
{
    struct list_node gone = LIST_INIT(gone);
    mutex_lock(&registry_lock);
    idle_budget_override = pages;
    trim_idle_locked(&gone);
    mutex_unlock(&registry_lock);
    destroy_all(&gone);
}

bool page_cache_frame_for_tests(struct vfs_file *file, uint64_t index, uint64_t *frame)
{
    struct page_cache *pc = page_cache_find(file);
    if (pc == NULL)
        return false;
    mutex_lock(&pc->lock);
    struct cache_page *cp = page_find(pc, index);
    if (cp != NULL)
        *frame = cp->frame;
    mutex_unlock(&pc->lock);
    page_cache_put(pc);
    return cp != NULL;
}

void page_cache_set_kept_budget_for_tests(size_t pages)
{
    struct list_node gone = LIST_INIT(gone);
    mutex_lock(&registry_lock);
    kept_budget_override = pages;
    trim_kept_locked(&gone);
    mutex_unlock(&registry_lock);
    destroy_all(&gone);
}

int page_cache_write_mapped_for_tests(struct vfs_file *writer, uint64_t offset,
                                      const void *data, size_t size)
{
    if (!(writer->flags & FILE_WRITE) || size == 0)
        return -EINVAL;
    struct page_cache *pc;
    int err = page_cache_get(writer, &pc);
    if (err < 0)
        return err;
    mutex_lock(&pc->lock);
    /* A mapping can only write pages the file reaches into. */
    if (offset > ALIGN_UP(pc->size, PAGE_SIZE) ||
        size > ALIGN_UP(pc->size, PAGE_SIZE) - offset)
        err = -EFAULT;
    if (err == 0 && pc->writer == NULL) {
        kobject_get(&writer->object);   /* as page_cache_attach does */
        pc->writer = writer;
    }
    for (size_t done = 0; err == 0 && done < size;) {
        uint64_t at = offset + done;
        size_t n = PAGE_SIZE - (size_t)(at % PAGE_SIZE);
        if (n > size - done)
            n = size - done;
        struct cache_page *cp = page_get(pc, at / PAGE_SIZE, &err);
        if (cp == NULL)
            break;
        memcpy((uint8_t *)phys_to_virt(cp->frame) + at % PAGE_SIZE,
               (const uint8_t *)data + done, n);
        set_dirty(pc, cp, true);
        done += n;
    }
    mutex_unlock(&pc->lock);
    page_cache_put(pc);
    return err;
}

size_t page_cache_dirty_pages_for_tests(struct vfs_file *file)
{
    struct page_cache *pc = page_cache_find(file);
    if (pc == NULL)
        return 0;
    mutex_lock(&pc->lock);
    size_t dirty = pc->dirty_pages;
    mutex_unlock(&pc->lock);
    page_cache_put(pc);
    return dirty;
}

int page_cache_make_room_keeping_for_tests(struct vfs_file *file, uint64_t index)
{
    struct page_cache *pc = page_cache_find(file);
    if (pc == NULL)
        return -ENOENT;
    mutex_lock(&pc->lock);
    struct cache_page *cp = page_find(pc, index);
    int err = -ENOENT;
    if (cp != NULL) {
        uint64_t frame = cp->frame;
        err = make_room(pc, cp);
        /* The kept page must still be the same record with the same
         * frame (a freed record would not be found, or a new one would
         * have another frame). */
        struct cache_page *after = page_find(pc, index);
        if (after != cp || after->frame != frame)
            err = -EFAULT;
    }
    mutex_unlock(&pc->lock);
    page_cache_put(pc);
    return err;
}

void page_cache_set_file_limit_for_tests(size_t pages)
{
    file_limit = pages == 0 ? PAGE_CACHE_FILE_MAX_PAGES : pages;
}
