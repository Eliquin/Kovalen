/*
 * msc.c - USB disks: external hard disks, USB sticks, card readers.
 *
 * A USB disk speaks SCSI, the command language of server disks since the
 * 1980s, wrapped in USB "bulk-only transport" (the USB side is in xhci.c).
 * We need only a handful of its commands:
 *
 *   INQUIRY            who are you? (vendor, product, "I am a disk")
 *   TEST UNIT READY    are you ready? (a hard disk first has to spin up;
 *                      a card reader without a card says "no medium")
 *   REQUEST SENSE      why did the last command fail?
 *   READ CAPACITY      how many blocks, of what size?
 *   MODE SENSE         settings; we want one bit: write-protected? (an SD
 *                      card with its lock switch on)
 *   READ / WRITE       blocks n..m (10-byte commands below 2 TiB, 16-byte
 *                      ones above)
 *
 * All numbers in SCSI commands are big-endian (most significant byte
 * first) - unlike everything else on a PC.
 *
 * WHEN THE DISK GOES AWAY FOR A MOMENT (K710)
 * A USB disk can vanish without being unplugged: its controller is reset
 * after a host system error (xhci.c: every device on it starts again),
 * or its bus drops for a moment. It then comes back as a NEW USB device.
 * Before K710 that was a new disk too: the old one (usb0) stayed dead
 * with everything mounted from it - the system disk and the encrypted
 * vault above it - while the same stick sat there as usb1. Now:
 *   - When the transport goes, a disk that is in use (mounted, an
 *     encrypted volume on it) or holds unwritten data is not forgotten
 *     at once: it WAITS for REATTACH_MS (struct msc_disk.state). Its
 *     reads and writes wait too (transport_get) instead of failing, and
 *     a command that met the loss is sent again once the disk is back.
 *   - A USB disk that appears is first compared with the waiting ones
 *     (find_waiting, same_disk): the same USB ids and serial number, the
 *     same INQUIRY model, size, block size and write protection - and the
 *     same CONTENT: its first IDENT_SECTORS (the MBR, the GPT header and
 *     entries, which hold random identifiers) read back exactly as this
 *     driver last wrote or read them, and so does every clean block the
 *     cache holds of it (block_sample_clean). Only then is the existing
 *     block device handed the new transport (adopt): its partitions,
 *     mounts, open files, the volume above it and its kept writes carry
 *     on, and the writes that waited go to it - never before the check.
 *   - Anything that does not match, more than one waiting disk that
 *     matches, a partition table write the loss cut off (ident_unsure):
 *     refused, with a log line that says why. The new device is then a
 *     new disk, as before K710, and the old one is lost when its time is
 *     up - a different stick is never written with another disk's data.
 *   - Not back within REATTACH_MS: what happened before K710 - the disk
 *     is unplugged (its reads and writes fail, it is unmounted when its
 *     files are closed), with a line that says it was lost and what to
 *     do.
 * One limit stays (K711): a drive that lost its POWER in the gap may
 * have lost writes still in its own cache (since the last flush, a few
 * seconds); the content check catches that only where it compares.
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/usb/msc.h"
#include "drivers/driver_list.h"
#include "block/block.h"
#include "fs/storage.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/list.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "drivers/timer.h"

#define SCSI_TEST_UNIT_READY    0x00
#define SCSI_REQUEST_SENSE      0x03
#define SCSI_INQUIRY            0x12
#define SCSI_MODE_SENSE_6       0x1A
#define SCSI_READ_CAPACITY_10   0x25
#define SCSI_READ_10            0x28
#define SCSI_WRITE_10           0x2A
#define SCSI_START_STOP_UNIT    0x1B
#define SCSI_SYNCHRONIZE_CACHE  0x35
#define SCSI_READ_16            0x88
#define SCSI_WRITE_16           0x8A
#define SCSI_READ_CAPACITY_16   0x9E

#define SENSE_NOT_READY         0x2
#define SENSE_ILLEGAL_REQUEST   0x5
#define SENSE_UNIT_ATTENTION    0x6
#define ASC_NO_MEDIUM           0x3A

#define READY_WAIT_MS           20000   /* a big disk spinning up */

/* WHEN THE DISK GOES AWAY FOR A MOMENT. How long a disk in use waits to
 * come back (a stick is back ~1 s after a controller reset; a hard disk
 * may need READY_WAIT_MS to spin up again). Owner to confirm (K710). */
#define REATTACH_MS             30000
/* The first sectors, kept as this driver last read or wrote them: the
 * MBR (0), the GPT header (1) and 128 entries (2-33), rounded up to whole
 * 4 KiB blocks for disks with 4 KiB sectors. At most 64 (a bit each in
 * ident_unsure). */
#define IDENT_SECTORS           40
/* Clean cached blocks compared when a disk comes back. */
#define SAMPLE_BLOCKS           16
/* A transport that failed with -ENODEV is reported gone soon after (the
 * USB driver sets `gone` at its next turn): waited for at most this long. */
#define GONE_WAIT_MS            5000
/* A new device that matches a disk not yet seen as gone (its thread
 * looks every 200 ms) waits this long for it. */
#define CANDIDATE_WAIT_MS       3000
/* One request meets the loss of the transport at most this often (each
 * time waiting for the disk to come back): a disk that keeps dropping
 * fails the request instead of holding it for minutes. */
#define TRANSPORT_LOSSES_MAX    3

enum msc_state {
    MSC_ATTACHED,                       /* t works (or will be seen gone)  */
    MSC_GOING,                          /* t is gone; commands on it end   */
    MSC_WAITING,                        /* no transport: waiting to come back */
    MSC_LOST,                           /* given up: everything fails      */
};

_Static_assert((int)MSC_ATTACHED == MSC_TEST_ATTACHED && (int)MSC_GOING == MSC_TEST_GOING &&
               (int)MSC_WAITING == MSC_TEST_WAITING && (int)MSC_LOST == MSC_TEST_LOST,
               "the tests' names of the states");

struct msc_disk {
    struct block_device dev;
    uint32_t block_size;
    uint64_t blocks;
    bool     no_cache_sync;             /* the bridge refused SYNCHRONIZE
                                           CACHE as unknown (msc_flush)  */
    bool     write_protected;
    /* Who it is (same_disk): */
    uint16_t vendor, product;           /* the USB ids                     */
    char     serial[MSC_SERIAL_MAX];    /* the USB serial number ("" none) */
    /* Its first ident_sectors as last read or written (ident_lock); a
     * set bit: a write of that sector was cut off by the loss - its
     * content is unknown, so the disk is never taken back. */
    struct mutex ident_lock;
    uint8_t *ident;
    uint32_t ident_sectors;
    uint64_t ident_unsure;
    /* The transport and the state (state_lock, interrupts off; waiters on
     * state_wait). `t` is used only between transport_get and
     * transport_put (counted in `inflight`), so the thread that owns it
     * can let it go once inflight is 0 (MSC_GOING). */
    struct spinlock state_lock;
    struct wait_queue state_wait;
    enum msc_state state;
    const struct msc_transport *t;
    uint32_t inflight;
    uint32_t reattached;                /* times it came back              */
    uint64_t epoch;                     /* +1 each time it came back: the
                                           thread that waited sees it    */
    bool     alone;                     /* msc_test_flush's: no thread runs
                                           its life, nothing waits        */
    struct list_node node;              /* msc_disks (msc_lock)            */
};

/* Every USB disk registered, for find_waiting. Taken before a disk's
 * ident_lock and state_lock, never while holding either; held across the
 * check of a device that came back, so a waiting disk it looks at is not
 * freed meanwhile (lose() takes it to leave the list). */
static struct mutex msc_lock = MUTEX_INIT(msc_lock, "usb disks");
static struct list_node msc_disks = LIST_INIT(msc_disks);
static uint32_t reattach_ms = REATTACH_MS;      /* msc_test_set_reattach_ms */
static uint64_t reattach_refusals;              /* atomic, for the tests    */

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int run(const struct msc_transport *t, const uint8_t *cdb, uint8_t length, bool in,
               void *data, uint32_t size, uint32_t *actual)
{
    uint32_t ignored;
    return t->command(t->context, cdb, length, in, data, size, actual ? actual : &ignored);
}

/*
 * The sense data of REQUEST SENSE, in either of its two formats (SPC-4,
 * 4.5): "fixed" (response code 0x70 current, 0x71 deferred; the key in
 * byte 2, the additional sense code in byte 12) or "descriptor" (0x72,
 * 0x73; the key in byte 1, the code in byte 2). Most USB bridges answer
 * in the fixed format, which is what we ask for (DESC = 0), but a device
 * may use the descriptor format anyway - and then byte 2 of the reply is
 * NOT its sense key. `got` is how many bytes the device really sent:
 * fields it did not send are not read. Returns the key (0-15) and sets
 * *asc, or -1 for a reply that is too short or of an unknown format.
 */
int msc_parse_sense(const uint8_t *sense, uint32_t got, uint8_t *asc)
{
    if (got < 1)
        return -1;
    switch (sense[0] & 0x7F) {
    case 0x70:
    case 0x71:
        if (got < 13)
            return -1;
        *asc = sense[12];
        return sense[2] & 0xF;
    case 0x72:
    case 0x73:
        if (got < 3)
            return -1;
        *asc = sense[2];
        return sense[1] & 0xF;
    default:
        return -1;
    }
}

/* Why did the last command fail? Returns the sense key (0-15) and sets
 * *asc ("additional sense code"), or -1. */
static int request_sense(const struct msc_transport *t, uint8_t *asc)
{
    uint8_t cdb[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
    uint8_t sense[18];
    memset(sense, 0, sizeof sense);
    uint32_t got;
    if (run(t, cdb, 6, true, sense, sizeof sense, &got) != 0)
        return -1;
    if (got > sizeof sense)
        got = sizeof sense;             /* the transport's claim, bounded */
    return msc_parse_sense(sense, got, asc);
}

/* A command that may fail once because the disk was just reset or had a
 * hiccup ("unit attention"): run it, and once more if so. */
static int run_retrying(const struct msc_transport *t, const uint8_t *cdb, uint8_t length,
                        bool in, void *data, uint32_t size, uint32_t *actual)
{
    for (int attempt = 0;; attempt++) {
        int result = run(t, cdb, length, in, data, size, actual);
        if (result == 0 || result == -ENODEV || attempt == 2)
            return result < 0 ? result : result == 0 ? 0 : -EIO;
        if (result == 1) {
            uint8_t asc;
            int key = request_sense(t, &asc);
            if (key != SENSE_UNIT_ATTENTION && key != 0) {
                if (attempt == 0)
                    klog_warn("USB disk: command %02x failed (sense %d/%02x)", cdb[0], key, asc);
                return -EIO;
            }
        }
        /* -EIO: the transport was reset; try again. */
    }
}

/* READ or WRITE `blocks` of the disk's blocks from `block` through `t`:
 * 0, -ENODEV (the transport is gone) or -EIO. Commands of at most
 * t->max_transfer bytes. */
static int rw_blocks(const struct msc_transport *t, uint32_t block_size, uint64_t block,
                     uint64_t blocks, uint8_t *p, bool write)
{
    uint32_t per_command = t->max_transfer / block_size;
    if (per_command == 0)
        return -EIO;
    while (blocks > 0) {
        uint32_t n = blocks < per_command ? (uint32_t)blocks : per_command;
        uint8_t cdb[16];
        uint8_t length;
        memset(cdb, 0, sizeof cdb);
        if (block + n <= UINT32_MAX) {
            cdb[0] = write ? SCSI_WRITE_10 : SCSI_READ_10;
            put_be32(cdb + 2, (uint32_t)block);
            cdb[7] = (uint8_t)(n >> 8);
            cdb[8] = (uint8_t)n;
            length = 10;
        } else {
            cdb[0] = write ? SCSI_WRITE_16 : SCSI_READ_16;
            put_be32(cdb + 2, (uint32_t)(block >> 32));
            put_be32(cdb + 6, (uint32_t)block);
            put_be32(cdb + 10, n);
            length = 16;
        }
        uint32_t size = n * block_size, moved;
        int err = run_retrying(t, cdb, length, !write, p, size, &moved);
        if (err == -ENODEV || (err != 0 && *t->gone))
            return -ENODEV;
        if (err == 0 && moved != size)
            err = -EIO;
        if (err < 0)
            return -EIO;
        p += size;
        block += n;
        blocks -= n;
    }
    return 0;
}

/* A disk's state_lock, with interrupts off as wait_queue_wait needs.
 * (The host fuzzer, tools/fuzz/storage/fuzz_usb.c, runs one thread and
 * may not switch interrupts: there it is nothing.) */
static inline uint64_t state_lock(struct msc_disk *d)
{
#ifdef KOVALEN_HOST_FUZZ
    (void)d;
    return 0;
#else
    return spin_lock_irqsave(&d->state_lock);
#endif
}

static inline void state_unlock(struct msc_disk *d, uint64_t flags)
{
#ifdef KOVALEN_HOST_FUZZ
    (void)d;
    (void)flags;
#else
    spin_unlock_irqrestore(&d->state_lock, flags);
#endif
}

/* Wake everyone waiting on the disk's state (state_lock held). */
static void state_changed_locked(struct msc_disk *d)
{
    wait_queue_wake_all(&d->state_wait);
}

/*
 * The transport to send a command through, counted in `inflight` until
 * transport_put; NULL when the disk is lost. While the disk is away
 * (going, waiting) this WAITS - for its return or its loss, both of
 * which its own thread decides within REATTACH_MS; the wait is bounded
 * here too (REATTACH_MS + GONE_WAIT_MS + CANDIDATE_WAIT_MS from now), so
 * a mistake there could not hold a reader for ever. Without `wait`, NULL
 * at once unless the transport works now.
 */
static const struct msc_transport *transport_get(struct msc_disk *d, bool wait)
{
    uint64_t limit = timer_deadline_ms((uint64_t)__atomic_load_n(&reattach_ms, __ATOMIC_RELAXED) +
                                       GONE_WAIT_MS + CANDIDATE_WAIT_MS);
    const struct msc_transport *t = NULL;
    uint64_t flags = state_lock(d);
    for (;;) {
        if (d->state == MSC_ATTACHED && !*d->t->gone) {
            t = d->t;
            d->inflight++;
            break;
        }
        if (!wait || d->state == MSC_LOST || timer_ticks() >= limit)
            break;
        /* Gone but not seen yet, going, or waiting: its thread moves it
         * on (it looks every 200 ms). The 250 ms wake is a safety net. */
        uint64_t next = timer_deadline_ms(250);
        wait_queue_wait(&d->state_wait, &d->state_lock, next < limit ? next : limit);
    }
    state_unlock(d, flags);
    return t;
}

static void transport_put(struct msc_disk *d)
{
    uint64_t flags = state_lock(d);
    KASSERT(d->inflight > 0);
    if (--d->inflight == 0)
        state_changed_locked(d);
    state_unlock(d, flags);
}

/* `t` failed with -ENODEV: wait until the disk's thread has seen it gone
 * (the state moved on, or another transport took its place). False if
 * that did not happen within GONE_WAIT_MS - then the command fails. */
static bool wait_off(struct msc_disk *d, const struct msc_transport *t)
{
    if (d->alone)
        return false;
    uint64_t limit = timer_deadline_ms(GONE_WAIT_MS);
    uint64_t flags = state_lock(d);
    while (d->state == MSC_ATTACHED && d->t == t && timer_ticks() < limit) {
        uint64_t next = timer_deadline_ms(100);
        wait_queue_wait(&d->state_wait, &d->state_lock, next < limit ? next : limit);
    }
    bool moved = d->state != MSC_ATTACHED || d->t != t;
    state_unlock(d, flags);
    return moved;
}

/* The sectors of [lba, lba + count) inside the kept first sectors, as a
 * bit mask (0: none). */
static uint64_t ident_mask(const struct msc_disk *d, uint64_t lba, uint64_t count)
{
    if (lba >= d->ident_sectors)
        return 0;
    uint64_t end = lba + count < d->ident_sectors ? lba + count : d->ident_sectors;
    uint64_t mask = 0;
    for (uint64_t s = lba; s < end; s++)
        mask |= 1ull << s;
    return mask;
}

/*
 * Read or write sectors (512 bytes) as the disk's blocks. Each piece goes
 * through the transport of the moment: a piece that met the loss of the
 * transport waits for the disk to come back and is sent again there (a
 * whole piece: reads and writes of the same data may be repeated), or
 * fails when the disk is lost. A write of the first sectors keeps the
 * copy that same_disk compares - updated before the piece's transport is
 * given back, so a check that comes after sees it; a write the loss cut
 * off marks its sectors unknown.
 */
static int transfer(struct block_device *dev, uint64_t lba, size_t count, void *buffer,
                    bool write)
{
    struct msc_disk *d = dev->driver_data;
    uint64_t bytes = (uint64_t)count * SECTOR_SIZE, offset = lba * SECTOR_SIZE;
    if (offset % d->block_size || bytes % d->block_size)
        return -EIO;                    /* the block layer only asks whole blocks */
    uint64_t block = offset / d->block_size, blocks = bytes / d->block_size;
    uint32_t per_sector = d->block_size / SECTOR_SIZE;
    uint8_t *p = buffer;
    int losses = 0;
    while (blocks > 0) {
        const struct msc_transport *t = transport_get(d, true);
        if (t == NULL)
            return -EIO;
        uint32_t per_command = t->max_transfer / d->block_size;
        uint64_t n = per_command == 0 ? 0 : blocks < per_command ? blocks : per_command;
        int err = n == 0 ? -EIO : rw_blocks(t, d->block_size, block, n, p, write);
        uint64_t mask = write ? ident_mask(d, block * per_sector, n * per_sector) : 0;
        if (mask != 0) {
            mutex_lock(&d->ident_lock);
            if (err == 0) {
                uint64_t first = block * per_sector;
                uint64_t end = first + n * per_sector;
                if (end > d->ident_sectors)
                    end = d->ident_sectors;
                memcpy(d->ident + first * SECTOR_SIZE, p, (end - first) * SECTOR_SIZE);
                d->ident_unsure &= ~mask;
            } else if (err == -ENODEV) {
                d->ident_unsure |= mask;
            }
            mutex_unlock(&d->ident_lock);
        }
        transport_put(d);
        if (err == -ENODEV) {
            if (++losses >= TRANSPORT_LOSSES_MAX || !wait_off(d, t))
                return -EIO;
            continue;                   /* the next transport, or lost */
        }
        if (err < 0)
            return -EIO;
        p += n * d->block_size;
        block += n;
        blocks -= n;
    }
    return 0;
}

static int msc_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return transfer(dev, lba, count, buffer, false);
}

static int msc_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    /* The block layer refuses writes to a read-only device already; the
     * driver refuses too, so the "usbdisk=rw" protection does not rest on
     * a single check far away from the hardware. The one exception (the
     * boot stick's own space, K171) is checked here again too. */
    if (dev->read_only && !block_driver_may_write(dev, lba, count))
        return -EROFS;
    return transfer(dev, lba, count, (void *)buffer, true);
}

/*
 * Empty the drive's write cache (SYNCHRONIZE CACHE (10)): what block_sync
 * relies on to say "it is on the disk". So it counts as done only when
 * the drive says so (G6): a transport that broke, an unplugged disk, or a
 * drive that answers CHECK CONDITION for any other reason (NOT READY, a
 * MEDIUM ERROR while writing its cache back) is -EIO - the block layer
 * then keeps the disk "unflushed" and tries again, and a save that waited
 * for this hears that it failed. The one exception: many USB bridges do
 * not implement the command at all and answer ILLEGAL REQUEST ("invalid
 * command operation code"). Such a bridge has nothing we could ask to
 * flush - it writes through, or keeps its cache to itself - so that is
 * not an error; it is remembered, and the command is not sent again. A
 * UNIT ATTENTION (the drive was reset, or its medium changed) means the
 * command was not run: it is sent again, up to three times in all, as is
 * one that met a transport reset.
 */
static int flush_on(struct msc_disk *d, const struct msc_transport *t)
{
    uint8_t cdb[10] = { SCSI_SYNCHRONIZE_CACHE };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (*t->gone)
            return -ENODEV;
        int result = run(t, cdb, 10, false, NULL, 0, NULL);
        if (result == 0)
            return 0;
        if (result == -ENODEV)
            return -ENODEV;
        if (result < 0)
            continue;                   /* the transport was reset: again */
        uint8_t asc = 0;
        int key = request_sense(t, &asc);   /* also clears the condition */
        if (key == SENSE_ILLEGAL_REQUEST) {
            d->no_cache_sync = true;
            klog_detail("%s: the drive has no SYNCHRONIZE CACHE; its writes are not "
                        "flushed by command", d->dev.name);
            return 0;
        }
        if (key == SENSE_UNIT_ATTENTION)
            continue;
        klog_warn("%s: the drive could not empty its write cache (%s %d/%02x)",
                  d->dev.name, key < 0 ? "no sense data," : "sense", key, asc);
        return -EIO;
    }
    klog_warn("%s: the drive did not empty its write cache (three tries)", d->dev.name);
    return -EIO;
}

/* A flush that met the loss of the transport waits for the disk to come
 * back and is sent there (K710): the same drive, so its cache holds what
 * it took before. Lost: -EIO. */
static int flush_disk(struct msc_disk *d)
{
    for (int losses = 0; losses < TRANSPORT_LOSSES_MAX; losses++) {
        if (d->no_cache_sync)
            return 0;
        const struct msc_transport *t = transport_get(d, true);
        if (t == NULL)
            return -EIO;
        int result = flush_on(d, t);
        transport_put(d);
        if (result != -ENODEV)
            return result;
        if (!wait_off(d, t))
            return -EIO;
    }
    return -EIO;
}

static int msc_flush(struct block_device *dev)
{
    return flush_disk(dev->driver_data);
}

/* The power is about to go: empty the drive's cache, then STOP it (a
 * hard disk parks its heads instead of an emergency retract; flash
 * drives finish their housekeeping). Neither writes the media. The
 * drive is stopped even when the flush failed (its own cache is then its
 * last chance), and the first failure is what is returned. A disk that
 * is away at this moment is not waited for. */
static int msc_shutdown(struct block_device *dev)
{
    struct msc_disk *d = dev->driver_data;
    const struct msc_transport *t = transport_get(d, false);
    if (t == NULL)
        return -ENODEV;
    int flushed = d->no_cache_sync ? 0 : flush_on(d, t);
    uint8_t cdb[6] = { SCSI_START_STOP_UNIT, 0, 0, 0, 0, 0 };  /* START = 0 */
    int result = run(t, cdb, 6, false, NULL, 0, NULL);
    if (result == 1) {
        uint8_t asc;
        request_sense(t, &asc);
    }
    transport_put(d);
    if (flushed == -ENODEV)
        flushed = -EIO;
    if (flushed < 0)
        return flushed;
    return result == 0 ? 0 : -EIO;
}

/* A disk structure with nothing in it yet but its locks. */
static struct msc_disk *disk_new(void)
{
    struct msc_disk *d = kzalloc(sizeof *d);
    if (d == NULL)
        return NULL;
    mutex_init(&d->ident_lock, "usb disk identity");
    d->state_lock = (struct spinlock)SPINLOCK_INIT("usb disk state");
    wait_queue_init(&d->state_wait, "usb disk state");
    d->state = MSC_ATTACHED;
    list_init(&d->node);
    return d;
}

int msc_test_flush(const struct msc_transport *t, bool *no_cache_sync)
{
    struct msc_disk *d = disk_new();
    if (d == NULL)
        return -ENOMEM;
    d->t = t;
    d->alone = true;
    d->no_cache_sync = *no_cache_sync;
    strlcpy(d->dev.name, "usbtest", sizeof d->dev.name);
    d->dev.driver_data = d;
    int result = msc_flush(&d->dev);
    *no_cache_sync = d->no_cache_sync;
    kfree(d);
    return result;
}

static const struct block_ops msc_ops = {
    .read = msc_read, .write = msc_write, .flush = msc_flush, .shutdown = msc_shutdown,
};

/* Copy a space-padded SCSI text field, trimmed. */
static void copy_text(char *out, size_t size, const uint8_t *in, size_t length)
{
    size_t n = 0;
    for (size_t i = 0; i < length && n + 1 < size; i++)
        out[n++] = in[i] >= 0x20 && in[i] < 0x7F ? (char)in[i] : ' ';
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = '\0';
}

/* Wait for the disk: false if it never got ready (or has no medium). */
static bool wait_ready(const struct msc_transport *t, const char *what)
{
    uint8_t cdb[6] = { SCSI_TEST_UNIT_READY };
    bool told = false;
    for (int waited = 0; waited < READY_WAIT_MS && !*t->gone; waited += 250) {
        int result = run(t, cdb, 6, false, NULL, 0, NULL);
        if (result == 0)
            return true;
        if (result == -ENODEV)
            return false;
        uint8_t asc = 0;
        int key = result == 1 ? request_sense(t, &asc) : -1;
        if (key == SENSE_NOT_READY && asc == ASC_NO_MEDIUM) {
            klog_info("USB disk %s: no medium (an empty card reader?)", what);
            return false;
        }
        if (key == SENSE_UNIT_ATTENTION)
            continue;                   /* "I was reset": ask again at once */
        if (!told && waited >= 1000) {
            klog_info("USB disk %s: waiting for it to be ready (spinning up?)", what);
            told = true;
        }
        thread_sleep_ms(250);
    }
    return !*t->gone;                   /* some never say ready but work: try */
}

static bool read_capacity(const struct msc_transport *t, uint64_t *blocks, uint32_t *size)
{
    uint8_t cdb10[10] = { SCSI_READ_CAPACITY_10 };
    uint8_t reply[32];
    memset(reply, 0, sizeof reply);
    uint32_t got;
    if (run_retrying(t, cdb10, 10, true, reply, 8, &got) != 0 || got < 8)
        return false;
    uint32_t last = get_be32(reply);
    *size = get_be32(reply + 4);
    *blocks = (uint64_t)last + 1;
    if (last == 0xFFFFFFFF) {
        /* Over 2 TiB: the 16-byte form has room for the number. */
        uint8_t cdb16[16] = { SCSI_READ_CAPACITY_16, 0x10 };
        put_be32(cdb16 + 10, 32);
        if (run_retrying(t, cdb16, 16, true, reply, 32, &got) != 0 || got < 12)
            return false;
        *blocks = ((uint64_t)get_be32(reply) << 32 | get_be32(reply + 4)) + 1;
        *size = get_be32(reply + 8);
    }
    return true;
}

/* Is the medium write-protected? (If the disk won't say: no.) */
static bool write_protected(const struct msc_transport *t)
{
    uint8_t cdb[6] = { SCSI_MODE_SENSE_6, 0, 0x3F, 0, 192, 0 };    /* all pages */
    uint8_t reply[192];
    uint32_t got;
    int result = run(t, cdb, 6, true, reply, sizeof reply, &got);
    if (result == 1) {
        uint8_t asc;
        request_sense(t, &asc);                 /* clear the error */
        return false;
    }
    /* Header: length, medium type, device-specific byte (bit 7: WP). */
    return result == 0 && got >= 4 && (reply[2] & 0x80);
}

static void size_text(uint64_t bytes, char *out, size_t size)
{
    if (bytes >= (1ull << 30))
        ksnprintf(out, size, "%lu.%lu GiB", bytes >> 30, ((bytes >> 20) & 1023) * 10 / 1024);
    else
        ksnprintf(out, size, "%lu MiB", bytes >> 20);
}

/*
 * Who is this disk: INQUIRY (a disk?), ready, its size, write protection,
 * and its first sectors - read through `d->t` alone, nothing registered.
 * False if it is not usable. A disk whose first sectors can't be read
 * is still usable (`image` reads what it can), but is never taken for a
 * disk that went away (ident stays NULL).
 */
static bool probe_identity(struct msc_disk *d, const char *what)
{
    const struct msc_transport *t = d->t;
    uint8_t cdb[6] = { SCSI_INQUIRY, 0, 0, 0, 36, 0 };
    uint8_t inquiry[36];
    memset(inquiry, 0, sizeof inquiry);
    uint32_t got;
    if (run_retrying(t, cdb, 6, true, inquiry, sizeof inquiry, &got) != 0 || got < 5) {
        klog_warn("USB disk %s: doesn't answer INQUIRY", what);
        return false;
    }
    if ((inquiry[0] & 0x1F) != 0) {
        klog_info("USB disk %s: SCSI device type %u, not a disk", what, inquiry[0] & 0x1F);
        return false;
    }
    char vendor[12], product[20];
    copy_text(vendor, sizeof vendor, inquiry + 8, 8);
    copy_text(product, sizeof product, inquiry + 16, 16);
    ksnprintf(d->dev.model, sizeof d->dev.model, "%s%s%s", vendor, vendor[0] ? " " : "",
              product);

    if (!wait_ready(t, what))
        return false;
    if (!read_capacity(t, &d->blocks, &d->block_size)) {
        klog_warn("USB disk %s: can't read its size", what);
        return false;
    }
    /* The size is whatever the device says. Over 2^48 sectors (128 PiB)
     * is a lie, and refusing it keeps every byte and sector count below
     * from overflowing (sectors here, lba * 512 in transfer). */
    if (d->block_size < SECTOR_SIZE || d->block_size > 4096 ||
        (d->block_size & (d->block_size - 1)) || d->blocks == 0 ||
        d->blocks > (1ull << 48) / (d->block_size / SECTOR_SIZE)) {
        klog_warn("USB disk %s: %lu blocks of %u bytes: not supported", what, d->blocks,
                  d->block_size);
        return false;
    }
    if (t->max_transfer < d->block_size)
        return false;
    d->dev.sectors = d->blocks * (d->block_size / SECTOR_SIZE);
    d->write_protected = write_protected(t);
    d->vendor = t->vendor;
    d->product = t->product;
    memcpy(d->serial, t->serial, sizeof d->serial);
    d->serial[sizeof d->serial - 1] = '\0';

    /* The first sectors, whole blocks of the disk. */
    uint32_t per_block = d->block_size / SECTOR_SIZE;
    uint64_t sectors = d->dev.sectors < IDENT_SECTORS ? d->dev.sectors : IDENT_SECTORS;
    sectors -= sectors % per_block;
    uint8_t *ident = sectors > 0 ? kmalloc(sectors * SECTOR_SIZE) : NULL;
    if (ident != NULL &&
        rw_blocks(t, d->block_size, 0, sectors / per_block, ident, false) == 0) {
        d->ident = ident;
        d->ident_sectors = (uint32_t)sectors;
    } else {
        kfree(ident);
        klog_detail("USB disk %s: its first sectors can't be read (it is never taken back "
                    "after a drop)", what);
    }
    return true;
}

/* Make a new disk of it: "usbN", read-only unless the boot option allows
 * writing, its partitions read. False if no name was free. */
static bool register_new(struct msc_disk *d, const char *what)
{
    bool protected = d->write_protected;
    d->dev.read_only = protected || !boot_cmdline_has("usbdisk=rw");
    if (protected)
        strlcpy(d->dev.read_only_reason, "the drive is write-protected",
                sizeof d->dev.read_only_reason);
    else if (d->dev.read_only)
        strlcpy(d->dev.read_only_reason, "started without the boot option usbdisk=rw",
                sizeof d->dev.read_only_reason);
    /* Read-only only by the boot gate: if this turns out to be the stick
     * Kovalen started from, its own space may be written (bootdisk.c). */
    d->dev.boot_gate = !protected && d->dev.read_only && d->block_size == SECTOR_SIZE;
    d->dev.bus = BLOCK_BUS_USB;
    d->dev.ops = &msc_ops;
    d->dev.driver_data = d;
    d->dev.ejected = d->t->no_automount;    /* the tests mount by hand */
    /* usb0, usb1, ...: the first name not in use. */
    for (int n = 0; n < 100; n++) {
        ksnprintf(d->dev.name, sizeof d->dev.name, "usb%d", n);
        if (!block_exists(d->dev.name) && block_register(&d->dev) == 0)
            break;
        if (n == 99)
            return false;
    }
    mutex_lock(&msc_lock);
    list_push_back(&msc_disks, &d->node);
    mutex_unlock(&msc_lock);
    char size[24];
    size_text(d->dev.sectors * SECTOR_SIZE, size, sizeof size);
    klog_ok("USB disk %s: %s \"%s\", %s%s", what, d->dev.name, d->dev.model, size,
            protected ? ", write-protected" :
            d->dev.read_only ? ", read-only (boot option usbdisk=rw to write)" : "");
    if (d->block_size != SECTOR_SIZE)
        klog_detail("%u-byte blocks%s", d->block_size,
                    " (partition tables written for them may not be found)");
    if (block_scan_partitions(&d->dev) > 0)
        block_log_partitions(&d->dev);
    return true;
}

static void disk_free(struct msc_disk *d)
{
    kfree(d->ident);
    kfree(d);
}

/* Could `fresh` be the disk `c` was, by what the device says of itself?
 * (The content is compared after this, same_content.) */
static bool same_identity(const struct msc_disk *c, const struct msc_disk *fresh)
{
    return c->vendor == fresh->vendor && c->product == fresh->product &&
           strcmp(c->serial, fresh->serial) == 0 &&
           strcmp(c->dev.model, fresh->dev.model) == 0 &&
           c->blocks == fresh->blocks && c->block_size == fresh->block_size &&
           c->write_protected == fresh->write_protected;
}

/*
 * Does `fresh` hold what waiting disk `c` held? Its first sectors exactly
 * as c's driver last read or wrote them (no write of them cut off), and
 * every clean block c's cache holds (block_sample_clean) - read through
 * fresh's transport. Writes to c wait meanwhile (it has no transport), so
 * neither changes under the check. msc_lock held (c is not freed). On
 * false, `why` (size bytes) says why for the log.
 */
static bool same_content(struct msc_disk *c, struct msc_disk *fresh, size_t *compared,
                         char *why, size_t size)
{
    *compared = 0;
    mutex_lock(&c->ident_lock);
    bool ok = false;
    if (c->ident == NULL || fresh->ident == NULL)
        strlcpy(why, "its first sectors could not be read", size);
    else if (c->ident_unsure != 0)
        strlcpy(why, "a write of its partition table was cut off by the drop", size);
    else if (c->ident_sectors != fresh->ident_sectors ||
             memcmp(c->ident, fresh->ident, (size_t)c->ident_sectors * SECTOR_SIZE) != 0)
        strlcpy(why, "its partition table differs", size);
    else
        ok = true;
    mutex_unlock(&c->ident_lock);
    if (!ok)
        return false;

    struct block_sample *samples = kmalloc(SAMPLE_BLOCKS * sizeof *samples);
    uint8_t *buffer = kmalloc(8 * SECTOR_SIZE);
    if (samples == NULL || buffer == NULL) {
        kfree(samples);
        kfree(buffer);
        strlcpy(why, "there was no memory to compare its content", size);
        return false;
    }
    size_t n = block_sample_clean(&c->dev, samples, SAMPLE_BLOCKS);
    uint32_t per_block = c->block_size / SECTOR_SIZE;
    for (size_t i = 0; i < n && ok; i++) {
        /* Cache blocks are 8 sectors from a multiple of 8: whole disk
         * blocks for every block size here (512 to 4096). */
        KASSERT(samples[i].lba % per_block == 0 && samples[i].sectors % per_block == 0);
        int err = rw_blocks(fresh->t, c->block_size, samples[i].lba / per_block,
                            samples[i].sectors / per_block, buffer, false);
        if (err != 0) {
            ksnprintf(why, size, "sector %lu could not be read back", samples[i].lba);
            ok = false;
        } else if (memcmp(buffer, samples[i].data, samples[i].sectors * SECTOR_SIZE) != 0) {
            ksnprintf(why, size, "sector %lu differs from what was there", samples[i].lba);
            ok = false;
        }
    }
    *compared = n;
    kfree(samples);
    kfree(buffer);
    return ok;
}

/*
 * A device that just appeared (`fresh`, probed): is it a disk waiting to
 * come back? Then that disk is handed fresh's transport and returned; the
 * caller frees `fresh`. NULL: a new disk (nothing waits that it could
 * be), or refused (logged: it is not taken for the disk it looks like).
 */
static struct msc_disk *reattach(struct msc_disk *fresh, const char *what)
{
    uint64_t limit = timer_deadline_ms(CANDIDATE_WAIT_MS);
    struct msc_disk *match = NULL;
    size_t matches;
    bool pending;
    mutex_lock(&msc_lock);
    for (;;) {
        matches = 0;
        pending = false;
        list_for_each(node, &msc_disks) {
            struct msc_disk *c = list_entry(node, struct msc_disk, node);
            if (!same_identity(c, fresh))
                continue;
            uint64_t flags = state_lock(c);
            enum msc_state state = c->state;
            bool gone = state == MSC_ATTACHED && *c->t->gone;
            state_unlock(c, flags);
            if (state == MSC_WAITING) {
                match = c;
                matches++;
            } else if (state == MSC_GOING || gone) {
                pending = true;         /* about to wait: give it a moment */
            }
        }
        if (matches > 0 || !pending || timer_ticks() >= limit)
            break;
        mutex_unlock(&msc_lock);
        thread_sleep_ms(100);
        mutex_lock(&msc_lock);
    }
    if (matches == 0) {
        mutex_unlock(&msc_lock);
        return NULL;
    }
    char why[96];
    size_t compared = 0;
    bool same = false;
    if (matches > 1 || pending)
        strlcpy(why, "more than one disk that went away looks the same", sizeof why);
    else
        same = same_content(match, fresh, &compared, why, sizeof why);
    bool adopted = false;
    if (same) {
        uint64_t flags = state_lock(match);
        if (match->state == MSC_WAITING) {
            match->t = fresh->t;
            match->state = MSC_ATTACHED;
            match->epoch++;
            match->reattached++;
            state_changed_locked(match);
            adopted = true;
        }
        state_unlock(match, flags);
        if (!adopted)
            strlcpy(why, "its time to come back ran out", sizeof why);
    }
    char name[BLOCK_NAME_MAX];
    strlcpy(name, match->dev.name, sizeof name);
    if (adopted) {
        __atomic_store_n(&match->dev.reattaching, false, __ATOMIC_RELEASE);
        klog_ok("USB disk %s: %s is back - the same USB ids%s, size and partition table, "
                "and %lu cached blocks read back unchanged; its volumes and open files "
                "carry on", what, name, fresh->serial[0] ? ", serial number" : "",
                (uint64_t)compared);
    }
    mutex_unlock(&msc_lock);
    if (!adopted) {
        __atomic_add_fetch(&reattach_refusals, 1, __ATOMIC_RELAXED);
        klog_warn("USB disk %s looks like %s, which went away, but %s: it is NOT taken for "
                  "%s and nothing of %s's is written to it. It becomes a new disk; %s is "
                  "lost if it does not come back in time", what, name, why, name, name, name);
        return NULL;
    }
    block_changed();
    return match;
}

/*
 * The disk is lost (unplugged, or not back in time): what happened before
 * K710. Unmount and forget it. Programs may still have files open there:
 * then wait (their reads fail meanwhile) and try again.
 */
static void lose(struct msc_disk *d)
{
    klog_info("USB disk %s unplugged", d->dev.name);
    d->dev.detached = true;
    bool told = false;
    while (storage_forget(&d->dev) < 0) {
        if (!told)
            klog_warn("%s: files are still open there; it is released when they're closed",
                      d->dev.name);
        told = true;
        thread_sleep_ms(1000);
    }
    driver_detach(DRIVER_USB_STORAGE, d->dev.name);
    mutex_lock(&msc_lock);
    list_remove(&d->node);
    mutex_unlock(&msc_lock);
    disk_free(d);
}

/*
 * The life of disk `d` while its transport is `t`: until `t` is gone.
 * Then: let `t` go (the commands on it end: MSC_GOING), and if the disk
 * is worth waiting for - in use, or holding unwritten data - wait up to
 * reattach_ms for reattach() to give it another transport (then the
 * thread of that one owns `d` now: return). Otherwise, or past the time:
 * lose it.
 */
static void life(struct msc_disk *d, const struct msc_transport *t)
{
    while (!*t->gone)
        thread_sleep_ms(200);

    uint64_t flags = state_lock(d);
    KASSERT(d->state == MSC_ATTACHED && d->t == t);
    d->state = MSC_GOING;
    state_changed_locked(d);
    while (d->inflight > 0)
        wait_queue_wait(&d->state_wait, &d->state_lock, timer_deadline_ms(100));
    d->t = NULL;
    uint64_t epoch = d->epoch;
    state_unlock(d, flags);

    uint32_t ms = __atomic_load_n(&reattach_ms, __ATOMIC_RELAXED);
    bool in_use = block_in_use(&d->dev);
    bool worth = ms > 0 && d->ident != NULL && (in_use || block_has_unwritten(&d->dev));
    if (worth) {
        __atomic_store_n(&d->dev.reattaching, true, __ATOMIC_RELEASE);
        flags = state_lock(d);
        d->state = MSC_WAITING;
        state_changed_locked(d);
        state_unlock(d, flags);
        block_changed();
        klog_warn("%s: the disk went away %s; waiting up to %u s for it to come back - its "
                  "reads and writes wait, nothing is lost yet", d->dev.name,
                  in_use ? "while in use" : "with data not written to it yet",
                  (ms + 999) / 1000);
        uint64_t deadline = timer_deadline_ms(ms);
        for (;;) {
            flags = state_lock(d);
            if (d->epoch != epoch) {
                /* Back: reattach() gave it a new transport, whose thread
                 * runs its life now. */
                state_unlock(d, flags);
                return;
            }
            if (timer_ticks() >= deadline) {
                d->state = MSC_LOST;
                state_changed_locked(d);
                state_unlock(d, flags);
                break;
            }
            state_unlock(d, flags);
            thread_sleep_ms(100);
        }
        __atomic_store_n(&d->dev.reattaching, false, __ATOMIC_RELEASE);
        klog_fail("%s: the disk did not come back within %u s: it is lost. Its reads and "
                  "writes fail from now on, and what was not written to it yet is lost when "
                  "it is unmounted. Copy what you still need from open files, then plug it "
                  "in again (it comes back as a new disk) - or restart Kovalen if it held "
                  "the system", d->dev.name, (ms + 999) / 1000);
    } else {
        flags = state_lock(d);
        d->state = MSC_LOST;
        state_changed_locked(d);
        state_unlock(d, flags);
    }
    lose(d);
}

void msc_run(const struct msc_transport *t)
{
    char what[16];
    ksnprintf(what, sizeof what, "%04x:%04x", t->vendor, t->product);
    struct msc_disk *d = disk_new();
    if (d == NULL)
        return;
    d->t = t;
    if (!probe_identity(d, what)) {
        disk_free(d);
        driver_fail(DRIVER_USB_STORAGE, what, "did not answer as a disk (the kernel log says why)");
        return;
    }
    struct msc_disk *back = d->ident != NULL ? reattach(d, what) : NULL;
    if (back != NULL) {
        disk_free(d);
        d = back;
    } else {
        if (!register_new(d, what)) {
            disk_free(d);
            driver_fail(DRIVER_USB_STORAGE, what, "no free disk name");
            return;
        }
        driver_attach(DRIVER_USB_STORAGE, d->dev.name);
        if (!t->no_automount)
            storage_hotplug();
    }
    life(d, t);
}

uint32_t msc_test_set_reattach_ms(uint32_t ms)
{
    return __atomic_exchange_n(&reattach_ms, ms, __ATOMIC_RELAXED);
}

uint64_t msc_test_refusals(void)
{
    return __atomic_load_n(&reattach_refusals, __ATOMIC_RELAXED);
}

struct block_device *msc_test_device(const struct msc_transport *t)
{
    struct block_device *dev = NULL;
    mutex_lock(&msc_lock);
    list_for_each(node, &msc_disks) {
        struct msc_disk *c = list_entry(node, struct msc_disk, node);
        uint64_t flags = state_lock(c);
        bool mine = c->t == t;
        state_unlock(c, flags);
        if (mine) {
            /* Registered (it is on the list): found by its name. */
            dev = block_get(c->dev.name);
            if (dev != &c->dev) {
                block_put(dev);
                dev = NULL;
            }
            break;
        }
    }
    mutex_unlock(&msc_lock);
    return dev;
}

int msc_test_state(struct block_device *dev)
{
    struct msc_disk *d = dev->driver_data;
    uint64_t flags = state_lock(d);
    int state = (int)d->state;
    state_unlock(d, flags);
    return state;
}
