/*
 * exfat_mkfs.c - making a new, empty exFAT volume on a device
 * (`disk format PART exfat`, the disk manager's DISK_REQ_EXFAT; PLAN.md
 * K492).
 *
 * exfat_format_plan and exfat_format_write (exfat_format.c) decide and
 * build every sector; this file gives them the device: the same gates as
 * every other write (a read-only device - NVMe without nvme=rw, a USB
 * disk without usbdisk=rw, SATA without sata=rw - is refused with -EROFS
 * by block_write's own check and here before anything is written), a
 * device in use is refused (-EBUSY), and the writes go through block_write
 * with block_sync as the flush the format's order depends on.
 *
 * Two things come from the device itself: the partition's place on its
 * disk (PartitionOffset), and the OEM Parameters of an exFAT volume that
 * was there, kept as the specification asks (3.3) when that old boot
 * region is whole (its checksum right).
 */
#include "fs/exfat.h"
#include "fs/exfat_format.h"
#include "fs/fat.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"

int exfat_format_fits(uint64_t sectors)
{
    struct exfat_format_plan plan;
    int err = exfat_format_plan(sectors, 0, &plan);
    return err == 0 ? 0 : -ENOSPC;
}

/* What the io functions get: the device and where progress goes. */
struct format_context {
    struct block_device *dev;
    const struct fat_progress *progress;    /* may be NULL */
};

static int context_write(void *context, uint64_t sector, uint32_t count, const void *data)
{
    return block_write(((struct format_context *)context)->dev, sector, count, data);
}

static int context_flush(void *context)
{
    return block_sync(((struct format_context *)context)->dev);
}

static void context_progress(void *context, uint32_t permille, const char *phase)
{
    const struct fat_progress *p = ((struct format_context *)context)->progress;
    if (p != NULL && p->report != NULL)
        p->report(p->context, permille, phase);
}

/* The old volume's OEM Parameters (sector 9), if an exFAT boot region with
 * a right checksum is there: true and copied to `oem`. A region that
 * can't be read or isn't whole keeps nothing (there is nothing to keep). */
static bool old_oem_parameters(struct block_device *dev, uint8_t *region, uint8_t *oem)
{
    if (block_read(dev, 0, 12, region) < 0 || memcmp(region + 3, "EXFAT   ", 8) != 0 ||
        region[510] != 0x55 || region[511] != 0xAA)
        return false;
    uint32_t sum = exfat_boot_checksum(region);
    for (uint32_t i = 0; i < EXFAT_FORMAT_SECTOR; i += 4) {
        uint32_t stored;
        memcpy(&stored, region + 11 * EXFAT_FORMAT_SECTOR + i, 4);
        if (stored != sum)
            return false;
    }
    memcpy(oem, region + 9 * EXFAT_FORMAT_SECTOR, EXFAT_FORMAT_SECTOR);
    return true;
}

int exfat_format(struct block_device *dev, const char *label, const struct fat_progress *progress)
{
    if (dev->read_only)
        return -EROFS;
    if (block_in_use(dev))
        return -EBUSY;
    if (!exfat_format_label_ok(label))
        return -EINVAL;
    struct exfat_format_plan plan;
    int err = exfat_format_plan(dev->sectors, 0, &plan);
    if (err < 0)
        return err;
    uint8_t *buffer = kmalloc(EXFAT_FORMAT_BUFFER);
    uint8_t *oem = kmalloc(EXFAT_FORMAT_SECTOR);
    if (buffer == NULL || oem == NULL) {
        kfree(buffer);
        kfree(oem);
        return -ENOMEM;
    }
    bool keep_oem = old_oem_parameters(dev, buffer, oem);
    uint32_t serial;
    random_bytes(&serial, sizeof serial);
    struct format_context context = { .dev = dev, .progress = progress };
    struct exfat_format_io io = {
        .write = context_write,
        .flush = context_flush,
        .progress = context_progress,
        .context = &context,
    };
    err = exfat_format_write(&plan, label, serial, dev->parent != NULL ? dev->start : 0,
                             keep_oem ? oem : NULL, &io, buffer);
    kfree(buffer);
    kfree(oem);
    return err;
}
