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
 *     encrypted volume on it) or holds unwritten data (or writes it took
 *     that no flush confirmed yet) is not forgotten at once: it WAITS
 *     for REATTACH_MS (struct msc_disk.state). Its reads and writes
 *     wait too (transport_get) instead of failing, and
 *     a command that met the loss is sent again once the disk is back.
 *   - A USB disk that appears is first compared with the waiting ones
 *     (reattach: same_identity, same_content): the same USB ids and the
 *     whole serial number, the same INQUIRY model, size, block size and
 *     write protection - and the same CONTENT: its first IDENT_SECTORS
 *     (the MBR, the GPT header and entries, which hold random
 *     identifiers) read back exactly as this driver last wrote or read
 *     them, and so does every clean block the cache holds of it
 *     (block_sample_clean). Only then is the existing block device handed
 *     the new transport: its partitions, mounts, open files, the volume
 *     above it and its kept writes carry on, and the writes that waited
 *     go to it - never before the check.
 *   - Anything that does not match, more than one waiting disk that
 *     matches, a partition table write the loss cut off (ident_unsure):
 *     refused, with a log line that says why. The new device is then a
 *     new disk, as before K710, and the old one is lost when its time is
 *     up - a different stick is never written with another disk's data.
 *   - TWINS. Two sticks can look the same in all of that: cheap ones
 *     with no (or the same) serial number, both written from the same
 *     image. If the other one dropped too, the device that comes back
 *     could be either. So a disk is never taken back while another disk
 *     that could be the device - the same identity, and first sectors
 *     the same as the device's (or unknown) - dropped as well: one that
 *     is lost but still listed (MSC_LOST), or lost in the last
 *     REATTACH_MS + GONE_WAIT_MS + CANDIDATE_WAIT_MS (kept for that
 *     long in msc_gone, at most GONE_KEPT; past that every disk is
 *     refused until the oldest's time is up). A disk that is attached
 *     and working is no candidate: it is somewhere else right now.
 *   - THE DRIVE'S OWN CACHE. Writes the drive took since the last
 *     flush may sit in its volatile cache; if it lost its power in the
 *     gap they are gone - and the cache would still hold them as
 *     written. So the driver keeps, for the last RECENT_WRITES write
 *     commands since the last flush, the place and checksum of their
 *     first and last block (recent[]), and reads them back from the
 *     device before taking it: one not there refuses it (it lost
 *     writes). Writes that can no longer be checked (pushed out by newer
 *     ones, partly overwritten, or met by a failed write) are counted;
 *     if any are left when the disk is taken back, it gets a LASTING
 *     error before any request goes on (block_mark_lost, as for data
 *     lost after failed writes): readable, read-only, every sync of it
 *     says -EIO until it is plugged in again. K711 holds the owner's
 *     choice between that and refusing such a disk. A bridge without
 *     SYNCHRONIZE CACHE treats each sync as its flush point.
 *     The whole check (content and writes) ends after CHECK_MS: a slow
 *     device is refused rather than hold msc_lock.
 *     Inherent: a clone of the disk plugged in while it waits, with no
 *     unflushed writes to tell them apart and the same sampled content,
 *     is taken for it.
 * ORDER. Requests that waited through the gap are woken together and go
 * out in any order. That is safe because nothing sends two writes of the
 * same place without waiting for the first: the cache writes a block
 * under its lock (one write of it at a time), an encrypted volume writes
 * under its own lock, and block_write_own_table holds the blocks it
 * writes. Two writes in flight at once were never ordered (USB sends one
 * command at a time, in whichever order they take the transport): a new
 * caller must keep that rule.
 * The flusher does not wait for a disk that is away (block_waiting,
 * block_sync_background), nor does making room in the cache; at shutdown
 * nothing waits any more (block_shutting_down). A disk that drops in the
 * middle of the flusher's own write makes that write wait, but before it
 * waits (transport_get, wait_off) block_will_wait lets a spare flusher
 * thread take the rounds on, so the other disks are written meanwhile
 * (K1142).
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
#include "lib/crc32.h"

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
/* Write commands since the last flush whose first block is read back
 * before a disk is taken back (THE DRIVE'S OWN CACHE). */
#define RECENT_WRITES           32
/* The whole content check of a device that came back (same_content,
 * writes_survived) ends by then: a slow or hostile device can't hold
 * msc_lock - and every other USB disk's arrival - for longer. */
#define CHECK_MS                10000
/* Disks lost lately, kept to tell twins apart (TWINS). */
#define GONE_KEPT               16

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
    /* Who it is (same_identity): */
    uint16_t vendor, product;           /* the USB ids                     */
    struct msc_serial serial;           /* the USB serial number           */
    /* Its first ident_sectors as last read or written (ident_lock); a
     * set bit: a write of that sector was cut off by the loss - its
     * content is unknown, so the disk is never taken back. */
    struct mutex ident_lock;
    uint8_t *ident;
    uint32_t ident_sectors;
    uint64_t ident_unsure;
    /* THE DRIVE'S OWN CACHE (ident_lock too): the last write commands
     * since the last flush (unordered), numbered from 1 (write_seq: the
     * last number given), each with its first and last block as
     * checkpoints (one block: one). Writes numbered up to flushed_seq
     * were flushed. unverified_seq is the newest write that can no longer
     * be checked (pushed out of recent[], partly overwritten, or met by a
     * failed write), 0: none; unverified_count counts them since the
     * last flush that covered them. */
    struct recent_write {
        uint64_t seq;
        uint64_t first, last;           /* the command's blocks            */
        uint64_t at[2];                 /* checkpoints: first, last block  */
        uint32_t crc[2];                /* crc32 of each                   */
        bool     has[2];                /* still checkable                 */
    } recent[RECENT_WRITES];
    uint32_t recent_count;
    uint64_t write_seq, flushed_seq, unverified_seq, unverified_count;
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
    /* The thread that runs this disk's life (msc_run's; the new
     * transport's after a reattach). Its own reads - the partition scan
     * of register_new - never wait for the disk to move on: only this
     * thread moves it, so it would wait for itself (17 s for a stick
     * pulled during its first scan, K937). Written with __atomic, read
     * only to compare with thread_current(). */
    struct thread *runner;
    struct list_node node;              /* msc_disks, then msc_gone
                                           (msc_lock)                      */
    uint64_t gone_until;                /* on msc_gone: dropped then (ticks) */
    /* K1174 (msc_lock): block_unregister gave up waiting for a leaked
     * reference (BLOCK_UNREGISTER_LATER) - the memory is freed only after
     * msc_release, and if the gone list dropped it first, by it. */
    bool     orphaned, block_released, free_deferred;
};

/* Every USB disk registered, for reattach. Taken before a disk's
 * ident_lock and state_lock, never while holding either; held across the
 * check of a device that came back, so a waiting disk it looks at is not
 * freed meanwhile (lose() takes it to leave the list). */
/*
 * THE NAMES (K1425). usb0, usb1, ... are the first names not in use. Two
 * sticks present at boot probe side by side (the xHCI lock is not held
 * across a bulk transfer, K1380), so without more the faster one took
 * usb0, and names could swap between boots - names a person or a script
 * typed would point at the other stick. So a stick found in a
 * controller's first scan waits, before it takes its name, until every
 * controller's first scan is over and every such stick with a lower
 * boot_order (the controller's PCI address, then the root port) has its
 * name or gave up. The wait is bounded (MSC_BOOT_NAME_WAIT_MS from the
 * moment this stick is ready to be named): a dead or slow stick never
 * holds up the others. A stick plugged in later takes the next free name
 * at once. The disk and the system disk follow a disk's identity anyway
 * (K1410); this keeps the names people use stable too.
 */
#define BOOT_STICKS_MAX 32
static struct mutex boot_lock = MUTEX_INIT(boot_lock, "usb disk names");
static uint32_t boot_scans;                     /* first scans still running */
static uint32_t boot_pending[BOOT_STICKS_MAX];  /* boot_order, 0: a free place */
static uint32_t boot_wait_ms = MSC_BOOT_NAME_WAIT_MS;

void msc_boot_scan_begin(void)
{
    mutex_lock(&boot_lock);
    boot_scans++;
    mutex_unlock(&boot_lock);
}

void msc_boot_scan_end(void)
{
    mutex_lock(&boot_lock);
    KASSERT(boot_scans > 0);
    boot_scans--;
    mutex_unlock(&boot_lock);
}

bool msc_boot_expect(uint32_t boot_order)
{
    if (boot_order == 0)
        return false;
    mutex_lock(&boot_lock);
    bool kept = false;
    for (int i = 0; i < BOOT_STICKS_MAX && !kept; i++)
        if (boot_pending[i] == 0) {
            boot_pending[i] = boot_order;
            kept = true;
        }
    mutex_unlock(&boot_lock);
    return kept;
}

uint32_t msc_test_set_boot_wait_ms(uint32_t ms)
{
    return __atomic_exchange_n(&boot_wait_ms, ms != 0 ? ms : MSC_BOOT_NAME_WAIT_MS,
                               __ATOMIC_RELAXED);
}

/* Is `order` tracked (announced and not yet done)? Called with boot_lock. */
static int boot_slot_locked(uint32_t order)
{
    for (int i = 0; i < BOOT_STICKS_MAX; i++)
        if (boot_pending[i] == order)
            return i;
    return -1;
}

/* Wait for the turn of boot stick `order` to take a name (above). */
static void boot_wait_turn(uint32_t order, const char *what)
{
    if (order == 0)
        return;
    uint64_t deadline = timer_deadline_ms(__atomic_load_n(&boot_wait_ms, __ATOMIC_RELAXED));
    for (;;) {
        mutex_lock(&boot_lock);
        bool earlier = false;
        if (boot_slot_locked(order) >= 0) {             /* (untracked: no wait) */
            earlier = boot_scans > 0;
            for (int i = 0; i < BOOT_STICKS_MAX && !earlier; i++)
                earlier = boot_pending[i] != 0 && boot_pending[i] < order;
        }
        mutex_unlock(&boot_lock);
        if (!earlier)
            return;
        if (timer_ticks() >= deadline || block_shutting_down()) {
            klog_detail("USB disk %s: named without waiting longer for the disks before it "
                        "(one of them is slow or doesn't answer)", what);
            return;
        }
        thread_sleep_ms(10);
    }
}

/* Boot stick `order` has its name, or won't get one: the others go on. */
void msc_boot_done(uint32_t order)
{
    if (order == 0)
        return;
    mutex_lock(&boot_lock);
    int i = boot_slot_locked(order);
    if (i >= 0)
        boot_pending[i] = 0;
    mutex_unlock(&boot_lock);
}

static struct mutex msc_lock = MUTEX_INIT(msc_lock, "usb disks");
static struct list_node msc_disks = LIST_INIT(msc_disks);
/* TWINS: disks lost lately (msc_lock), oldest first; past GONE_KEPT the
 * oldest is dropped and every disk refused until gone_overflow_until. */
static struct list_node msc_gone = LIST_INIT(msc_gone);
static size_t gone_count;
static uint64_t gone_overflow_until;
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
static bool own_thread(struct msc_disk *d)
{
    return __atomic_load_n(&d->runner, __ATOMIC_RELAXED) == thread_current();
}

static const struct msc_transport *transport_get(struct msc_disk *d, bool wait)
{
    /* Its own thread: nobody else moves the disk on - never wait. */
    if (wait && own_thread(d))
        wait = false;
    uint64_t limit = timer_deadline_ms((uint64_t)__atomic_load_n(&reattach_ms, __ATOMIC_RELAXED) +
                                       GONE_WAIT_MS + CANDIDATE_WAIT_MS);
    const struct msc_transport *t = NULL;
    bool told = false;
    uint64_t flags = state_lock(d);
    for (;;) {
        if (d->state == MSC_ATTACHED && !*d->t->gone) {
            t = d->t;
            d->inflight++;
            break;
        }
        if (!wait || d->state == MSC_LOST || block_shutting_down() || timer_ticks() >= limit)
            break;                      /* (shutting down: nothing waits) */
        if (!told) {
            /* About to wait: the flusher hands its rounds on first (K1142;
             * without our spinlock), then everything is looked at again. */
            told = true;
            state_unlock(d, flags);
            block_will_wait();
            flags = state_lock(d);
            continue;
        }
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
    if (d->alone || own_thread(d))
        return false;                   /* (nothing would move it on) */
    block_will_wait();                  /* the flusher hands its rounds on (K1142) */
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

/* Write `seq` can't be checked any more (ident_lock held). */
static void unverified_locked(struct msc_disk *d, uint64_t seq)
{
    if (seq > d->unverified_seq)
        d->unverified_seq = seq;
    d->unverified_count++;
}

/* THE DRIVE'S OWN CACHE: a write of blocks [block, block + n) ended
 * (`err`); `data` holds them. Checkpoints of earlier entries inside it
 * go: a later write that worked replaced them (an entry it covers whole
 * is simply gone; one it covers in part with no checkpoint left can't be
 * checked any more), one cut off by the loss is sent again by transfer
 * (or the disk is lost), and one that failed otherwise left them unknown
 * (its entries can't be checked any more). One that worked is added.
 * ident_lock held. */
static void recent_wrote_locked(struct msc_disk *d, uint64_t block, uint64_t n,
                                const uint8_t *data, int err)
{
    uint64_t end = block + n;           /* (n <= 2^48: no overflow) */
    for (uint32_t i = 0; i < d->recent_count;) {
        struct recent_write *r = &d->recent[i];
        bool touched = false;
        for (int k = 0; k < 2; k++)
            if (r->has[k] && r->at[k] >= block && r->at[k] < end) {
                r->has[k] = false;
                touched = true;
            }
        bool whole = r->first >= block && r->last < end;
        if (touched && err != 0 && err != -ENODEV) {
            unverified_locked(d, r->seq);   /* its blocks now unknown */
            d->recent[i] = d->recent[--d->recent_count];
        } else if (!r->has[0] && !r->has[1]) {
            if (!whole && err == 0)
                unverified_locked(d, r->seq);
            d->recent[i] = d->recent[--d->recent_count];
        } else {
            i++;
        }
    }
    if (err != 0)
        return;
    if (d->recent_count == RECENT_WRITES) {
        /* Full: the oldest can't be checked any more. */
        uint32_t oldest = 0;
        for (uint32_t i = 1; i < d->recent_count; i++)
            if (d->recent[i].seq < d->recent[oldest].seq)
                oldest = i;
        unverified_locked(d, d->recent[oldest].seq);
        d->recent[oldest] = d->recent[--d->recent_count];
    }
    uint64_t last = end - 1;
    d->recent[d->recent_count++] = (struct recent_write){
        .seq = ++d->write_seq, .first = block, .last = last,
        .at = { block, last },
        .crc = { crc32(0, data, d->block_size),
                 crc32(0, data + (last - block) * d->block_size, d->block_size) },
        .has = { true, n > 1 },
    };
}

/* The last write number before a flush is sent: what it covers. */
static uint64_t recent_mark(struct msc_disk *d)
{
    mutex_lock(&d->ident_lock);
    uint64_t seq = d->write_seq;
    mutex_unlock(&d->ident_lock);
    return seq;
}

/* A flush sent after write `upto` worked: those writes are safe. */
static void recent_flushed(struct msc_disk *d, uint64_t upto)
{
    mutex_lock(&d->ident_lock);
    for (uint32_t i = 0; i < d->recent_count;) {
        if (d->recent[i].seq <= upto)
            d->recent[i] = d->recent[--d->recent_count];
        else
            i++;
    }
    if (upto > d->flushed_seq)
        d->flushed_seq = upto;
    if (d->unverified_seq <= upto) {
        d->unverified_seq = 0;
        d->unverified_count = 0;
    }
    mutex_unlock(&d->ident_lock);
}

/*
 * Read or write sectors (512 bytes) as the disk's blocks. Each piece goes
 * through the transport of the moment: a piece that met the loss of the
 * transport waits for the disk to come back and is sent again there (a
 * whole piece: reads and writes of the same data may be repeated), or
 * fails when the disk is lost. A write of the first sectors keeps the
 * copy that same_content compares - updated before the piece's transport is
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
        if (write && n > 0) {
            mutex_lock(&d->ident_lock);
            recent_wrote_locked(d, block, n, p, err);
        }
        if (mask != 0) {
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
        }
        if (write && n > 0)
            mutex_unlock(&d->ident_lock);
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
 * back and is sent there (K710). Whether the drive still holds what it
 * took before the drop is not known from the flush: if it lost its power,
 * its cache is gone. reattach() checked what it could of the writes since
 * the last flush, and marked the rest lost (THE DRIVE'S OWN CACHE).
 * A bridge without the command (no_cache_sync) has nothing to flush: the
 * sync is its flush point - what it took is as safe as it will get, and
 * a sync of it says 0, as it did before K710. Lost: -EIO. */
static int flush_disk(struct msc_disk *d)
{
    int result = -EIO;
    for (int losses = 0; losses < TRANSPORT_LOSSES_MAX; losses++) {
        uint64_t upto = recent_mark(d);
        if (d->no_cache_sync) {
            recent_flushed(d, upto);
            result = 0;
            break;
        }
        const struct msc_transport *t = transport_get(d, true);
        if (t == NULL)
            break;
        result = flush_on(d, t);
        transport_put(d);
        if (result == 0)
            recent_flushed(d, upto);
        if (result != -ENODEV)
            break;
        result = -EIO;
        if (!wait_off(d, t))
            break;
    }
    return result;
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

static void msc_release(struct block_device *dev);
static const struct block_ops msc_ops = {
    .read = msc_read, .write = msc_write, .flush = msc_flush, .shutdown = msc_shutdown,
    .release = msc_release,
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
    d->serial = t->serial;              /* (bounded: the driver's word) */
    if (d->serial.length > MSC_SERIAL_BYTES)
        d->serial.length = MSC_SERIAL_BYTES;
    d->serial.text[MSC_SERIAL_MAX - 1] = '\0';
    /* For the disk service's rules (K1436): fixed before the disk is
     * registered, and a disk taken back (K710) matched on these same
     * ids and serial. */
    _Static_assert(MSC_SERIAL_BYTES <= BLOCK_IDENTITY_SERIAL_MAX, "identity holds a serial");
    d->dev.identity.usb = true;
    d->dev.identity.usb_vendor = d->vendor;
    d->dev.identity.usb_product = d->product;
    d->dev.identity.serial_length = d->serial.length;
    memcpy(d->dev.identity.serial, d->serial.bytes, d->serial.length);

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
    /* usb0, usb1, ...: the first name not in use - for a stick found at
     * boot, in root-port order (THE NAMES). */
    boot_wait_turn(d->t->boot_order, what);
    bool named = false;
    for (int n = 0; n < 100 && !named; n++) {
        ksnprintf(d->dev.name, sizeof d->dev.name, "usb%d", n);
        named = !block_exists(d->dev.name) && block_register(&d->dev) == 0;
    }
    msc_boot_done(d->t->boot_order);        /* named (or none free): the next one's turn */
    if (!named)
        return false;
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

/* A lost disk leaves the gone list (msc_lock held): freed - unless the
 * block layer still holds it (K1174), then msc_release frees it. */
static void gone_free_locked(struct msc_disk *d)
{
    if (d->orphaned && !d->block_released)
        d->free_deferred = true;
    else
        disk_free(d);
}

/* ops->release (K1174): the last reference to an orphaned disk is back. */
static void msc_release(struct block_device *dev)
{
    struct msc_disk *d = dev->driver_data;
    mutex_lock(&msc_lock);
    d->block_released = true;
    bool free_now = d->free_deferred;
    mutex_unlock(&msc_lock);
    if (free_now)
        disk_free(d);
}

/* Could `fresh` be the disk `c` was, by what the device says of itself?
 * (The content is compared after this, same_content.) */
static bool same_identity(const struct msc_disk *c, const struct msc_disk *fresh)
{
    return c->vendor == fresh->vendor && c->product == fresh->product &&
           c->serial.length == fresh->serial.length &&
           memcmp(c->serial.bytes, fresh->serial.bytes, c->serial.length) == 0 &&
           strcmp(c->dev.model, fresh->dev.model) == 0 &&
           c->blocks == fresh->blocks && c->block_size == fresh->block_size &&
           c->write_protected == fresh->write_protected;
}

/*
 * Does `fresh` hold what waiting disk `c` held? Its first sectors exactly
 * as c's driver last read or wrote them (no write of them cut off), and
 * every clean block c's cache holds (block_sample_clean) - read through
 * fresh's transport. Writes to c wait meanwhile (it has no transport), so
 * neither changes under the check, which ends at `deadline` (refused
 * then). msc_lock held (c is not freed). On
 * false, `why` (size bytes) says why for the log.
 */
static bool same_content(struct msc_disk *c, struct msc_disk *fresh, uint64_t deadline,
                         size_t *compared, char *why, size_t size)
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
        if (timer_ticks() >= deadline) {
            strlcpy(why, "it was too slow to be checked", size);
            ok = false;
            break;
        }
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

/* THE DRIVE'S OWN CACHE: does `fresh` hold the newest writes made to
 * `c` since its last flush? Each one's checkpoints (its first and last
 * block) are read back and their checksums compared, until `deadline`
 * (CHECK_MS for the whole check). msc_lock held; c has no transport (no
 * writes). */
static bool writes_survived(struct msc_disk *c, struct msc_disk *fresh, uint64_t deadline,
                            char *why, size_t size)
{
    struct recent_write *copy = kmalloc(sizeof c->recent);
    uint8_t *buffer = kmalloc(c->block_size);
    if (copy == NULL || buffer == NULL) {
        kfree(copy);
        kfree(buffer);
        strlcpy(why, "there was no memory to check its last writes", size);
        return false;
    }
    mutex_lock(&c->ident_lock);
    uint32_t n = c->recent_count;
    memcpy(copy, c->recent, n * sizeof *copy);
    mutex_unlock(&c->ident_lock);
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++) {
        for (int k = 0; k < 2 && ok; k++) {
            if (!copy[i].has[k])
                continue;
            if (timer_ticks() >= deadline) {
                strlcpy(why, "it was too slow to be checked", size);
                ok = false;
            } else if (rw_blocks(fresh->t, c->block_size, copy[i].at[k], 1, buffer,
                                 false) != 0) {
                ksnprintf(why, size, "block %lu could not be read back", copy[i].at[k]);
                ok = false;
            } else if (crc32(0, buffer, c->block_size) != copy[i].crc[k]) {
                ksnprintf(why, size, "a write it took just before the drop (block %lu) is "
                          "not on it - it lost its power, and the writes in its cache "
                          "with it", copy[i].at[k]);
                ok = false;
            }
        }
    }
    kfree(copy);
    kfree(buffer);
    return ok;
}

/* TWINS: could `x` (another disk, lost) be the device `fresh` is? The
 * same identity, and the same first sectors - or ones not known. */
static bool could_be(struct msc_disk *x, const struct msc_disk *fresh)
{
    if (!same_identity(x, fresh))
        return false;
    mutex_lock(&x->ident_lock);
    bool unknown = x->ident == NULL || x->ident_unsure != 0 || fresh->ident == NULL;
    bool same = !unknown && x->ident_sectors == fresh->ident_sectors &&
                memcmp(x->ident, fresh->ident, (size_t)x->ident_sectors * SECTOR_SIZE) == 0;
    mutex_unlock(&x->ident_lock);
    return unknown || same;
}

/* Forget the disks lost longer ago than TWINS needs. msc_lock held. */
static void prune_gone_locked(void)
{
    uint64_t now = timer_ticks();
    struct list_node *n = msc_gone.next;
    while (n != &msc_gone) {
        struct list_node *next = n->next;
        struct msc_disk *x = list_entry(n, struct msc_disk, node);
        if (now >= x->gone_until) {
            list_remove(&x->node);
            gone_count--;
            gone_free_locked(x);
        }
        n = next;
    }
}

/* TWINS: did another disk that could be `fresh` drop as well (lost, and
 * still listed or lost lately)? msc_lock held. */
static bool twin_dropped_locked(struct msc_disk *match, struct msc_disk *fresh)
{
    prune_gone_locked();
    if (timer_ticks() < gone_overflow_until)
        return true;                    /* too many lost lately to know */
    list_for_each(node, &msc_disks) {
        struct msc_disk *x = list_entry(node, struct msc_disk, node);
        if (x == match)
            continue;
        uint64_t flags = state_lock(x);
        bool lost = x->state == MSC_LOST;
        state_unlock(x, flags);
        if (lost && could_be(x, fresh))
            return true;
    }
    list_for_each(node, &msc_gone) {
        if (could_be(list_entry(node, struct msc_disk, node), fresh))
            return true;
    }
    return false;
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
    uint64_t deadline = 0;              /* the content check's (CHECK_MS) */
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
    char why[160];
    size_t compared = 0;
    bool same = false;
    deadline = timer_deadline_ms(CHECK_MS);
    if (matches > 1 || pending)
        strlcpy(why, "more than one disk that went away looks the same", sizeof why);
    else if (twin_dropped_locked(match, fresh))
        strlcpy(why, "another disk that looks the same went away too, so which one is back "
                "can't be told", sizeof why);
    else
        same = same_content(match, fresh, deadline, &compared, why, sizeof why) &&
               writes_survived(match, fresh, deadline, why, sizeof why);
    bool adopted = false;
    if (same) {
        /* Writes since the last flush that could not be checked: maybe
         * lost, and nobody can say which - a lasting error on the disk
         * (WHEN WRITES FAIL), raised before any request goes on, so no
         * sync, not even one waiting through the drop, says 0 for them. */
        mutex_lock(&match->ident_lock);
        uint64_t unchecked = match->unverified_seq > match->flushed_seq
                             ? match->unverified_count : 0;
        mutex_unlock(&match->ident_lock);
        if (unchecked > 0) {
            klog_fail("%s: back from a drop with %lu write(s) from before it that could not "
                      "be checked - they may be lost. Its data stays readable, but it is "
                      "read-only now and every save on it fails until it is plugged in "
                      "again: copy what you need, then check it (fsck) on its next start",
                      match->dev.name, unchecked);
            block_mark_lost(&match->dev, unchecked);
        }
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
                "carry on", what, name, fresh->serial.length ? ", serial number" : "",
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
    int forgot;
    while ((forgot = storage_forget(&d->dev)) < 0) {
        if (!told)
            klog_warn("%s: files are still open there; it is released when they're closed",
                      d->dev.name);
        told = true;
        thread_sleep_ms(1000);
    }
    driver_detach(DRIVER_USB_STORAGE, d->dev.name);
    /* Kept a while for TWINS (only what tells it apart is used: its block
     * device is unregistered). */
    uint64_t window = (uint64_t)__atomic_load_n(&reattach_ms, __ATOMIC_RELAXED) +
                      GONE_WAIT_MS + CANDIDATE_WAIT_MS;
    mutex_lock(&msc_lock);
    /* K1174: a reference not given back - the block layer frees it
     * through msc_release, never before (msc_release may have come
     * already: then block_released is set and this changes nothing). */
    d->orphaned = forgot == BLOCK_UNREGISTER_LATER;
    list_remove(&d->node);
    prune_gone_locked();
    if (gone_count == GONE_KEPT) {
        struct msc_disk *oldest = list_entry(msc_gone.next, struct msc_disk, node);
        if (oldest->gone_until > gone_overflow_until)
            gone_overflow_until = oldest->gone_until;
        list_remove(&oldest->node);
        gone_count--;
        gone_free_locked(oldest);
    }
    d->gone_until = timer_deadline_ms(window);
    list_push_back(&msc_gone, &d->node);
    gone_count++;
    mutex_unlock(&msc_lock);
}

/*
 * The life of disk `d` while its transport is `t`: until `t` is gone.
 * Then: let `t` go (the commands on it end: MSC_GOING), and if the disk
 * is worth waiting for - in use, or holding unwritten data, or writes no
 * flush confirmed yet - wait up to reattach_ms for reattach() to give it
 * another transport (then the thread of that one owns `d` now: return).
 * Otherwise, or past the time: lose it.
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
    /* Writes it took that no flush has confirmed yet count as unwritten
     * data too: a sync may be waiting to flush them. */
    mutex_lock(&d->ident_lock);
    bool unflushed = d->write_seq > d->flushed_seq;
    mutex_unlock(&d->ident_lock);
    bool worth = ms > 0 && d->ident != NULL && !block_shutting_down() &&
                 (in_use || unflushed || block_has_unwritten(&d->dev));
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
            if (timer_ticks() >= deadline || block_shutting_down()) {
                d->state = MSC_LOST;
                state_changed_locked(d);
                state_unlock(d, flags);
                break;
            }
            state_unlock(d, flags);
            thread_sleep_ms(100);
        }
        __atomic_store_n(&d->dev.reattaching, false, __ATOMIC_RELEASE);
        if (block_shutting_down())
            klog_warn("%s: Kovalen is shutting down: the disk that went away is not waited "
                      "for any more; what was not written to it is lost", d->dev.name);
        else
            klog_fail("%s: the disk did not come back within %u s: it is lost. Its reads "
                      "and writes fail from now on, and what was not written to it yet is "
                      "lost when it is unmounted. Copy what you still need from open files, "
                      "then plug it in again (it comes back as a new disk) - or restart "
                      "Kovalen if it held the system", d->dev.name, (ms + 999) / 1000);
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
    if (d == NULL) {
        msc_boot_done(t->boot_order);
        return;
    }
    d->t = t;
    __atomic_store_n(&d->runner, thread_current(), __ATOMIC_RELAXED);
    if (!probe_identity(d, what)) {
        msc_boot_done(t->boot_order);
        disk_free(d);
        driver_fail(DRIVER_USB_STORAGE, what, "did not answer as a disk (the kernel log says why)");
        return;
    }
    struct msc_disk *back = d->ident != NULL ? reattach(d, what) : NULL;
    if (back != NULL) {
        msc_boot_done(t->boot_order);       /* (its old name: nothing to wait for) */
        disk_free(d);
        d = back;
        /* (the thread that ran it before has returned: this one runs it) */
        __atomic_store_n(&d->runner, thread_current(), __ATOMIC_RELAXED);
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
