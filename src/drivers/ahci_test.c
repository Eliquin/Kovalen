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

#define SCRATCH_MAGIC  "KOVALEN-SCRATCH-DISK"
#define BIG_COUNT      300                  /* 150 KiB: more than one DMA buffer */

/* The scratch disk, or NULL if this machine doesn't have one. */
static struct block_device *scratch_disk(void)
{
    struct block_device *list[16];
    size_t count = block_get_all(list, 16);
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    struct block_device *found = NULL;
    for (size_t i = 0; sector && i < count && !found; i++) {
        struct block_device *d = list[i];
        if (d->parent == NULL && strncmp(d->name, "sata", 4) == 0 &&
            d->ops->read(d, 0, 1, sector) == 0 &&
            memcmp(sector, SCRATCH_MAGIC, sizeof SCRATCH_MAGIC - 1) == 0)
            found = d;
    }
    if (found != NULL)
        block_hold(found);              /* the caller's reference */
    block_put_all(list, count);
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
    block_put(dev);

    /* The controller signalled completion with interrupts (QEMU always
     * routes them; the driver would still work by polling without). */
    KCHECK(ahci_interrupt_count() > irqs_before);
}

/*
 * K67: a port given up during setup frees its DMA memory only once its
 * engine has stopped; one that won't stop keeps the memory for good (the
 * controller may still write there). Tried on a pretend port: 0x80 bytes
 * of RAM as its registers, where a "command list running" bit that is set
 * simply stays set - a port that never stops. (Costs about a second: the
 * driver gives a port 500 ms to stop, twice.)
 */
#include "mm/dma.h"

#define FAKE_PORT_CMD   0x18
#define FAKE_PORT_SSTS  0x28
#define FAKE_CMD_CR     (1u << 15)

KTEST(ahci_released_port_frees_memory_only_when_stopped)
{
    volatile uint8_t *regs = kzalloc(0x80);
    KCHECK(regs != NULL);
    struct dma_stats before, after;
    void *memory, *dma;

    /* A port that stops at once: its buffers go back. */
    dma_get_stats(&before);
    uint64_t leaked = ahci_ports_leaked();
    KCHECK(ahci_release_fake_port(regs, &memory, &dma));
    KCHECK(memory == NULL && dma == NULL);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    KCHECK_EQ(ahci_ports_leaked(), leaked);

    /* A port whose command engine keeps running, even after a COMRESET
     * (the link "comes back": DET = 3): its buffers are kept. */
    *(volatile uint32_t *)(regs + FAKE_PORT_CMD) = FAKE_CMD_CR;
    *(volatile uint32_t *)(regs + FAKE_PORT_SSTS) = 3;
    bool freed = ahci_release_fake_port(regs, &memory, &dma);
    dma_get_stats(&after);
    KCHECK(!freed);
    KCHECK(memory != NULL && dma != NULL);
    KCHECK_EQ(after.buffers, before.buffers + 2);
    KCHECK_EQ(ahci_ports_leaked(), leaked + 1);
    /* The engine was told to stop (ST cleared), and the bit stuck. */
    KCHECK_EQ(*(volatile uint32_t *)(regs + FAKE_PORT_CMD) & 1u, 0u);

    /* Pretend hardware never touches them: the test may free them. */
    dma_free_coherent(memory, 4096);
    dma_free_coherent(dma, 128 * 1024);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    kfree((void *)regs);
}

/*
 * G6: the driver refuses a write to a read-only SATA disk itself - not
 * only the block layer - so the "sata=rw" gate does not rest on one check
 * far from the hardware. (The test boot has sata=rw, so the scratch disk
 * is writable: it is made read-only for the check, as a boot without the
 * option would leave it.)
 */
KTEST(ahci_driver_refuses_writes_to_a_read_only_disk)
{
    struct block_device *dev = scratch_disk();
    if (dev == NULL)
        return;
    uint8_t *sector = kzalloc(SECTOR_SIZE);
    KCHECK(sector != NULL);
    KCHECK_EQ(dev->ops->read(dev, 2000, 1, sector), 0);
    bool was = dev->read_only;
    dev->read_only = true;
    KCHECK_EQ(dev->ops->write(dev, 2000, 1, sector), -EROFS);
    dev->read_only = was;
    KCHECK(!was);                           /* the test boot has sata=rw */
    kfree(sector);
    block_put(dev);
}

/* IDENTIFY's answer is the disk's: strings come out printable, the size
 * bounded, a disk the driver can't use refused with the reason. */
static void put_string(uint16_t *words, int first, int count, const char *text)
{
    size_t n = strlen(text);
    for (int i = 0; i < count; i++) {
        uint8_t hi = (size_t)(2 * i) < n ? (uint8_t)text[2 * i] : ' ';
        uint8_t lo = (size_t)(2 * i + 1) < n ? (uint8_t)text[2 * i + 1] : ' ';
        words[first + i] = (uint16_t)(hi << 8 | lo);
    }
}

KTEST(ahci_identify_is_read_with_every_field_checked)
{
    uint16_t *id = kzalloc(512);
    KCHECK(id != NULL);
    struct ahci_identity out;
    put_string(id, 27, 20, "  QEMU HARDDISK");
    put_string(id, 10, 10, "QM00005");
    id[83] = 1u << 10;                      /* 48-bit addressing */
    id[100] = 0x0000;
    id[101] = 0x0010;                       /* 0x100000 sectors: 512 MiB */
    KCHECK_EQ(ahci_parse_identify(id, &out), 0);
    KCHECK_EQ(strcmp(out.model, "QEMU HARDDISK"), 0);
    KCHECK_EQ(strcmp(out.serial, "QM00005"), 0);
    KCHECK_EQ(out.sectors, 0x100000u);

    /* Control characters and bytes past ASCII become '?' (before G6 they
     * went to the log and the Disks app as they were); a NUL inside is a
     * space, not the end. */
    id[27] = (uint16_t)('A' << 8 | 0x1B);   /* "A", ESC */
    id[28] = (uint16_t)(0xFF << 8 | 0x00);
    id[29] = (uint16_t)('B' << 8 | 'C');
    KCHECK_EQ(ahci_parse_identify(id, &out), 0);
    KCHECK_EQ(strncmp(out.model, "A?? BC", 6), 0);
    for (size_t i = 0; out.model[i] != '\0'; i++)
        KCHECK(out.model[i] >= 0x20 && out.model[i] < 0x7F);

    /* Sizes past 2^48 sectors (what a command can address): capped. */
    id[100] = id[101] = id[102] = id[103] = 0xFFFF;
    KCHECK_EQ(ahci_parse_identify(id, &out), 0);
    KCHECK_EQ(out.sectors, 1ull << 48);
    /* Size 0, no 48-bit addressing, 4 KiB sectors: refused, with why. */
    id[100] = id[101] = id[102] = id[103] = 0;
    KCHECK_EQ(ahci_parse_identify(id, &out), -ENODEV);
    KCHECK(out.why != NULL);
    id[100] = 8;
    id[83] = 0;
    KCHECK_EQ(ahci_parse_identify(id, &out), -ENODEV);
    id[83] = 1u << 10;
    id[106] = 0x4000 | 1u << 12;
    KCHECK_EQ(ahci_parse_identify(id, &out), -ENODEV);
    kfree(id);
}
