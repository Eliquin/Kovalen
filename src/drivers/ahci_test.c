/*
 * ahci_test.c - tests for the SATA driver, on a real (virtual) disk.
 *
 * These only run on the SCRATCH DISK that tests/run-tests.sh attaches as
 * the second SATA disk: its first sector starts with SCRATCH_MAGIC. Any
 * other disk is left alone - a test must never destroy someone's data.
 */
#include "test/ktest.h"
#include "drivers/ahci.h"
#include "block/block.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

#define SCRATCH_MAGIC  "LEARNOS-SCRATCH-DISK"
#define BIG_COUNT      300                  /* 150 KiB: more than one DMA buffer */

/* The scratch disk, or NULL if this machine doesn't have one. */
static struct block_device *scratch_disk(void)
{
    struct block_device *list[16];
    size_t count = block_list(list, 16);
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    struct block_device *found = NULL;
    for (size_t i = 0; sector && i < count && !found; i++) {
        struct block_device *d = list[i];
        if (d->parent == NULL && strncmp(d->name, "sata", 4) == 0 &&
            d->ops->read(d, 0, 1, sector) == 0 &&
            memcmp(sector, SCRATCH_MAGIC, sizeof SCRATCH_MAGIC - 1) == 0)
            found = d;
    }
    kfree(sector);
    return found;
}

static uint8_t pattern(uint64_t lba, size_t offset)
{
    return (uint8_t)(lba * 3 + offset * 11 + 5);
}

KTEST(ahci_transfers_reach_the_disk)
{
    struct block_device *dev = scratch_disk();
    if (dev == NULL)
        return;                             /* no scratch disk: nothing to test */
    uint64_t irqs_before = ahci_interrupt_count();
    /* +1: deliberately unaligned, the driver must cope (it bounces). */
    uint8_t *raw = kmalloc(BIG_COUNT * SECTOR_SIZE + 1);
    KCHECK(raw != NULL);
    uint8_t *buffer = raw + 1;

    /* Straight through the driver (no cache): write, read back, compare. */
    for (size_t s = 0; s < BIG_COUNT; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            buffer[s * SECTOR_SIZE + i] = pattern(1000 + s, i);
    KCHECK_EQ(dev->ops->write(dev, 1000, BIG_COUNT, buffer), 0);
    memset(buffer, 0, BIG_COUNT * SECTOR_SIZE);
    KCHECK_EQ(dev->ops->read(dev, 1000, BIG_COUNT, buffer), 0);
    uint32_t wrong = 0;
    for (size_t s = 0; s < BIG_COUNT; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            wrong += buffer[s * SECTOR_SIZE + i] != pattern(1000 + s, i);
    KCHECK_EQ(wrong, 0);

    /* The very last sector works; one past it is refused (by the cache). */
    memset(buffer, 0xA5, SECTOR_SIZE);
    KCHECK_EQ(dev->ops->write(dev, dev->sectors - 1, 1, buffer), 0);
    KCHECK_EQ(block_read(dev, dev->sectors, 1, buffer), -EINVAL);

    /* Through the cache: after sync, the data must be on the disk. */
    memset(buffer, 0x3C, 8 * SECTOR_SIZE);
    KCHECK_EQ(block_write(dev, 4096, 8, buffer), 0);
    KCHECK_EQ(block_sync(dev), 0);
    memset(buffer, 0, 8 * SECTOR_SIZE);
    KCHECK_EQ(dev->ops->read(dev, 4096, 8, buffer), 0);
    KCHECK_EQ(buffer[0], 0x3C);
    KCHECK_EQ(buffer[8 * SECTOR_SIZE - 1], 0x3C);
    if (dev->ops->flush != NULL)
        KCHECK_EQ(dev->ops->flush(dev), 0);
    kfree(raw);

    /* The controller signalled completion with interrupts (QEMU always
     * routes them; the driver would still work by polling without). */
    KCHECK(ahci_interrupt_count() > irqs_before);
}
