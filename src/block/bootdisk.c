/*
 * bootdisk.c - the stick Kovalen started from keeps its boot partitions.
 *
 * A stick written from Kovalen's ISO starts with the ISO image: the
 * partitions the firmware and the bootloader read (the EFI system
 * partition, the ISO's own) all lie inside it. Writing there could leave
 * the stick unable to start, or - with Secure Boot - change what starts.
 * So on that one disk the sectors up to the end of the boot partitions
 * are never written, even with usbdisk=rw: their partitions are
 * read-only, and a partition table may only be written if it keeps them
 * and the boot code exactly as they are. The rest of the stick (a
 * partition after them) is like any other USB disk - except that started
 * WITHOUT usbdisk=rw it is the stick's own space, which may be written all
 * the same (own_start here; the decision is block.c's block_own_space,
 * block.h "THE BOOT STICK'S OWN SPACE"); the one table change allowed then
 * is the partition added there (bootdisk_check_own_table).
 *
 * Which disk: the bootloader tells the disk id of the table it read the
 * kernel from (the MBR's 32-bit id, or the GPT's disk GUID). Two sticks
 * written from the same ISO have the same id: both are kept - the safe
 * side.
 */
#include "block/bootdisk.h"
#include "boot/boot_info.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/*
 * Does entry `e` lie inside a disk of `disk_sectors`? ptable_read marks
 * every entry that doesn't `bad`, but bootdisk_end is a pure function a
 * test (or a caller with a table of its own) may hand anything: its sums
 * must not wrap. By subtraction, as ptable.c checks.
 */
static bool inside(const struct pt_entry *e, uint64_t disk_sectors)
{
    return e->start < disk_sectors && e->sectors <= disk_sectors - e->start;
}

static bool is_esp(const struct ptable *t, const struct pt_entry *e)
{
    char name[32];
    ptable_type_name(t, e, name, sizeof name);
    return strcmp(name, "EFI system") == 0;
}

uint64_t bootdisk_end(const struct bootdisk_media *m, const uint8_t *sector0,
                      const uint8_t *gpt_header, const uint8_t *pvd,
                      const struct ptable *t, uint64_t disk_sectors)
{
    /* Only a boot from a DISK names a disk: after a CD/DVD or network
     * boot, a stick written from the same ISO (the same id) is just a
     * stick (K1410 review L2: keepfiles would offer it, and the system
     * disk rule would disagree). */
    if (m == NULL || sector0 == NULL || m->media_type != 0)
        return 0;
    bool same = false;
    if (m->mbr_disk_id != 0 && sector0[510] == 0x55 && sector0[511] == 0xAA &&
        le32(sector0 + 440) == m->mbr_disk_id)
        same = true;
    if (!all_zero(m->gpt_disk_uuid, 16) && gpt_header != NULL &&
        memcmp(gpt_header, "EFI PART", 8) == 0 &&
        memcmp(gpt_header + 56, m->gpt_disk_uuid, 16) == 0)
        same = true;
    if (!same)
        return 0;

    /* The ISO image, on a stick written from one. */
    uint64_t end = 0;
    if (pvd != NULL && pvd[0] == 1 && memcmp(pvd + 1, "CD001", 5) == 0 && pvd[6] == 1)
        end = (uint64_t)le32(pvd + 80) * 4;             /* 2048-byte blocks */
    /* The partition the kernel came from, and the EFI system partitions. */
    for (size_t i = 0; t != NULL && i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        if (e->bad || e->extended || !inside(e, disk_sectors))
            continue;
        if ((m->partition_index != 0 && e->number == m->partition_index) || is_esp(t, e))
            if (e->start + e->sectors > end)
                end = e->start + e->sectors;
    }
    /* Every partition that starts inside is kept whole. */
    for (bool grew = true; grew && t != NULL;) {
        grew = false;
        for (size_t i = 0; i < t->count; i++) {
            const struct pt_entry *e = &t->e[i];
            if (!e->bad && !e->extended && inside(e, disk_sectors) && e->start < end &&
                e->start + e->sectors > end) {
                end = e->start + e->sectors;
                grew = true;
            }
        }
    }
    /* Booted from the whole disk, and nothing above found its end. */
    if (end == 0 && m->partition_index == 0)
        end = disk_sectors;
    return end < disk_sectors ? end : disk_sectors;
}

/*
 * Where the stick's own space starts (block.h, "THE BOOT STICK'S OWN
 * SPACE"), or 0: only on a USB disk read-only by the boot gate alone,
 * found by its GPT disk GUID (not by an MBR id: no GPT, no exception), its
 * table a GPT with a good main copy saying the same GUID; then the first
 * whole MiB after the boot partitions - the disk manager's rule (K176).
 */
static uint64_t own_start(const struct block_device *disk, uint64_t boot_end,
                          const struct bootdisk_media *m, const uint8_t *gpt_header,
                          const struct ptable *t)
{
    if (!disk->boot_gate || disk->bus != BLOCK_BUS_USB || disk->parent != NULL ||
        m->media_type != 0 || boot_end == 0 || t == NULL)
        return 0;
    if (all_zero(m->gpt_disk_uuid, 16) || memcmp(gpt_header, "EFI PART", 8) != 0 ||
        memcmp(gpt_header + 56, m->gpt_disk_uuid, 16) != 0)
        return 0;
    if (t->kind != PT_GPT || (t->state != PT_OK && t->state != PT_BACKUP_BAD) ||
        memcmp(t->disk_guid, m->gpt_disk_uuid, 16) != 0)
        return 0;
    uint64_t from = (boot_end + PT_ALIGN - 1) / PT_ALIGN * PT_ALIGN;
    return from >= boot_end && from < disk->sectors ? from : 0;
}

static const struct bootdisk_media *test_media;

void bootdisk_pretend(const struct bootdisk_media *m)
{
    __atomic_store_n(&test_media, m, __ATOMIC_RELEASE);
}

/* The bootloader's answer, or the one a test pretends: false when there
 * is none. */
static bool media_now(struct bootdisk_media *m)
{
    const struct bootdisk_media *pretend = __atomic_load_n(&test_media, __ATOMIC_ACQUIRE);
    if (pretend != NULL) {
        *m = *pretend;
        return true;
    }
    const struct boot_info *b = boot_info();
    if (b == NULL)
        return false;
    *m = (struct bootdisk_media){
        .media_type = b->boot_media_type,
        .partition_index = b->boot_partition_index,
        .mbr_disk_id = b->boot_mbr_disk_id,
    };
    memcpy(m->gpt_disk_uuid, b->boot_gpt_disk_uuid, 16);
    return true;
}

/*
 * Limine's media types: 0 a disk, 1 optical, 2 TFTP. A "disk" counts only
 * with an id to know it by (the MBR's or the GPT's): without one, nothing
 * here can tell which of the disks it was - unknown, never a guess.
 */
enum bootdisk_origin bootdisk_origin(void)
{
    struct bootdisk_media m;
    if (!media_now(&m))
        return BOOTDISK_FROM_UNKNOWN;
    switch (m.media_type) {
    case 0:
        return m.mbr_disk_id != 0 || !all_zero(m.gpt_disk_uuid, 16) ? BOOTDISK_FROM_DISK
                                                                     : BOOTDISK_FROM_UNKNOWN;
    case 1:
        return BOOTDISK_FROM_OPTICAL;
    case 2:
        return BOOTDISK_FROM_NETWORK;
    default:
        return BOOTDISK_FROM_UNKNOWN;
    }
}

const char *bootdisk_origin_name(enum bootdisk_origin origin)
{
    switch (origin) {
    case BOOTDISK_FROM_DISK:    return "a disk";
    case BOOTDISK_FROM_OPTICAL: return "a CD or DVD";
    case BOOTDISK_FROM_NETWORK: return "the network";
    default:                    return "somewhere the boot loader did not say";
    }
}

/*
 * The answer is worked out first and stored at the end, never cleared
 * before it: a rescan (after the disk manager changed the table) must not
 * leave the real stick looking unmarked for a moment, or a twin unseen
 * (K1410 review M1). Logged when it changes, not at every rescan.
 */
static void mark(struct block_device *disk, const struct ptable *t, bool quiet)
{
    uint64_t end = 0, own = 0;
    struct bootdisk_media m;
    uint8_t *buf = NULL;
    if (media_now(&m) && (m.mbr_disk_id != 0 || !all_zero(m.gpt_disk_uuid, 16)) &&
        (buf = kmalloc(1024 + 2048)) != NULL && block_read(disk, 0, 2, buf) == 0) {
        bool have_pvd = disk->sectors > 68 && block_read(disk, 64, 4, buf + 1024) == 0;
        end = bootdisk_end(&m, buf, buf + 512, have_pvd ? buf + 1024 : NULL, t,
                           disk->sectors);
        if (end != 0)
            own = own_start(disk, end, &m, buf + 512, t);
    }
    kfree(buf);
    bool changed = end != disk->boot_end || own != disk->own_start;
    __atomic_store_n(&disk->own_start, own, __ATOMIC_RELEASE);
    __atomic_store_n(&disk->boot_end, end, __ATOMIC_RELEASE);
    /* Before registration the name may still change (msc.c tries usb0,
     * usb1, ...): nothing is said then, and the twin mark waits for the
     * scan - the live check (block_is_the_boot_disk) sees it already. */
    if (quiet)
        return;
    if (end != 0)
        block_boot_mark_check(disk);    /* a second disk with the id: K1410 */
    if (!changed && disk->boot_said)
        return;
    disk->boot_said = true;
    if (end != 0)
        klog_info("%s: the stick Kovalen started from: its boot partitions (the first "
                  "%lu MiB) stay read-only", disk->name, (unsigned long)((end + 2047) / 2048));
    if (own != 0 && block_own_space_active(disk))
        klog_info("%s: its own space, from %lu MiB to its end, may be written (the rest of "
                  "it, and every other disk, stays read-only)", disk->name,
                  (unsigned long)(own / 2048));
    else if (own != 0)
        klog_warn("%s: another disk looks like the stick Kovalen started from: neither is "
                  "written", disk->name);
}

void bootdisk_mark(struct block_device *disk, const struct ptable *t)
{
    mark(disk, t, false);
}

/*
 * Before a real disk goes on the device list (block_register): marked
 * from the start, so no one ever sees it registered but not yet checked
 * - a twin of the boot stick in that moment would not count (K1410
 * review M1). block_scan_partitions marks it again with the same table.
 */
void bootdisk_premark(struct block_device *disk)
{
    struct bootdisk_media m;
    if (disk->parent != NULL || !media_now(&m) || m.media_type != 0 ||
        (m.mbr_disk_id == 0 && all_zero(m.gpt_disk_uuid, 16)))
        return;
    struct ptable *t = kzalloc(sizeof *t);
    if (t == NULL)
        return;
    if (ptable_read(disk, t) == 0)
        mark(disk, t, true);
    ptable_free(t);
    kfree(t);
}

static bool same_entry(const struct pt_entry *a, const struct pt_entry *b)
{
    return a->number == b->number && a->start == b->start && a->sectors == b->sectors &&
           a->mbr_type == b->mbr_type && memcmp(a->type_guid, b->type_guid, 16) == 0 &&
           memcmp(a->unique_guid, b->unique_guid, 16) == 0;
}

int bootdisk_check_table(struct block_device *disk, const struct ptable *t,
                         char *what, size_t size)
{
    if (disk->boot_end == 0)
        return 0;
    struct ptable *now = kzalloc(sizeof *now);
    if (now == NULL)
        return -ENOMEM;
    int err = ptable_read(disk, now);
    const char *why = NULL;
    if (err < 0)
        why = NULL;
    else if (t->wipe_old || t->kind != now->kind)
        why = "a new partition table would remove them";
    else if (memcmp(t->mbr, now->mbr, 446) != 0)
        why = "the boot code would change";
    else {
        /* Each boot partition stays exactly as it is... */
        for (size_t i = 0; i < now->count && why == NULL; i++) {
            const struct pt_entry *e = &now->e[i];
            if (e->start >= disk->boot_end)
                continue;
            bool kept = false;
            for (size_t j = 0; j < t->count; j++)
                if (same_entry(e, &t->e[j]))
                    kept = true;
            if (!kept)
                why = "a boot partition would change";
        }
        /* ...and nothing new starts among them. */
        for (size_t j = 0; j < t->count && why == NULL; j++)
            if (t->e[j].start < disk->boot_end) {
                bool old = false;
                for (size_t i = 0; i < now->count; i++)
                    if (same_entry(&now->e[i], &t->e[j]))
                        old = true;
                if (!old)
                    why = "a partition would start among the boot partitions";
            }
    }
    ptable_free(now);
    kfree(now);
    if (err < 0)
        return err;
    if (why != NULL) {
        if (what != NULL)
            ksnprintf(what, size, "%s holds the system Kovalen started from, so its boot "
                      "partitions (the first %lu MiB) never change - %s. Nothing was "
                      "written.", disk->name,
                      (unsigned long)((disk->boot_end + 2047) / 2048), why);
        return -EROFS;
    }
    return 0;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

int bootdisk_check_own_table(struct block_device *disk, const struct ptable *t,
                             uint64_t *window_end, char *what, size_t size)
{
    *window_end = 0;
    if (disk->parent != NULL || !block_own_space_active(disk)) {
        if (what != NULL)
            ksnprintf(what, size, "%s is read-only (%s). Nothing was written.", disk->name,
                      disk->read_only_reason[0] ? disk->read_only_reason : "the device");
        return -EROFS;
    }
    struct ptable *now = kzalloc(sizeof *now);
    uint8_t *h = kmalloc(SECTOR_SIZE);
    if (now == NULL || h == NULL) {
        kfree(now);
        kfree(h);
        return -ENOMEM;
    }
    const char *why = NULL;
    int err = ptable_read(disk, now);
    uint64_t array = 0;
    if (err == 0 && block_read(disk, 1, 1, h) < 0)
        why = "its partition table can't be read";
    else if (err < 0)
        why = NULL;
    else if (t->kind != PT_GPT || now->kind != PT_GPT || t->wipe_old)
        why = "only a partition added to its GPT may be written";
    else if (!ptable_editable(now) || t->disk_sectors != disk->sectors ||
             now->disk_sectors != disk->sectors)
        why = "its partition table is not in a state to be changed";
    else if (memcmp(h, "EFI PART", 8) != 0 || get64(h + 24) != 1 || get64(h + 72) != 2 ||
             memcmp(h + 56, now->disk_guid, 16) != 0)
        why = "its GPT's main copy is not where Kovalen writes it";
    else if (memcmp(t->disk_guid, now->disk_guid, 16) != 0 ||
             t->entry_count != now->entry_count || t->entry_size != now->entry_size ||
             t->first_usable != now->first_usable || t->gpt_entries == NULL ||
             now->gpt_entries == NULL)
        why = "the table would change more than one new partition";
    if (err == 0 && why == NULL) {
        array = ((uint64_t)t->entry_count * t->entry_size + SECTOR_SIZE - 1) / SECTOR_SIZE;
        if (2 + array > 34 || 2 + array > disk->boot_end)
            why = "its GPT's main copy is not where Kovalen writes it";
    }
    /* Nothing after the boot partitions yet: this makes THE partition. */
    for (size_t i = 0; err == 0 && why == NULL && i < now->count; i++)
        if (now->e[i].start + now->e[i].sectors > disk->boot_end)
            why = "a partition is there already";
    /* Exactly one entry added, in an empty slot; every other byte kept. */
    uint32_t added = 0, added_number = 0;
    for (uint32_t i = 0; err == 0 && why == NULL && i < t->entry_count; i++) {
        const uint8_t *a = now->gpt_entries + (size_t)i * t->entry_size;
        const uint8_t *b = t->gpt_entries + (size_t)i * t->entry_size;
        if (memcmp(a, b, t->entry_size) == 0)
            continue;
        if (all_zero(a, 16) && !all_zero(b, 16) && added++ == 0)
            added_number = i + 1;
        else
            why = "the table would change more than one new partition";
    }
    if (err == 0 && why == NULL) {
        const struct pt_entry *e = NULL;
        for (size_t i = 0; i < t->count; i++)
            if (t->e[i].number == added_number)
                e = &t->e[i];
        if (added != 1 || e == NULL || e->bad || t->count != now->count + 1)
            why = "the table would change more than one new partition";
        else if (e->start < disk->own_start || e->sectors == 0 ||
                 e->start >= disk->sectors - 1 - array ||
                 e->sectors > disk->sectors - 1 - array - e->start)   /* (no sum to wrap) */
            why = "the new partition would not lie in the stick's own space";
    }
    ptable_free(now);
    kfree(now);
    kfree(h);
    if (err < 0)
        return err;
    if (why != NULL) {
        if (what != NULL)
            ksnprintf(what, size, "%s is read-only (%s); only a partition in the free space "
                      "after its boot partitions may be added - %s. Nothing was written.",
                      disk->name, disk->read_only_reason[0] ? disk->read_only_reason
                                                            : "the device", why);
        return -EROFS;
    }
    *window_end = 2 + array;
    return 0;
}
