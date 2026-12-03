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
 */
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define MAX_PARTITIONS   32
#define MAX_LOGICAL      24          /* extended partition chain length limit */

struct found_partition {
    uint64_t start, sectors;
    char     type[24];
};

struct scan {
    struct block_device   *disk;
    struct found_partition parts[MAX_PARTITIONS];
    size_t                 count;
    uint8_t                sector[SECTOR_SIZE];
};

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* Accept a partition only if it lies completely inside the disk. */
static void add(struct scan *s, uint64_t start, uint64_t sectors, const char *type)
{
    if (sectors == 0 || start == 0 || start >= s->disk->sectors ||
        sectors > s->disk->sectors - start) {
        klog_warn("%s: ignoring a partition outside the disk "
                "(start %lu, %lu sectors)", s->disk->name, start, sectors);
        return;
    }
    if (s->count == MAX_PARTITIONS)
        return;
    /* Two partitions sharing sectors would be two filesystems writing the
     * same blocks - each silently destroying the other. Only a damaged
     * (or deliberately crafted) table has that; keep the first one. */
    for (size_t i = 0; i < s->count; i++) {
        const struct found_partition *q = &s->parts[i];
        if (start < q->start + q->sectors && q->start < start + sectors) {
            klog_warn("%s: ignoring a partition that overlaps another "
                    "(start %lu, %lu sectors)", s->disk->name, start, sectors);
            return;
        }
    }
    struct found_partition *p = &s->parts[s->count++];
    p->start = start;
    p->sectors = sectors;
    strlcpy(p->type, type, sizeof p->type);
}

/* ------------------------------------------------------------------ MBR -- */

static const char *mbr_type_name(uint8_t type)
{
    switch (type) {
    case 0x01: return "FAT12";
    case 0x04: case 0x06: case 0x0E: return "FAT16";
    case 0x0B: case 0x0C: return "FAT32";
    case 0x07: return "NTFS/exFAT";
    case 0x83: return "Linux";
    case 0x82: return "Linux swap";
    case 0xEF: return "EFI system";
    default:   return "unknown";
    }
}

static bool is_extended(uint8_t type)
{
    return type == 0x05 || type == 0x0F || type == 0x85;
}

/* Follow the chain of EBRs. Each holds the logical partition (relative to
 * this EBR) and a link to the next EBR (relative to the extended start). */
static void scan_extended(struct scan *s, uint64_t extended_start, uint64_t extended_size)
{
    uint64_t ebr = extended_start;
    for (int n = 0; n < MAX_LOGICAL; n++) {
        if (ebr >= s->disk->sectors || block_read(s->disk, ebr, 1, s->sector) < 0)
            return;
        if (s->sector[510] != 0x55 || s->sector[511] != 0xAA)
            return;
        const uint8_t *e1 = s->sector + 446, *e2 = s->sector + 462;
        uint8_t type = e1[4];
        uint64_t next = get32(e2 + 8);
        if (type != 0)
            add(s, ebr + get32(e1 + 8), get32(e1 + 12), mbr_type_name(type));
        /* The chain must move forward: a link back (or to itself) in a
         * damaged table would otherwise list the same partitions again. */
        if (!is_extended(e2[4]) || next == 0 || next >= extended_size ||
            extended_start + next <= ebr)
            return;
        ebr = extended_start + next;
    }
}

static void scan_mbr(struct scan *s)
{
    uint8_t mbr[SECTOR_SIZE];
    memcpy(mbr, s->sector, sizeof mbr);
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + 446 + i * 16;
        uint8_t type = e[4];
        uint64_t start = get32(e + 8), sectors = get32(e + 12);
        if (type == 0)
            continue;
        if (is_extended(type))
            scan_extended(s, start, sectors);
        else
            add(s, start, sectors, mbr_type_name(type));
    }
}

/* ------------------------------------------------------------------ GPT -- */

static const uint8_t GUID_BASIC_DATA[16] = {   /* EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
static const uint8_t GUID_EFI_SYSTEM[16] = {   /* C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t GUID_LINUX_DATA[16] = {   /* 0FC63DAF-8483-4772-8E79-3D69D8477DE4 */
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };

/* Read and check the GPT header at `lba`, then its entries. Returns true
 * if both were valid (and adds the partitions). */
static bool scan_gpt_at(struct scan *s, uint64_t lba)
{
    uint8_t header[SECTOR_SIZE];
    if (block_read(s->disk, lba, 1, header) < 0 || memcmp(header, "EFI PART", 8) != 0)
        return false;
    uint32_t header_size = get32(header + 12);
    if (header_size < 92 || header_size > SECTOR_SIZE)
        return false;
    uint32_t stored_crc = get32(header + 16);
    memset(header + 16, 0, 4);
    if (crc32(0, header, header_size) != stored_crc)
        return false;

    uint64_t entries_lba = get64(header + 72);
    uint32_t entry_count = get32(header + 80);
    uint32_t entry_size = get32(header + 84);
    uint32_t entries_crc = get32(header + 88);
    if (entry_size < 128 || entry_size > 4096 || entry_size % 8 != 0 ||
        entry_count == 0 || entry_count > 1024)
        return false;
    uint64_t bytes = (uint64_t)entry_count * entry_size;
    uint64_t sectors = (bytes + SECTOR_SIZE - 1) / SECTOR_SIZE;
    if (entries_lba >= s->disk->sectors || sectors > s->disk->sectors - entries_lba)
        return false;

    uint8_t *entries = kmalloc(sectors * SECTOR_SIZE);
    if (entries == NULL)
        return false;
    bool ok = block_read(s->disk, entries_lba, sectors, entries) == 0 &&
              crc32(0, entries, bytes) == entries_crc;
    for (uint32_t i = 0; ok && i < entry_count; i++) {
        const uint8_t *e = entries + (size_t)i * entry_size;
        static const uint8_t zero[16];
        if (memcmp(e, zero, 16) == 0)
            continue;                                   /* unused entry */
        uint64_t first = get64(e + 32), last = get64(e + 40);
        if (last < first)
            continue;
        const char *type = memcmp(e, GUID_BASIC_DATA, 16) == 0 ? "Basic data (FAT/NTFS)"
                         : memcmp(e, GUID_EFI_SYSTEM, 16) == 0 ? "EFI system"
                         : memcmp(e, GUID_LINUX_DATA, 16) == 0 ? "Linux"
                         : "unknown";
        add(s, first, last - first + 1, type);
    }
    kfree(entries);
    return ok;
}

static void scan_gpt(struct scan *s)
{
    if (scan_gpt_at(s, 1))
        return;
    s->count = 0;
    if (scan_gpt_at(s, s->disk->sectors - 1)) {
        klog_warn("%s: the main GPT is damaged; using the backup copy",
                s->disk->name);
        return;
    }
    s->count = 0;
    klog_warn("%s: the GPT partition table is damaged (both copies)", s->disk->name);
}

/* ---------------------------------------------------------- registering -- */

int block_scan_partitions(struct block_device *disk)
{
    if (disk->parent != NULL)
        return -EINVAL;
    int err = block_remove_partitions(disk);
    if (err < 0)
        return err;

    struct scan *s = kzalloc(sizeof *s);
    if (s == NULL)
        return -ENOMEM;
    s->disk = disk;
    err = block_read(disk, 0, 1, s->sector);
    if (err == 0 && s->sector[510] == 0x55 && s->sector[511] == 0xAA) {
        bool protective = false;
        for (int i = 0; i < 4; i++)
            if (s->sector[446 + i * 16 + 4] == 0xEE)
                protective = true;
        if (protective)
            scan_gpt(s);
        else
            scan_mbr(s);
    }

    int registered = 0;
    for (size_t i = 0; err == 0 && i < s->count; i++) {
        struct block_device *p = kzalloc(sizeof *p);
        if (p == NULL) {
            err = -ENOMEM;
            break;
        }
        ksnprintf(p->name, sizeof p->name, "%sp%d", disk->name, (int)i + 1);
        ksnprintf(p->model, sizeof p->model, "partition %d of %s", (int)i + 1, disk->name);
        p->parent = disk;
        p->start = s->parts[i].start;
        p->sectors = s->parts[i].sectors;
        p->partition_number = (int)i + 1;
        p->read_only = disk->read_only;
        strlcpy(p->partition_type, s->parts[i].type, sizeof p->partition_type);
        if (block_register(p) < 0) {
            kfree(p);
            continue;
        }
        registered++;
    }
    kfree(s);
    return err < 0 ? err : registered;
}

int block_create_single_partition(struct block_device *disk)
{
    if (disk->parent != NULL)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    if (block_in_use(disk))
        return -EBUSY;
    const uint64_t start = 2048;
    if (disk->sectors < start + 2048)
        return -ENOSPC;
    uint64_t sectors = disk->sectors - start;
    if (sectors > 0xFFFFFFFFull)
        sectors = 0xFFFFFFFFull;          /* MBR limit: 2 TiB */

    uint8_t mbr[SECTOR_SIZE] = { 0 };
    uint8_t *e = mbr + 446;
    e[0] = 0x00;                          /* not bootable */
    /* CHS fields: 0xFE 0xFF 0xFF means "use the LBA values". */
    e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;
    e[4] = 0x0C;                          /* FAT32 with LBA */
    e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
    uint32_t start32 = (uint32_t)start, size32 = (uint32_t)sectors;
    memcpy(e + 8, &start32, 4);
    memcpy(e + 12, &size32, 4);
    /* A random-ish disk signature, so Windows can tell disks apart. */
    uint32_t signature = (uint32_t)(disk->sectors * 2654435761u) ^ 0x4C4F5321u;
    memcpy(mbr + 440, &signature, 4);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    int err = block_remove_partitions(disk);
    if (err == 0)
        err = block_write(disk, 0, 1, mbr);
    /* Wipe what may remain of an old GPT (header at sector 1 and the backup
     * at the end), or tools would find the old partitions. */
    uint8_t zero[SECTOR_SIZE] = { 0 };
    if (err == 0)
        err = block_write(disk, 1, 1, zero);
    if (err == 0)
        err = block_write(disk, disk->sectors - 1, 1, zero);
    if (err == 0)
        err = block_sync(disk);
    if (err == 0)
        err = block_scan_partitions(disk);
    return err < 0 ? err : 0;
}
