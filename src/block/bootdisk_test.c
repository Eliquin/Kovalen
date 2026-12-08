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
#include "lib/crc32.h"
#include "abi/disk.h"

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

/* ------------------------------------------------ a stick with a GPT -- */

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

#define ISO_ENTRIES 52u                         /* after limine bios-install */
#define ISO_ARRAY   (ISO_ENTRIES * 128 / 512)   /* 13 sectors                */

static void iso_gpt_header(uint8_t *h, uint64_t my, uint64_t other, uint64_t entries,
                           uint64_t image, const uint8_t guid[16], uint32_t entries_crc)
{
    memset(h, 0, 512);
    memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000);
    put32(h + 12, 92);
    put64(h + 24, my);
    put64(h + 32, other);
    put64(h + 40, 64);
    put64(h + 48, image - 64);                  /* as xorriso leaves it */
    memcpy(h + 56, guid, 16);
    put64(h + 72, entries);
    put32(h + 80, ISO_ENTRIES);
    put32(h + 84, 128);
    put32(h + 88, entries_crc);
    put32(h + 16, crc32(0, h, 92));
}

/*
 * A stick written (as dd does) from Kovalen's ISO as tools/secureboot/
 * pack_iso.sh makes it: an image of `image` sectors at the start of
 * `disk`, with xorriso's GPT - "Gap0" at 64, the EFI system partition,
 * "Gap1" to near the image's end - whose entry arrays limine bios-install
 * shrank to 52 entries, putting its second stage after the main array
 * (sector 15) and in the room freed before the backup array. The backup
 * sits at the end of the IMAGE, not of the disk. Boot code in sector 0,
 * and the ISO 9660 volume descriptor at sector 64 saying the image's
 * size. The disk GUID is put in `guid`. (diskman_test.c uses it too.)
 */
int bootdisk_test_write_iso_stick(struct block_device *disk, uint64_t image, uint8_t guid[16]);
int bootdisk_test_write_iso_stick(struct block_device *disk, uint64_t image, uint8_t guid[16])
{
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA, esp[16] = DISK_GUID_EFI_SYSTEM;
    uint8_t *array = kzalloc(ISO_ARRAY * 512), *s = kzalloc(2048);
    if (array == NULL || s == NULL) {
        kfree(array);
        kfree(s);
        return -ENOMEM;
    }
    for (int i = 0; i < 16; i++)
        guid[i] = (uint8_t)(0x40 + i);
    const uint64_t at[3][2] = { { 64, 195 }, { 196, image / 2 }, { image / 2 + 1, image - 65 } };
    for (int i = 0; i < 3; i++) {
        uint8_t *e = array + i * 128;
        memcpy(e, i == 1 ? esp : basic, 16);
        memset(e + 16, 0x60 + i, 16);
        put64(e + 32, at[i][0]);
        put64(e + 40, at[i][1]);
        e[56] = (uint8_t)(i == 1 ? 'E' : 'G');
    }
    uint32_t crc = crc32(0, array, ISO_ENTRIES * 128);
    int err = block_write(disk, 2, ISO_ARRAY, array);
    if (err == 0)
        err = block_write(disk, image - 1 - ISO_ARRAY, ISO_ARRAY, array);
    iso_gpt_header(s, 1, image - 1, 2, image, guid, crc);
    if (err == 0)
        err = block_write(disk, 1, 1, s);
    iso_gpt_header(s, image - 1, 1, image - 1 - ISO_ARRAY, image, guid, crc);
    if (err == 0)
        err = block_write(disk, image - 1, 1, s);
    /* Limine's second stage, twice. */
    memset(s, 0, 512);
    memcpy(s, "STAGE2", 6);
    if (err == 0)
        err = block_write(disk, 15, 1, s);
    if (err == 0)
        err = block_write(disk, image - 50, 1, s);
    /* The protective MBR, with boot code. */
    memset(s, 0, 512);
    s[0] = 0xEB;
    s[1] = 0x63;
    s[446 + 4] = 0xEE;
    put32(s + 446 + 8, 1);
    put32(s + 446 + 12, (uint32_t)(image - 1));
    s[510] = 0x55;
    s[511] = 0xAA;
    if (err == 0)
        err = block_write(disk, 0, 1, s);
    /* The ISO's primary volume descriptor. */
    memset(s, 0, 2048);
    s[0] = 1;
    memcpy(s + 1, "CD001", 5);
    s[6] = 1;
    put32(s + 80, (uint32_t)(image / 4));
    if (err == 0)
        err = block_write(disk, 64, 4, s);
    if (err == 0)
        err = block_sync(disk);
    kfree(array);
    kfree(s);
    return err;
}

#define STICK   131072u                         /* 64 MiB                    */
#define IMAGE   8192u                           /* the ISO: 4 MiB            */

KTEST(bootdisk_gpt_stick_gets_a_partition_after_its_boot_partitions)
{
    struct block_device *disk = ramdisk_create("gptstick", STICK);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_register(disk), 0);
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *before = kzalloc(2 * 512), *s = kzalloc(512);
    KCHECK(t != NULL && before != NULL && s != NULL);
    uint8_t guid[16];
    KCHECK_EQ(bootdisk_test_write_iso_stick(disk, IMAGE, guid), 0);

    /* Read: a GPT whose backup is at the image's end - editable, with
     * the space up to the stick's end usable. */
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->kind, PT_GPT);
    KCHECK_EQ(t->state, PT_BACKUP_BAD);
    KCHECK(t->backup_moved);
    KCHECK(ptable_editable(t));
    KCHECK(ptable_has_free_entry(t));
    KCHECK_EQ(t->count, 3);
    KCHECK_EQ(t->entry_count, ISO_ENTRIES);
    KCHECK_EQ(t->last_usable, STICK - 2 - ISO_ARRAY);
    KCHECK_EQ(memcmp(t->disk_guid, guid, 16), 0);

    /* Found by its disk GUID: everything up to the image's end is kept. */
    struct bootdisk_media m = { 0 };
    memcpy(m.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(disk), 3);
    KCHECK_EQ(disk->boot_end, IMAGE);
    struct bootdisk_media other = m;
    other.gpt_disk_uuid[0] ^= 1;
    KCHECK_EQ(block_read(disk, 1, 1, s), 0);
    KCHECK_EQ(bootdisk_end(&m, t->mbr, s, NULL, t, STICK), IMAGE / 2 + 1);  /* no PVD: the ESP */
    KCHECK_EQ(bootdisk_end(&other, t->mbr, s, NULL, t, STICK), 0);
    struct block_device *p1 = block_get("gptstickp1"), *p3 = block_get("gptstickp3");
    KCHECK(p1 != NULL && p3 != NULL);
    KCHECK(p1->read_only && p3->read_only);
    block_put(p1);
    block_put(p3);
    memset(s, 0, 512);
    KCHECK_EQ(block_write(disk, 0, 1, s), -EROFS);
    KCHECK_EQ(block_write(disk, IMAGE - 1, 1, s), -EROFS);
    KCHECK_EQ(block_write(disk, IMAGE, 1, s), 0);

    /* The free space starts after the image, on a whole MiB. */
    struct pt_gap gaps[4];
    KCHECK_EQ(ptable_gaps(t, gaps, 4), 1);
    KCHECK_EQ(gaps[0].start, IMAGE);

    /* A partition there: written, the backup moved to the stick's end;
     * the boot code, the old backup and Limine's stages untouched. */
    KCHECK_EQ(block_read(disk, 0, 1, before), 0);
    KCHECK_EQ(block_read(disk, IMAGE - 1, 1, before + 512), 0);
    char what[200];
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA, esp[16] = DISK_GUID_EFI_SYSTEM;
    uint32_t n;
    KCHECK_EQ(ptable_add(t, IMAGE, 16 * PT_ALIGN, 0, basic, "Kovalen", &n), 0);
    KCHECK_EQ(n, 4);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_OK);
    KCHECK(!t->backup_moved);
    KCHECK_EQ(t->count, 4);
    KCHECK_EQ(t->entry_count, ISO_ENTRIES);
    KCHECK_EQ(block_read(disk, STICK - 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);
    KCHECK_EQ(block_read(disk, 0, 1, s), 0);
    KCHECK_EQ(memcmp(s, before, 446), 0);
    KCHECK_EQ(s[446 + 4], 0xEE);
    KCHECK_EQ(block_read(disk, IMAGE - 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, before + 512, 512), 0);
    KCHECK_EQ(block_read(disk, 15, 1, s), 0);
    KCHECK_EQ(memcmp(s, "STAGE2", 6), 0);
    KCHECK_EQ(block_read(disk, IMAGE - 50, 1, s), 0);
    KCHECK_EQ(memcmp(s, "STAGE2", 6), 0);

    /* Still the boot stick (same GUID), the same boot area; the new
     * partition is writable. */
    KCHECK_EQ(block_scan_partitions(disk), 4);
    KCHECK_EQ(disk->boot_end, IMAGE);
    struct block_device *p4 = block_get("gptstickp4");
    KCHECK(p4 != NULL);
    KCHECK(!p4->read_only);
    KCHECK_EQ(block_write(p4, 0, 1, s), 0);
    block_put(p4);

    /* The boot partitions themselves, or a new table: refused. */
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(ptable_remove(t, 2), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(ptable_set_type(t, 3, 0, esp), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(ptable_new(t, STICK, PT_GPT), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    KCHECK_EQ(ptable_new(t, STICK, PT_MBR), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), -EROFS);
    /* The partition after them can go again. */
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(ptable_remove(t, 4), 0);
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->count, 3);
    bootdisk_pretend(NULL);

    ptable_free(t);
    kfree(t);
    kfree(before);
    kfree(s);
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

/* A disk image written to a bigger disk, nothing to do with booting: its
 * GPT can be changed too, and the first change moves the backup. */
KTEST(ptable_moves_a_gpt_backup_left_before_the_end)
{
    struct block_device *disk = ramdisk_create("bigimage", STICK);
    KCHECK(disk != NULL);
    KCHECK_EQ(block_register(disk), 0);
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *s = kzalloc(512);
    KCHECK(t != NULL && s != NULL);
    uint8_t guid[16];
    KCHECK_EQ(bootdisk_test_write_iso_stick(disk, IMAGE, guid), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK(t->backup_moved && ptable_editable(t));
    KCHECK(strstr(t->note, "not at the end") != NULL);
    /* A damaged backup is something else: not editable. */
    KCHECK_EQ(block_read(disk, IMAGE - 1, 1, s), 0);
    s[40] ^= 1;
    KCHECK_EQ(block_write(disk, IMAGE - 1, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK(!t->backup_moved && !ptable_editable(t));
    s[40] ^= 1;
    KCHECK_EQ(block_write(disk, IMAGE - 1, 1, s), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK(ptable_editable(t));
    /* A partition from the image's end to the disk's end. */
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    uint32_t n;
    KCHECK_EQ(ptable_add(t, IMAGE, STICK - IMAGE - PT_ALIGN, 0, basic, NULL, &n), 0);
    char what[200];
    KCHECK_EQ(ptable_write(disk, t, what, sizeof what), 0);
    KCHECK_EQ(reread(disk, t), 0);
    KCHECK_EQ(t->state, PT_OK);
    KCHECK_EQ(t->count, 4);
    kfree(s);
    ptable_free(t);
    kfree(t);
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}
