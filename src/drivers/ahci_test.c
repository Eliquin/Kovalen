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
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"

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

/* ---- a disk that is gone (K1051) and a stopped controller (K1050) ------- */

/* The port's registers (ahci.c's offsets). */
#define P_IS    0x10
#define P_CMD   0x18
#define P_TFD   0x20
#define P_SSTS  0x28
#define P_CI    0x38

/* A thread playing one port of a controller over 0x80 bytes of RAM: the
 * engines run when told (CR follows ST, FR follows FRE; started, as
 * setup leaves a port), the link is up while `present`, and a command
 * (PxCI bit 0) is finished at once while `answers`. The port and its
 * registers are static, not the test's: a test that fails a check
 * returns at once, and the thread it leaves behind (stopped by the next
 * fake_port_start) must touch nothing freed. */
struct fake_port {
    volatile uint8_t *regs;
    struct thread *thread;
    volatile bool stop, present, answers;
    volatile uint32_t commands;
};

static uint32_t fp_reg(struct fake_port *f, uint32_t at)
{
    return *(volatile uint32_t *)(f->regs + at);
}

static void fp_set(struct fake_port *f, uint32_t at, uint32_t value)
{
    *(volatile uint32_t *)(f->regs + at) = value;
}

static int fake_port_main(void *argument)
{
    struct fake_port *f = argument;
    bool seen = false;
    while (!f->stop) {
        uint32_t cmd = fp_reg(f, P_CMD);
        cmd = (cmd & 1) ? cmd | (1u << 15) : cmd & ~(1u << 15);     /* CR = ST  */
        cmd = (cmd & (1u << 4)) ? cmd | (1u << 14) : cmd & ~(1u << 14);  /* FR = FRE */
        fp_set(f, P_CMD, cmd);
        if (!(cmd & 1)) {
            fp_set(f, P_CI, 0);                     /* ST off clears PxCI */
            seen = false;
        }
        fp_set(f, P_SSTS, f->present ? 0x113u : 0u);
        if (f->present)
            fp_set(f, P_TFD, 0x50);                 /* ready, no error */
        bool issued = (fp_reg(f, P_CI) & 1) != 0;
        if (issued && !seen)
            f->commands++;
        seen = issued;
        if (issued && f->present && f->answers) {
            fp_set(f, P_CI, 0);
            seen = false;
        }
        thread_sleep_ms(1);
    }
    return 0;
}

static struct fake_port the_port;
static uint8_t the_port_regs[0x80] __attribute__((aligned(16)));

static void fake_port_stop(struct fake_port *f)
{
    if (f->thread != NULL) {
        f->stop = true;
        thread_join(f->thread);
        f->thread = NULL;
    }
}

static struct fake_port *fake_port_start(void)
{
    struct fake_port *f = &the_port;
    fake_port_stop(f);                      /* one a failed test left */
    memset(f, 0, sizeof *f);
    memset(the_port_regs, 0, sizeof the_port_regs);
    f->present = f->answers = true;
    f->regs = the_port_regs;
    fp_set(f, P_CMD, 1u | 1u << 4 | 1u << 14 | 1u << 15);   /* ST FRE FR CR */
    fp_set(f, P_SSTS, 0x113);
    fp_set(f, P_TFD, 0x50);
    f->thread = thread_create("fake ahci port", fake_port_main, f);
    return f->thread != NULL ? f : NULL;
}

struct waiting_read {
    struct block_device *dev;
    int result;
    uint64_t ended_ms;
};

static int waiting_read_main(void *argument)
{
    struct waiting_read *r = argument;
    uint8_t sector[SECTOR_SIZE];
    r->result = r->dev->ops->read(r->dev, 0, 1, sector);
    r->ended_ms = timer_uptime_ms();
    return 0;
}

/*
 * A read waits on a disk that stops answering, and then its link goes
 * (pulled from the bay). The read fails within a few seconds - before
 * K1051 it waited 10 s, reset the port and waited 10 s again - the disk
 * is marked gone and detached, every later command is refused at once
 * without reaching the port, and shutdown skips its flush and standby.
 */
KTEST(ahci_gone_disk_fails_fast_and_is_skipped_at_shutdown)
{
    struct fake_port *f = fake_port_start();
    KCHECK(f != NULL);
    struct block_device *dev = ahci_test_fake_disk(f->regs);
    if (dev == NULL)
        fake_port_stop(f);
    KCHECK(dev != NULL);
    uint8_t sector[SECTOR_SIZE];
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), 0);
    KCHECK(!ahci_test_fake_gone(dev));

    f->answers = false;
    struct waiting_read reader = { .dev = dev, .result = 1 };
    struct thread *t = thread_create("ahci waiting read", waiting_read_main, &reader);
    KCHECK(t != NULL);
    if (t != NULL) {
        uint64_t deadline = timer_uptime_ms() + 2000;
        while (f->commands < 2 && timer_uptime_ms() < deadline)
            thread_sleep_ms(5);
        uint32_t waiting = f->commands;                 /* 2: it is waiting */
        thread_sleep_ms(100);
        uint64_t pulled = timer_uptime_ms();
        f->present = false;
        thread_join(t);                 /* (before any check can return) */
        KCHECK_EQ(waiting, 2u);
        KCHECK_EQ(reader.result, -EIO);
        kprintf("    the read ended %lu ms after the disk went\n",
                (unsigned long)(reader.ended_ms - pulled));
        KCHECK(reader.ended_ms - pulled < 4000);        /* not 10 s + 10 s */
    }
    KCHECK(ahci_test_fake_gone(dev));
    KCHECK(dev->detached);

    /* From now on: refused at once, nothing sent. */
    uint32_t sent = f->commands;
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(dev->ops->write(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(dev->ops->flush(dev), -EIO);
    KCHECK_EQ(dev->ops->shutdown(dev), -EIO);           /* keeps the lock */
    KCHECK(timer_uptime_ms() - start < 100);
    KCHECK_EQ(f->commands, sent);
    fake_port_stop(f);
    ahci_test_fake_free(dev);
}

/* A disk that is not there when a command comes: refused after one
 * COMRESET (1 s for the link to come back), never sent. */
KTEST(ahci_disk_without_a_link_is_gone_before_a_command)
{
    struct fake_port *f = fake_port_start();
    KCHECK(f != NULL);
    struct block_device *dev = ahci_test_fake_disk(f->regs);
    if (dev == NULL)
        fake_port_stop(f);
    KCHECK(dev != NULL);
    f->present = false;
    thread_sleep_ms(20);
    uint8_t sector[SECTOR_SIZE];
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK(timer_uptime_ms() - start < 2500);
    KCHECK_EQ(f->commands, 0u);
    KCHECK(ahci_test_fake_gone(dev));
    fake_port_stop(f);
    ahci_test_fake_free(dev);
}

/* The IOMMU stops the controller while a read waits (K1050): the read
 * ends within a second, not at its 10 s limit, and the disk is gone. */
KTEST(ahci_stopped_by_the_iommu_ends_its_waits_at_once)
{
    struct fake_port *f = fake_port_start();
    KCHECK(f != NULL);
    struct block_device *dev = ahci_test_fake_disk(f->regs);
    if (dev == NULL)
        fake_port_stop(f);
    KCHECK(dev != NULL);
    f->answers = false;
    struct waiting_read reader = { .dev = dev, .result = 1 };
    struct thread *t = thread_create("ahci waiting read", waiting_read_main, &reader);
    KCHECK(t != NULL);
    if (t != NULL) {
        uint64_t deadline = timer_uptime_ms() + 2000;
        while (f->commands < 1 && timer_uptime_ms() < deadline)
            thread_sleep_ms(5);
        uint32_t waiting = f->commands;                 /* 1: it is waiting */
        thread_sleep_ms(100);
        uint64_t stopped = timer_uptime_ms();
        ahci_test_fake_iommu_stop(dev);
        thread_join(t);                 /* (before any check can return) */
        KCHECK_EQ(waiting, 1u);
        KCHECK_EQ(reader.result, -EIO);
        KCHECK(reader.ended_ms - stopped < 1000);
    }
    KCHECK(ahci_test_fake_gone(dev));
    uint8_t sector[SECTOR_SIZE];
    uint32_t sent = f->commands;
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(f->commands, sent);
    fake_port_stop(f);
    ahci_test_fake_free(dev);
}

/* Fresh review of K1051: a link that drops during the probe's IDENTIFY,
 * before the port was ever a disk, is a quiet "no disk" - the port is
 * gone, but port_gone reports nothing (no [FAILED] line, no driver-list
 * failure for a disk the system never had), and the reason setup_port
 * logs is set (before, identity.why, never filled on that path). A
 * registered disk that goes is still reported. */
KTEST(ahci_link_lost_during_the_probe_is_a_quiet_no_disk)
{
    struct fake_port *f = fake_port_start();
    KCHECK(f != NULL);
    struct block_device *dev = ahci_test_fake_disk(f->regs);
    if (dev == NULL)
        fake_port_stop(f);
    KCHECK(dev != NULL);
    f->present = false;
    thread_sleep_ms(20);
    const char *why = NULL;
    KCHECK_EQ(ahci_test_fake_probe_identify(dev, &why), -ENODEV);
    KCHECK(why != NULL);
    if (why != NULL)
        KCHECK(strcmp(why, "no link to the disk during IDENTIFY") == 0);
    KCHECK(ahci_test_fake_gone(dev));
    KCHECK(!ahci_test_fake_gone_reported(dev));
    fake_port_stop(f);
    ahci_test_fake_free(dev);

    /* The same on a registered disk: reported. */
    f = fake_port_start();
    KCHECK(f != NULL);
    dev = ahci_test_fake_disk(f->regs);
    if (dev == NULL)
        fake_port_stop(f);
    KCHECK(dev != NULL);
    f->present = false;
    thread_sleep_ms(20);
    uint8_t sector[SECTOR_SIZE];
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK(ahci_test_fake_gone(dev));
    KCHECK(ahci_test_fake_gone_reported(dev));
    fake_port_stop(f);
    ahci_test_fake_free(dev);
}
