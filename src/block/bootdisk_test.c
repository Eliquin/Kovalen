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
#include "sched/thread.h"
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

/* ---------------- the boot stick's own space, without usbdisk=rw (K171) -- */

#define OWN_IMAGE   8292u                       /* ends mid-MiB, as a real ISO */
#define OWN_START   10240u                      /* the next whole MiB          */

/* A RAM disk made to look like a USB disk started without usbdisk=rw (as
 * msc.c sets it), or like an NVMe SSD without nvme=rw. */
static struct block_device *gated_disk(const char *name, uint64_t sectors, uint8_t bus)
{
    struct block_device *d = ramdisk_create(name, sectors);
    if (d == NULL)
        return NULL;
    d->ejected = true;
    d->bus = bus;
    if (block_register(d) < 0) {
        ramdisk_destroy(d);
        return NULL;
    }
    return d;
}

static void gate(struct block_device *d)
{
    d->read_only = true;
    d->boot_gate = d->bus == BLOCK_BUS_USB;
    strlcpy(d->read_only_reason, d->bus == BLOCK_BUS_USB
            ? "started without the boot option usbdisk=rw"
            : "started without the boot option nvme=rw", sizeof d->read_only_reason);
}

static void drop(struct block_device *d)
{
    if (d == NULL)
        return;
    block_remove_partitions(d);
    block_unregister(d);
    ramdisk_destroy(d);
}

static uint32_t crc_of(struct block_device *d, uint64_t from, uint64_t to)
{
    uint8_t *s = kmalloc(512);
    uint32_t crc = 0;
    for (uint64_t at = from; s != NULL && at < to; at++) {
        if (block_read(d, at, 1, s) < 0)
            return 0xDEADu;
        crc = crc32(crc, s, 512);
    }
    kfree(s);
    return crc;
}

/*
 * Started without usbdisk=rw: the stick Kovalen started from may be
 * written from the first whole MiB after its boot partitions to its end,
 * and its table only to add the one partition there (the main GPT around
 * the cache, never sector 0); its boot partitions, sector 0, the gap before
 * the next MiB, another USB disk and an NVMe SSD stay refused, and a twin
 * stick takes the exception away from both.
 */
KTEST(bootdisk_own_space_is_writable_without_usbdisk_rw_and_nothing_else)
{
    struct block_device *stick = gated_disk("ownstick", STICK, BLOCK_BUS_USB);
    struct block_device *other = gated_disk("ownother", 8192, BLOCK_BUS_USB);
    struct block_device *nvme = gated_disk("ownnvme", 8192, BLOCK_BUS_NVME);
    struct block_device *twin = NULL;
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *s = kzalloc(512);
    KCHECK(stick != NULL && other != NULL && nvme != NULL && t != NULL && s != NULL);
    uint8_t guid[16];
    KCHECK_EQ(bootdisk_test_write_iso_stick(stick, OWN_IMAGE, guid), 0);
    gate(stick);
    gate(other);
    gate(nvme);
    struct bootdisk_media m = { 0 };
    memcpy(m.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(stick->boot_end, OWN_IMAGE);
    KCHECK_EQ(stick->own_start, OWN_START);
    KCHECK(block_own_space_active(stick));
    KCHECK(!block_own_space_active(other) && !block_own_space_active(nvme));
    KCHECK_EQ(other->own_start, 0);
    uint8_t sector0[512];
    KCHECK_EQ(block_read(stick, 0, 1, sector0), 0);
    uint32_t boot_area = crc_of(stick, 15, OWN_START);

    /* The block layer: the own space yes, everything else no. */
    memset(s, 0x5A, 512);
    KCHECK_EQ(block_write(stick, OWN_START, 1, s), 0);
    KCHECK_EQ(block_write(stick, STICK - 1, 1, s), 0);
    KCHECK_EQ(block_write(stick, 0, 1, s), -EROFS);
    KCHECK_EQ(block_write(stick, 1, 1, s), -EROFS);
    KCHECK_EQ(block_write(stick, 2000, 1, s), -EROFS);              /* a boot partition */
    KCHECK_EQ(block_write(stick, OWN_IMAGE - 1, 1, s), -EROFS);
    KCHECK_EQ(block_write(stick, OWN_IMAGE, 1, s), -EROFS);         /* before the MiB  */
    KCHECK_EQ(block_write(stick, OWN_START - 1, 2, s), -EROFS);     /* across it       */
    KCHECK_EQ(block_write(other, 4096, 1, s), -EROFS);
    KCHECK_EQ(block_write(other, 0, 1, s), -EROFS);
    KCHECK_EQ(block_write(nvme, 4096, 1, s), -EROFS);
    KCHECK_EQ(block_sync(stick), 0);
    /* The drivers' own check says the same. */
    KCHECK(block_driver_may_write(stick, OWN_START, 8));
    KCHECK(!block_driver_may_write(stick, 0, 8));
    KCHECK(!block_driver_may_write(stick, 1, 14));                  /* window closed */
    KCHECK(!block_driver_may_write(stick, OWN_START - 8, 8));
    KCHECK(!block_driver_may_write(other, 4096, 8));
    KCHECK(!block_driver_may_write(nvme, 4096, 8));
    KCHECK_EQ(block_write_own_table(stick, 1, 1, s), -EROFS);       /* not open */
    /* The boot partitions stay read-only. */
    struct block_device *p1 = block_get("ownstickp1"), *p2 = block_get("ownstickp2");
    KCHECK(p1 != NULL && p2 != NULL);
    KCHECK(p1->read_only && p2->read_only && !block_writable(p1) && !block_writable(p2));
    KCHECK_EQ(block_write(p2, 0, 1, s), -EROFS);
    block_put(p1);
    block_put(p2);

    /* The table: refused unless it is exactly one partition added in the
     * own space; nothing written then. */
    char what[240];
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA, esp[16] = DISK_GUID_EFI_SYSTEM;
    uint32_t n;
    KCHECK_EQ(reread(stick, t), 0);
    /* (Between the boot partitions and the next MiB: the disk manager
     * never offers it, so it is made by hand here.) */
    KCHECK_EQ(ptable_add(t, OWN_START, PT_ALIGN, 0, basic, "X", &n), 0);
    struct pt_entry *early = ptable_find(t, n);
    KCHECK(early != NULL);
    if (early != NULL) {
        early->start = OWN_IMAGE + 8;
        put64(t->gpt_entries + (size_t)(n - 1) * t->entry_size + 32, OWN_IMAGE + 8);
    }
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK(strstr(what, "own space") != NULL);
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_add(t, OWN_START, PT_ALIGN, 0, basic, "A", &n), 0);
    KCHECK_EQ(ptable_add(t, OWN_START + PT_ALIGN, PT_ALIGN, 0, basic, "B", &n), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);   /* two at once */
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_add(t, OWN_START, PT_ALIGN, 0, basic, "A", &n), 0);
    KCHECK_EQ(ptable_set_name(t, 3, "Gap9"), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);   /* and a boot one */
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_remove(t, 2), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_set_type(t, 3, 0, esp), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(ptable_new(t, STICK, PT_GPT), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(ptable_new(t, STICK, PT_MBR), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(block_create_single_partition(stick), -EROFS);
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(t->count, 3);
    KCHECK(t->backup_moved);
    KCHECK_EQ(block_read(stick, 0, 1, s), 0);
    KCHECK_EQ(memcmp(s, sector0, 512), 0);

    /* A twin stick (K173): no exception for either; its own space too. */
    twin = gated_disk("owntwin", STICK, BLOCK_BUS_USB);
    KCHECK(twin != NULL);
    if (twin != NULL) {
        uint8_t same[16];
        twin->read_only = false;
        KCHECK_EQ(bootdisk_test_write_iso_stick(twin, OWN_IMAGE, same), 0);
        gate(twin);
        KCHECK_EQ(block_scan_partitions(twin), 3);
        KCHECK(twin->boot_end != 0);
        KCHECK(!block_own_space_active(stick) && !block_own_space_active(twin));
        KCHECK_EQ(block_write(stick, OWN_START, 1, s), -EROFS);
        KCHECK_EQ(block_write(twin, OWN_START, 1, s), -EROFS);
        KCHECK_EQ(reread(stick, t), 0);
        KCHECK_EQ(ptable_add(t, OWN_START, 16 * PT_ALIGN, 0, basic, "K", &n), 0);
        KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
        drop(twin);
        twin = NULL;
    }
    /* So does an NVMe SSD with a copy of the image. */
    KCHECK_EQ(block_scan_partitions(stick), 3);
    nvme->read_only = false;
    uint8_t copy[16];
    KCHECK_EQ(bootdisk_test_write_iso_stick(nvme, 4096, copy), 0);
    gate(nvme);
    block_scan_partitions(nvme);
    KCHECK(nvme->boot_end != 0);
    KCHECK_EQ(block_write(stick, OWN_START, 1, s), -EROFS);
    KCHECK_EQ(block_write(nvme, 4096, 1, s), -EROFS);
    block_remove_partitions(nvme);
    nvme->boot_end = 0;
    KCHECK(block_own_space_active(stick));

    /* The partition in the own space: the table written - the backup at
     * the stick's end, the main copy in sectors 1-14 - and nothing else
     * below the own space, not sector 0. */
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_add(t, OWN_START, 16 * PT_ALIGN, 0, basic, "Kovalen homes", &n), 0);
    KCHECK_EQ(n, 4);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), 0);
    KCHECK_EQ(stick->own_table_end, 0);                             /* closed again */
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(t->state, PT_OK);
    KCHECK_EQ(t->count, 4);
    KCHECK_EQ(block_read_device(stick, 0, 1, s), 0);
    KCHECK_EQ(memcmp(s, sector0, 512), 0);
    KCHECK_EQ(crc_of(stick, 15, OWN_START), boot_area);
    KCHECK_EQ(block_read_device(stick, STICK - 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);
    KCHECK_EQ(block_read_device(stick, 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);
    KCHECK_EQ(block_scan_partitions(stick), 4);
    KCHECK_EQ(stick->own_start, OWN_START);
    struct block_device *p4 = block_get("ownstickp4");
    KCHECK(p4 != NULL);
    if (p4 != NULL) {
        KCHECK(!p4->read_only && block_writable(p4));
        KCHECK_EQ(block_write(p4, 0, 1, s), 0);
        KCHECK_EQ(block_write(p4, p4->sectors - 1, 1, s), 0);
        KCHECK_EQ(block_sync(p4), 0);
        block_put(p4);
    }
    /* Only one partition: a second, or deleting it, needs usbdisk=rw. */
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_add(t, OWN_START + 16 * PT_ALIGN, PT_ALIGN, 0, basic, "B", &n), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(reread(stick, t), 0);
    KCHECK_EQ(ptable_remove(t, 4), 0);
    KCHECK_EQ(ptable_write(stick, t, what, sizeof what), -EROFS);
    KCHECK_EQ(block_read_device(stick, 0, 1, s), 0);
    KCHECK_EQ(memcmp(s, sector0, 512), 0);

    /* Started from something else (another GUID), or found by an MBR id
     * only: no own space. */
    struct bootdisk_media elsewhere = m;
    elsewhere.gpt_disk_uuid[0] ^= 1;
    bootdisk_pretend(&elsewhere);
    KCHECK_EQ(block_scan_partitions(stick), 4);
    KCHECK_EQ(stick->own_start, 0);
    KCHECK_EQ(block_write(stick, OWN_START, 1, s), -EROFS);
    p4 = block_get("ownstickp4");
    KCHECK(p4 != NULL && p4->read_only);
    block_put(p4);
    struct block_device *mbr = gated_disk("ownmbr", 8192, BLOCK_BUS_USB);
    KCHECK(mbr != NULL);
    if (mbr != NULL) {
        iso_like_mbr(s);
        KCHECK_EQ(block_write(mbr, 0, 1, s), 0);
        gate(mbr);
        struct bootdisk_media by_id = { .mbr_disk_id = ID };
        bootdisk_pretend(&by_id);
        block_scan_partitions(stick);                   /* (no longer marked) */
        KCHECK_EQ(block_scan_partitions(mbr), 2);
        KCHECK_EQ(mbr->boot_end, 564);
        KCHECK_EQ(mbr->own_start, 0);
        KCHECK_EQ(block_write(mbr, 4096, 1, s), -EROFS);
        drop(mbr);
    }
    /* (The boot loader's real answer again.) */
    bootdisk_pretend(NULL);

    kfree(s);
    ptable_free(t);
    kfree(t);
    drop(twin);
    drop(stick);
    drop(other);
    drop(nvme);
}

/* ------------------------------------------- the own table vs the cache -- */

static bool race_stop;                  /* __atomic */

static int race_sync_main(void *argument)
{
    struct block_device *disk = argument;
    while (!__atomic_load_n(&race_stop, __ATOMIC_ACQUIRE))
        block_sync(disk);
    return 0;
}

/*
 * G5: block_write_own_table writes the boot stick's main GPT around the
 * cache. A dirty, OLDER cached copy of those sectors (the block shares
 * sector 0) must never be written over it by a block_sync running at the
 * same moment: the cached blocks are held from before the direct write to
 * after their copies are updated. A thread syncs the stick without a
 * break while the table is written again and again; each time, the disk
 * itself must end up with the new table.
 */
KTEST(bootdisk_own_table_write_is_not_undone_by_a_concurrent_block_sync)
{
    struct block_device *stick = gated_disk("ownrace", STICK, BLOCK_BUS_USB);
    uint8_t *old = kmalloc(8 * 512), *new = kmalloc(8 * 512), *got = kmalloc(8 * 512);
    KCHECK(stick != NULL && old != NULL && new != NULL && got != NULL);
    uint8_t guid[16];
    if (stick == NULL || old == NULL || new == NULL || got == NULL ||
        bootdisk_test_write_iso_stick(stick, OWN_IMAGE, guid) != 0) {
        KCHECK(!"setup failed");
        kfree(old);
        kfree(new);
        kfree(got);
        drop(stick);
        return;
    }
    gate(stick);
    struct bootdisk_media m = { 0 };
    memcpy(m.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(stick->own_start, OWN_START);

    __atomic_store_n(&race_stop, false, __ATOMIC_RELEASE);
    struct thread *syncer = thread_create("kt own-table sync", race_sync_main, stick);
    KCHECK(syncer != NULL);
    int wrong = 0, failed = 0;
    for (int round = 0; round < 200; round++) {
        memset(old, 2 * round, 8 * 512);
        memset(new, 2 * round + 1, 8 * 512);
        /* An older copy, dirty in the cache - made by hand: the stick is
         * read-only and these are its boot sectors. */
        stick->read_only = false;
        stick->table_write_open = true;
        if (block_write(stick, 2, 8, old) != 0)
            failed++;
        stick->table_write_open = false;
        stick->read_only = true;
        /* What ptable_write does once bootdisk_check_own_table agreed. */
        stick->own_table_end = 34;
        if (block_write_own_table(stick, 2, 8, new) != 0)
            failed++;
        stick->own_table_end = 0;
        if (block_sync(stick) != 0 || block_read_device(stick, 2, 8, got) != 0)
            failed++;
        else if (memcmp(got, new, 8 * 512) != 0)
            wrong++;
        if (block_read(stick, 2, 8, got) != 0 || memcmp(got, new, 8 * 512) != 0)
            wrong++;                                /* the cache: the new one too */
    }
    __atomic_store_n(&race_stop, true, __ATOMIC_RELEASE);
    if (syncer != NULL)
        thread_join(syncer);
    KCHECK_EQ(failed, 0);
    KCHECK_EQ(wrong, 0);

    bootdisk_pretend(NULL);
    kfree(old);
    kfree(new);
    kfree(got);
    drop(stick);
}

/*
 * bootdisk_end is a pure function: a table handed to it may hold entries
 * ptable_read would have marked bad - ones past the disk, ones whose end
 * doesn't fit in 64 bits. They are ignored, never summed into a wrapped
 * end that would shrink (or move) what is kept.
 */
KTEST(bootdisk_end_ignores_entries_outside_the_disk)
{
    struct ptable *t = kzalloc(sizeof *t);
    uint8_t *mbr = kzalloc(512);
    KCHECK(t != NULL && mbr != NULL);
    if (t == NULL || mbr == NULL) {
        kfree(t);
        kfree(mbr);
        return;
    }
    iso_like_mbr(mbr);
    t->kind = PT_MBR;
    t->disk_sectors = 8192;
    memcpy(t->mbr, mbr, 512);
    /* 1: the partition booted from, its end past 2^64; 2: an ESP running
     * off the disk; 3: the ESP for real. */
    t->e[0] = (struct pt_entry){ .number = 1, .start = UINT64_MAX - 10, .sectors = 100,
                                 .mbr_type = 0x07 };
    t->e[1] = (struct pt_entry){ .number = 2, .start = 100, .sectors = UINT64_MAX,
                                 .mbr_type = 0xEF };
    t->e[2] = (struct pt_entry){ .number = 3, .start = 264, .sectors = 300,
                                 .mbr_type = 0xEF };
    t->count = 3;
    struct bootdisk_media m = { .mbr_disk_id = ID, .partition_index = 1 };
    KCHECK_EQ(bootdisk_end(&m, mbr, NULL, NULL, t, 8192), 564);
    t->count = 2;                       /* only the ones outside: nothing */
    KCHECK_EQ(bootdisk_end(&m, mbr, NULL, NULL, t, 8192), 0);
    m.partition_index = 0;              /* the whole disk: all of it */
    KCHECK_EQ(bootdisk_end(&m, mbr, NULL, NULL, t, 8192), 8192);
    kfree(t);
    kfree(mbr);
}
