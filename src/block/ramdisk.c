/*
 * ramdisk.c - a disk made of RAM.
 *
 * Useful for testing filesystems without real hardware (the kernel tests
 * format and fill RAM disks), and later for temporary storage. It is a
 * block device like any other, with a cache in front of it - a little
 * wasteful for RAM, but it means tests exercise the real code path.
 *
 * SPARSE: the disk is divided into 4 KiB pages, and a page of RAM is only
 * taken when part of it is first written. Unwritten parts read as zeros.
 * So a 64 MiB RAM disk with 1 MiB of data uses about 1 MiB.
 */
#include "block/block.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "sync/mutex.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define SECTORS_PER_PAGE (PAGE_SIZE / SECTOR_SIZE)
#define RAMDISK_MAX_SECTORS (1ull << 24)        /* 8 GiB */

struct ramdisk {
    struct block_device device;
    struct mutex        lock;
    size_t              page_count;
    phys_addr_t        *pages;                  /* PHYS_NULL: never written */
};

static struct ramdisk *ramdisk_of(struct block_device *dev)
{
    return dev->driver_data;
}

/* The block layer checks every request against the disk's size; checked
 * here again because the page array is indexed with it directly - a
 * caller that goes around the block layer (a test, a future driver) must
 * get an error, not memory past the array. */
static bool in_range(const struct block_device *dev, uint64_t lba, size_t count)
{
    return lba <= dev->sectors && count <= dev->sectors - lba;
}

static int ramdisk_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    struct ramdisk *r = ramdisk_of(dev);
    uint8_t *out = buffer;
    if (!in_range(dev, lba, count))
        return -EINVAL;
    mutex_lock(&r->lock);
    for (size_t i = 0; i < count; i++) {
        uint64_t sector = lba + i;
        phys_addr_t page = r->pages[sector / SECTORS_PER_PAGE];
        if (page == PHYS_NULL)
            memset(out, 0, SECTOR_SIZE);
        else
            memcpy(out, (uint8_t *)phys_to_virt(page) +
                        (sector % SECTORS_PER_PAGE) * SECTOR_SIZE, SECTOR_SIZE);
        out += SECTOR_SIZE;
    }
    mutex_unlock(&r->lock);
    return 0;
}

static int ramdisk_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    struct ramdisk *r = ramdisk_of(dev);
    const uint8_t *in = buffer;
    if (!in_range(dev, lba, count))
        return -EINVAL;
    mutex_lock(&r->lock);
    for (size_t i = 0; i < count; i++) {
        uint64_t sector = lba + i;
        phys_addr_t *page = &r->pages[sector / SECTORS_PER_PAGE];
        if (*page == PHYS_NULL) {
            *page = pmm_alloc_page_zeroed();
            if (*page == PHYS_NULL) {
                mutex_unlock(&r->lock);
                return -ENOSPC;             /* out of RAM = disk full */
            }
        }
        memcpy((uint8_t *)phys_to_virt(*page) + (sector % SECTORS_PER_PAGE) * SECTOR_SIZE,
               in, SECTOR_SIZE);
        in += SECTOR_SIZE;
    }
    mutex_unlock(&r->lock);
    return 0;
}

static const struct block_ops ramdisk_ops = {
    .read = ramdisk_read,
    .write = ramdisk_write,
    .flush = NULL,
};

struct block_device *ramdisk_create(const char *name, uint64_t sectors)
{
    if (sectors == 0 || sectors > RAMDISK_MAX_SECTORS)
        return NULL;
    struct ramdisk *r = kzalloc(sizeof *r);
    if (r == NULL)
        return NULL;
    r->page_count = (size_t)((sectors + SECTORS_PER_PAGE - 1) / SECTORS_PER_PAGE);
    r->pages = kcalloc(r->page_count, sizeof *r->pages);
    if (r->pages == NULL) {
        kfree(r);
        return NULL;
    }
    mutex_init(&r->lock, "ramdisk");
    strlcpy(r->device.name, name, sizeof r->device.name);
    strlcpy(r->device.model, "RAM disk", sizeof r->device.model);
    r->device.sectors = sectors;
    r->device.ops = &ramdisk_ops;
    r->device.bus = BLOCK_BUS_MEMORY;
    r->device.driver_data = r;
    return &r->device;
}

void ramdisk_destroy(struct block_device *dev)
{
    struct ramdisk *r = ramdisk_of(dev);
    KASSERT(dev->ops == &ramdisk_ops);
    /* Still in the device list (a caller that went on after
     * block_unregister refused, -EBUSY): freeing it would leave the list
     * pointing into freed memory, found much later by whoever walks it.
     * Stop here, where the mistake is. (block_register links `node`;
     * block_unregister sets `unregistered`; a disk never registered has
     * a zeroed node.) */
    if (dev->node.next != NULL && !dev->unregistered)
        panic("ramdisk_destroy: %s is still registered - block_unregister failed or was "
              "not called", dev->name);
    /* Never registered but written through the cache (made and
     * formatted, then given up): its cached blocks point at it. */
    if (dev->node.next == NULL)
        block_cache_forget_disk(dev);
    for (size_t i = 0; i < r->page_count; i++)
        if (r->pages[i] != PHYS_NULL)
            pmm_free_page(r->pages[i]);
    kfree(r->pages);
    kfree(r);
}
