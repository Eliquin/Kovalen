/*
 * keepfiles_test.c - "Keep your files on this stick?" (keepfiles.h) on
 * RAM disks: a stick written from the ISO (bootdisk_test.c's), next to an
 * NVMe SSD that looks exactly like it (the same disk GUID), a second
 * blank USB disk, and for a moment a second stick from the same image.
 *
 * keepfiles_offers_and_sets_up_only_the_boot_stick
 *     Only the boot stick is ever chosen (never the NVMe, never the other
 *     disk; two look-alike sticks: nothing); "not now" lasts the boot,
 *     "don't ask again" is one sector at the stick's end and can be taken
 *     back; wrong passwords and sizes are refused; the setup makes the
 *     partition after the boot partitions and the encrypted homes in it;
 *     the boot area and the other disks are byte for byte as before. A
 *     setup cut between the partition and a READY volume is offered again
 *     and finished on the same partition.
 */
#include "test/ktest.h"
#include "session/keepfiles.h"
#include "session/vault.h"
#include "fs/diskman.h"
#include "session/homes.h"
#include "block/block.h"
#include "block/bootdisk.h"
#include "block/ptable.h"
#include "block/crypt.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/crc32.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/errno.h"

#define STICK    (64u * 2048)                   /* 64 MiB                    */
#define IMAGE    8292u                          /* the ISO: 4 MiB and a bit,
                                                 * not a whole MiB, as a real
                                                 * one: the free space starts
                                                 * at the next MiB          */
#define ROOT_PW  "toor"

int bootdisk_test_write_iso_stick(struct block_device *disk, uint64_t image, uint8_t guid[16]);

static struct block_device *stick, *nvme, *other, *twin;
static struct bootdisk_media media;

static struct block_device *new_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev == NULL)
        return NULL;
    dev->ejected = true;                    /* (nobody mounts it by itself) */
    if (block_register(dev) < 0) {
        ramdisk_destroy(dev);
        return NULL;
    }
    return dev;
}

static void drop_disk(struct block_device **dev)
{
    if (*dev == NULL)
        return;
    block_remove_partitions(*dev);
    block_unregister(*dev);
    ramdisk_destroy(*dev);
    *dev = NULL;
}

/* A CRC of sectors [from, to) of a disk. */
static uint32_t sum(struct block_device *d, uint64_t from, uint64_t to)
{
    uint8_t *buffer = kmalloc(64 * SECTOR_SIZE);
    if (buffer == NULL)
        return 0;
    uint32_t crc = 0;
    for (uint64_t at = from; at < to; at += 64) {
        size_t n = to - at < 64 ? (size_t)(to - at) : 64;
        if (block_read(d, at, n, buffer) < 0) {
            crc ^= 0xDEAD;
            break;
        }
        crc = crc32(crc, buffer, n * SECTOR_SIZE);
    }
    kfree(buffer);
    return crc;
}

static void info_as(const struct cred *who, struct disk_keep_info *k)
{
    keepfiles_info(k, who, false);
}

static int lines;
static void hear(const char *line, void *arg)
{
    (void)line;
    (void)arg;
    lines++;
}

static void body(struct ktest_context *ktest_ctx)
{
    struct cred root = CRED_ROOT, user = CRED_USER;
    static struct disk_keep_info k;
    uint8_t guid[16], same[16];
    char device[BLOCK_NAME_MAX], key[CRYPT_RECOVERY_TEXT];

    /* The boot stick, and an NVMe SSD with the very same image (and so
     * the same GUID: bootdisk.c marks it too). */
    KCHECK(stick != NULL && nvme != NULL && other != NULL);
    KCHECK_EQ(bootdisk_test_write_iso_stick(stick, IMAGE, guid), 0);
    KCHECK_EQ(bootdisk_test_write_iso_stick(nvme, IMAGE, same), 0);
    memcpy(media.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&media);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(block_scan_partitions(nvme), 3);
    KCHECK_EQ(stick->boot_end, IMAGE);
    KCHECK_EQ(nvme->boot_end, IMAGE);
    uint32_t boot_area = sum(stick, 15, IMAGE);
    uint32_t nvme_all = sum(nvme, 0, STICK), other_all = sum(other, 0, other->sectors);

    /* Offered: the stick's free space after the boot partitions. */
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);
    KCHECK_STR_EQ(k.disk, "ktkstick");
    KCHECK(k.free_start >= IMAGE);
    KCHECK_EQ(k.free_start % 2048, 0);
    KCHECK(k.free_sectors >= KEEPFILES_TEST_MIN_SECTORS);
    KCHECK(k.free_start + k.free_sectors <= STICK - 34);
    KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_READ_ONLY | DISK_KEEP_DECLINED),
              DISK_KEEP_ASK);
    /* The disk manager's layout (what `disk create` and Disks offer)
     * shows the same free space: none among the boot partitions, though
     * the image ends mid-MiB. */
    struct disk_layout *lay = kzalloc(sizeof *lay);
    KCHECK(lay != NULL);
    if (lay != NULL) {
        KCHECK_EQ(diskman_describe(stick->name, lay), 0);
        KCHECK(lay->info.gap_count >= 1);
        for (uint32_t i = 0; i < lay->info.gap_count; i++)
            KCHECK(lay->gaps[i].start >= IMAGE && lay->gaps[i].start % 2048 == 0);
        if (lay->info.gap_count >= 1)
            KCHECK_EQ(lay->gaps[lay->info.gap_count - 1].start, k.free_start);
        kfree(lay);
    }
    info_as(&user, &k);
    KCHECK_EQ(k.flags & DISK_KEEP_ASK, 0);

    /* A second stick from the same image: which one is it? Nothing. */
    twin = new_disk("ktktwin", STICK);
    KCHECK(twin != NULL);
    KCHECK_EQ(bootdisk_test_write_iso_stick(twin, IMAGE, same), 0);
    KCHECK_EQ(block_scan_partitions(twin), 3);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_NONE);
    KCHECK(strstr(k.why, "Two sticks") != NULL);
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), -ENODEV);
    drop_disk(&twin);

    /* Started from something else (another GUID): nothing either. */
    struct bootdisk_media elsewhere = media;
    elsewhere.gpt_disk_uuid[0] ^= 1;
    bootdisk_pretend(&elsewhere);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(block_scan_partitions(nvme), 3);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_NONE);
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), -ENODEV);
    bootdisk_pretend(&media);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(block_scan_partitions(nvme), 3);

    /* "Not now": not again this boot. Root's only. */
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NOT_NOW, &user), -EPERM);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NOT_NOW, &root), 0);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);
    KCHECK_EQ(k.flags & DISK_KEEP_ASK, 0);
    keepfiles_test_mode(true);                      /* (a restart) */

    /* "Don't ask again": one sector at the stick's end, outside every
     * partition; taken back by "ask again". */
    uint8_t *s = kmalloc(SECTOR_SIZE);
    KCHECK(s != NULL);
    uint64_t at = keepfiles_marker_sector(STICK);
    KCHECK_EQ(at, STICK - 34);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NEVER, &user), -EPERM);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NEVER, &root), 0);
    keepfiles_test_mode(true);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);
    KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_DECLINED), DISK_KEEP_DECLINED);
    KCHECK_EQ(block_read(stick, at, 1, s), 0);
    KCHECK_EQ(memcmp(s, "KOVALEN-KEEPFILES", 17), 0);
    KCHECK_EQ(memcmp(s + 32, guid, 16), 0);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_ASK_AGAIN, &root), 0);
    info_as(&root, &k);
    KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_DECLINED), DISK_KEEP_ASK);
    KCHECK_EQ(block_read(stick, at, 1, s), 0);
    bool zero = true;
    for (size_t i = 0; i < SECTOR_SIZE; i++)
        zero = zero && s[i] == 0;
    KCHECK(zero);
    kfree(s);

    /* Refused: a wrong password, a size that doesn't fit, no partition
     * to use; nothing written. */
    KCHECK_EQ(keepfiles_run(0, false, "wrong", 0, device, key, NULL, NULL), -EACCES);
    KCHECK_EQ(keepfiles_run(STICK, false, ROOT_PW, 0, device, key, NULL, NULL), -ENOSPC);
    KCHECK_EQ(keepfiles_run(2048, false, ROOT_PW, 0, device, key, NULL, NULL), -ENOSPC);
    KCHECK_EQ(keepfiles_run(16 * 2048 + 1, false, ROOT_PW, 0, device, key, NULL, NULL),
              -EINVAL);
    KCHECK_EQ(keepfiles_run(0, true, ROOT_PW, 0, device, key, NULL, NULL), -ENODEV);
    struct disk_keep_request req;
    memset(&req, 0, sizeof req);
    strlcpy(req.password, ROOT_PW, sizeof req.password);
    KCHECK_EQ(keepfiles_start(&req, &user), -EPERM);
    strlcpy(req.password, "wrong", sizeof req.password);
    KCHECK_EQ(keepfiles_start(&req, &root), -EACCES);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);

    /* The setup: a partition after the boot partitions, the encrypted
     * homes in it. */
    lines = 0;
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, hear, NULL), 0);
    secure_zero(key, sizeof key);
    KCHECK_STR_EQ(device, "ktkstickp4");
    KCHECK(lines >= 3);
    KCHECK(vault_is_open());
    struct block_device *p4 = block_get(device);
    KCHECK(p4 != NULL);
    KCHECK(p4->parent == stick && p4->start >= IMAGE);
    block_put(p4);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_DONE);
    KCHECK_EQ(k.flags & DISK_KEEP_ASK, 0);
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(t != NULL);
    KCHECK_EQ(ptable_read(stick, t), 0);
    struct pt_entry *e = ptable_find(t, 4);
    KCHECK(e != NULL);
    char name[64];
    ptable_entry_name(e, name, sizeof name);
    KCHECK_STR_EQ(name, KEEPFILES_PART_NAME);
    KCHECK(e->start + e->sectors <= at);            /* the marker's sector stays out */
    ptable_free(t);
    kfree(t);
    KCHECK_EQ(sum(stick, 15, IMAGE), boot_area);
    KCHECK_EQ(sum(nvme, 0, STICK), nvme_all);
    KCHECK_EQ(sum(other, 0, other->sectors), other_all);
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), -EEXIST);

    /* Locked and forgotten (a restart): still done - the partition's
     * header says so. */
    KCHECK_EQ(vault_test_forget(), 0);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_DONE);

    /* A power cut after the partition, before the volume was READY: the
     * header isn't there. Offered again, finished on that partition. */
    p4 = block_get("ktkstickp4");
    KCHECK(p4 != NULL);
    uint8_t *blank = kzalloc(CRYPT_DATA_OFFSET * SECTOR_SIZE);
    KCHECK(blank != NULL);
    KCHECK_EQ(block_write(p4, 0, CRYPT_DATA_OFFSET, blank), 0);
    kfree(blank);
    block_put(p4);
    KCHECK_EQ(vault_test_forget(), 0);              /* (the restart after it) */
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_EXISTING);
    KCHECK_STR_EQ(k.device, "ktkstickp4");
    KCHECK_EQ(k.flags & (DISK_KEEP_UNFINISHED | DISK_KEEP_ASK),
              DISK_KEEP_UNFINISHED | DISK_KEEP_ASK);
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), -ENODEV);
    KCHECK_EQ(keepfiles_run(0, true, ROOT_PW, 0, device, key, NULL, NULL), 0);
    secure_zero(key, sizeof key);
    KCHECK_STR_EQ(device, "ktkstickp4");
    KCHECK(vault_is_open());
    KCHECK_EQ(sum(stick, 15, IMAGE), boot_area);
    KCHECK_EQ(sum(nvme, 0, STICK), nvme_all);
    KCHECK_EQ(sum(other, 0, other->sectors), other_all);
}

KTEST(keepfiles_offers_and_sets_up_only_the_boot_stick)
{
    accounts_test_mode(true);
    keepfiles_test_mode(true);
    KCHECK(!vault_scan());
    memset(&media, 0, sizeof media);
    stick = new_disk("ktkstick", STICK);
    nvme = new_disk("ktknvme", STICK);
    other = new_disk("ktkother", 32u * 2048);
    if (nvme != NULL)
        nvme->bus = BLOCK_BUS_NVME;
    body(ktest_ctx);
    vault_test_forget();
    drop_disk(&twin);
    drop_disk(&stick);
    drop_disk(&nvme);
    drop_disk(&other);
    bootdisk_pretend(NULL);
    keepfiles_test_mode(false);
    KCHECK(!vault_scan());
    homes_refresh();
}

/*
 * keepfiles_sets_up_the_boot_stick_without_usbdisk_rw
 *     The same, started with the normal entries: every USB disk read-only
 *     by the boot gate (no usbdisk=rw), the NVMe SSD too (no nvme=rw).
 *     The stick's own space after its boot partitions is all that may be
 *     written (block.h, "THE BOOT STICK'S OWN SPACE", K171): offered,
 *     "don't ask again" noted, set up; of the stick's first MiBs only its
 *     main GPT (sectors 1-14) changes, never sector 0; the other USB disk
 *     and the NVMe SSD are byte for byte as before, and refuse writes; an
 *     NVMe SSD carrying a copy of the image (the stick is then not certain)
 *     takes the exception away.
 */
static void gate(struct block_device *d, uint8_t bus)
{
    d->bus = bus;
    d->read_only = true;
    d->boot_gate = bus == BLOCK_BUS_USB;
    strlcpy(d->read_only_reason, bus == BLOCK_BUS_USB
            ? "started without the boot option usbdisk=rw"
            : "started without the boot option nvme=rw", sizeof d->read_only_reason);
}

static void gated_body(struct ktest_context *ktest_ctx)
{
    struct cred root = CRED_ROOT;
    static struct disk_keep_info k;
    uint8_t guid[16], same[16];
    char device[BLOCK_NAME_MAX], key[CRYPT_RECOVERY_TEXT];
    KCHECK(stick != NULL && nvme != NULL && other != NULL);
    KCHECK_EQ(bootdisk_test_write_iso_stick(stick, IMAGE, guid), 0);
    uint8_t *s = kzalloc(SECTOR_SIZE);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    memset(s, 0x77, SECTOR_SIZE);
    for (uint64_t at = 0; at < nvme->sectors; at += 997)
        KCHECK_EQ(block_write(nvme, at, 1, s), 0);
    KCHECK_EQ(block_sync(nvme), 0);
    gate(stick, BLOCK_BUS_USB);
    gate(other, BLOCK_BUS_USB);
    gate(nvme, BLOCK_BUS_NVME);
    memcpy(media.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&media);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(stick->boot_end, IMAGE);
    KCHECK_EQ(stick->own_start, 5u * 2048);
    uint32_t sector0 = sum(stick, 0, 1), boot_area = sum(stick, 15, stick->own_start);
    uint32_t nvme_all = sum(nvme, 0, nvme->sectors), other_all = sum(other, 0, other->sectors);

    /* Offered, not read-only. */
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);
    KCHECK_EQ(k.free_start, 5u * 2048);
    KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_READ_ONLY | DISK_KEEP_DECLINED),
              DISK_KEEP_ASK);

    /* An NVMe SSD with a copy of the image: which disk did Kovalen start
     * from? No exception, nothing written. */
    struct block_device *copy = new_disk("ktkcopy", STICK);
    KCHECK(copy != NULL);
    if (copy != NULL) {
        KCHECK_EQ(bootdisk_test_write_iso_stick(copy, IMAGE, same), 0);
        gate(copy, BLOCK_BUS_NVME);
        KCHECK_EQ(block_scan_partitions(copy), 3);
        info_as(&root, &k);
        KCHECK_EQ(k.state, DISK_KEEP_FREE);
        KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_READ_ONLY), DISK_KEEP_READ_ONLY);
        KCHECK(strstr(k.why, "looks just like it") != NULL);
        KCHECK_EQ(keepfiles_choose(DISK_KEEP_NEVER, &root), -EROFS);
        KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), -EROFS);
        KCHECK_EQ(block_write(stick, stick->own_start, 1, s), -EROFS);
        drop_disk(&copy);
    }
    keepfiles_test_mode(true);

    /* "Don't ask again", and back: the marker sector, in the own space. */
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NEVER, &root), 0);
    keepfiles_test_mode(true);
    info_as(&root, &k);
    KCHECK_EQ(k.flags & (DISK_KEEP_ASK | DISK_KEEP_DECLINED), DISK_KEEP_DECLINED);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_ASK_AGAIN, &root), 0);
    info_as(&root, &k);
    KCHECK_EQ(k.flags & DISK_KEEP_ASK, DISK_KEEP_ASK);

    /* The other disks refuse every write. */
    KCHECK_EQ(block_write(other, 0, 1, s), -EROFS);
    KCHECK_EQ(block_write(other, other->sectors - 34, 1, s), -EROFS);
    KCHECK_EQ(block_write(nvme, nvme->sectors - 34, 1, s), -EROFS);
    KCHECK_EQ(block_write(stick, 0, 1, s), -EROFS);
    KCHECK_EQ(block_write(stick, 64, 1, s), -EROFS);

    /* The setup. */
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), 0);
    secure_zero(key, sizeof key);
    KCHECK_STR_EQ(device, "ktkstickp4");
    KCHECK(vault_is_open());
    struct block_device *p4 = block_get(device);
    KCHECK(p4 != NULL);
    if (p4 != NULL) {
        KCHECK(p4->parent == stick && p4->start == stick->own_start);
        KCHECK(!p4->read_only && block_writable(p4));
        block_put(p4);
    }
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_DONE);
    KCHECK_EQ(sum(stick, 0, 1), sector0);
    KCHECK_EQ(sum(stick, 15, stick->own_start), boot_area);
    KCHECK_EQ(sum(nvme, 0, nvme->sectors), nvme_all);
    KCHECK_EQ(sum(other, 0, other->sectors), other_all);
    KCHECK(stick->read_only && other->read_only && nvme->read_only);

    /* After a restart (the partitions read again): still writable. */
    KCHECK_EQ(vault_test_forget(), 0);
    KCHECK_EQ(block_scan_partitions(stick), 4);
    p4 = block_get("ktkstickp4");
    KCHECK(p4 != NULL && !p4->read_only && block_writable(p4));
    block_put(p4);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_DONE);
    kfree(s);
}

KTEST(keepfiles_sets_up_the_boot_stick_without_usbdisk_rw)
{
    accounts_test_mode(true);
    keepfiles_test_mode(true);
    KCHECK(!vault_scan());
    memset(&media, 0, sizeof media);
    stick = new_disk("ktkstick", STICK);
    nvme = new_disk("ktknvme", 16u * 2048);
    other = new_disk("ktkother", 32u * 2048);
    gated_body(ktest_ctx);
    vault_test_forget();
    drop_disk(&twin);
    drop_disk(&stick);
    drop_disk(&nvme);
    drop_disk(&other);
    bootdisk_pretend(NULL);
    keepfiles_test_mode(false);
    KCHECK(!vault_scan());
    homes_refresh();
}
