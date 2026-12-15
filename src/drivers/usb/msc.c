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

struct msc_disk {
    struct block_device dev;
    const struct msc_transport *t;
    uint32_t block_size;
    uint64_t blocks;
    bool     no_cache_sync;             /* the bridge refused SYNCHRONIZE
                                           CACHE as unknown (msc_flush)  */
};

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

/* Read or write sectors (512 bytes) as the disk's blocks. */
static int transfer(struct block_device *dev, uint64_t lba, size_t count, void *buffer,
                    bool write)
{
    struct msc_disk *d = dev->driver_data;
    const struct msc_transport *t = d->t;
    if (*t->gone)
        return -EIO;
    uint64_t bytes = (uint64_t)count * SECTOR_SIZE, offset = lba * SECTOR_SIZE;
    if (offset % d->block_size || bytes % d->block_size)
        return -EIO;                    /* the block layer only asks whole blocks */
    uint64_t block = offset / d->block_size, blocks = bytes / d->block_size;
    uint32_t per_command = t->max_transfer / d->block_size;
    uint8_t *p = buffer;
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
        uint32_t size = n * d->block_size, moved;
        int err = run_retrying(t, cdb, length, !write, p, size, &moved);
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
static int flush_disk(struct msc_disk *d)
{
    const struct msc_transport *t = d->t;
    if (d->no_cache_sync)
        return 0;
    uint8_t cdb[10] = { SCSI_SYNCHRONIZE_CACHE };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (*t->gone)
            return -EIO;
        int result = run(t, cdb, 10, false, NULL, 0, NULL);
        if (result == 0)
            return 0;
        if (result == -ENODEV)
            return -EIO;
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

static int msc_flush(struct block_device *dev)
{
    return flush_disk(dev->driver_data);
}

/* The power is about to go: empty the drive's cache, then STOP it (a
 * hard disk parks its heads instead of an emergency retract; flash
 * drives finish their housekeeping). Neither writes the media. The
 * drive is stopped even when the flush failed (its own cache is then its
 * last chance), and the first failure is what is returned. */
static int msc_shutdown(struct block_device *dev)
{
    struct msc_disk *d = dev->driver_data;
    if (*d->t->gone)
        return -ENODEV;
    int flushed = flush_disk(d);
    uint8_t cdb[6] = { SCSI_START_STOP_UNIT, 0, 0, 0, 0, 0 };  /* START = 0 */
    int result = run(d->t, cdb, 6, false, NULL, 0, NULL);
    if (result == 1) {
        uint8_t asc;
        request_sense(d->t, &asc);
    }
    if (flushed < 0)
        return flushed;
    return result == 0 ? 0 : -EIO;
}

int msc_test_flush(const struct msc_transport *t, bool *no_cache_sync)
{
    struct msc_disk *d = kzalloc(sizeof *d);
    if (d == NULL)
        return -ENOMEM;
    d->t = t;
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

/* Set the disk up as a block device; false if it is not usable. */
static bool probe(struct msc_disk *d, const char *what)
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
    bool protected = write_protected(t);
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
    /* usb0, usb1, ...: the first name not in use. */
    for (int n = 0; n < 100; n++) {
        ksnprintf(d->dev.name, sizeof d->dev.name, "usb%d", n);
        if (!block_exists(d->dev.name) && block_register(&d->dev) == 0)
            break;
        if (n == 99)
            return false;
    }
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

void msc_run(const struct msc_transport *t)
{
    char what[16];
    ksnprintf(what, sizeof what, "%04x:%04x", t->vendor, t->product);
    struct msc_disk *d = kzalloc(sizeof *d);
    if (d == NULL)
        return;
    d->t = t;
    if (!probe(d, what)) {
        kfree(d);
        driver_fail(DRIVER_USB_STORAGE, what, "did not answer as a disk (the kernel log says why)");
        return;
    }
    driver_attach(DRIVER_USB_STORAGE, d->dev.name);
    storage_hotplug();

    /* Until it is unplugged. */
    while (!*t->gone)
        thread_sleep_ms(200);

    /* Unmount and forget it. Programs may still have files open there:
     * then wait (their reads fail meanwhile) and try again. */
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
    kfree(d);
}
