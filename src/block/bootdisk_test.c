/*
 * bootdisk_test.c - the stick Kovalen started from keeps its boot
 * partitions (bootdisk.c), on RAM disks.
 */
#include "test/ktest.h"
#include "block/block.h"
#include "block/ptable.h"
#include "block/bootdisk.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

#define ID 0x4B4F5641u

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = v >> 24;
}

/* Sector 0 of a stick written from Kovalen's ISO, in small: boot code, a
 * disk id, a little ISO partition at 64 and the EFI system partition after
 * it (not on whole MiB, as xorriso makes them). */
static void iso_like_mbr(uint8_t *mbr)
{
    memset(mbr, 0, 512);
    mbr[0] = 0xEB;
    put32(mbr + 440, ID);
    mbr[446 + 4] = 0x07;
    put32(mbr + 446 + 8, 64);
    put32(mbr + 446 + 12, 200);
    mbr[462 + 4] = 0xEF;
    put32(mbr + 462 + 8, 264);
    put32(mbr + 462 + 12, 300);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
}

static int reread(struct block_device *disk, struct ptable *t)
{
    ptable_free(t);
    memset(t, 0, sizeof *t);
    return ptable_read(disk, t);
}

KTEST(bootdisk_finds_the_boot_partitions_of_the_stick_it_started_from)
{
    struct block_device *disk = ramdisk_create("isolike", 8192);
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *pvd = kzalloc(2048), *mbr = kzalloc(512);
    KCHECK(disk != NULL && t != NULL && pvd != NULL && mbr != NULL);
    KCHECK_EQ(block_register(disk), 0);
    iso_like_mbr(mbr);
    KCHECK_EQ(block_write(disk, 0, 1, mbr), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->count, 2);
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    pvd[80] = 100;                                  /* 100 * 2048 bytes      */

    struct bootdisk_media m = { .mbr_disk_id = ID };
    /* The ISO ends at 400, inside the EFI partition: kept whole, to 564. */
    KCHECK_EQ(bootdisk_end(&m, t->mbr, NULL, pvd, t, 8192), 564);
    KCHECK_EQ(bootdisk_end(&m, t->mbr, NULL, NULL, t, 8192), 564);   /* the ESP */
    struct bootdisk_media other = { .mbr_disk_id = ID + 1 };
    KCHECK_EQ(bootdisk_end(&other, t->mbr, NULL, pvd, t, 8192), 0);
    struct bootdisk_media net = { .media_type = 2, .mbr_disk_id = ID };
    KCHECK_EQ(bootdisk_end(&net, t->mbr, NULL, pvd, t, 8192), 0);
    struct bootdisk_media none = { 0 };
    KCHECK_EQ(bootdisk_end(&none, t->mbr, NULL, pvd, t, 8192), 0);
    ptable_free(t);
    kfree(t);
    kfree(pvd);
    kfree(mbr);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

KTEST(bootdisk_keeps_the_boot_partitions_and_lets_the_rest_be_used)
{
    struct block_device *disk = ramdisk_create("bootstick", 8192);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_register(disk), 0);
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *buf = kzalloc(512);
    KCHECK(t != NULL && buf != NULL);
    iso_like_mbr(buf);
    KCHECK_EQ(block_write(disk, 0, 1, buf), 0);

    struct bootdisk_media m = { .mbr_disk_id = ID };
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(disk), 2);
    bootdisk_pretend(NULL);
    KCHECK_EQ(disk->boot_end, 564);

    /* Its partitions are read-only, saying why; the disk's start too. */
    struct block_device *p1 = block_get("bootstickp1"), *p2 = block_get("bootstickp2");
    KCHECK(p1 != NULL && p2 != NULL);
    KCHECK(p1->read_only && p2->read_only);
    KCHECK_EQ(strcmp(p2->read_only_reason, BOOTDISK_REASON), 0);
    KCHECK_EQ(block_write(p1, 0, 1, buf), -EROFS);
    block_put(p1);
    block_put(p2);
    KCHECK_EQ(block_write(disk, 0, 1, buf), -EROFS);
    KCHECK_EQ(block_write(disk, 563, 1, buf), -EROFS);
    KCHECK_EQ(block_write(disk, 600, 1, buf), 0);

    /* A partition after them: allowed. */
    char what[200];
    KCHECK_EQ(reread(disk, t), 0);
    uint32_t n;
    KCHECK_EQ(ptable_add(t, 2048, 4096, 0x0C, NULL, NULL, &n), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);

    /* Removing or moving a boot partition, a partition among them, new
     * boot code, a new table: refused, and nothing is written. */
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(ptable_remove(t, 2), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK(strstr(what, "boot partitions") != NULL);
    KCHECK_EQ(reread(disk, t), 0);
    t->mbr[0] = 0x90;
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(ptable_set_type(t, 1, 0x0C, NULL), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(ptable_new(t, 8192, PT_MBR), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(block_create_single_partition(disk), -EROFS);

    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->count, 3);
    KCHECK_EQ(t->mbr[0], 0xEB);

    ptable_free(t);
    kfree(t);
    kfree(buf);
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}
