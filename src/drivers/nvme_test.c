/*
 * nvme_test.c - the NVMe driver against a pretend SSD (G6).
 *
 * The test machine's NVMe disk (QEMU's) always answers, so what the
 * driver does when an SSD does NOT - a command that never completes, a
 * controller that reports a fatal error (CSTS.CFS), one that drops off
 * the bus (registers reading all ones) - is tried here on pretend
 * hardware: 8 KiB of RAM as the controller's registers, and a thread of
 * this test playing the SSD. That thread does what a controller does: it
 * watches CC.EN and answers with CSTS.RDY, reads the admin queue's
 * address from ASQ/ACQ, takes commands from the submission queues when
 * their doorbells move, and posts completions with the phase bit - so the
 * driver's real code runs, queues, doorbells, PRP lists and all. Knobs
 * make it misbehave on the next I/O command.
 *
 * Also checked: the pure parsers of Identify (namespace) and the APST
 * table the driver builds from a controller's power states.
 */
#include "test/ktest.h"
#include "drivers/nvme.h"
#include "block/block.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "mm/dma.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "abi/hwinfo.h"
#include "drivers/sensors/watchdog.h"
#include "lib/kprintf.h"

#define FAKE_SIZE       0x2000
#define FAKE_BLOCKS     2048u           /* 1 MiB of 512-byte blocks      */
#define FAKE_TIMEOUT_MS 300
#define QUEUE_ENTRIES   64

#define R_CAP   0x00
#define R_VS    0x08
#define R_CC    0x14
#define R_CSTS  0x1C
#define R_AQA   0x24
#define R_ASQ   0x28
#define R_ACQ   0x30
#define DB_ADMIN_SQ 0x1000
#define DB_IO_SQ    0x1008              /* stride 4 (CAP.DSTRD 0)        */

struct fake_command {
    uint8_t  opcode, flags;
    uint16_t id;
    uint32_t nsid;
    uint64_t reserved, metadata, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

struct fake_completion {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id, id, status;
};

struct fake_queue {
    struct fake_command *sq;
    volatile struct fake_completion *cq;
    uint32_t head, cq_tail;
    uint8_t  phase;
    bool     live;
};

struct fake_ssd {
    volatile uint8_t *regs;
    struct thread *thread;
    volatile bool stop;
    bool enabled;
    struct fake_queue admin, io;
    uint64_t io_cq_phys;
    uint8_t *store;                     /* FAKE_BLOCKS * 512             */
    /* Knobs, for the next I/O commands. */
    volatile uint32_t drop_io;          /* swallow this many: no answer  */
    volatile bool fail_on_io;           /* set CSTS.CFS instead          */
    volatile bool gone_on_io;           /* "unplugged": registers all 1s */
    volatile uint32_t drop_log;         /* swallow this many GET LOG PAGE */
    bool advertise_apst;
    /* What it saw. */
    volatile uint32_t disables;         /* CC.EN 1 -> 0                  */
    volatile uint32_t io_commands;
    volatile uint32_t apst_sets;
    volatile uint32_t logs;             /* GET LOG PAGE commands seen    */
    uint64_t apst[32];
};

static uint32_t reg(struct fake_ssd *f, uint32_t at)
{
    return *(volatile uint32_t *)(f->regs + at);
}

static void set_reg(struct fake_ssd *f, uint32_t at, uint32_t value)
{
    *(volatile uint32_t *)(f->regs + at) = value;
}

static uint64_t reg64(struct fake_ssd *f, uint32_t at)
{
    return reg(f, at) | (uint64_t)reg(f, at + 4) << 32;
}

/* The page of data number `k` of a command moving `bytes` (its PRPs). */
static uint8_t *data_page(const struct fake_command *c, size_t bytes, size_t k)
{
    size_t pages = (bytes + 4095) / 4096;
    if (k == 0)
        return phys_to_virt(c->prp1);
    if (pages == 2)
        return phys_to_virt(c->prp2);
    const uint64_t *list = phys_to_virt(c->prp2);
    return phys_to_virt(list[k - 1]);
}

static void copy_out(const struct fake_command *c, const uint8_t *from, size_t bytes)
{
    for (size_t k = 0; k * 4096 < bytes; k++) {
        size_t piece = bytes - k * 4096 < 4096 ? bytes - k * 4096 : 4096;
        memcpy(data_page(c, bytes, k), from + k * 4096, piece);
    }
}

static void copy_in(const struct fake_command *c, uint8_t *to, size_t bytes)
{
    for (size_t k = 0; k * 4096 < bytes; k++) {
        size_t piece = bytes - k * 4096 < 4096 ? bytes - k * 4096 : 4096;
        memcpy(to + k * 4096, data_page(c, bytes, k), piece);
    }
}

static void complete(struct fake_queue *q, uint16_t sq_id, uint16_t id, uint16_t status)
{
    volatile struct fake_completion *e = &q->cq[q->cq_tail];
    e->result = 0;
    e->sq_head = (uint16_t)q->head;
    e->sq_id = sq_id;
    e->id = id;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e->status = (uint16_t)(status << 1 | q->phase);     /* last: hands it over */
    if (++q->cq_tail == QUEUE_ENTRIES) {
        q->cq_tail = 0;
        q->phase ^= 1;
    }
}

static void identify_controller(struct fake_ssd *f, uint8_t *page)
{
    memset(page, 0, 4096);
    page[0] = 0x86;                                     /* VID           */
    page[1] = 0x80;
    memcpy(page + 4, "FAKE0001            ", 20);
    memcpy(page + 24, "Kovalen pretend SSD                     ", 40);
    memcpy(page + 64, "1.0     ", 8);
    page[77] = 5;                                       /* MDTS: 128 KiB */
    if (f->advertise_apst) {
        page[263] = 4;                                  /* NPSS: 5 states */
        page[265] = 1;                                  /* APSTA         */
        /* PS0-2 operational; PS3 non-operational, 1 + 2 ms; PS4 non-
         * operational, 10 + 40 ms. */
        static const uint32_t entry[5] = { 0, 0, 0, 1000, 10000 };
        static const uint32_t exit[5] = { 0, 0, 0, 2000, 40000 };
        for (int i = 0; i < 5; i++) {
            uint8_t *d = page + 2048 + 32 * i;
            d[0] = (uint8_t)(900 - i * 150);
            d[3] = i >= 3 ? 2 : 0;
            memcpy(d + 4, &entry[i], 4);
            memcpy(d + 8, &exit[i], 4);
        }
    }
}

static void identify_namespace(uint8_t *page)
{
    memset(page, 0, 4096);
    uint64_t blocks = FAKE_BLOCKS;
    memcpy(page, &blocks, 8);
    page[25] = 0;                                       /* one format    */
    page[26] = 0;                                       /* using it      */
    page[128 + 2] = 9;                                  /* LBADS: 512    */
}

static void admin_command(struct fake_ssd *f, const struct fake_command *c)
{
    uint16_t status = 0;
    uint8_t page[4096];
    switch (c->opcode) {
    case 0x06:                                          /* Identify      */
        if ((c->cdw10 & 0xFF) == 1)
            identify_controller(f, page);
        else
            identify_namespace(page);
        copy_out(c, page, 4096);
        break;
    case 0x05:                                          /* Create CQ     */
        f->io_cq_phys = c->prp1;
        break;
    case 0x01:                                          /* Create SQ     */
        f->io.sq = phys_to_virt(c->prp1);
        f->io.cq = phys_to_virt(f->io_cq_phys);
        f->io.head = f->io.cq_tail = 0;
        f->io.phase = 1;
        f->io.live = true;
        break;
    case 0x09:                                          /* Set Features  */
        if ((c->cdw10 & 0xFF) == 0x0C) {
            copy_in(c, (uint8_t *)f->apst, sizeof f->apst);
            f->apst_sets++;
        }
        break;
    case 0x02:                                          /* Get Log Page  */
        f->logs++;
        if (f->drop_log > 0) {
            f->drop_log--;
            return;                                     /* never answered */
        }
        memset(page, 0, sizeof page);
        copy_out(c, page, 512);
        break;
    default:
        status = 1;                                     /* invalid opcode */
        break;
    }
    complete(&f->admin, 0, c->id, status);
}

/* False: the command was swallowed (no answer). */
static void io_command(struct fake_ssd *f, const struct fake_command *c)
{
    f->io_commands++;
    if (f->gone_on_io) {
        /* Off the bus: every register reads all ones from now on. */
        for (uint32_t at = 0; at < 0x40; at += 4)
            set_reg(f, at, 0xFFFFFFFFu);
        return;
    }
    if (f->fail_on_io) {
        f->fail_on_io = false;
        set_reg(f, R_CSTS, reg(f, R_CSTS) | 2u);        /* CFS           */
        return;
    }
    if (f->drop_io > 0) {
        f->drop_io--;
        return;
    }
    uint64_t lba = c->cdw10 | (uint64_t)c->cdw11 << 32;
    uint32_t blocks = (c->cdw12 & 0xFFFF) + 1;
    uint16_t status = 0;
    if ((c->opcode == 0x01 || c->opcode == 0x02) && lba + blocks > FAKE_BLOCKS)
        status = 0x80;                                  /* LBA out of range */
    else if (c->opcode == 0x02)
        copy_out(c, f->store + lba * 512, (size_t)blocks * 512);
    else if (c->opcode == 0x01)
        copy_in(c, f->store + lba * 512, (size_t)blocks * 512);
    else if (c->opcode != 0x00)
        status = 1;
    complete(&f->io, 1, c->id, status);
}

static void run_queue(struct fake_ssd *f, struct fake_queue *q, uint32_t doorbell, bool admin)
{
    uint32_t tail = reg(f, doorbell) % QUEUE_ENTRIES;
    while (q->live && q->head != tail && reg(f, R_CSTS) != 0xFFFFFFFFu &&
           !(reg(f, R_CSTS) & 2u)) {
        struct fake_command c;
        memcpy(&c, &q->sq[q->head], sizeof c);
        q->head = (q->head + 1) % QUEUE_ENTRIES;
        if (admin)
            admin_command(f, &c);
        else
            io_command(f, &c);
    }
}

static int fake_ssd_main(void *argument)
{
    struct fake_ssd *f = argument;
    while (!f->stop) {
        if (reg(f, R_CSTS) == 0xFFFFFFFFu) {            /* gone for good */
            thread_sleep_ms(1);
            continue;
        }
        uint32_t cc = reg(f, R_CC);
        if (f->enabled && !(cc & 1)) {
            /* Controller reset: not ready, queues forgotten, CFS cleared,
             * doorbells back to 0 (a new queue starts at slot 0). */
            f->enabled = false;
            f->admin.live = f->io.live = false;
            for (uint32_t at = DB_ADMIN_SQ; at < DB_ADMIN_SQ + 16; at += 4)
                set_reg(f, at, 0);
            set_reg(f, R_CSTS, 0);
            f->disables++;
        } else if (!f->enabled && (cc & 1)) {
            f->admin.sq = phys_to_virt(reg64(f, R_ASQ));
            f->admin.cq = phys_to_virt(reg64(f, R_ACQ));
            f->admin.head = f->admin.cq_tail = 0;
            f->admin.phase = 1;
            f->admin.live = true;
            f->enabled = true;
            set_reg(f, R_CSTS, 1);                       /* RDY           */
        }
        if (f->enabled) {
            run_queue(f, &f->admin, DB_ADMIN_SQ, true);
            run_queue(f, &f->io, DB_IO_SQ, false);
        }
        thread_sleep_ms(1);
    }
    return 0;
}

static bool fake_ssd_start(struct fake_ssd *f, bool apst)
{
    memset(f, 0, sizeof *f);
    f->advertise_apst = apst;
    f->regs = kzalloc(FAKE_SIZE);
    f->store = kzalloc(FAKE_BLOCKS * 512);
    if (f->regs == NULL || f->store == NULL)
        return false;
    /* CAP: 64-entry queues, TO = 500 ms, doorbell stride 4, 4 KiB pages. */
    set_reg(f, R_CAP, 63u | 1u << 24);
    set_reg(f, R_CAP + 4, 1u << 5);                     /* CSS: NVM      */
    set_reg(f, R_VS, 0x00010400);
    f->thread = thread_create("fake nvme", fake_ssd_main, f);
    return f->thread != NULL;
}

static void fake_ssd_stop(struct fake_ssd *f)
{
    if (f->thread != NULL) {
        f->stop = true;
        thread_join(f->thread);
    }
    kfree((void *)f->regs);
    kfree(f->store);
}

static uint8_t pattern(uint64_t sector, size_t i)
{
    return (uint8_t)(sector * 7 + i * 13 + 1);
}

/* Write 64 sectors at `lba` through the driver and read them back. */
static bool round_trip(struct block_device *dev, uint64_t lba, int *write_err, int *read_err)
{
    uint8_t *buffer = kmalloc(64 * 512);
    if (buffer == NULL)
        return false;
    for (size_t s = 0; s < 64; s++)
        for (size_t i = 0; i < 512; i++)
            buffer[s * 512 + i] = pattern(lba + s, i);
    *write_err = dev->ops->write(dev, lba, 64, buffer);
    memset(buffer, 0, 64 * 512);
    *read_err = dev->ops->read(dev, lba, 64, buffer);
    bool same = true;
    for (size_t s = 0; s < 64; s++)
        for (size_t i = 0; i < 512; i++)
            same = same && buffer[s * 512 + i] == pattern(lba + s, i);
    kfree(buffer);
    return same;
}

KTEST(nvme_pretend_ssd_reads_writes_and_sets_power_states)
{
    struct fake_ssd f;
    struct dma_stats before, after;
    dma_get_stats(&before);
    KCHECK(fake_ssd_start(&f, true));
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, FAKE_TIMEOUT_MS);
    KCHECK(n != NULL);
    struct block_device *dev = nvme_test_fake_device(n);
    KCHECK_EQ(dev->sectors, (uint64_t)FAKE_BLOCKS);
    KCHECK_EQ(strcmp(dev->model, "Kovalen pretend SSD"), 0);

    int w, r;
    KCHECK(round_trip(dev, 100, &w, &r));               /* 32 KiB: a PRP list */
    KCHECK_EQ(w, 0);
    KCHECK_EQ(r, 0);
    KCHECK_EQ(dev->ops->flush(dev), 0);
    /* Past the end: the SSD's error status, not a reset. */
    uint8_t sector[512];
    KCHECK_EQ(dev->ops->read(dev, FAKE_BLOCKS, 1, sector), -EIO);

    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    KCHECK(!s.dead);
    KCHECK_EQ(s.resets, 0u);
    /* The power state table the SSD was given: PS0-PS3 go to PS4 (10 +
     * 40 ms: 2.5 s idle), PS4 stays. */
    KCHECK(s.apst_on);
    KCHECK_EQ(f.apst_sets, 1u);
    for (int i = 0; i < 4; i++)
        KCHECK_EQ(f.apst[i], 4ull << 3 | 2500ull << 8);
    KCHECK_EQ(f.apst[4], 0u);

    nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(nvme_command_without_answer_resets_the_controller_and_keeps_its_memory)
{
    struct fake_ssd f;
    struct dma_stats before, after;
    dma_get_stats(&before);
    KCHECK(fake_ssd_start(&f, false));
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, FAKE_TIMEOUT_MS);
    KCHECK(n != NULL);
    struct block_device *dev = nvme_test_fake_device(n);
    struct dma_stats running;
    dma_get_stats(&running);

    /* The first write is swallowed: after the time limit the controller
     * is reset (CC.EN off: the SSD saw it), and the write done again on
     * new queues - the caller sees success, the data is there. */
    f.drop_io = 1;
    int w, r;
    KCHECK(round_trip(dev, 300, &w, &r));
    KCHECK_EQ(w, 0);
    KCHECK_EQ(r, 0);
    KCHECK_EQ(f.disables, 1u);
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    KCHECK(!s.dead);
    KCHECK_EQ(s.resets, 1u);
    /* The old queues, bounce buffer and PRP list were kept, never reused:
     * the SSD may still answer into them. */
    KCHECK_EQ(s.kept_allocations, 6u);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, running.buffers + 6);

    /* A flush that is swallowed: reset, and sent again. */
    f.drop_io = 1;
    KCHECK_EQ(dev->ops->flush(dev), 0);
    nvme_test_fake_state(n, &s);
    KCHECK_EQ(s.resets, 2u);

    nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
}

KTEST(nvme_failed_controller_is_noticed_at_once_and_reset)
{
    struct fake_ssd f;
    KCHECK(fake_ssd_start(&f, false));
    /* A long time limit: the failure must be seen in CSTS, not by waiting
     * the limit out. */
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, 20000);
    KCHECK(n != NULL);
    struct block_device *dev = nvme_test_fake_device(n);
    f.fail_on_io = true;
    uint64_t start = timer_uptime_ms();
    int w, r;
    KCHECK(round_trip(dev, 0, &w, &r));
    KCHECK_EQ(w, 0);
    KCHECK_EQ(r, 0);
    KCHECK(timer_uptime_ms() - start < 5000);
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    KCHECK_EQ(s.resets, 1u);
    KCHECK(!s.dead);
    nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
}

KTEST(nvme_ssd_gone_from_the_bus_is_dead_at_once)
{
    struct fake_ssd f;
    KCHECK(fake_ssd_start(&f, false));
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, 20000);
    KCHECK(n != NULL);
    struct block_device *dev = nvme_test_fake_device(n);
    f.gone_on_io = true;
    uint8_t sector[512];
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK(timer_uptime_ms() - start < 5000);
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    KCHECK(s.dead);
    KCHECK_EQ(s.resets, 0u);                            /* nothing to reset */
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(dev->ops->flush(dev), -EIO);
    nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
}

KTEST(nvme_ssd_that_keeps_failing_is_given_up)
{
    struct fake_ssd f;
    KCHECK(fake_ssd_start(&f, false));
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, FAKE_TIMEOUT_MS);
    KCHECK(n != NULL);
    struct block_device *dev = nvme_test_fake_device(n);
    f.drop_io = 1000;                                   /* never answers */
    uint8_t sector[512];
    /* Each read: a reset, the read again, no answer. The third reset in a
     * minute is the last: then the disk is dead. */
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);     /* resets 1, 2   */
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);     /* 3, then dead  */
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);     /* refused       */
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    KCHECK(s.dead);
    KCHECK_EQ(s.resets, 3u);
    KCHECK_EQ(s.kept_allocations, 18u);
    uint32_t seen = f.io_commands;
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(f.io_commands, seen);                     /* not even sent */
    nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
}

KTEST(nvme_apst_table_follows_the_power_states)
{
    struct nvme_controller_id *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    uint64_t table[NVME_APST_ENTRIES];
    /* Without APST: nothing. */
    c->power_states = 4;
    c->states[3].non_operational = true;
    KCHECK_EQ(nvme_apst_table(c, 100000, table), 0u);
    /* PS0, PS1 operational; PS2 non-operational, 0.1 + 0.4 ms (idle: the
     * 100 ms floor); PS3 non-operational, 5 + 50 ms (2.75 s); PS4 too
     * deep (200 ms). */
    c->apst = true;
    c->power_states = 5;
    c->states[2] = (struct nvme_power_state){ .non_operational = true,
                                              .entry_latency_us = 100, .exit_latency_us = 400 };
    c->states[3] = (struct nvme_power_state){ .non_operational = true,
                                              .entry_latency_us = 5000, .exit_latency_us = 50000 };
    c->states[4] = (struct nvme_power_state){ .non_operational = true,
                                              .entry_latency_us = 100000, .exit_latency_us = 100000 };
    KCHECK_EQ(nvme_apst_table(c, 100000, table), 3u);
    KCHECK_EQ(table[0], 3ull << 3 | 2750ull << 8);
    KCHECK_EQ(table[1], 3ull << 3 | 2750ull << 8);
    KCHECK_EQ(table[2], 3ull << 3 | 2750ull << 8);
    KCHECK_EQ(table[3], 0u);                            /* PS4 too slow  */
    KCHECK_EQ(table[4], 0u);
    /* A tighter limit: only PS2, after the 100 ms floor. */
    KCHECK_EQ(nvme_apst_table(c, 1000, table), 2u);
    KCHECK_EQ(table[0], 2ull << 3 | 100ull << 8);
    KCHECK_EQ(table[2], 0u);
    /* Latencies near 2^31 us each, any limit: the sum does not wrap, and
     * the idle time is capped at what 24 bits hold. */
    c->states[4].entry_latency_us = 0x7FFFFFFFu;
    c->states[4].exit_latency_us = 0x7FFFFFFFu;
    KCHECK_EQ(nvme_apst_table(c, 0xFFFFFFFFu, table), 4u);
    KCHECK_EQ(table[0], 4ull << 3 | 0xFFFFFFull << 8);
    KCHECK_EQ(table[3], 4ull << 3 | 0xFFFFFFull << 8);
    c->states[4].entry_latency_us = 0xFFFFFFFFu;        /* sum past 2^32 */
    c->states[4].exit_latency_us = 0xFFFFFFFFu;
    KCHECK_EQ(nvme_apst_table(c, 0xFFFFFFFFu, table), 3u);
    KCHECK_EQ(table[0], 3ull << 3 | 2750ull << 8);
    kfree(c);
}

KTEST(nvme_identify_namespace_refuses_what_the_driver_cannot_use)
{
    uint8_t *page = kzalloc(4096);
    KCHECK(page != NULL);
    struct nvme_namespace_id ns;
    uint64_t blocks = 1000;
    memcpy(page, &blocks, 8);
    page[25] = 1;                                       /* two formats   */
    page[128 + 2] = 9;                                  /* 0: 512        */
    page[132 + 2] = 12;                                 /* 1: 4096       */
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), 0);
    KCHECK_EQ(ns.block_shift, 9u);
    KCHECK_EQ(ns.blocks, 1000u);
    page[26] = 1;
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), 0);
    KCHECK_EQ(ns.block_shift, 12u);
    page[26] = 2;                                       /* not listed    */
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), -ENODEV);
    page[26] = 0;
    page[128] = 8;                                      /* metadata      */
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), -ENODEV);
    page[128] = 0;
    page[128 + 2] = 13;                                 /* 8 KiB blocks  */
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), -ENODEV);
    page[128 + 2] = 9;
    blocks = 0;
    memcpy(page, &blocks, 8);
    KCHECK_EQ(nvme_parse_identify_namespace(page, &ns), -ENODEV);
    kfree(page);
}

/* ---- health queries never hold anyone up (K1049) ------------------------ */

/*
 * The tests below run their checks in a body that returns what failed
 * (WANT) instead of KCHECK's early return: the pretend SSD's thread, the
 * driver's health thread and the watchdog's limits are always put back
 * first, so one failure cannot leave a thread on a dead stack frame or a
 * changed limit for the tests after it.
 */
#define WANT_STR2(x) #x
#define WANT_STR(x)  WANT_STR2(x)
#define WANT(c) do { if (!(c)) return "nvme_test.c:" WANT_STR(__LINE__) ": " #c; } while (0)

typedef const char *(*fake_body)(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d);

/* Set by a body whose disk's health thread is stuck for good (a failed
 * check): nvme_test_fake_stop would wait for it for ever, so the disk is
 * left as it is - leaked by a failing test, never by a passing one. */
static bool fake_keep;

/* Start a pretend SSD and its driver (command limit `timeout_ms`), run
 * `body`, stop both: NULL, or what failed. */
static const char *with_fake_ssd(uint32_t timeout_ms, fake_body body)
{
    struct fake_ssd f;
    if (!fake_ssd_start(&f, false))
        return "the pretend SSD did not start";
    struct nvme *n = nvme_test_fake_start(f.regs, FAKE_SIZE, timeout_ms);
    struct hwinfo_nvme *d = kzalloc(sizeof *d);
    fake_keep = false;
    const char *problem = n == NULL ? "the driver did not start on the pretend SSD"
                        : d == NULL ? "no memory" : body(&f, n, d);
    if (n != NULL && !fake_keep)
        nvme_test_fake_stop(n);
    fake_ssd_stop(&f);
    kfree(d);
    return problem;
}

static void say_problem(const char *problem)
{
    if (problem != NULL)
        kprintf("    %s\n", problem);
}

/* A reader of the pretend disk on a thread of its own (K1050's test). */
struct stuck_read {
    struct block_device *dev;
    int result;
    uint64_t ended_ms;
};

static int stuck_read_main(void *argument)
{
    struct stuck_read *r = argument;
    uint8_t sector[512];
    r->result = r->dev->ops->read(r->dev, 0, 1, sector);
    r->ended_ms = timer_uptime_ms();
    return 0;
}

static const char *stalled_body_quick(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d,
                                      int index)
{
    uint64_t rounds_before = watchdog_rounds();
    uint64_t start = timer_uptime_ms(), slowest_round = 0, slowest_describe = 0;
    uint32_t looks = 0;
    while (timer_uptime_ms() - start < 4500) {
        uint64_t t = timer_uptime_ms();
        watchdog_check_now();
        uint64_t took = timer_uptime_ms() - t;
        slowest_round = took > slowest_round ? took : slowest_round;
        t = timer_uptime_ms();
        WANT(nvme_describe((size_t)index, d, 0) == 0);
        took = timer_uptime_ms() - t;
        slowest_describe = took > slowest_describe ? took : slowest_describe;
        looks++;
        thread_sleep_ms(150);
    }
    kprintf("    %u looks; slowest round %lu ms, slowest describe %lu ms\n", looks,
            slowest_round, slowest_describe);
    WANT(f->logs >= 1);                                 /* it was asked  */
    WANT(slowest_round < 500);
    WANT(slowest_describe < 100);
    WANT(watchdog_rounds() >= rounds_before + looks);   /* every one counted */
    (void)n;
    return NULL;
}

static const char *stalled_body(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d)
{
    f->drop_log = 1000;
    int index = nvme_test_fake_list(n, true);
    WANT(index >= 0);
    struct watchdog_limits saved = watchdog_get_limits(), quick = saved;
    quick.nvme_period_s = 1;
    watchdog_set_limits(&quick);
    const char *problem = stalled_body_quick(f, n, d, index);
    watchdog_set_limits(&saved);
    if (problem != NULL)
        return problem;

    /* The query ran out (3 s) and the health says so; nothing was reset,
     * the disk is not dead, and the page it may still answer into was
     * left to it. */
    WANT(nvme_describe((size_t)index, d, 0) == 0);
    WANT(d->health_status == -ETIMEDOUT);
    WANT(!(d->flags & HWINFO_NVME_HEALTH));
    WANT(!(d->flags & HWINFO_NVME_DEAD));
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    WANT(s.resets == 0u);
    WANT(!s.dead);
    WANT(s.health_lost == 1u);
    WANT(f->disables == 0u);
    int w, r;
    WANT(round_trip(nvme_test_fake_device(n), 40, &w, &r));
    WANT(w == 0);
    WANT(r == 0);
    /* It waits five minutes before the next query: asking again sends
     * nothing. */
    uint32_t logs = f->logs;
    WANT(nvme_describe((size_t)index, d, 500) == 0);
    WANT(f->logs == logs);
    return NULL;
}

/*
 * The SSD never answers a health query (GET LOG PAGE), with a limit of
 * 3 s: the watchdog's rounds go on all the while, each one quick - the
 * round only copies the disk's last reading; the disk's health thread is
 * the one that waits. Before K1049 the round waited inside nvme_describe
 * (60 s on a real disk, then a reset), the round count stood still, and
 * the HPET NMI watchdog reset a release machine. Afterwards: the health
 * says "timed out", no reset was made, and reads still work.
 */
KTEST(nvme_stalled_health_query_never_holds_up_the_watchdog)
{
    const char *problem = with_fake_ssd(3000, stalled_body);
    say_problem(problem);
    KCHECK(problem == NULL);
}

static const char *budget_body(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d)
{
    nvme_test_fake_health_limits(n, 200, 0);            /* no pause after one */
    int index = nvme_test_fake_list(n, true);
    WANT(index >= 0);

    /* First a reading that works. */
    WANT(nvme_describe((size_t)index, d, 2000) == 0);
    WANT(d->health_status == 0);
    WANT(d->flags & HWINFO_NVME_HEALTH);
    WANT(d->health_ms != 0);

    f->drop_log = 1000;
    for (int i = 0; i < 5; i++) {
        thread_sleep_ms(1100);                          /* the copy is old */
        WANT(nvme_describe((size_t)index, d, 2000) == 0);
        WANT(d->health_status == -ETIMEDOUT);
        WANT(!(d->flags & HWINFO_NVME_DEAD));
    }
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    WANT(s.resets == 0u);
    WANT(!s.dead);
    WANT(s.health_lost == 4u);                          /* then: not asked */
    WANT(f->logs == 2u + 4u);                           /* 2 good, 4 lost  */
    WANT(f->disables == 0u);
    int w, r;
    WANT(round_trip(nvme_test_fake_device(n), 80, &w, &r));
    WANT(w == 0);
    WANT(r == 0);
    return NULL;
}

/*
 * Health queries that are never answered spend nothing of the disk's
 * reset budget (three a minute, then the disk is dead): a System Monitor
 * left open, or a program asking SYS_HWINFO in a loop, must not retire a
 * disk whose reads and writes work. After HEALTH_LOST_MAX (4) of them the
 * health is not asked for again.
 */
KTEST(nvme_health_queries_never_spend_the_reset_budget)
{
    const char *problem = with_fake_ssd(FAKE_TIMEOUT_MS, budget_body);
    say_problem(problem);
    KCHECK(problem == NULL);
}

static const char *shut_down_body(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d)
{
    (void)f;
    int index = nvme_test_fake_list(n, true);
    WANT(index >= 0);
    WANT(nvme_describe((size_t)index, d, 2000) == 0);
    WANT(d->flags & HWINFO_NVME_HEALTH);
    /* The pretend SSD ignores the shutdown notice (CC.SHN): -ETIMEDOUT
     * after its limit, as a real disk that never confirms; either way
     * the driver keeps the lock from now on. */
    int down = nvme_test_fake_shutdown(n);
    WANT(down == 0 || down == -ETIMEDOUT);
    thread_sleep_ms(1100);                              /* the copy is old */
    uint64_t t = timer_uptime_ms();
    WANT(nvme_describe((size_t)index, d, 2000) == 0);
    WANT(timer_uptime_ms() - t < 100);
    WANT(d->flags & HWINFO_NVME_DEAD);
    WANT(d->health_status == -EIO);
    return NULL;
}

/* nvme_shutdown keeps the disk's lock for good; nvme_describe still
 * answers at once (from the copy, saying dead) - before K1049 it waited
 * for that lock for ever. */
KTEST(nvme_describe_answers_after_the_disk_is_shut_down)
{
    const char *problem = with_fake_ssd(FAKE_TIMEOUT_MS, shut_down_body);
    say_problem(problem);
    KCHECK(problem == NULL);
}

static const char *shutdown_race_body(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d)
{
    (void)f;
    int index = nvme_test_fake_list(n, true);
    WANT(index >= 0);
    /* The health thread decides to read (no reading yet: one is due),
     * then pauses before the disk's lock; the shutdown comes in that
     * pause. */
    nvme_test_fake_health_pause(n, 300);
    WANT(nvme_describe((size_t)index, d, 0) == 0);
    thread_sleep_ms(50);
    int down = nvme_test_fake_shutdown(n);
    WANT(down == 0 || down == -ETIMEDOUT);
    /* The reading finished before the shutdown kept the lock: published,
     * and the thread is free to end. Before the fix the shutdown took the
     * lock first and the thread waited on it for ever - no reading, and
     * nvme_test_fake_stop's join never returned. */
    uint64_t deadline = timer_uptime_ms() + 3000;
    for (;;) {
        WANT(nvme_describe((size_t)index, d, 0) == 0);
        if (d->health_ms != 0 || timer_uptime_ms() >= deadline)
            break;
        thread_sleep_ms(20);
    }
    if (d->health_ms == 0)
        fake_keep = true;                   /* the thread is stuck: see fake_keep */
    WANT(d->health_ms != 0);
    WANT(d->flags & HWINFO_NVME_HEALTH);                /* the reading's pages */
    WANT(d->flags & HWINFO_NVME_DEAD);                  /* (so the status says -EIO) */
    return NULL;
}

/* Fresh review of K1049: a health reading that passed its shut_down check
 * just before nvme_shutdown took the disk's lock for good. The shutdown
 * now lets it finish first, so the thread never waits on that lock for
 * ever (a hung-thread report at power-off). */
KTEST(nvme_shutdown_lets_a_health_reading_under_way_finish)
{
    const char *problem = with_fake_ssd(FAKE_TIMEOUT_MS, shutdown_race_body);
    say_problem(problem);
    KCHECK(problem == NULL);
}

/* ---- stopped by the IOMMU (K1050) --------------------------------------- */

static const char *stopped_body(struct fake_ssd *f, struct nvme *n, struct hwinfo_nvme *d)
{
    f->drop_io = 1000;
    struct stuck_read reader = { .dev = nvme_test_fake_device(n), .result = 1 };
    struct thread *t = thread_create("nvme stuck read", stuck_read_main, &reader);
    WANT(t != NULL);
    uint64_t deadline = timer_uptime_ms() + 2000;
    while (f->io_commands == 0 && timer_uptime_ms() < deadline)
        thread_sleep_ms(5);
    bool waiting = f->io_commands > 0;
    thread_sleep_ms(100);
    uint64_t stopped = timer_uptime_ms();
    nvme_test_fake_iommu_stop(n);
    thread_join(t);                     /* (before any check can return) */
    WANT(waiting);
    WANT(reader.result == -EIO);
    kprintf("    the read ended %lu ms after the stop\n",
            (unsigned long)(reader.ended_ms - stopped));
    WANT(reader.ended_ms - stopped < 1000);
    struct nvme_fake_state s;
    nvme_test_fake_state(n, &s);
    WANT(s.dead);
    WANT(s.resets == 0u);
    WANT(f->disables == 0u);
    int index = nvme_test_fake_list(n, true);
    WANT(index >= 0);
    WANT(nvme_describe((size_t)index, d, 0) == 0);
    WANT(d->flags & HWINFO_NVME_DEAD);
    WANT(d->health_status == -EIO);
    uint8_t sector[512];
    uint32_t seen = f->io_commands;
    WANT(reader.dev->ops->read(reader.dev, 0, 1, sector) == -EIO);
    WANT(f->io_commands == seen);                       /* not even sent */
    return NULL;
}

/*
 * A read waits for an SSD that never answers (limit 20 s); the IOMMU
 * stops the device. The read ends within a second - not after its 20 s
 * and a reset - and the disk is dead, with no reset spent, and says so.
 */
KTEST(nvme_stopped_by_the_iommu_ends_its_waits_at_once)
{
    const char *problem = with_fake_ssd(20000, stopped_body);
    say_problem(problem);
    KCHECK(problem == NULL);
}
