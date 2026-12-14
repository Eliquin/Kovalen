/*
 * dma.c - DMA memory for drivers. See dma.h.
 *
 * Every buffer and every mapping is a record in one list. The list is
 * guarded by a spinlock, so without an IOMMU nothing here ever sleeps -
 * exactly as when drivers took pages from the page allocator themselves.
 * With an IOMMU, the mapping calls (iommu_map/unmap) wait for the
 * hardware under the IOMMU's own mutex, always OUTSIDE the spinlock.
 *
 * THE DEVICE ADDRESS
 * It is the physical address, mapped 1:1 in the device's IOMMU domain
 * (iommu.h explains why: translation can be switched off at any moment
 * without a driver noticing, and DMA_32BIT keeps meaning what it says).
 * Only this file and iommu.c know that; everything else uses the address
 * it is given.
 */
#include "mm/dma.h"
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

struct record {
    struct list_node node;
    enum record_kind kind;
    const struct pci_device *dev;
    phys_addr_t first_page;         /* physical, page aligned               */
    size_t      pages;
    size_t      bytes;              /* buffers: what was asked for          */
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
    phys_addr_t phys = pages == 1 ? pmm_alloc_page() : pmm_alloc_pages(pages);
    if (r == NULL || phys == PHYS_NULL)
        goto fail;
    /* A 32-bit device can't reach the buffer: not usable. (The page
     * allocator gives out low memory first, so this is rare.) */
    if ((flags & DMA_32BIT) && phys + pages * PAGE_SIZE > (1ull << 32))
        goto fail;
    memset(phys_to_virt(phys), 0, pages * PAGE_SIZE);
    if (iommu_map(dev, device_address_of(phys), phys, pages,
                  IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE) < 0)
        goto fail;

    r->kind = RECORD_BUFFER;
    r->dev = dev;
    r->first_page = phys;
    r->pages = pages;
    r->bytes = bytes;
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_push_back(&records, &r->node);
    stats.buffers++;
    stats.buffer_pages += pages;
    spin_unlock_irqrestore(&records_lock, irq);
    *device_address = device_address_of(phys);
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
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_for_each(node, &records) {
        struct record *r = list_entry(node, struct record, node);
        if (r->kind == RECORD_BUFFER && r->first_page == phys) {
            found = r;
            break;
        }
    }
    if (found != NULL && found->bytes == bytes) {
        list_remove(&found->node);
        stats.buffers--;
        stats.buffer_pages -= found->pages;
    }
    spin_unlock_irqrestore(&records_lock, irq);
    if (found == NULL)
        panic("dma_free_coherent: %p is not a DMA buffer", virt);
    if (found->bytes != bytes)
        panic("dma_free_coherent: %p has %zu bytes, not %zu", virt, found->bytes, bytes);
    /* Out of the device's reach (and out of the IOMMU's caches) before
     * anyone else can get the pages. */
    if (iommu_unmap(found->dev, device_address_of(phys), found->pages) < 0)
        panic("dma_free_coherent: %p was not mapped for its device", virt);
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
    r->dev = dev;
    r->first_page = first;
    r->pages = pages;
    r->bytes = bytes;

    /* Refuse a second mapping of the same pages for the same device: the
     * first unmap would take both away. The record goes in before the
     * IOMMU call, so two callers can't race past this check. */
    bool clash = false;
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_for_each(node, &records) {
        struct record *o = list_entry(node, struct record, node);
        if (o->dev == dev && o->first_page < first + pages * PAGE_SIZE &&
            first < o->first_page + o->pages * PAGE_SIZE)
            clash = true;
    }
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
    int err = iommu_map(dev, device_address_of(first), first, pages, access);
    irq = spin_lock_irqsave(&records_lock);
    if (err < 0) {
        list_remove(&r->node);
        stats.failures++;
    } else {
        stats.mappings++;
        stats.mapped_pages += pages;
    }
    spin_unlock_irqrestore(&records_lock, irq);
    if (err < 0) {
        kfree(r);
        return err;
    }
    *device_address = device_address_of(phys);
    return 0;
}

void dma_unmap_phys(const struct pci_device *dev, dma_addr_t device_address, size_t bytes)
{
    phys_addr_t first = ALIGN_DOWN(device_address, PAGE_SIZE);
    struct record *found = NULL;
    uint64_t irq = spin_lock_irqsave(&records_lock);
    list_for_each(node, &records) {
        struct record *r = list_entry(node, struct record, node);
        if (r->kind == RECORD_MAPPING && r->dev == dev && r->first_page == first &&
            r->bytes == bytes) {
            found = r;
            break;
        }
    }
    if (found != NULL) {
        list_remove(&found->node);
        stats.mappings--;
        stats.mapped_pages -= found->pages;
    }
    spin_unlock_irqrestore(&records_lock, irq);
    if (found == NULL)
        panic("dma_unmap_phys: nothing mapped at %#lx (%zu bytes) for this device",
              (unsigned long)device_address, bytes);
    if (iommu_unmap(dev, first, found->pages) < 0)
        panic("dma_unmap_phys: the IOMMU had no mapping at %#lx", (unsigned long)first);
    kfree(found);
}

void dma_get_stats(struct dma_stats *out)
{
    uint64_t irq = spin_lock_irqsave(&records_lock);
    *out = stats;
    spin_unlock_irqrestore(&records_lock, irq);
}
