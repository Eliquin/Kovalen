/*
 * partition.c - reading (and writing) partition tables.
 *
 * A disk is usually divided into PARTITIONS: separate areas, each with its
 * own filesystem. The table that says where they are comes in two kinds:
 *
 * MBR ("master boot record", 1983)
 *   Sector 0 ends with the bytes 0x55 0xAA, and holds 4 entries of 16
 *   bytes at offset 446: type, first sector, number of sectors. One entry
 *   can be an EXTENDED partition: a chain of more tables ("EBRs"), each
 *   describing one more "logical" partition. Sizes are 32-bit sector
 *   counts, so at most 2 TiB.
 *
 * GPT ("GUID partition table", part of UEFI)
 *   Sector 0 still holds an MBR, with one entry of type 0xEE covering the
 *   disk ("protective MBR": old tools see the disk as in use). Sector 1
 *   holds the GPT header ("EFI PART"), which points to an array of 128-byte
 *   entries. Types are 16-byte GUIDs, sizes 64-bit. Everything is protected
 *   by CRC-32 checksums, and a BACKUP copy of the header and entries sits
 *   at the very end of the disk: if the main copy is damaged, the backup
 *   is used.
 *
 * Every number read from the disk is checked before use: a corrupt or
 * malicious table must never make us read outside the disk.
 *
 * The reading (and the writing, for the Disks app) lives in ptable.c:
 * this file turns what it found into block devices. They are NUMBERED
 * like Linux numbers them, by their place in the table: GPT entry 3 is
 * p3 even when entries 1 and 2 are empty, MBR slots are p1-p4, logical
 * partitions p5 and up. So deleting or adding a partition never renames
 * the others.
 */
#include "block/block.h"
#include "block/ptable.h"
#include "block/bootdisk.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

/* The reading itself - every field, both GPT copies, every check - is
 * ptable.c's; here we only register a device for each good partition. */
int block_scan_partitions(struct block_device *disk)
{
    if (disk->parent != NULL)
        return -EINVAL;
    int err = block_remove_partitions(disk);
    if (err < 0)
        return err;

    struct ptable *t = kmalloc(sizeof *t);
    if (t == NULL)
        return -ENOMEM;
    err = ptable_read(disk, t);
    if (err == 0 && t->state != PT_OK)
        klog_warn("%s: %s", disk->name, t->note);
    if (err == 0)
        bootdisk_mark(disk, t);

    int registered = 0;
    for (size_t i = 0; err == 0 && i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        /* A damaged entry (outside the disk, overlapping another) gets no
         * device: two file systems on the same sectors would destroy each
         * other. The extended container holds the logical partitions; it
         * isn't a volume itself. */
        if (e->bad || e->extended)
            continue;
        struct block_device *p = kzalloc(sizeof *p);
        if (p == NULL) {
            err = -ENOMEM;
            break;
        }
        ksnprintf(p->name, sizeof p->name, "%sp%u", disk->name, e->number);
        ksnprintf(p->model, sizeof p->model, "partition %u of %s", e->number, disk->name);
        p->parent = disk;
        p->start = e->start;
        p->sectors = e->sectors;
        p->partition_number = (int)e->number;
        p->read_only = disk->read_only;
        strlcpy(p->read_only_reason, disk->read_only_reason, sizeof p->read_only_reason);
        /* On the boot stick started without usbdisk=rw: a partition
         * entirely in its own space is writable (block_own_space). */
        if (p->read_only && block_own_space(disk, p->start, p->sectors)) {
            p->read_only = false;
            p->read_only_reason[0] = '\0';
        }
        if (!p->read_only && p->start < disk->boot_end) {
            p->read_only = true;
            strlcpy(p->read_only_reason, BOOTDISK_REASON, sizeof p->read_only_reason);
        }
        p->bus = disk->bus;
        ptable_type_name(t, e, p->partition_type, sizeof p->partition_type);
        if (block_register(p) < 0) {
            kfree(p);
            continue;
        }
        registered++;
    }
    ptable_free(t);
    kfree(t);
    return err < 0 ? err : registered;
}

int block_create_single_partition(struct block_device *disk)
{
    if (disk->parent != NULL)
        return -EINVAL;
    if (disk->read_only || disk->boot_end != 0)
        return -EROFS;
    if (block_in_use(disk))
        return -EBUSY;
    uint64_t end = disk->sectors < PT_MBR_LIMIT ? disk->sectors : PT_MBR_LIMIT;
    if (end < 2 * PT_ALIGN)
        return -ENOSPC;
    /* From 1 MiB to the end (whole MiB; MBR's limit is 2 TiB). */
    uint64_t sectors = (end - PT_ALIGN) / PT_ALIGN * PT_ALIGN;

    struct ptable *t = kzalloc(sizeof *t);
    if (t == NULL)
        return -ENOMEM;
    uint32_t number;
    int err = ptable_new(t, disk->sectors, PT_MBR);
    if (err == 0)
        err = ptable_add(t, PT_ALIGN, sectors, 0x0C, NULL, NULL, &number);   /* FAT32 LBA */
    if (err == 0)
        err = block_remove_partitions(disk);
    if (err < 0) {
        /* Nothing was written: the partitions (if removed at all - only
         * all or none are) still describe the disk. */
        ptable_free(t);
        kfree(t);
        return err;
    }
    err = ptable_write(disk, t, NULL, 0);
    ptable_free(t);
    kfree(t);
    /* Once a write was tried - whether it worked or not, the disk may
     * hold the old table, the new one or part of each - the devices are
     * made again from what the disk holds NOW: never left removed, and
     * never describing a table that isn't there. The write's error comes
     * first; the scan's is only reported when the write worked. */
    int scan = block_scan_partitions(disk);
    if (err < 0)
        return err;
    return scan < 0 ? scan : 0;
}
