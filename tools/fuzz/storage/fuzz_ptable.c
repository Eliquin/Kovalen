/*
 * fuzz_ptable.c - fuzz the partition table reader (block/ptable.c) and
 * the code that turns a table into partition devices (block/partition.c).
 *
 * A USB stick's sector 0 and GPT are the first thing the kernel reads
 * from it, before any file system: an MBR with a chain of extended boot
 * records, a protective MBR with two GPT copies, CRCs, entry arrays of
 * any size the header claims. Every input is a whole disk image; we read
 * its table, describe every entry (names, types, gaps), register the
 * partition devices, read through each one - and then, as the Disks app
 * would, try to edit a writable copy and write it back, which reads the
 * table again and must agree with itself.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shim.h"
#include "block/ptable.h"
#include "lib/panic.h"
#include "lib/list.h"

/* ------------------------------------------- the block device list -- */

/* partition.c registers a device per partition; a small list here. */
static struct block_device *registered[256];
static size_t registered_count;

int block_register(struct block_device *dev)
{
    for (size_t i = 0; i < registered_count; i++)
        if (strcmp(registered[i]->name, dev->name) == 0)
            return -17;                 /* -EEXIST: two partitions, one name */
    if (registered_count == 256)
        return -12;
    registered[registered_count++] = dev;
    return 0;
}

int block_remove_partitions(struct block_device *disk)
{
    size_t kept = 0;
    for (size_t i = 0; i < registered_count; i++) {
        if (registered[i]->parent == disk)
            free(registered[i]);
        else
            registered[kept++] = registered[i];
    }
    registered_count = kept;
    return 0;
}

/* The boot stick's own space (block.c): no fuzzed disk is the boot
 * stick, so the exception never holds here. */
bool block_own_space(struct block_device *disk, uint64_t sector, uint64_t count)
{
    (void)disk; (void)sector; (void)count;
    return false;
}

bool block_own_space_active(struct block_device *disk)
{
    (void)disk;
    return false;
}

int block_write_own_table(struct block_device *disk, uint64_t lba, size_t count,
                          const void *buffer)
{
    (void)disk; (void)lba; (void)count; (void)buffer;
    return -30;                         /* -EROFS */
}

static void check_partitions(struct block_device *disk)
{
    uint8_t sector[SECTOR_SIZE];
    for (size_t i = 0; i < registered_count; i++) {
        struct block_device *p = registered[i];
        if (p->parent != disk)
            continue;
        /* A partition device must lie inside its disk: a table that
         * reaches past the end must have been refused. */
        if (p->sectors == 0 || p->start >= disk->sectors ||
            p->sectors > disk->sectors - p->start)
            panic("partition %s (%lu+%lu) is outside its disk (%lu sectors)", p->name,
                  (unsigned long)p->start, (unsigned long)p->sectors,
                  (unsigned long)disk->sectors);
        if (memchr(p->name, '\0', sizeof p->name) == NULL ||
            memchr(p->partition_type, '\0', sizeof p->partition_type) == NULL)
            panic("unterminated name");
        if (block_read(p, 0, 1, sector) != 0 || block_read(p, p->sectors - 1, 1, sector) != 0)
            panic("partition %s can't be read at its own ends", p->name);
        if (p->read_only != disk->read_only)
            panic("partition %s lost its disk's read-only flag", p->name);
        for (size_t j = 0; j < registered_count; j++) {
            const struct block_device *q = registered[j];
            if (q != p && q->parent == disk && p->start < q->start + q->sectors &&
                q->start < p->start + p->sectors)
                panic("partitions %s and %s overlap", p->name, q->name);
        }
    }
}

static void describe(struct ptable *t)
{
    char text[128];
    for (size_t i = 0; i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        ptable_type_name(t, e, text, sizeof text);
        ptable_entry_name(e, text, sizeof text);
        ptable_protected_type(t, e);
        ptable_type_is_windows_data(t, e);
        if (ptable_find(t, e->number) == NULL)
            panic("entry %u can't be found by its number", e->number);
    }
    struct pt_gap gaps[64];
    size_t n = ptable_gaps(t, gaps, 64);
    uint64_t first, end;
    ptable_usable(t, &first, &end);
    for (size_t i = 0; i < n; i++) {
        if (gaps[i].sectors == 0 || gaps[i].start < first || gaps[i].start + gaps[i].sectors > end)
            panic("a gap outside the usable area");
        if (!ptable_region_free(t, gaps[i].start, gaps[i].sectors, 0))
            panic("a free gap is not free");
    }
    uint32_t max, used;
    ptable_entry_counts(t, &max, &used);
    ptable_has_free_entry(t);
}

/* Edit and write back, as the disk manager does on a healthy table. */
static void edit(struct block_device *disk, struct ptable *t)
{
    if (!ptable_editable(t))
        return;
    static const uint8_t basic[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                       0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
    struct pt_gap gap;
    uint32_t number = 0;
    if (ptable_gaps(t, &gap, 1) == 1)
        ptable_add(t, gap.start, PT_ALIGN, 0x0C, t->kind == PT_GPT ? basic : NULL,
                   t->kind == PT_GPT ? "fuzz \xC3\xA9" : NULL, &number);
    if (t->count > 0) {
        uint32_t first = t->e[0].number;
        ptable_set_name(t, first, "renamed");
        ptable_set_type(t, first, 0x07, basic);
        ptable_set_size(t, first, t->e[0].sectors + PT_ALIGN);
    }
    if (number != 0)
        ptable_remove(t, number);
    char what[256];
    ptable_write(disk, t, what, sizeof what);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t *image;
    size_t image_size;
    if (!fuzz_expand_image(data, size, &image, &image_size)) {
        image = malloc(size ? size : 1);
        if (image == NULL)
            return 0;
        memcpy(image, data, size);
        image_size = size;
    }
    struct fuzz_disk disk;
    fuzz_disk_init(&disk, "fuzz0", image, image_size, true);

    /* What the kernel does when a disk appears. */
    if (block_scan_partitions(&disk.dev) >= 0)
        check_partitions(&disk.dev);
    block_remove_partitions(&disk.dev);

    /* What the Disks app sees, and does. */
    static struct ptable t;             /* ~20 KB */
    memset(&t, 0, sizeof t);
    if (ptable_read(&disk.dev, &t) == 0) {
        describe(&t);
        disk.dev.read_only = false;
        edit(&disk.dev, &t);
    }
    ptable_free(&t);
    if (block_scan_partitions(&disk.dev) >= 0)
        check_partitions(&disk.dev);
    block_remove_partitions(&disk.dev);
    free(image);
    return 0;
}
