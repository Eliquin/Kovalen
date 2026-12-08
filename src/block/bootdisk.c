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
 * partition after them) is like any other USB disk.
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
    if (m == NULL || sector0 == NULL || m->media_type == 2)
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
        if (e->bad || e->extended)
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
            if (!e->bad && !e->extended && e->start < end && e->start + e->sectors > end) {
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

static const struct bootdisk_media *test_media;

void bootdisk_pretend(const struct bootdisk_media *m)
{
    test_media = m;
}

void bootdisk_mark(struct block_device *disk, const struct ptable *t)
{
    disk->boot_end = 0;
    struct bootdisk_media m;
    if (test_media != NULL) {
        m = *test_media;
    } else {
        const struct boot_info *b = boot_info();
        if (b == NULL || (b->boot_mbr_disk_id == 0 && all_zero(b->boot_gpt_disk_uuid, 16)))
            return;
        m = (struct bootdisk_media){
            .media_type = b->boot_media_type,
            .partition_index = b->boot_partition_index,
            .mbr_disk_id = b->boot_mbr_disk_id,
        };
        memcpy(m.gpt_disk_uuid, b->boot_gpt_disk_uuid, 16);
    }

    uint8_t *buf = kmalloc(1024 + 2048);
    if (buf == NULL)
        return;
    bool have_pvd = disk->sectors > 68;
    if (block_read(disk, 0, 2, buf) < 0) {
        kfree(buf);
        return;
    }
    if (have_pvd && block_read(disk, 64, 4, buf + 1024) < 0)
        have_pvd = false;
    disk->boot_end = bootdisk_end(&m, buf, buf + 512, have_pvd ? buf + 1024 : NULL, t,
                                  disk->sectors);
    kfree(buf);
    if (disk->boot_end != 0)
        klog_info("%s: the stick Kovalen started from: its boot partitions (the first "
                  "%lu MiB) stay read-only", disk->name,
                  (unsigned long)((disk->boot_end + 2047) / 2048));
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
