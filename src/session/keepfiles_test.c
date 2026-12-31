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
 *
 * keepfiles_unmounts_only_the_sticks_boot_partitions: see at its body.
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
#include "fs/fat.h"
#include "fs/storage.h"
#include "fs/vfs.h"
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

/* Every disk a test makes is one of these, so its KTEST drops them even
 * when a KCHECK returned from the body half-way: a stick image left
 * registered (the same disk GUID) makes every later boot-stick test see
 * "another disk looks like the stick Kovalen started from". */
static struct block_device *stick, *nvme, *other, *twin, *copy;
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
    /* An agent, even with root's cred and password: the person's alone
     * (security review, 23 December 2026), before any other check. */
    struct cred agent = root;
    agent.agent = 1;
    KCHECK_EQ(keepfiles_start(&req, &agent), -EACCES);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_NOT_NOW, &agent), -EACCES);
    KCHECK_EQ(keepfiles_choose(DISK_KEEP_ASK_AGAIN, &agent), -EACCES);
    struct disk_keep_status agents;
    KCHECK_EQ(keepfiles_status(&agents, &agent), -EACCES);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);              /* nothing started */
    strlcpy(req.password, "wrong", sizeof req.password);
    KCHECK_EQ(keepfiles_start(&req, &root), -EACCES);
    info_as(&root, &k);
    KCHECK_EQ(k.state, DISK_KEEP_FREE);
    /* K462, the reserved rule: a reserved word, an undefined use_existing
     * or a size off the partition alignment is refused before anything
     * else (with the wrong password, so a missed check can't start the
     * setup; the line above is the control: -EACCES, not -EINVAL). */
    req.reserved = 1;
    KCHECK_EQ(keepfiles_start(&req, &root), -EINVAL);
    req.reserved = 0;
    req.use_existing = 2;
    KCHECK_EQ(keepfiles_start(&req, &root), -EINVAL);
    req.use_existing = 0;
    req.sectors = 1;
    KCHECK_EQ(keepfiles_start(&req, &root), -EINVAL);
    req.sectors = 0;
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

/*
 * Keep files' setup is the real one (vault_setup): it takes the homes from
 * where they are now. On the test run's FAT32 system disk that is /disk,
 * and a finished setup would write /disk's Kovalen/ENCRYPTED note and wipe
 * its Kovalen/Home and System for every later test (vault_test.c,
 * homes_calls_set_up_a_partition_and_change_the_recovery_key, found by the
 * K1186 test). /home goes into memory first and back at the end.
 * 1: it was on a disk (path in `was`), 0: it wasn't, <0: it can't move.
 */
static int homes_off_the_system_disk(char *was, size_t size)
{
    if (!homes_where(was, size))
        return 0;
    int err = homes_to_memory();
    return err < 0 ? err : 1;
}

static void homes_back_on_the_system_disk(struct ktest_context *ktest_ctx, int moved,
                                          const char *was)
{
    char where[FILE_PATH_MAX];
    homes_test_choose();
    KCHECK(!vault_noted_missing());     /* no note left on the system disk */
    if (moved == 1) {
        KCHECK(homes_where(where, sizeof where));
        KCHECK_STR_EQ(where, was);
    }
}

KTEST(keepfiles_offers_and_sets_up_only_the_boot_stick)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    char homes_were[FILE_PATH_MAX];
    int homes_moved = homes_off_the_system_disk(homes_were, sizeof homes_were);
    KCHECK(homes_moved >= 0);
    if (homes_moved < 0)
        return;
    keepfiles_test_mode(true);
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
    bool vault_left = vault_scan();
    homes_back_on_the_system_disk(ktest_ctx, homes_moved, homes_were);
    KCHECK(!vault_left);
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
    copy = new_disk("ktkcopy", STICK);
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
    KCHECK(!vault_scan());
    char homes_were[FILE_PATH_MAX];
    int homes_moved = homes_off_the_system_disk(homes_were, sizeof homes_were);
    KCHECK(homes_moved >= 0);
    if (homes_moved < 0)
        return;
    keepfiles_test_mode(true);
    memset(&media, 0, sizeof media);
    stick = new_disk("ktkstick", STICK);
    nvme = new_disk("ktknvme", 16u * 2048);
    other = new_disk("ktkother", 32u * 2048);
    gated_body(ktest_ctx);
    vault_test_forget();
    drop_disk(&copy);
    drop_disk(&twin);
    drop_disk(&stick);
    drop_disk(&nvme);
    drop_disk(&other);
    bootdisk_pretend(NULL);
    keepfiles_test_mode(false);
    bool vault_left = vault_scan();
    homes_back_on_the_system_disk(ktest_ctx, homes_moved, homes_were);
    KCHECK(!vault_left);
}

/*
 * keepfiles_unmounts_only_the_sticks_boot_partitions (G8 item 7)
 *     The partition step asks the disk manager to unmount what is in the
 *     way (DISK_REQ_UNMOUNT_FIRST), and only the stick's boot partitions
 *     may be (DISK_REQ_UNMOUNT_BOOT_ONLY). A stick whose EFI partition
 *     holds a FAT32 volume, mounted as the desktop mounts it, next to
 *     another disk with a mounted volume: the setup unmounts the EFI
 *     partition and nothing else - the other disk's volume stays mounted,
 *     its file readable. And the flag itself: a job with it on the other
 *     disk (its volume is not a boot partition) is refused before
 *     anything is unmounted.
 */
#define BIG_STICK (192u * 2048)
#define BIG_IMAGE (72u * 2048 + 100)   /* the EFI partition: ~36 MiB, FAT32's minimum is 33 */

static void boot_only_body(struct ktest_context *ktest_ctx)
{
    struct cred root = CRED_ROOT;
    uint8_t guid[16];
    char device[BLOCK_NAME_MAX], key[CRYPT_RECOVERY_TEXT], reply[160];
    KCHECK(stick != NULL && other != NULL);
    KCHECK_EQ(bootdisk_test_write_iso_stick(stick, BIG_IMAGE, guid), 0);
    /* The EFI partition formatted before the stick is the boot medium
     * (its boot area is never written after that). */
    KCHECK_EQ(block_scan_partitions(stick), 3);
    struct block_device *esp = block_get("ktkbigp2");
    KCHECK(esp != NULL);
    int formatted = fat_format(esp, "KTBOOT");
    block_put(esp);
    KCHECK_EQ(formatted, 0);
    memcpy(media.gpt_disk_uuid, guid, 16);
    bootdisk_pretend(&media);
    KCHECK_EQ(block_scan_partitions(stick), 3);
    KCHECK_EQ(stick->boot_end, BIG_IMAGE);
    esp = block_get("ktkbigp2");
    KCHECK(esp != NULL);
    int mounted = storage_mount(esp, "/tmp/ktkboot", NULL);
    block_put(esp);
    KCHECK_EQ(mounted, 0);

    /* The other disk: a FAT32 volume, mounted, with a file. */
    KCHECK_EQ(fat_format(other, "KTOTHER"), 0);
    KCHECK_EQ(storage_mount(other, "/tmp/ktkother", NULL), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/ktkother/keep.txt", FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "keep", 4), 4);
    vfs_close(f);

    /* The flag on its own: the other disk's volume is no boot partition. */
    struct disk_request *r = kzalloc(sizeof *r);
    KCHECK(r != NULL);
    r->op = DISK_OP_NEW_TABLE;
    r->table = DISK_TABLE_GPT;
    r->flags = DISK_REQ_UNMOUNT_FIRST | DISK_REQ_UNMOUNT_BOOT_ONLY;
    strlcpy(r->disk, other->name, sizeof r->disk);
    strlcpy(r->confirm, other->name, sizeof r->confirm);
    uint64_t id = 0;
    int started = diskman_start(r, &root, &id, reply, sizeof reply);
    kfree(r);
    KCHECK_EQ(started, 0);
    struct disk_job job;
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    KCHECK(job.state != DISK_JOB_DONE);
    KCHECK_EQ(job.result, -EBUSY);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_point(other, where), 0);

    /* The setup: the EFI partition unmounted, the other disk not. */
    KCHECK_EQ(keepfiles_run(0, false, ROOT_PW, 0, device, key, NULL, NULL), 0);
    secure_zero(key, sizeof key);
    KCHECK_STR_EQ(device, "ktkbigp4");
    esp = block_get("ktkbigp2");
    KCHECK(esp != NULL);
    int esp_mounted = storage_mount_point(esp, where);
    block_put(esp);
    KCHECK_EQ(esp_mounted, -ENOENT);
    KCHECK_EQ(storage_mount_point(other, where), 0);
    KCHECK_STR_EQ(where, "/tmp/ktkother");
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole("/tmp/ktkother/keep.txt", 64, &data, &size), 0);
    KCHECK(size == 4 && memcmp(data, "keep", 4) == 0);
    kfree(data);
}

KTEST(keepfiles_unmounts_only_the_sticks_boot_partitions)
{
    accounts_test_mode(true);
    KCHECK(!vault_scan());
    char homes_were[FILE_PATH_MAX];
    int homes_moved = homes_off_the_system_disk(homes_were, sizeof homes_were);
    KCHECK(homes_moved >= 0);
    if (homes_moved < 0)
        return;
    keepfiles_test_mode(true);
    memset(&media, 0, sizeof media);
    stick = new_disk("ktkbig", BIG_STICK);
    other = new_disk("ktkother", 40u * 2048);
    boot_only_body(ktest_ctx);
    vault_test_forget();
    storage_unmount("/tmp/ktkother");
    storage_unmount("/tmp/ktkboot");
    /* The mount points too: /tmp is RAM for every later test, and the
     * runner fails a test that leaves names there (K654). */
    vfs_rmdir("/tmp/ktkother");
    vfs_rmdir("/tmp/ktkboot");
    drop_disk(&stick);
    drop_disk(&other);
    bootdisk_pretend(NULL);
    keepfiles_test_mode(false);
    bool vault_left = vault_scan();
    homes_back_on_the_system_disk(ktest_ctx, homes_moved, homes_were);
    KCHECK(!vault_left);
}

/* START's password answers (security review, 23 December 2026): before,
 * every refusal of account_check_password read as a wrong password, so
 * root kept waiting after wrong ones was told "not root's password" and
 * the window's "wait a little" was never said. */
KTEST(keepfiles_says_wait_and_service_errors_apart_from_a_wrong_password)
{
    KCHECK_EQ(keepfiles_password_answer(0), 0);
    KCHECK_EQ(keepfiles_password_answer(-EACCES), -EACCES);
    KCHECK_EQ(keepfiles_password_answer(-ENOKEY), -EACCES);
    KCHECK_EQ(keepfiles_password_answer(-EAGAIN), -EAGAIN);
    KCHECK_EQ(keepfiles_password_answer(-EHOSTDOWN), -EIO);
    KCHECK_EQ(keepfiles_password_answer(-ETIMEDOUT), -EIO);
    KCHECK_EQ(keepfiles_password_answer(-ENOMEM), -EIO);
    KCHECK_EQ(keepfiles_password_answer(1), -EIO);      /* never a yes */
}
