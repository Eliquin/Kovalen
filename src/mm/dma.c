/*
 * dma.c - DMA memory for drivers. See dma.h.
 *
 * Every buffer and every mapping is a record in one list. The list is
 * guarded by a spinlock, so without an IOMMU nothing here ever sleeps -
 * exactly as when drivers took pages from the page allocator themselves.
 * With an IOMMU, the mapping calls (iommu_map/unmap) wait for the
 * hardware under the IOMMU's own mutex, always OUTSIDE the spinlock.
 *
 * A RECORD'S STATE (G1b, from an outside review)
 * Because the IOMMU call runs outside the lock, a record has a state:
 *
 *   MAPPING    listed, its iommu_map not finished yet
 *   ACTIVE     mapped: the caller has its device address
 *   UNMAPPING  its iommu_unmap not finished yet
 *
 * A record is listed BEFORE its iommu_map and taken off only AFTER its
 * iommu_unmap has returned, so the clash check of dma_map_phys sees the
 * pages in every state. Before, dma_unmap_phys took its record off first:
 * meanwhile a new mapping of the same pages for the same device passed
 * the check, and its iommu_map ran beside (or before) the old unmap -
 * which then took the new mapping away, or was refused and panicked. And
 * only an ACTIVE record can be freed or unmapped: an unmap that finds its
 * record still MAPPING (or already UNMAPPING) is a driver bug, and says
 * so. An unmap matches its record by the exact device address the map
 * returned (the offset into the first page included) and the size.
 * The statistics count a record from the end of its iommu_map to the end
 * of its iommu_unmap: as long as the device may reach the pages.
 *
 * THE DEVICE ADDRESS
 * It is the physical address, mapped 1:1 in the device's IOMMU domain
 * (iommu.h explains why: translation can be switched off at any moment
 * without a driver noticing, and DMA_32BIT keeps meaning what it says).
 * Only this file and iommu.c know that; everything else uses the address
 * it is given.
 */
#include "mm/dma.h"
#include "lib/sha256.h"         /* secure_zero */
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/iommu_pt.h"
#include "sync/spinlock.h"
#include "lib/errno.h"
#include "lib/list.h"
#include "lib/elf_symbols.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "test/ktest.h"

enum record_kind { RECORD_BUFFER, RECORD_MAPPING };
enum record_state { STATE_MAPPING, STATE_ACTIVE, STATE_UNMAPPING };  /* (above) */

struct record {
    struct list_node node;
    enum record_kind kind;
    enum record_state state;        /* under records_lock                  */
    const struct pci_device *dev;
    phys_addr_t first_page;         /* physical, page aligned               */
    size_t      pages;
    size_t      bytes;              /* what was asked for                   */
    dma_addr_t  device_address;     /* what the caller was given: for a
                                     * mapping, with the offset into its
                                     * first page                          */
};

static struct list_node records = LIST_INIT(records);
static struct spinlock records_lock = SPINLOCK_INIT("dma records");
static struct dma_stats stats;

/*
 * The largest buffer or mapping served (DMA_MAX_BYTES, dma.h). Checked
 * before any arithmetic, so rounding up to pages can't wrap around: a
 * size near SIZE_MAX would otherwise round to a few pages - refused only
 * because that happened to round to 0 (G1, from an outside review).
 */
static bool size_ok(size_t bytes)
{
    return bytes != 0 && bytes <= DMA_MAX_BYTES;
}

/* Whole pages for `bytes` (size_ok already). */
static size_t pages_for(size_t bytes)
{
    return (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
}

/* The device's address for a physical address (see the top). */
static dma_addr_t device_address_of(phys_addr_t phys)
{
    return phys;
}

static void count_failure(void)
{
    uint64_t flags = spin_lock_irqsave(&records_lock);
    stats.failures++;
    spin_unlock_irqrestore(&records_lock, flags);
}

/*
 * The tests' pause (dma.h, dma_set_test_hook): called with no lock held
 * just before each IOMMU call, while the record is MAPPING or UNMAPPING,
 * so a test can hold one caller there and check what others see. Used
 * only while the kernel tests run; one atomic load otherwise.
 */
static dma_test_hook test_hook;

static void at_test_point(enum dma_test_point point, const struct pci_device *dev,
                          dma_addr_t device_address)
{
    dma_test_hook hook = __atomic_load_n(&test_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL && ktest_is_running())
        hook(point, dev, device_address);
}

dma_test_hook dma_set_test_hook(dma_test_hook hook)
{
    KASSERT(hook == NULL || ktest_is_running());
    return __atomic_exchange_n(&test_hook, hook, __ATOMIC_ACQ_REL);
}

/* Do the pages [first, first + pages) overlap a record of `dev`, in any
 * state? (records_lock held) */
static bool clashes_locked(const struct pci_device *dev, phys_addr_t first, size_t pages)
{
    list_for_each(node, &records) {
        struct record *o = list_entry(node, struct record, node);
        if (o->dev == dev && o->first_page < first + pages * PAGE_SIZE &&
            first < o->first_page + o->pages * PAGE_SIZE)
            return true;
    }
    return false;
}

/* The mapping record of `dev` the caller was given `device_address` for,
 * `bytes` long, in any state; NULL if none. (records_lock held) */
static struct record *find_mapping_locked(const struct pci_device *dev,
                                          dma_addr_t device_address, size_t bytes)
{
    list_for_each(node, &records) {
        struct record *r = list_entry(node, struct record, node);
        if (r->kind == RECORD_MAPPING && r->dev == dev &&
            r->device_address == device_address && r->bytes == bytes)
            return r;
    }
    return NULL;
}

static const char *state_name(enum record_state state)
{
    switch (state) {
    case STATE_MAPPING:   return "still being mapped (its map has not returned)";
    case STATE_ACTIVE:    return "mapped";
    case STATE_UNMAPPING: return "already being unmapped";
    }
    return "?";
}

/* Take a record off the list once its iommu_unmap is done, or its
 * iommu_map failed (counted as a failure). */
static void unlist(struct record *r, bool was_active, bool failed)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_remove(&r->node);
    if (was_active && r->kind == RECORD_BUFFER) {
        stats.buffers--;
        stats.buffer_pages -= r->pages;
    } else if (was_active) {
        stats.mappings--;
        stats.mapped_pages -= r->pages;
    }
    if (failed)
        stats.failures++;
    spin_unlock_irqrestore(&records_lock, irq);
}

/* The record's iommu_map is done: ACTIVE and counted. */
static void activate(struct record *r)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    KASSERT(r->state == STATE_MAPPING);
    r->state = STATE_ACTIVE;
    if (r->kind == RECORD_BUFFER) {
        stats.buffers++;
        stats.buffer_pages += r->pages;
    } else {
        stats.mappings++;
        stats.mapped_pages += r->pages;
    }
    spin_unlock_irqrestore(&records_lock, irq);
}

/*
 * NO DEVICE (dma.h, K359): a NULL device is the tests' pretend hardware
 * and is allowed only while the kernel tests or benchmarks run. Anywhere
 * else it is a driver bug: the buffer would be mapped for no device, so
 * behind an IOMMU the real device's DMA to it is refused - silently, and
 * only on machines with the IOMMU on. Refused here instead, with the
 * caller named, so the driver fails to start on every machine and every
 * test run. A refusal, not a panic: the driver already handles a failed
 * allocation, and the rest of the machine keeps running.
 */
static bool device_allowed(const struct pci_device *dev, const char *what, const void *caller)
{
    if (dev != NULL || ktest_is_running())
        return true;
    struct elf_symbol sym;
    if (kernel_symbol_lookup((uint64_t)(uintptr_t)caller, &sym))
        klog_fail("DMA: %s without a device (NULL), called from %.*s+%#lx: refused - only "
                  "the kernel tests' pretend hardware may do that; a driver passes its PCI "
                  "device", what, (int)(sym.name_length < 48 ? sym.name_length : 48), sym.name,
                  sym.offset);
    else
        klog_fail("DMA: %s without a device (NULL), called from %p: refused - only the "
                  "kernel tests' pretend hardware may do that; a driver passes its PCI device",
                  what, caller);
    return false;
}

void *dma_alloc_coherent(const struct pci_device *dev, size_t bytes, unsigned flags,
                         dma_addr_t *device_address)
{
    KASSERT(device_address != NULL);
    *device_address = 0;
    if (!device_allowed(dev, "dma_alloc_coherent", __builtin_return_address(0)) ||
        !size_ok(bytes) || (flags & ~DMA_32BIT) != 0) {
        count_failure();
        return NULL;
    }
    size_t pages = pages_for(bytes);
    struct record *r = kzalloc(sizeof *r);
    /* A 32-bit device gets memory below 4 GiB, searched for there (K824:
     * a single page used to come from a CPU's stash - anywhere - and a
     * high one failed the request with low memory still free). */
    phys_addr_t phys = (flags & DMA_32BIT) ? pmm_alloc_pages_below(pages, 1ull << 32)
                     : pages == 1           ? pmm_alloc_page()
                                            : pmm_alloc_pages(pages);
    if (r == NULL || phys == PHYS_NULL)
        goto fail;
    KASSERT(!(flags & DMA_32BIT) || phys + pages * PAGE_SIZE <= (1ull << 32));
    memset(phys_to_virt(phys), 0, pages * PAGE_SIZE);

    /* Listed (MAPPING) before the IOMMU call, as every record is. The
     * pages are new from the page allocator, so nothing can clash. */
    r->kind = RECORD_BUFFER;
    r->state = STATE_MAPPING;
    r->dev = dev;
    r->first_page = phys;
    r->pages = pages;
    r->bytes = bytes;
    r->device_address = device_address_of(phys);
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_push_back(&records, &r->node);
    spin_unlock_irqrestore(&records_lock, irq);
    at_test_point(DMA_TEST_BEFORE_MAP, dev, r->device_address);
    if (iommu_map(dev, r->device_address, phys, pages,
                  IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE) < 0) {
        unlist(r, false, true);
        pmm_free_pages(phys, pages);
        kfree(r);
        return NULL;
    }
    activate(r);
    *device_address = r->device_address;
    return phys_to_virt(phys);

fail:
    if (phys != PHYS_NULL)
        pmm_free_pages(phys, pages);
    kfree(r);
    count_failure();
    return NULL;
}

void dma_free_coherent(void *virt, size_t bytes)
{
    if (virt == NULL)
        return;
    phys_addr_t phys = virt_to_phys(virt);
    struct record *found = NULL;
    enum record_state state = STATE_ACTIVE;
    size_t found_bytes = 0;
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_for_each(node, &records) {
        struct record *r = list_entry(node, struct record, node);
        if (r->kind == RECORD_BUFFER && r->first_page == phys) {
            found = r;
            break;
        }
    }
    if (found != NULL) {
        state = found->state;
        found_bytes = found->bytes;     /* (read here: a record that is not
                                         * ours to free may go any moment) */
        if (state == STATE_ACTIVE && found->bytes == bytes)
            found->state = STATE_UNMAPPING;     /* stays listed (see the top) */
    }
    spin_unlock_irqrestore(&records_lock, irq);
    if (found == NULL)
        panic("dma_free_coherent: %p is not a DMA buffer", virt);
    if (found_bytes != bytes)
        panic("dma_free_coherent: %p has %zu bytes, not %zu", virt, found_bytes, bytes);
    if (state != STATE_ACTIVE)
        panic("dma_free_coherent: buffer %p is %s", virt, state_name(state));
    /* Out of the device's reach (and out of the IOMMU's caches) before
     * anyone else can get the pages. */
    at_test_point(DMA_TEST_BEFORE_UNMAP, found->dev, found->device_address);
    int unmapped = iommu_unmap(found->dev, found->device_address, found->pages);
    if (unmapped < 0)
        panic("dma_free_coherent: %p was not mapped for its device", virt);
    unlist(found, true, false);
    if (unmapped == IOMMU_UNMAP_UNCONFIRMED) {
        /* The device's IOMMU unit failed: it may still translate to these
         * pages (K1070). They are never given to anyone else - kept for
         * the rest of the boot, counted, said once per buffer. */
        secure_zero(phys_to_virt(phys), found->pages * PAGE_SIZE);   /* (K826) */
        uint64_t irq = spin_lock_irqsave(&records_lock);
        stats.kept_pages += found->pages;
        spin_unlock_irqrestore(&records_lock, irq);
        klog_warn("DMA: %zu page(s) of a freed buffer kept for good: the device's IOMMU unit "
                  "failed, so it may still reach them", found->pages);
        kfree(found);
        return;
    }
    /* What the device read or wrote - a disk's sectors, perhaps an
     * encrypted volume's plain text - leaves no copy in free memory
     * (K826). */
    secure_zero(phys_to_virt(phys), found->pages * PAGE_SIZE);
    pmm_free_pages(phys, found->pages);
    kfree(found);
}

int dma_map_phys(const struct pci_device *dev, phys_addr_t phys, size_t bytes,
                 unsigned direction, dma_addr_t *device_address)
{
    KASSERT(device_address != NULL);
    *device_address = 0;
    if (!device_allowed(dev, "dma_map_phys", __builtin_return_address(0)) ||
        !size_ok(bytes) || direction == 0 || (direction & ~DMA_BIDIRECTIONAL) != 0 ||
        phys == PHYS_NULL || phys > (1ull << 52) - bytes) {
        count_failure();
        return -EINVAL;
    }
    phys_addr_t first = ALIGN_DOWN(phys, PAGE_SIZE);
    size_t pages = pages_for(phys + bytes - first);
    struct record *r = kzalloc(sizeof *r);
    if (r == NULL) {
        count_failure();
        return -ENOMEM;
    }
    r->kind = RECORD_MAPPING;
    r->state = STATE_MAPPING;
    r->dev = dev;
    r->first_page = first;
    r->pages = pages;
    r->bytes = bytes;
    r->device_address = device_address_of(first) + (phys - first);

    /* Refuse a second mapping of the same pages for the same device: the
     * first unmap would take both away. The record goes in (MAPPING)
     * before the IOMMU call, and every record stays listed until its
     * IOMMU call is done, so nobody can race past this check. */
    uint64_t irq = spin_lock_irqsave(&records_lock);
    bool clash = clashes_locked(dev, first, pages);
    if (!clash)
        list_push_back(&records, &r->node);
    spin_unlock_irqrestore(&records_lock, irq);
    if (clash) {
        kfree(r);
        count_failure();
        return -EBUSY;
    }

    unsigned access = IOMMU_ACCESS_READ;
    if (direction & DMA_FROM_DEVICE)
        access |= IOMMU_ACCESS_WRITE;
    at_test_point(DMA_TEST_BEFORE_MAP, dev, r->device_address);
    int err = iommu_map(dev, device_address_of(first), first, pages, access);
    if (err < 0) {
        unlist(r, false, true);
        kfree(r);
        return err;
    }
    *device_address = r->device_address;
    activate(r);
    return 0;
}

int dma_unmap_phys(const struct pci_device *dev, dma_addr_t device_address, size_t bytes)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    struct record *found = find_mapping_locked(dev, device_address, bytes);
    enum record_state state = found != NULL ? found->state : STATE_ACTIVE;
    if (found != NULL && state == STATE_ACTIVE)
        found->state = STATE_UNMAPPING;         /* stays listed (see the top) */
    spin_unlock_irqrestore(&records_lock, irq);
    if (found == NULL)
        panic("dma_unmap_phys: nothing mapped at %#lx (%zu bytes) for this device",
              (unsigned long)device_address, bytes);
    if (state != STATE_ACTIVE)
        panic("dma_unmap_phys: the mapping at %#lx (%zu bytes) is %s",
              (unsigned long)device_address, bytes, state_name(state));
    at_test_point(DMA_TEST_BEFORE_UNMAP, dev, device_address);
    int unmapped = iommu_unmap(dev, device_address_of(found->first_page), found->pages);
    if (unmapped < 0)
        panic("dma_unmap_phys: the IOMMU had no mapping at %#lx",
              (unsigned long)found->first_page);
    unlist(found, true, false);
    int result = 0;
    if (unmapped == IOMMU_UNMAP_UNCONFIRMED) {
        /* The pages are the caller's, not ours to keep - but the unit may
         * still translate to them (iommu.h: they must NEVER be reused), so
         * the caller is told, and must keep them out of circulation for
         * the boot (fresh review r2 of K1070: before, it got them back as
         * if nothing had happened). Said loudly, and counted. */
        uint64_t irq = spin_lock_irqsave(&records_lock);
        stats.unconfirmed_unmaps++;
        spin_unlock_irqrestore(&records_lock, irq);
        klog_fail("DMA: a mapping of %zu page(s) at %#lx was taken out of the tables, but the "
                  "device's IOMMU unit failed and may still reach them; they are kept",
                  found->pages, (unsigned long)found->first_page);
        result = -EIO;
    }
    kfree(found);
    return result;
}

bool dma_is_mapped(const struct pci_device *dev, dma_addr_t device_address, size_t bytes)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    struct record *r = find_mapping_locked(dev, device_address, bytes);
    bool mapped = r != NULL && r->state == STATE_ACTIVE;
    spin_unlock_irqrestore(&records_lock, irq);
    return mapped;
}

void dma_get_stats(struct dma_stats *out)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    *out = stats;
    spin_unlock_irqrestore(&records_lock, irq);
}
