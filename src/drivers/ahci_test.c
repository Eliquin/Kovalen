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

/* ---- hot-plug: a disk put in after the boot (K1078) ---------------------- */

#include "mm/memory.h"
#include "boot/boot_info.h"

#define H_IS      0x08                  /* HBA interrupt status           */
#define P0        0x100                 /* port 0's registers             */
#define P_SIG     0x24
#define P_SERR    0x30
#define P_IE      0x14
#define P_CLB     0x00
#define P_CLBU    0x04
#define HP_PCS    (1u << 6)
#define HP_PRCS   (1u << 22)
#define HP_DHRS   (1u << 0)
#define HP_TFES   (1u << 30)
#define P_SCTL    0x2C
#define HP_SERR_N (1u << 16)
#define HP_SERR_X (1u << 26)

/* A controller with one port (0) over RAM, played by a thread: the
 * engines follow ST/FRE; the link, the signature and TFD follow
 * `present`; PxIS.PCS/PRCS mirror PxSERR.X/N as the real ones do; a
 * command is answered at once - IDENTIFY with `serial`'s disk of 2048
 * sectors, READ with zeros - and writes are counted. Static, as the_port
 * is (a failed test's thread must touch nothing freed). */
struct fake_hba {
    volatile uint8_t *abar;
    struct thread *thread;
    volatile bool stop, present;
    volatile char serial[12];
    volatile uint32_t writes, identifies;
    /* Fresh review r2 of K1078: a CD drive's signature instead of a
     * disk's (atapi); the next `fail_identifies` IDENTIFYs end with a
     * disk error (a disk not ready yet); the link reads down until the
     * driver's COMRESET (drop_link: pulled and another disk put in
     * between two commands, unseen by any change bit); the size IDENTIFY
     * gives (`sectors`; 0: 2048). */
    volatile bool atapi, drop_link;
    volatile uint32_t fail_identifies, sectors;
};
static struct fake_hba the_hba;
static uint8_t the_hba_regs[0x100 + 32 * 0x80] __attribute__((aligned(16)));

static volatile uint32_t *hba_reg(struct fake_hba *f, uint32_t at)
{
    return (volatile uint32_t *)(f->abar + at);
}

static void fake_identify(struct fake_hba *f, uint16_t *id)
{
    memset(id, 0, 512);
    char serial[12];
    for (int i = 0; i < 12; i++)
        serial[i] = f->serial[i];
    serial[11] = '\0';
    put_string(id, 27, 20, "KOVALEN HOTPLUG DISK");
    put_string(id, 10, 10, serial);
    id[83] = 1u << 10;
    uint32_t sectors = f->sectors != 0 ? f->sectors : 2048;
    id[100] = (uint16_t)sectors;
    id[101] = (uint16_t)(sectors >> 16);
}

static void fake_command(struct fake_hba *f)
{
    uint64_t list = *hba_reg(f, P0 + P_CLB) | (uint64_t)*hba_reg(f, P0 + P_CLBU) << 32;
    const uint32_t *header = phys_to_virt(list);
    uint64_t table = header[2] | (uint64_t)header[3] << 32;
    const uint8_t *fis = phys_to_virt(table);
    const uint32_t *prd = (const uint32_t *)(fis + 0x80);
    uint8_t *data = (header[0] >> 16) ? phys_to_virt(prd[0] | (uint64_t)prd[1] << 32) : NULL;
    size_t bytes = data != NULL ? (prd[3] & 0x3FFFFF) + 1 : 0;
    if (fis[2] == 0xEC && f->fail_identifies > 0) {
        f->fail_identifies--;
        __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_IS), HP_TFES, __ATOMIC_SEQ_CST);
    } else if (fis[2] == 0xEC && data != NULL && bytes >= 512) {
        fake_identify(f, (uint16_t *)data);
        f->identifies++;
    } else if (fis[2] == 0x25 && data != NULL) {
        memset(data, 0, bytes);
    } else if (fis[2] == 0x35) {
        f->writes++;
    }
}

static int fake_hba_main(void *argument)
{
    struct fake_hba *f = argument;
    while (!f->stop) {
        volatile uint32_t *cmdr = hba_reg(f, P0 + P_CMD);
        uint32_t cmd = *cmdr;
        cmd = (cmd & 1) ? cmd | (1u << 15) : cmd & ~(1u << 15);
        cmd = (cmd & (1u << 4)) ? cmd | (1u << 14) : cmd & ~(1u << 14);
        *cmdr = cmd;
        if (f->drop_link && (*hba_reg(f, P0 + P_SCTL) & 0xF) == 1)
            f->drop_link = false;                   /* the COMRESET brings it back */
        *hba_reg(f, P0 + P_SSTS) = f->present && !f->drop_link ? 0x113u : 0u;
        *hba_reg(f, P0 + P_SIG) = !f->present ? 0xFFFFFFFFu : f->atapi ? 0xEB140101u : 0x101u;
        *hba_reg(f, P0 + P_TFD) = f->present ? 0x50u : 0x7Fu;
        /* PCS/PRCS mirror SERR.X/N (atomically: the driver clears beside). */
        uint32_t serr = *hba_reg(f, P0 + P_SERR);
        uint32_t want = ((serr & HP_SERR_X) ? HP_PCS : 0) | ((serr & HP_SERR_N) ? HP_PRCS : 0);
        __atomic_and_fetch((uint32_t *)hba_reg(f, P0 + P_IS), ~((HP_PCS | HP_PRCS) & ~want),
                           __ATOMIC_SEQ_CST);
        __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_IS), want, __ATOMIC_SEQ_CST);
        if (!(cmd & 1))
            *hba_reg(f, P0 + P_CI) = 0;
        if ((*hba_reg(f, P0 + P_CI) & 1) && (cmd & 1) && f->present) {
            fake_command(f);
            __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_IS), HP_DHRS, __ATOMIC_SEQ_CST);
            *hba_reg(f, P0 + P_CI) = 0;
        }
        thread_sleep_ms(1);
    }
    return 0;
}

static void fake_hba_stop(struct fake_hba *f)
{
    if (f->thread != NULL) {
        f->stop = true;
        thread_join(f->thread);
        f->thread = NULL;
    }
}

static struct fake_hba *fake_hba_start(void)
{
    struct fake_hba *f = &the_hba;
    fake_hba_stop(f);
    memset(f, 0, sizeof *f);
    memset(the_hba_regs, 0, sizeof the_hba_regs);
    f->abar = the_hba_regs;
    *hba_reg(f, 0x0C) = 1;                          /* PI: port 0 */
    f->thread = thread_create("fake ahci hba", fake_hba_main, f);
    return f->thread != NULL ? f : NULL;
}

static void fake_set_serial(struct fake_hba *f, const char *serial)
{
    bool ended = false;
    for (int i = 0; i < 12; i++) {
        ended = ended || i == 11 || serial[i] == '\0';
        f->serial[i] = ended ? '\0' : serial[i];
    }
}

/* The PHY reports a change: SERR.X/N, mirrored in PxIS by the thread
 * (set here too, so the handler sees it at once), and the HBA's bit. */
static void fake_link_change(struct fake_hba *f)
{
    /* The link's state first, as a real port has it before it reports
     * the change (the thread would follow within a millisecond). */
    *hba_reg(f, P0 + P_SSTS) = f->present ? 0x113u : 0u;
    *hba_reg(f, P0 + P_SIG) = !f->present ? 0xFFFFFFFFu : f->atapi ? 0xEB140101u : 0x101u;
    *hba_reg(f, P0 + P_TFD) = f->present ? 0x50u : 0x7Fu;
    __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_SERR), HP_SERR_X | HP_SERR_N,
                      __ATOMIC_SEQ_CST);
    __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_IS), HP_PCS | HP_PRCS, __ATOMIC_SEQ_CST);
    __atomic_or_fetch((uint32_t *)hba_reg(f, H_IS), 1u, __ATOMIC_SEQ_CST);
}

/* Wait up to `ms` for port 0 to hold a disk (`want`) or none; its name. */
static bool wait_disk(struct ahci_controller *h, bool want, uint64_t ms, char *name)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    for (;;) {
        char now[16];
        if (ahci_test_controller_disk(h, 0, now) == want) {
            if (want)
                strlcpy(name, now, 16);
            return true;
        }
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
}

/* The hot-plug thread counts a disk after setup_port has listed it, so
 * the disk can be seen a moment before the count moves (seen once on 4
 * CPUs, 1 January 2027): wait for the count, as for the disk. */
static bool wait_attached(struct ahci_controller *h, uint32_t want, uint64_t ms)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    while (ahci_test_controller_attached(h) != want) {
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
    return true;
}

static bool wait_unlisted(const char *name, uint64_t ms)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    while (block_exists(name)) {
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
    return true;
}

/*
 * K1078: before it, a SATA disk put into a port after the boot was never
 * found, and a gone disk stayed on the list for good. With interrupts:
 * a disk put in is set up and registered (gated by sata=rw as at boot);
 * pulled, it is gone and off the list without any command; a disk
 * SWAPPED in the bay between two commands - no interrupt yet - gets none
 * of the old one's writes: the next command checks its IDENTIFY, the old
 * disk is gone and the new one attached under its own name; a link blip
 * with the same disk keeps it. Polled: a disk put in is found by the
 * 2 s scan.
 */
KTEST(ahci_hotplug_finds_new_disks_and_retires_gone_ones)
{
    struct fake_hba *f = fake_hba_start();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    struct ahci_controller *h = ahci_test_fake_controller(f->abar, 1, true);
    KCHECK(h != NULL);
    if (h == NULL) {
        fake_hba_stop(f);
        return;
    }
    char a[16] = "", b[16] = "", c[16] = "";
    KCHECK(!ahci_test_controller_disk(h, 0, a));
    /* The empty port reports a disk put in. */
    KCHECK_EQ(*hba_reg(f, P0 + P_IE) & (HP_PCS | HP_PRCS), HP_PCS | HP_PRCS);

    /* 1. Put in: found, registered, gated as at boot, readable. */
    fake_set_serial(f, "HOTPLUG-A");
    f->present = true;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_disk(h, true, 3000, a));
    KCHECK(block_exists(a));
    struct block_device *dev = block_get(a);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        KCHECK_EQ(dev->sectors, 2048u);
        KCHECK_EQ(dev->read_only, !boot_cmdline_has("sata=rw"));
        uint8_t sector[SECTOR_SIZE];
        KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), 0);
        block_put(dev);
    }
    KCHECK(wait_attached(h, 1u, 3000));

    /* 2. Pulled: gone and off the list, no command needed. */
    f->present = false;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_disk(h, false, 3000, a));
    KCHECK(wait_unlisted(a, 3000));

    /* 3. Another put in: a new name. */
    fake_set_serial(f, "HOTPLUG-B");
    f->present = true;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_disk(h, true, 3000, b));
    KCHECK(strcmp(a, b) != 0);

    /* 4. Swapped between two commands, before any interrupt: the next
     * command checks; nothing of the old disk's reaches the new one. */
    dev = block_get(b);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        uint8_t sector[SECTOR_SIZE];
        memset(sector, 0x5A, sizeof sector);
        fake_set_serial(f, "HOTPLUG-C");
        __atomic_or_fetch((uint32_t *)hba_reg(f, P0 + P_SERR), HP_SERR_X | HP_SERR_N,
                          __ATOMIC_SEQ_CST);
        thread_sleep_ms(5);
        uint32_t writes = f->writes;
        int r = dev->read_only ? dev->ops->read(dev, 0, 1, sector)
                               : dev->ops->write(dev, 0, 1, sector);
        KCHECK_EQ(r, -EIO);
        KCHECK_EQ(f->writes, writes);
        KCHECK(dev->detached);
        block_put(dev);
    }
    KCHECK(wait_unlisted(b, 3000));
    KCHECK(wait_disk(h, true, 3000, c));
    KCHECK(strcmp(c, b) != 0 && strcmp(c, a) != 0);

    /* 5. A link blip, the same disk: kept, checked once more. */
    dev = block_get(c);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        uint32_t checks = ahci_test_identity_checks(dev);
        fake_link_change(f);
        ahci_test_fake_interrupt(h);
        uint64_t deadline = timer_uptime_ms() + 3000;
        while (ahci_test_identity_checks(dev) == checks && timer_uptime_ms() < deadline)
            thread_sleep_ms(10);
        KCHECK(ahci_test_identity_checks(dev) > checks);
        KCHECK(!dev->detached);
        uint8_t sector[SECTOR_SIZE];
        KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), 0);
        block_put(dev);
    }
    ahci_test_fake_controller_free(h);
    KCHECK(!block_exists(c));
    fake_hba_stop(f);

    /* 6. Polled (no interrupts): the scan finds a disk put in. */
    f = fake_hba_start();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    h = ahci_test_fake_controller(f->abar, 1, false);
    KCHECK(h != NULL);
    if (h != NULL) {
        fake_set_serial(f, "HOTPLUG-D");
        f->present = true;
        fake_link_change(f);
        char d[16] = "";
        KCHECK(wait_disk(h, true, 4000, d));
        ahci_test_fake_controller_free(h);
    }
    fake_hba_stop(f);
}

/* ---- the fresh review r2 of K1078 ---------------------------------------- */

/* A pretend controller with interrupts, port 0 empty: the test's own. */
static struct ahci_controller *irq_controller(struct fake_hba **out)
{
    *out = fake_hba_start();
    if (*out == NULL)
        return NULL;
    struct ahci_controller *h = ahci_test_fake_controller((*out)->abar, 1, true);
    if (h == NULL)
        fake_hba_stop(*out);
    return h;
}

/* Put a disk (`serial`) into port 0 and say so by interrupt; its name. */
static bool put_in(struct ahci_controller *h, struct fake_hba *f, const char *serial,
                   char name[16])
{
    fake_set_serial(f, serial);
    f->present = true;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    return wait_disk(h, true, 3000, name);
}

static bool wait_ignored(struct ahci_controller *h, bool want, uint64_t ms)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    while (((ahci_test_controller_ignored(h) & 1u) != 0) != want) {
        if (timer_uptime_ms() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
    return true;
}

/*
 * Fresh review r2 of K1078, finding 1. A port whose device was refused is
 * tried again once its link changes - but with interrupts, the handler
 * must clear PxSERR's change bits to end itself, and the thread looked
 * only at those: a CD drive swapped for a disk while the link stayed up
 * (DET = 3 whenever the thread looked) was never tried. And a disk refused
 * only because it was not ready (its IDENTIFY failed: a hard disk still
 * spinning up) was left for good while it stayed in. Now the interrupt's
 * change is kept for the thread (link_events), and a device that was not
 * ready is tried again 5 s later without any event.
 */
KTEST(ahci_hotplug_tries_a_refused_port_again_after_a_change_or_when_ready)
{
    struct fake_hba *f;
    struct ahci_controller *h = irq_controller(&f);
    KCHECK(h != NULL);
    if (h == NULL)
        return;
    char a[16] = "", b[16] = "";

    /* 1. A CD drive: refused, ignored. Swapped for a disk, the link up
     * throughout: the interrupt's change makes the thread try again. */
    f->atapi = true;
    f->present = true;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_ignored(h, true, 3000));
    KCHECK(!ahci_test_controller_disk(h, 0, a));
    f->atapi = false;
    KCHECK(put_in(h, f, "REFUSED-A", a));

    /* 2. Pulled; a disk that fails its first IDENTIFY: refused as not
     * ready, then tried again by itself (5 s) and found - no event. */
    f->present = false;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_disk(h, false, 3000, a));
    KCHECK(wait_unlisted(a, 3000));
    f->fail_identifies = 1;
    fake_set_serial(f, "REFUSED-B");
    f->present = true;
    fake_link_change(f);
    ahci_test_fake_interrupt(h);
    KCHECK(wait_ignored(h, true, 3000));
    uint64_t refused = timer_uptime_ms();
    KCHECK(wait_disk(h, true, 9000, b));
    kprintf("    the not-ready disk was found %lu ms after its refusal\n",
            (unsigned long)(timer_uptime_ms() - refused));
    KCHECK(strcmp(a, b) != 0);
    KCHECK_EQ(f->fail_identifies, 0u);
    ahci_test_fake_controller_free(h);
    fake_hba_stop(f);
}

/*
 * Fresh review r2 of K1078, finding 2. run_command checked the link's
 * change bits, then issue_command found the link down, reset it - and sent
 * the command, perhaps a write, to whatever answered: another disk put in
 * meanwhile. Now a command that had to reset the link goes back through
 * the identity check first: the other disk is found, the old one is gone,
 * and nothing reaches the new one.
 */
KTEST(ahci_a_command_that_reset_the_link_checks_the_disk_first)
{
    struct fake_hba *f;
    struct ahci_controller *h = irq_controller(&f);
    KCHECK(h != NULL);
    if (h == NULL)
        return;
    char a[16] = "";
    KCHECK(put_in(h, f, "RESET-A", a));
    struct block_device *dev = block_get(a);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        uint8_t sector[SECTOR_SIZE];
        memset(sector, 0x5A, sizeof sector);
        /* Pulled and another put in, no change bit seen: the link reads
         * down until the driver's COMRESET. */
        fake_set_serial(f, "RESET-B");
        f->drop_link = true;
        thread_sleep_ms(5);
        uint32_t writes = f->writes, identifies = f->identifies;
        int r = dev->read_only ? dev->ops->read(dev, 0, 1, sector)
                               : dev->ops->write(dev, 0, 1, sector);
        KCHECK_EQ(r, -EIO);
        KCHECK_EQ(f->writes, writes);
        KCHECK(f->identifies > identifies);         /* it asked who is there */
        KCHECK(dev->detached);
        block_put(dev);
    }
    KCHECK(wait_unlisted(a, 3000));
    ahci_test_fake_controller_free(h);
    fake_hba_stop(f);
}

/*
 * Fresh review r2 of K1078, finding 6. A disk whose size changed across a
 * link reset (a host protected area the firmware set as volatile, undone
 * by the COMRESET) was taken for another disk and dropped with its
 * volumes. Now the same serial number and model with MORE sectors is the
 * same disk, kept at its registered size; FEWER sectors is gone (what was
 * registered no longer fits).
 */
KTEST(ahci_a_disk_that_grew_is_kept_one_that_shrank_is_gone)
{
    struct fake_hba *f;
    struct ahci_controller *h = irq_controller(&f);
    KCHECK(h != NULL);
    if (h == NULL)
        return;
    char a[16] = "";
    KCHECK(put_in(h, f, "SIZE-A", a));
    struct block_device *dev = block_get(a);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        uint32_t checks = ahci_test_identity_checks(dev);
        f->sectors = 4096;
        fake_link_change(f);
        ahci_test_fake_interrupt(h);
        uint64_t deadline = timer_uptime_ms() + 3000;
        while (ahci_test_identity_checks(dev) == checks && timer_uptime_ms() < deadline)
            thread_sleep_ms(10);
        thread_sleep_ms(20);                        /* (the check's end) */
        KCHECK(ahci_test_identity_checks(dev) > checks);
        KCHECK(!dev->detached);
        KCHECK_EQ(dev->sectors, 2048u);
        uint8_t sector[SECTOR_SIZE];
        KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), 0);

        f->sectors = 1024;
        fake_link_change(f);
        ahci_test_fake_interrupt(h);
        /* The shrunk disk is gone. The fake keeps its link up, so the
         * hot-plug scan may at once find it again as a NEW disk under a
         * new name (the full make test of 31 December 2026 saw sata7):
         * what matters is that the old device is detached and the port
         * no longer holds it. */
        uint64_t gone_by = timer_uptime_ms() + 3000;
        char now[16] = "";
        while (timer_uptime_ms() < gone_by &&
               (!dev->detached ||
                (ahci_test_controller_disk(h, 0, now) && strcmp(now, a) == 0)))
            thread_sleep_ms(10);
        KCHECK(dev->detached);
        KCHECK(!ahci_test_controller_disk(h, 0, now) || strcmp(now, a) != 0);
        block_put(dev);
    }
    KCHECK(wait_unlisted(a, 3000));
    ahci_test_fake_controller_free(h);
    fake_hba_stop(f);
}

/*
 * Fresh review r2 of K1078, finding 7. ahci_shutdown keeps a port's lock
 * for good; when that port's disk was gone, the hot-plug thread later
 * freed the structure with the mutex still held. Now it is kept (and
 * counted), off the disk list all the same.
 */
KTEST(ahci_a_gone_port_whose_lock_shutdown_kept_is_never_freed)
{
    struct fake_hba *f;
    struct ahci_controller *h = irq_controller(&f);
    KCHECK(h != NULL);
    if (h == NULL)
        return;
    char a[16] = "";
    KCHECK(put_in(h, f, "KEPT-A", a));
    struct block_device *dev = block_get(a);
    KCHECK(dev != NULL);
    if (dev != NULL) {
        f->present = false;                         /* gone, no event */
        thread_sleep_ms(5);
        uint8_t sector[SECTOR_SIZE];
        KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
        KCHECK(dev->detached);
        KCHECK_EQ(dev->ops->shutdown(dev), -EIO);   /* keeps the lock */
        block_put(dev);
    }
    /* Off the list once unused (retried every 5 s), and kept. The failed
     * read's port reset can take its full 3 s first, so allow two retries
     * (8 s was at the edge: missed once on 4 CPUs, 1 January 2027). */
    KCHECK(wait_unlisted(a, 13000));
    /* The hot-plug thread counts the kept port just after the disk left
     * the list (the full make test's no-AML run read it in between). */
    uint64_t counted_by = timer_uptime_ms() + 2000;
    while (ahci_test_controller_kept(h) == 0 && timer_uptime_ms() < counted_by)
        thread_sleep_ms(10);
    KCHECK_EQ(ahci_test_controller_kept(h), 1u);
    ahci_test_fake_controller_free(h);
    fake_hba_stop(f);
}
