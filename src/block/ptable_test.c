/*
 * ptable_test.c - the partition table reader's checks against hostile
 * tables (ptable.c), and partition.c keeping the partition devices true
 * to the disk when writing a table fails. Part of G5 in the gardening
 * pass (PLAN.md). Everything runs on RAM disks.
 *
 *  - a GPT whose headers break the layout the UEFI specification sets
 *    (a header naming itself as its backup, arrays on headers or in the
 *    usable space, copies that disagree) loses that copy; the good one
 *    is used, and only the documented repair may write such a table;
 *  - an MBR's chain of logical partitions that points backwards, into a
 *    partition, at sector 0, or on for ever is cut where it goes wrong;
 *  - partition names read from a disk can't carry control characters;
 *  - a table write that fails leaves the devices matching the disk.
 */
#include "test/ktest.h"
#include "block/block.h"
#include "block/ptable.h"
#include "drivers/timer.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "mm/kheap.h"

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static const uint8_t BASIC[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                   0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };

static struct block_device *make_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev != NULL && block_register(dev) < 0) {
        ramdisk_destroy(dev);
        dev = NULL;
    }
    return dev;
}

static void drop_disk(struct block_device *dev)
{
    block_remove_partitions(dev);
    block_unregister(dev);
    ramdisk_destroy(dev);
}

static void mbr_entry(uint8_t *sector, int slot, uint8_t type, uint32_t start, uint32_t count)
{
    uint8_t *e = sector + 446 + slot * 16;
    memset(e, 0, 16);
    e[4] = type;
    put32(e + 8, start);
    put32(e + 12, count);
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

/* Header fields by offset (UEFI 5.3.2). */
#define H_MY        24
#define H_ALTERNATE 32
#define H_FIRST     40
#define H_LAST      48
#define H_GUID      56
#define H_ENTRIES   72

/* Called on each header before its CRC is set: copy 0 is the main one. */
typedef void (*gpt_fix)(uint8_t *header, int copy);

/*
 * A GPT on `dev` whose backup ends the first `image` sectors (dev->sectors:
 * at the disk's end), 128 entries of which the first `parts` are used, 64
 * sectors each from 2048 - and one more of 64 at `extra_start` if that is
 * not 0. `fix` may break a header (its CRC stays right, so only the new
 * layout checks can tell). A backup past the disk's end (an image bigger
 * than the disk: truncated) is left out, as dd would.
 */
static uint64_t extra_start;

static int put_gpt(struct block_device *dev, uint64_t image, uint32_t parts, gpt_fix fix)
{
    uint64_t last = image - 1;
    uint8_t *entries = kzalloc(32 * SECTOR_SIZE);
    uint8_t *h = kzalloc(SECTOR_SIZE);
    int err = entries != NULL && h != NULL ? 0 : -ENOMEM;
    for (uint32_t i = 0; err == 0 && i < parts; i++) {
        uint8_t *e = entries + i * 128;
        memcpy(e, BASIC, 16);
        put32(e + 16, i + 1);                           /* unique GUID */
        put64(e + 32, 2048 + (uint64_t)i * 64);
        put64(e + 40, 2048 + (uint64_t)i * 64 + 63);
    }
    if (err == 0 && extra_start != 0) {
        uint8_t *e = entries + parts * 128;
        memcpy(e, BASIC, 16);
        put32(e + 16, 1000);
        put64(e + 32, extra_start);
        put64(e + 40, extra_start + 63);
    }
    uint32_t crc = err == 0 ? crc32(0, entries, 128 * 128) : 0;
    for (int copy = 0; copy < 2 && err == 0; copy++) {
        uint64_t my = copy ? last : 1, entries_lba = copy ? last - 32 : 2;
        memset(h, 0, SECTOR_SIZE);
        memcpy(h, "EFI PART", 8);
        put32(h + 8, 0x00010000);
        put32(h + 12, 92);
        put64(h + H_MY, my);
        put64(h + H_ALTERNATE, copy ? 1 : last);
        put64(h + H_FIRST, 34);
        put64(h + H_LAST, last - 33);
        h[H_GUID] = 0x42;
        put64(h + H_ENTRIES, entries_lba);
        put32(h + 80, 128);
        put32(h + 84, 128);
        put32(h + 88, crc);
        if (fix != NULL)
            fix(h, copy);
        put32(h + 16, crc32(0, h, 92));
        if (my >= dev->sectors)
            continue;
        /* The array first: one moved onto the header loses to it. */
        err = block_write(dev, get64(h + H_ENTRIES), 32, entries);
        if (err == 0)
            err = block_write(dev, my, 1, h);
    }
    if (err == 0) {
        memset(h, 0, SECTOR_SIZE);
        mbr_entry(h, 0, 0xEE, 1, (uint32_t)(dev->sectors - 1));
        err = block_write(dev, 0, 1, h);
    }
    kfree(entries);
    kfree(h);
    return err;
}

static int reread(struct block_device *disk, struct ptable *t)
{
    ptable_free(t);
    memset(t, 0, sizeof *t);
    return ptable_read(disk, t);
}

/* ---------------------------------------------- the GPT's layout -- */

#define DISK 40000u

static void main_names_itself(uint8_t *h, int copy)    { if (!copy) put64(h + H_ALTERNATE, 1); }
static void main_backup_outside(uint8_t *h, int copy)  { if (!copy) put64(h + H_ALTERNATE, DISK); }
static void main_usable_past_end(uint8_t *h, int copy)
{
    if (!copy)
        put64(h + H_FIRST, DISK + 100);
}
static void main_backup_in_usable(uint8_t *h, int copy)
{
    if (!copy)
        put64(h + H_ALTERNATE, 20000);
}
static void main_array_in_usable(uint8_t *h, int copy)
{
    if (!copy)
        put64(h + H_ENTRIES, 40);       /* 40..71, but usable from 34 */
}
static void main_usable_over_array(uint8_t *h, int copy)
{
    if (!copy)
        put64(h + H_FIRST, 20);         /* the array 2..33 runs past it */
}
static void backup_points_away(uint8_t *h, int copy)  { if (copy) put64(h + H_ALTERNATE, 2); }
static void backup_array_in_usable(uint8_t *h, int copy)
{
    if (copy)
        put64(h + H_ENTRIES, DISK - 40);    /* last_usable is DISK - 34 */
}
static void backup_array_after_header(uint8_t *h, int copy)
{
    if (copy)
        put64(h + H_ENTRIES, get64(h + H_MY) + 1);
}
static void backup_guid_differs(uint8_t *h, int copy) { if (copy) h[H_GUID] = 0x43; }
static void backup_usable_differs(uint8_t *h, int copy)
{
    if (copy)
        put64(h + H_LAST, DISK - 100);
}
static void both_name_themselves(uint8_t *h, int copy)
{
    put64(h + H_ALTERNATE, copy ? DISK - 1 : 1);
}

KTEST(ptable_gpt_headers_must_follow_the_layout)
{
    struct block_device *disk = make_disk("ktgpt0", DISK);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);

    /* The healthy table first: both copies used, editable. */
    KCHECK_EQ(put_gpt(disk, DISK, 2, NULL), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_OK);
    KCHECK_EQ(t->count, 2);

    /* A main header that fails a check: the backup is used. Before, one
     * naming itself as its backup read the main copy back as its own
     * "backup" and passed. */
    static const gpt_fix main_bad[] = { main_names_itself, main_backup_in_usable, main_array_in_usable,
                                        main_usable_over_array };
    for (size_t i = 0; i < sizeof main_bad / sizeof main_bad[0]; i++) {
        KCHECK_EQ(put_gpt(disk, DISK, 2, main_bad[i]), 0);
        KCHECK_EQ(reread(disk, t), 0);
        KCHECK_EQ(t->state, PT_PRIMARY_BAD);
        KCHECK_EQ(t->count, 2);
        KCHECK(!ptable_editable(t));
        KCHECK_EQ(block_scan_partitions(disk), 2);
    }

    /* A backup that fails one: the main copy is used. */
    static const gpt_fix backup_bad[] = { backup_points_away, backup_array_in_usable,
                                          backup_array_after_header };
    for (size_t i = 0; i < sizeof backup_bad / sizeof backup_bad[0]; i++) {
        /* (An array after its header needs room there: an image.) */
        uint64_t image = backup_bad[i] == backup_array_after_header ? DISK - 100 : DISK;
        KCHECK_EQ(put_gpt(disk, image, 2, backup_bad[i]), 0);
        KCHECK_EQ(reread(disk, t), 0);
        KCHECK_EQ(t->state, PT_BACKUP_BAD);
        KCHECK(strstr(t->note, "missing or damaged") != NULL);
        KCHECK(!ptable_editable(t));
    }

    /* Two good copies that describe different tables. */
    static const gpt_fix differ[] = { backup_guid_differs, backup_usable_differs };
    for (size_t i = 0; i < sizeof differ / sizeof differ[0]; i++) {
        KCHECK_EQ(put_gpt(disk, DISK, 2, differ[i]), 0);
        KCHECK_EQ(reread(disk, t), 0);
        KCHECK_EQ(t->state, PT_BACKUP_BAD);
        KCHECK(strstr(t->note, "differ") != NULL);
    }

    /* Each header pointing at itself: nothing usable, nothing writable. */
    KCHECK_EQ(put_gpt(disk, DISK, 2, both_name_themselves), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_DAMAGED);
    KCHECK_EQ(block_scan_partitions(disk), 0);
    char what[200];
    what[0] = '\0';
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EINVAL);
    KCHECK(what[0] != '\0');

    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/* The repair (DISK_OP_REPAIR_TABLE) still writes a table one copy of which
 * failed the checks - from the good copy - and both are good after. */
KTEST(ptable_gpt_repair_writes_the_good_copy_back)
{
    struct block_device *disk = make_disk("ktgpt1", DISK);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    char what[200];

    KCHECK_EQ(put_gpt(disk, DISK, 2, main_array_in_usable), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_PRIMARY_BAD);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_OK);
    KCHECK_EQ(t->count, 2);

    KCHECK_EQ(put_gpt(disk, DISK, 2, backup_points_away), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_BACKUP_BAD);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_OK);

    /* Not with a hybrid MBR: the rewrite would drop its other entries. */
    KCHECK_EQ(put_gpt(disk, DISK, 2, main_array_in_usable), 0);
    uint8_t s[SECTOR_SIZE];
    KCHECK_EQ(block_read(disk, 0, 1, s), 0);
    mbr_entry(s, 1, 0x0C, 2048, 64);
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_PRIMARY_BAD);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EINVAL);

    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/* A backup left before the disk's end (an image on a bigger disk) is
 * still accepted and editable - but not next to a hybrid MBR, whose
 * state used to be hidden behind "backup moved". */
KTEST(ptable_gpt_backup_moved_still_editable_unless_hybrid)
{
    struct block_device *disk = make_disk("ktgpt2", DISK);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    KCHECK_EQ(put_gpt(disk, DISK - 4000, 2, NULL), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_BACKUP_BAD);
    KCHECK(t->backup_moved && ptable_editable(t));
    KCHECK_EQ(t->last_usable, DISK - 34);

    uint8_t s[SECTOR_SIZE];
    KCHECK_EQ(block_read(disk, 0, 1, s), 0);
    mbr_entry(s, 1, 0x0C, 2048, 64);
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK(t->backup_moved && !ptable_editable(t));
    char what[200];
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EINVAL);
    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/*
 * An image written to a smaller disk: its main header names a backup past
 * the disk's end, and its usable space runs past it. The main copy is
 * still read (a read-only view beats losing a good table); a partition
 * reaching past the end is bad, the others are registered; nothing may
 * write it - not an edit, not the repair.
 */
KTEST(ptable_gpt_of_a_truncated_image_is_read_only)
{
    struct block_device *disk = make_disk("ktgpt3", DISK);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    extra_start = DISK - 32;                    /* runs 32 sectors past the end */
    int err = put_gpt(disk, DISK + 20000, 2, NULL);
    extra_start = 0;
    KCHECK_EQ(err, 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->kind, PT_GPT);
    KCHECK_EQ(t->state, PT_BACKUP_BAD);
    KCHECK(strstr(t->note, "past the end of the disk") != NULL);
    KCHECK(t->backup_past_end && !t->backup_moved);
    KCHECK_EQ(t->count, 3);
    KCHECK(!t->e[0].bad && !t->e[1].bad && t->e[2].bad);
    KCHECK_EQ(t->last_usable, DISK - 1);        /* no free space past the end */
    KCHECK(!ptable_editable(t));
    char what[200];
    what[0] = '\0';
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EINVAL);
    KCHECK(what[0] != '\0');
    KCHECK_EQ(block_scan_partitions(disk), 2);

    /* Only the alternate past the end (the usable space fits): the same. */
    KCHECK_EQ(put_gpt(disk, DISK, 2, main_backup_outside), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_BACKUP_BAD);
    KCHECK(t->backup_past_end);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EINVAL);
    KCHECK_EQ(block_scan_partitions(disk), 2);

    /* A usable space that starts past the end: nothing to read (the
     * backup the case above left at the end is wiped first). */
    uint8_t zero[SECTOR_SIZE];
    memset(zero, 0, sizeof zero);
    KCHECK_EQ(block_write(disk, DISK - 1, 1, zero), 0);
    KCHECK_EQ(put_gpt(disk, DISK + 20000, 2, main_usable_past_end), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_DAMAGED);

    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/* ------------------------------------------- MBR logical chains -- */

KTEST(ptable_mbr_logical_chain_is_checked)
{
    struct block_device *disk = make_disk("ktebr0", 100000);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    uint8_t s[SECTOR_SIZE];

    /* A logical partition over its own EBR (relative start 0): cut. */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x0F, 20000, 60000);
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 0, 5000);
    KCHECK_EQ(block_write(disk, 20000, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_BAD_ENTRIES);
    KCHECK_EQ(t->count, 1);                             /* the container */
    KCHECK_EQ(block_scan_partitions(disk), 0);

    /* The next EBR inside the logical partition before it: cut there,
     * the first logical kept. */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 5000);                    /* 20063..25062  */
    mbr_entry(s, 1, 0x05, 3000, 7000);                  /* EBR at 23000  */
    KCHECK_EQ(block_write(disk, 20000, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 100);
    KCHECK_EQ(block_write(disk, 23000, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_BAD_ENTRIES);
    KCHECK_EQ(t->count, 2);
    KCHECK(!ptable_editable(t));
    KCHECK_EQ(block_scan_partitions(disk), 1);

    /* A chain of empty EBRs, each one sector on: only MAX_LOGICAL (24)
     * are followed, and that is said. */
    for (uint32_t i = 0; i < 40; i++) {
        memset(s, 0, sizeof s);
        mbr_entry(s, 1, 0x05, i + 1, 1);
        KCHECK_EQ(block_write(disk, 20000 + i, 1, s), 0);
    }
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_UNSUPPORTED);
    KCHECK_EQ(t->logical_count, 0);

    /* Two extended partitions: the second is reported, and the logicals
     * of the first are listed once. */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x0F, 20000, 30000);
    mbr_entry(s, 1, 0x05, 60000, 30000);
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 5000);
    KCHECK_EQ(block_write(disk, 20000, 1, s), 0);
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x83, 63, 5000);
    KCHECK_EQ(block_write(disk, 60000, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_UNSUPPORTED);
    KCHECK_EQ(t->logical_count, 1);
    KCHECK_EQ(t->count, 3);
    KCHECK_EQ(block_scan_partitions(disk), 1);

    /* An extended partition at sector 0 isn't followed (its "EBR" would
     * be the MBR itself). */
    memset(s, 0, sizeof s);
    mbr_entry(s, 0, 0x0F, 0, 60000);
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->logical_count, 0);
    KCHECK_EQ(t->state, PT_BAD_ENTRIES);

    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/* ----------------------------------------------------------- names -- */

KTEST(ptable_names_from_the_disk_carry_no_control_characters)
{
    struct pt_entry e;
    memset(&e, 0, sizeof e);
    static const uint16_t name[] = { 'a', 0x1B, '[', '2', 'J', '\n', 0x85, 0xD800, 'z' };
    memcpy(e.name16, name, sizeof name);
    char out[64];
    ptable_entry_name(&e, out, sizeof out);
    /* ESC, the line feed, NEL and the lone surrogate each become U+FFFD. */
    KCHECK_EQ(strcmp(out, "a\xEF\xBF\xBD[2J\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz"), 0);
    char small[4];
    ptable_entry_name(&e, small, sizeof small);
    KCHECK_EQ(small[0], '\0');                          /* left out whole */
}

/* ------------------------------------------------ a failed write -- */

/* Writes from here on fail: everything, or (fail_from) only the sectors
 * from there on - the end of the disk, where a table's backup goes. */
static uint64_t fail_from;
static const struct block_ops *real_ops;   /* the RAM disk's own */

static int failing_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    if (lba + count > fail_from)
        return -EIO;
    return real_ops->write(dev, lba, count, buffer);
}

/* Are the registered partitions of `disk` exactly what a fresh read of
 * its table finds (no more, no fewer, same places)? */
static bool devices_match_table(struct block_device *disk, struct ptable *t)
{
    if (reread(disk, t) != 0)
        return false;
    size_t good = 0;
    for (size_t i = 0; i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        if (e->bad || e->extended)
            continue;
        good++;
        char name[BLOCK_NAME_MAX];
        ksnprintf(name, sizeof name, "%sp%u", disk->name, e->number);
        struct block_device *p = block_get(name);
        bool same = p != NULL && p->start == e->start && p->sectors == e->sectors;
        block_put(p);
        if (!same)
            return false;
    }
    struct block_device *all[64];
    size_t n = block_get_all(all, 64), children = 0;
    for (size_t i = 0; i < n; i++)
        children += all[i]->parent == disk;
    block_put_all(all, n);
    return children == good;
}

/* Undo what the failed writes did to the RAM disk's state, to drop it:
 * the blocks the cache kept unwritten (block.h, WHEN WRITES FAIL) are
 * dropped, and the disk made writable again. */
static void heal(struct block_device *disk, const struct block_ops *working)
{
    disk->ops = working;
    block_discard_failed(disk);
    disk->read_only = false;
    disk->write_failed = false;
    disk->write_failed_ro = false;
    disk->lost_writes = 0;
    disk->read_only_reason[0] = '\0';
}

/*
 * block_create_single_partition removes the partition devices before
 * writing the new table. When the write fails the disk holds the old
 * table, the new one or a mix: the devices must be made again from what
 * it holds - before, they were left removed - and the write's error is
 * returned.
 */
KTEST(partition_devices_match_the_disk_after_a_failed_table_write)
{
    struct block_device *disk = make_disk("ktfail0", DISK);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(disk != NULL && t != NULL);
    static struct block_ops broken;
    const struct block_ops *working = disk->ops;
    real_ops = working;
    broken = *working;
    broken.write = failing_write;

    /* The end fails: the new MBR reaches sector 0, the wipe of the old
     * GPT's backup does not. The disk now holds the new MBR - and its
     * partition is registered, not nothing. */
    KCHECK_EQ(put_gpt(disk, DISK, 2, NULL), 0);
    KCHECK_EQ(block_sync(disk), 0);
    KCHECK_EQ(block_scan_partitions(disk), 2);
    fail_from = DISK - 64;
    disk->ops = &broken;
    KCHECK_EQ(block_create_single_partition(disk), -EIO);
    uint8_t s[SECTOR_SIZE];
    KCHECK_EQ(block_read_device(disk, 0, 1, s), 0);
    KCHECK_EQ(s[446 + 4], 0x0C);
    KCHECK(devices_match_table(disk, t));
    KCHECK_EQ(t->kind, PT_MBR);
    KCHECK(block_exists("ktfail0p1") && !block_exists("ktfail0p2"));
    heal(disk, working);

    /* Every write fails: the devices still match the table every reader
     * of the disk is given. (Which table that is belongs to the cache:
     * block.c keeps a block it could not write (WHEN WRITES FAIL), so it
     * reads the new table back although the device kept the old one.) */
    KCHECK_EQ(put_gpt(disk, DISK, 2, NULL), 0);
    KCHECK_EQ(block_sync(disk), 0);
    KCHECK_EQ(block_scan_partitions(disk), 2);
    fail_from = 0;
    disk->ops = &broken;
    KCHECK_EQ(block_create_single_partition(disk), -EIO);
    KCHECK(devices_match_table(disk, t));
    heal(disk, working);

    ptable_free(t);
    kfree(t);
    drop_disk(disk);
}

/* ------------------------------------------------------ the cost -- */

/*
 * Not a benchmark suite (the scan is not a hot path: once per disk that
 * appears, and after each table change), but measured: a GPT with all
 * 128 entries used, scanned and registered. The layout checks are O(1)
 * per header plus one comparison of the two arrays (16 KiB).
 */
KTEST(partition_scan_of_a_full_gpt_takes)
{
    struct block_device *disk = make_disk("ktscan0", DISK);
    KCHECK(disk != NULL);
    KCHECK_EQ(put_gpt(disk, DISK, 128, NULL), 0);
    KCHECK_EQ(block_scan_partitions(disk), 128);        /* warm the cache */
    enum { ROUNDS = 20 };
    uint64_t start = timer_uptime_ns();
    for (int i = 0; i < ROUNDS; i++)
        KCHECK_EQ(block_scan_partitions(disk), 128);
    uint64_t each = (timer_uptime_ns() - start) / ROUNDS;
    kprintf("  partition scan, GPT with 128 entries: %lu us\n", (unsigned long)(each / 1000));
    drop_disk(disk);
}
