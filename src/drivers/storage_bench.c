/*
 * storage_bench.c - benchmarks of the disk drivers: NVMe (nvme.c), SATA
 * (ahci.c) and USB disks (usb/xhci.c, usb/msc.c). Step one of the storage
 * part of G6 in the gardening pass (PLAN.md, docs/BENCHMARKS.md): the
 * "before" of every change to those drivers.
 *
 *   drivers.nvme  a 4 KiB read that misses every cache (latency of 256
 *                 single reads, forward through the disk, every other
 *                 4 KiB); 128 KiB reads (the driver's largest command);
 *                 64 MiB read front to back in 1 MiB calls: time per MiB
 *                 (judged), MiB/s and the controller commands per MiB
 *   drivers.ahci  the same on a SATA disk
 *   drivers.usb   a 64 KiB read (one SCSI READ, the transport's largest:
 *                 latency of 128), the same 64 MiB in 1 MiB calls with
 *                 SCSI commands per MiB, and the round trip of an xHCI No
 *                 Op command (ring, doorbell, completion event: latency of
 *                 256)
 *
 * Everything here READS. The reads go straight to the driver (the
 * block_device's ops), around the block cache, so what is measured is
 * the driver and the (emulated) hardware, not the cache. No write is
 * made: the test machine's NVMe and USB copies of the Windows-shaped disk
 * are read-only in QEMU, and nothing about the drivers' writing path
 * differs from their reading path but the opcode and the copy direction.
 *
 * WHICH DISK
 * The test machine (tests/run-tests.sh) has several disks of each kind.
 * For results that compare across boots, each suite takes the same one
 * every time: the smallest whole disk of its bus with at least 72 MiB
 * (the 64 MiB run, and room for the single reads to wander). On the
 * test machine: the 150 MiB Windows-shaped disk (NVMe and USB) and the
 * ext4 disk (SATA, 164 MiB). A machine without such a disk fails the
 * suite with the reason (kbench_fail), rather than measuring something
 * else under the same name.
 *
 * USB disks are found by a thread of their own after the controller has
 * started, a few seconds into the boot; the benchmarks start sooner. So a
 * suite waits up to 15 s for its disk to appear.
 */
#include "test/kbench.h"
#include "block/block.h"
#include "drivers/nvme.h"
#include "drivers/ahci.h"
#include "drivers/usb/xhci.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define MIB_SECTORS     2048u                   /* 1 MiB in sectors          */
#define SEQ_MIB         64u                     /* the long read             */
#define SEQ_SAMPLES     3                       /* ...done this many times   */
#define MIN_DISK_MIB    72u
#define SINGLE_READS    256                     /* latency samples           */
#define USB_READS       128
#define NOOPS           256
#define WAIT_FOR_DISK_MS 15000

struct disk_bench {
    struct kbench_context *kb;
    struct block_device *dev;           /* a whole disk, held          */
    uint8_t *buffer;                    /* 1 MiB                       */
    uint64_t next;                      /* the next sector to read     */
    int error;                          /* the first failure           */
};

/* The smallest whole disk on `bus` with MIN_DISK_MIB or more, held; NULL
 * if none (yet). */
static struct block_device *find_disk(enum block_bus bus)
{
    struct block_device *list[64];
    size_t count = block_get_all(list, 64);
    struct block_device *best = NULL;
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = list[i];
        if (d->parent != NULL || d->bus != bus || d->detached ||
            d->sectors < (uint64_t)MIN_DISK_MIB * MIB_SECTORS)
            continue;
        if (best == NULL || d->sectors < best->sectors)
            best = d;
    }
    if (best != NULL)
        block_hold(best);
    block_put_all(list, count);
    return best;
}

static struct block_device *wait_for_disk(struct kbench_context *kb, enum block_bus bus,
                                          const char *what)
{
    for (uint64_t waited = 0;; waited += 100) {
        struct block_device *d = find_disk(bus);
        if (d != NULL)
            return d;
        if (waited >= WAIT_FOR_DISK_MS) {
            kbench_fail(kb, "no %s disk of %u MiB or more on this machine", what,
                        MIN_DISK_MIB);
            return NULL;
        }
        thread_sleep_ms(100);
    }
}

static bool bench_begin(struct disk_bench *b, struct kbench_context *kb, enum block_bus bus,
                        const char *what)
{
    memset(b, 0, sizeof *b);
    b->kb = kb;
    b->dev = wait_for_disk(kb, bus, what);
    if (b->dev == NULL)
        return false;
    b->buffer = kmalloc(MIB_SECTORS * SECTOR_SIZE);
    if (b->buffer == NULL) {
        kbench_fail(kb, "no memory for a 1 MiB buffer");
        block_put(b->dev);
        return false;
    }
    return true;
}

static void bench_end(struct disk_bench *b)
{
    kfree(b->buffer);
    block_put(b->dev);
}

/* `sectors` from the driver at b->next, which then moves on by `step`
 * (wrapping before the end of the disk). */
static int read_next(struct disk_bench *b, size_t sectors, uint64_t step)
{
    if (b->next + sectors > b->dev->sectors)
        b->next = 0;
    int err = b->dev->ops->read(b->dev, b->next, sectors, b->buffer);
    b->next += step;
    return err;
}

/* Latency of `count` single reads of `sectors`, every other such piece
 * going forward: never where the last ended (no help from a disk's own
 * read-ahead, if it has one). */
static void single_reads(struct disk_bench *b, const char *label, size_t sectors,
                         unsigned count)
{
    kbench_latency_begin(b->kb);
    for (unsigned i = 0; i < count; i++) {
        uint64_t start = kbench_now_ns();
        int err = read_next(b, sectors, 2 * sectors);
        uint64_t took = kbench_now_ns() - start;
        if (err < 0) {
            kbench_fail(b->kb, "%s: %s: %s", label, b->dev->name, error_name(err));
            kbench_latency_end(b->kb, label);
            return;
        }
        kbench_record(b->kb, took);
    }
    kbench_latency_end(b->kb, label);
}

/* For kbench_time: 128 KiB reads, one after another. */
static void read_128k(void *arg, uint64_t n)
{
    struct disk_bench *b = arg;
    for (uint64_t i = 0; i < n && b->error == 0; i++) {
        int err = read_next(b, 256, 256);
        if (err < 0)
            b->error = err;
    }
}

/*
 * SEQ_MIB MiB from sector 0, in 1 MiB calls, SEQ_SAMPLES times: the time
 * per MiB (judged), MiB/s from the median, and `commands()` - the
 * driver's own count of what it sent the hardware - per MiB.
 */
static void sequential(struct disk_bench *b, const char *label, uint64_t (*commands)(void))
{
    uint64_t ps[SEQ_SAMPLES];
    uint64_t before = commands();
    for (unsigned s = 0; s < SEQ_SAMPLES; s++) {
        uint64_t start = kbench_now_ns();
        for (uint64_t m = 0; m < SEQ_MIB; m++) {
            int err = b->dev->ops->read(b->dev, m * MIB_SECTORS, MIB_SECTORS, b->buffer);
            if (err < 0) {
                kbench_fail(b->kb, "%s: %s at MiB %lu: %s", label, b->dev->name, m,
                            error_name(err));
                return;
            }
        }
        ps[s] = (kbench_now_ns() - start) * 1000 / SEQ_MIB;
    }
    uint64_t sent = commands() - before;
    kbench_time_samples(b->kb, label, ps, SEQ_SAMPLES, SEQ_MIB);    /* sorts ps */
    char name[64];
    uint64_t median = ps[SEQ_SAMPLES / 2];
    if (median > 0) {
        ksnprintf(name, sizeof name, "%s_MiB_per_s", label);
        kbench_value(b->kb, name, "MiB_per_s", 1000000000000ull / median);
    }
    ksnprintf(name, sizeof name, "%s_commands", label);
    uint64_t total = (uint64_t)SEQ_SAMPLES * SEQ_MIB;
    kbench_value(b->kb, name, "per_MiB", (sent + total / 2) / total);
}

static uint64_t nvme_commands(void)
{
    struct nvme_interrupt_info info;
    nvme_test_interrupt_info(&info);
    return info.commands;
}

KBENCH(drivers_nvme)
{
    struct disk_bench b;
    if (!bench_begin(&b, kb, BLOCK_BUS_NVME, "NVMe"))
        return;
    /* nvme_commands counts the first controller's: it must be this disk's. */
    if (nvme_test_block_device() != b.dev) {
        kbench_fail(kb, "%s is not the first NVMe disk; its commands can't be counted",
                    b.dev->name);
        bench_end(&b);
        return;
    }
    single_reads(&b, "read_4k_uncached", 8, SINGLE_READS);
    kbench_time(kb, "read_128k", read_128k, &b);
    if (b.error != 0)
        kbench_fail(kb, "read_128k: %s", error_name(b.error));
    sequential(&b, "read_64m_sequential", nvme_commands);
    bench_end(&b);
}

KBENCH(drivers_ahci)
{
    struct disk_bench b;
    if (!bench_begin(&b, kb, BLOCK_BUS_SATA, "SATA"))
        return;
    single_reads(&b, "read_4k_uncached", 8, SINGLE_READS);
    kbench_time(kb, "read_128k", read_128k, &b);
    if (b.error != 0)
        kbench_fail(kb, "read_128k: %s", error_name(b.error));
    sequential(&b, "read_64m_sequential", ahci_commands_issued);
    bench_end(&b);
}

KBENCH(drivers_usb)
{
    struct disk_bench b;
    if (!bench_begin(&b, kb, BLOCK_BUS_USB, "USB"))
        return;
    single_reads(&b, "read_64k_scsi", 128, USB_READS);
    sequential(&b, "read_64m_sequential", xhci_storage_commands);
    bench_end(&b);

    kbench_latency_begin(kb);
    for (unsigned i = 0; i < NOOPS; i++) {
        uint64_t ns;
        int err = xhci_bench_noop(&ns);
        if (err < 0) {
            kbench_fail(kb, "xhci_noop_command: %s", error_name(err));
            break;
        }
        kbench_record(kb, ns);
    }
    kbench_latency_end(kb, "xhci_noop_command");
}
