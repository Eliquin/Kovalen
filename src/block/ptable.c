/*
 * ptable.c - partition tables: read completely, edit, write safely.
 * See ptable.h for the model, and partition.c for the two kinds of table
 * (MBR and GPT) explained.
 *
 * THE GPT ON DISK (what ptable_write produces, as every tool does)
 *
 *   LBA 0          protective MBR: one entry, type 0xEE, covering the disk
 *   LBA 1          main header  ("EFI PART", CRC-32 of itself and of the
 *                  entry array, where everything is)
 *   LBA 2..33      the entry array: 128 entries of 128 bytes
 *   LBA 34..       partitions (we start them at 2048: 1 MiB)
 *   LBA N-33..N-2  the backup entry array
 *   LBA N-1        the backup header (pointing back at the main one)
 *
 * An entry: type GUID (16 bytes; all zero = unused), unique GUID (16),
 * first LBA (8), last LBA (8, inclusive), attributes (8), name (72 bytes:
 * 36 UTF-16 characters). GUIDs are stored with their first three groups
 * little-endian, which is why the constants below look scrambled.
 */
#include "block/ptable.h"
#include "block/bootdisk.h"
#include "block/block.h"
#include "abi/disk.h"
#include "mm/kheap.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/random.h"
#include "lib/unicode.h"

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

#define MBR_ENTRIES      446
#define GPT_HEADER_SIZE  92
#define GPT_MAX_ARRAY    (128u * 1024)  /* entry array bytes we accept      */
#define MAX_LOGICAL      24

/* ------------------------------------------------------------- types -- */

static const uint8_t GUID_ZERO[16];
static const uint8_t GUID_BASIC_DATA[16] = DISK_GUID_BASIC_DATA;

/* Every type we can name, and whether it belongs to another system. A
 * basic data partition is protected or not by what is inside (diskman). */
static const struct gpt_type {
    uint8_t     guid[16];
    const char *name;
    const char *protected;          /* the reason, or NULL               */
} gpt_types[] = {
    { DISK_GUID_BASIC_DATA, "Microsoft basic data", NULL },
    { { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E,
        0xC9, 0x3B }, "EFI system", "EFI system partition (boots the computer)" },
    { { 0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D, 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02,
        0x15, 0xAE }, "Microsoft reserved", "Microsoft reserved (Windows)" },
    { { 0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D, 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79,
        0xD6, 0xAC }, "Windows recovery", "Windows recovery" },
    { { 0xAA, 0xC8, 0x08, 0x58, 0x8F, 0x7E, 0xE0, 0x42, 0x85, 0xD2, 0xE1, 0xE9, 0x04, 0x34,
        0xCF, 0xB3 }, "Windows LDM metadata", "Windows dynamic disk" },
    { { 0xA0, 0x60, 0x9B, 0xAF, 0x31, 0x14, 0x62, 0x4F, 0xBC, 0x68, 0x33, 0x11, 0x71, 0x4A,
        0x69, 0xAD }, "Windows LDM data", "Windows dynamic disk" },
    { { 0x8F, 0xAF, 0x5C, 0xE7, 0x80, 0xF6, 0xEE, 0x4C, 0xAF, 0xA3, 0xB0, 0x01, 0xE5, 0x6E,
        0xFC, 0x2D }, "Windows Storage Spaces", "Windows Storage Spaces" },
    { { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47,
        0x7D, 0xE4 }, "Linux filesystem", "Linux file system" },
    { { 0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43, 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B,
        0x4F, 0x4F }, "Linux swap", "Linux swap" },
    { { 0x79, 0xD3, 0xD6, 0xE6, 0x07, 0xF5, 0xC2, 0x44, 0xA2, 0x3C, 0x23, 0x8F, 0x2A, 0x3D,
        0xF9, 0x28 }, "Linux LVM", "Linux LVM" },
    { { 0x0F, 0x88, 0x9D, 0xA1, 0xFC, 0x05, 0x3B, 0x4D, 0xA0, 0x06, 0x74, 0x3F, 0x0F, 0x84,
        0x91, 0x1E }, "Linux RAID", "Linux RAID" },
    { { 0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D, 0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84,
        0xB7, 0x09 }, "Linux root (x86-64)", "Linux system" },
    { { 0xE1, 0xC7, 0x3A, 0x93, 0xB4, 0x2E, 0x13, 0x4F, 0xB8, 0x44, 0x0E, 0x14, 0xE2, 0xAE,
        0xF9, 0x15 }, "Linux /home", "Linux home folders" },
    { { 0xFF, 0xC2, 0x13, 0xBC, 0xE6, 0x59, 0x62, 0x42, 0xA3, 0x52, 0xB2, 0x75, 0xFD, 0x6F,
        0x71, 0x72 }, "Linux /boot", "Linux boot loader" },
    { { 0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6F, 0x6E, 0x74, 0x4E, 0x65, 0x65, 0x64, 0x45,
        0x46, 0x49 }, "BIOS boot", "BIOS boot partition" },
    { { 0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43,
        0xEC, 0xAC }, "Apple HFS+", "Apple macOS" },
    { { 0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43,
        0xEC, 0xAC }, "Apple APFS", "Apple macOS" },
};
#define GPT_TYPE_COUNT (sizeof gpt_types / sizeof gpt_types[0])

static const struct gpt_type *gpt_type_of(const uint8_t guid[16])
{
    for (size_t i = 0; i < GPT_TYPE_COUNT; i++)
        if (memcmp(gpt_types[i].guid, guid, 16) == 0)
            return &gpt_types[i];
    return NULL;
}

static bool is_extended(uint8_t type)
{
    return type == 0x05 || type == 0x0F || type == 0x85;
}

static const char *mbr_type_text(uint8_t type)
{
    switch (type) {
    case 0x01: return "FAT12";
    case 0x04: case 0x06: case 0x0E: return "FAT16";
    case 0x0B: return "FAT32";
    case 0x0C: return "FAT32 (LBA)";
    case 0x07: return "NTFS / exFAT";
    case 0x05: case 0x0F: case 0x85: return "Extended";
    case 0x11: case 0x14: case 0x16: case 0x1B: case 0x1C: case 0x1E: return "Hidden FAT";
    case 0x17: return "Hidden NTFS";
    case 0x12: return "OEM diagnostics";
    case 0x27: return "Windows recovery";
    case 0x42: return "Windows dynamic";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    case 0x8E: return "Linux LVM";
    case 0xA5: return "FreeBSD";
    case 0xA6: return "OpenBSD";
    case 0xA9: return "NetBSD";
    case 0xAF: return "Apple HFS+";
    case 0xDE: return "Dell utility";
    case 0xEE: return "GPT protective";
    case 0xEF: return "EFI system";
    case 0xFD: return "Linux RAID";
    default:   return NULL;
    }
}

void ptable_type_name(const struct ptable *t, const struct pt_entry *e, char *out, size_t size)
{
    if (t->kind == PT_GPT) {
        const struct gpt_type *type = gpt_type_of(e->type_guid);
        strlcpy(out, type != NULL ? type->name : "Unknown type", size);
        return;
    }
    const char *text = mbr_type_text(e->mbr_type);
    if (text != NULL)
        strlcpy(out, text, size);
    else
        ksnprintf(out, size, "Type 0x%02X", e->mbr_type);
}

/* The name comes from the disk: control characters in it (an escape
 * sequence for the terminal the shell prints it on, a line break that
 * fakes another line of a listing) become U+FFFD, like a broken
 * surrogate pair does in utf16_to_utf8. A name too long for `out` is
 * left out whole rather than cut inside a character. */
void ptable_entry_name(const struct pt_entry *e, char *out, size_t size)
{
    if (size == 0)
        return;
    uint16_t name[PT_NAME_UNITS];
    size_t units = 0;
    while (units < PT_NAME_UNITS && e->name16[units] != 0) {
        uint16_t u = e->name16[units];
        name[units++] = u < 0x20 || (u >= 0x7F && u < 0xA0) ? 0xFFFD : u;
    }
    if (units == 0 || !utf16_to_utf8(name, units, out, size))
        out[0] = '\0';
}

bool ptable_type_is_windows_data(const struct ptable *t, const struct pt_entry *e)
{
    if (t->kind == PT_GPT)
        return memcmp(e->type_guid, GUID_BASIC_DATA, 16) == 0;
    return e->mbr_type == 0x07;
}

const char *ptable_protected_type(const struct ptable *t, const struct pt_entry *e)
{
    if (t->kind == PT_GPT) {
        if (e->attributes & 1)                  /* "platform required" */
            return "required by the computer's firmware";
        const struct gpt_type *type = gpt_type_of(e->type_guid);
        if (type == NULL)
            return "unknown type: may belong to another system";
        return type->protected;
    }
    switch (e->mbr_type) {
    case 0x01: case 0x04: case 0x06: case 0x0B: case 0x0C: case 0x0E:
    case 0x07:                                  /* by what is inside */
        return NULL;
    case 0x27: case 0x12: case 0xDE:
    case 0x11: case 0x14: case 0x16: case 0x17: case 0x1B: case 0x1C: case 0x1E:
        return "a recovery or hidden system partition";
    case 0x42: return "Windows dynamic disk";
    case 0xEF: return "EFI system partition (boots the computer)";
    case 0x82: case 0x83: case 0x8E: case 0xFD: return "Linux";
    case 0xA5: case 0xA6: case 0xA9: return "BSD";
    case 0xAF: return "Apple macOS";
    default:   return "unknown type: may belong to another system";
    }
}

/* ----------------------------------------------------------- helpers -- */

struct pt_entry *ptable_find(struct ptable *t, uint32_t number)
{
    for (size_t i = 0; i < t->count; i++)
        if (t->e[i].number == number)
            return &t->e[i];
    return NULL;
}

void ptable_usable(const struct ptable *t, uint64_t *first, uint64_t *end)
{
    if (t->kind == PT_GPT) {
        *first = t->first_usable;
        *end = t->last_usable + 1;
    } else {
        *first = 1;
        *end = t->disk_sectors < PT_MBR_LIMIT ? t->disk_sectors : PT_MBR_LIMIT;
    }
}

/*
 * A GPT whose state names only its first problem (set_state) may have
 * more: is everything else right - no entry marked bad, every entry in
 * the usable area, no hybrid MBR next to the protective entry? A table
 * read PT_OK always is; this matters for one whose state says only
 * "backup moved" or "one copy damaged".
 */
static bool gpt_otherwise_clean(const struct ptable *t)
{
    for (size_t i = 0; i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        if (e->bad || e->start < t->first_usable || e->start + e->sectors - 1 > t->last_usable)
            return false;
    }
    for (int slot = 0; slot < 4; slot++) {
        uint8_t type = t->mbr[MBR_ENTRIES + slot * 16 + 4];
        if (type != 0 && type != 0xEE)
            return false;
    }
    return true;
}

bool ptable_editable(const struct ptable *t)
{
    if (t->kind != PT_MBR && t->kind != PT_GPT)
        return false;
    if (t->state == PT_OK)
        return true;
    return t->kind == PT_GPT && t->state == PT_BACKUP_BAD && t->backup_moved &&
           !t->backup_past_end && gpt_otherwise_clean(t);
}

bool ptable_region_free(const struct ptable *t, uint64_t start, uint64_t sectors,
                        uint32_t ignore)
{
    uint64_t first, end;
    ptable_usable(t, &first, &end);
    if (sectors == 0 || start < first || start >= end || sectors > end - start)
        return false;
    for (size_t i = 0; i < t->count; i++) {
        const struct pt_entry *e = &t->e[i];
        if (e->number == ignore && !e->logical)
            continue;
        /* An entry check_entries found bad is ignored here as everywhere
         * else (ptable_gaps skips it too, so the two agree). Its numbers
         * may even wrap around (a GPT entry ending at 2^64), which would
         * make the overlap test below meaningless. A table with a bad
         * entry is not editable (ptable_editable), so this never lets a
         * new partition be written over one. */
        if (e->bad)
            continue;
        if (start < e->start + e->sectors && e->start < start + sectors)
            return false;
    }
    return true;
}

void ptable_entry_counts(const struct ptable *t, uint32_t *max, uint32_t *used)
{
    *max = 0;
    *used = 0;
    if (t->kind == PT_MBR) {
        *max = 4;
        for (size_t i = 0; i < t->count; i++)
            if (!t->e[i].logical)
                (*used)++;
    } else if (t->kind == PT_GPT) {
        *max = t->entry_count;
        *used = (uint32_t)t->count;
    }
}

bool ptable_has_free_entry(const struct ptable *t)
{
    uint32_t max, used;
    ptable_entry_counts(t, &max, &used);
    return used < max && t->count < PT_MAX;
}

static uint64_t align_up(uint64_t v)   { return (v + PT_ALIGN - 1) / PT_ALIGN * PT_ALIGN; }
static uint64_t align_down(uint64_t v) { return v / PT_ALIGN * PT_ALIGN; }

size_t ptable_gaps(const struct ptable *t, struct pt_gap *out, size_t max)
{
    uint64_t first, end;
    ptable_usable(t, &first, &end);
    if (t->kind != PT_MBR && t->kind != PT_GPT)
        return 0;
    /* Walk the occupied ranges in order of start (a selection sort over
     * a small list: at most PT_MAX entries). */
    size_t n = 0;
    uint64_t cursor = first;
    for (;;) {
        const struct pt_entry *next = NULL;
        for (size_t i = 0; i < t->count; i++) {
            const struct pt_entry *e = &t->e[i];
            if (e->bad || e->start + e->sectors <= cursor)
                continue;
            if (next == NULL || e->start < next->start)
                next = e;
        }
        uint64_t gap_end = next != NULL && next->start < end ? next->start : end;
        if (gap_end > cursor) {
            uint64_t a = align_up(cursor), b = align_down(gap_end);
            if (b > a && b - a >= PT_ALIGN && n < max) {
                out[n].start = a;
                out[n].sectors = b - a;
                n++;
            }
        }
        if (next == NULL || next->start >= end)
            break;
        uint64_t after = next->start + next->sectors;
        if (after > cursor)
            cursor = after;
    }
    return n;
}

/* ---------------------------------------------------------- reading -- */

static void set_state(struct ptable *t, enum pt_state state, const char *note)
{
    /* Keep the first (most important) problem. */
    if (t->state == PT_OK || state == PT_DAMAGED || state == PT_IO_ERROR) {
        t->state = state;
        strlcpy(t->note, note, sizeof t->note);
    }
}

/* Sector 0 holds a file system's boot sector (a disk without a table). */
static bool looks_like_boot_sector(const uint8_t *s)
{
    if (s[0] != 0xEB && s[0] != 0xE9)
        return false;
    if (memcmp(s + 3, "NTFS    ", 8) == 0 || memcmp(s + 3, "EXFAT   ", 8) == 0 ||
        memcmp(s + 3, "-FVE-FS-", 8) == 0)
        return true;
    uint16_t bytes = (uint16_t)(s[11] | s[12] << 8);
    uint8_t spc = s[13];
    uint16_t reserved = (uint16_t)(s[14] | s[15] << 8);
    bool bpb = bytes == 512 && spc != 0 && (spc & (spc - 1)) == 0 && reserved != 0 &&
               s[16] >= 1 && s[16] <= 4;
    return bpb && (memcmp(s + 82, "FAT32   ", 8) == 0 || memcmp(s + 54, "FAT1", 4) == 0);
}

static void add_entry(struct ptable *t, const struct pt_entry *e)
{
    if (t->count == PT_MAX) {
        set_state(t, PT_UNSUPPORTED, "more partitions than Kovalen can handle (128)");
        return;
    }
    t->e[t->count++] = *e;
}

/* Mark entries that leave the disk or overlap an earlier one: the table
 * is damaged, and such an entry is ignored (partition.c registers no
 * device for it - two file systems on the same sectors would destroy
 * each other). Logical partitions must lie inside their container. */
static void check_entries(struct ptable *t)
{
    const struct pt_entry *container = NULL;
    for (size_t i = 0; i < t->count && container == NULL; i++)
        if (t->e[i].extended)
            container = &t->e[i];       /* the first: parse_mbr's */
    for (size_t i = 0; i < t->count; i++) {
        struct pt_entry *e = &t->e[i];
        if (e->sectors == 0 || e->start == 0 || e->start >= t->disk_sectors ||
            e->sectors > t->disk_sectors - e->start) {
            e->bad = true;
            set_state(t, PT_BAD_ENTRIES, "a partition reaches outside the disk");
            continue;
        }
        if (e->logical && container != NULL &&
            (e->start < container->start ||
             e->start + e->sectors > container->start + container->sectors)) {
            e->bad = true;
            set_state(t, PT_BAD_ENTRIES, "a logical partition is outside its container");
            continue;
        }
        for (size_t j = 0; j < i; j++) {
            const struct pt_entry *q = &t->e[j];
            if (q->bad)
                continue;
            /* A logical partition lies inside its container by design. */
            if ((e->logical && q->extended) || (q->logical && e->extended))
                continue;
            if (e->start < q->start + q->sectors && q->start < e->start + e->sectors) {
                e->bad = true;
                set_state(t, PT_BAD_ENTRIES, "two partitions overlap");
                break;
            }
        }
    }
    if (t->kind == PT_GPT) {
        for (size_t i = 0; i < t->count; i++) {
            const struct pt_entry *e = &t->e[i];
            if (!e->bad && (e->start < t->first_usable ||
                            e->start + e->sectors - 1 > t->last_usable))
                set_state(t, PT_BAD_ENTRIES, "a partition lies outside the GPT's usable area");
        }
    }
}

/*
 * Follow the extended partition's chain of EBRs (see partition.c). Each
 * EBR describes one logical partition (its first entry, relative to the
 * EBR) and links to the next EBR (its second entry, relative to the
 * container). Every link is distrusted:
 *  - the container must lie on the disk, away from sector 0 (an "EBR" at
 *    0 would be the MBR itself read again);
 *  - a logical partition starts after its own EBR (relative start 0 would
 *    put the EBR inside the partition: writing to it would break the
 *    chain), and the next EBR lies after the partition before it, inside
 *    the container - so the chain only moves forward and nothing in it
 *    overlaps, and a loop is impossible;
 *  - at most MAX_LOGICAL links are followed: a longer chain is reported.
 * A broken chain makes the table PT_BAD_ENTRIES (not editable); the
 * logical partitions before the break are kept.
 */
static void read_logicals(struct block_device *disk, struct ptable *t, uint64_t ext_start,
                          uint64_t ext_size, uint8_t *sector)
{
    if (ext_start == 0 || ext_size == 0 || ext_start >= t->disk_sectors ||
        ext_size > t->disk_sectors - ext_start)
        return;                         /* check_entries marks the container bad */
    uint64_t ebr = ext_start;
    for (int n = 0;; n++) {
        if (block_read(disk, ebr, 1, sector) < 0) {
            set_state(t, PT_BAD_ENTRIES, "a logical partition's boot record can't be read");
            return;
        }
        if (sector[510] != 0x55 || sector[511] != 0xAA) {
            /* An empty container may hold no EBR at all; a link that
             * leads nowhere is a broken chain. */
            if (n > 0)
                set_state(t, PT_BAD_ENTRIES, "the chain of logical partitions is broken");
            return;
        }
        const uint8_t *e1 = sector + MBR_ENTRIES, *e2 = sector + MBR_ENTRIES + 16;
        uint64_t after = ebr + 1;       /* where the next EBR may be      */
        if (e1[4] != 0) {
            uint32_t rel = get32(e1 + 8);
            if (rel == 0) {
                set_state(t, PT_BAD_ENTRIES, "a logical partition covers its own boot record");
                return;
            }
            struct pt_entry *e = &t->logicals[t->logical_count++];
            memset(e, 0, sizeof *e);
            e->number = 5 + (uint32_t)(t->logical_count - 1);
            e->start = ebr + rel;
            e->sectors = get32(e1 + 12);
            e->mbr_type = e1[4];
            e->logical = true;
            e->active = e1[0] == 0x80;
            after = e->start + e->sectors;
        }
        uint64_t next = get32(e2 + 8);
        if (!is_extended(e2[4]) || next == 0)
            return;                     /* the end of the chain           */
        if (next >= ext_size || ext_start + next < after) {
            set_state(t, PT_BAD_ENTRIES, "the chain of logical partitions is broken");
            return;
        }
        if (n + 1 == MAX_LOGICAL) {    /* EBRs read; logicals <= that   */
            set_state(t, PT_UNSUPPORTED,
                      "the chain of logical partitions is longer than Kovalen follows (24)");
            return;
        }
        ebr = ext_start + next;
    }
}

/* The primary entries of t->mbr (and the logicals kept aside) into e[]. An
 * MBR has at most one extended partition: the logicals belong to the
 * first (ptable_read follows only its chain, and reports a second). */
static void parse_mbr(struct ptable *t)
{
    t->count = 0;
    bool container = false;
    for (int slot = 0; slot < 4; slot++) {
        const uint8_t *p = t->mbr + MBR_ENTRIES + slot * 16;
        if (p[4] == 0)
            continue;
        struct pt_entry e;
        memset(&e, 0, sizeof e);
        e.number = (uint32_t)slot + 1;
        e.start = get32(p + 8);
        e.sectors = get32(p + 12);
        e.mbr_type = p[4];
        e.active = p[0] == 0x80;
        e.extended = is_extended(p[4]);
        add_entry(t, &e);
        if (e.extended && !container)
            for (size_t i = 0; i < t->logical_count; i++)
                add_entry(t, &t->logicals[i]);
        container = container || e.extended;
    }
}

/* The entries of t->gpt_entries into e[]. */
static void parse_gpt(struct ptable *t)
{
    t->count = 0;
    for (uint32_t i = 0; i < t->entry_count; i++) {
        const uint8_t *p = t->gpt_entries + (size_t)i * t->entry_size;
        if (memcmp(p, GUID_ZERO, 16) == 0)
            continue;
        struct pt_entry e;
        memset(&e, 0, sizeof e);
        e.number = i + 1;
        uint64_t first = get64(p + 32), last = get64(p + 40);
        e.start = first;
        e.sectors = last >= first ? last - first + 1 : 0;
        memcpy(e.type_guid, p, 16);
        memcpy(e.unique_guid, p + 16, 16);
        e.attributes = get64(p + 48);
        memcpy(e.name16, p + 56, sizeof e.name16);
        add_entry(t, &e);
    }
}

static void reparse(struct ptable *t)
{
    enum pt_state state = t->state;
    if (t->kind == PT_MBR)
        parse_mbr(t);
    else if (t->kind == PT_GPT)
        parse_gpt(t);
    t->state = state;
    for (size_t i = 0; i < t->count; i++)
        t->e[i].bad = false;
    check_entries(t);
}

struct gpt_header {
    uint64_t my_lba, alternate_lba, first_usable, last_usable, entries_lba;
    uint32_t entry_count, entry_size, entries_crc;
    uint8_t  disk_guid[16];
};

/* Sectors of a header's entry array (its size is checked before: at most
 * GPT_MAX_ARRAY bytes). */
static uint64_t gpt_array_sectors(const struct gpt_header *h)
{
    uint64_t bytes = (uint64_t)h->entry_count * h->entry_size;
    return (bytes + SECTOR_SIZE - 1) / SECTOR_SIZE;
}

/*
 * Is the layout a header describes the one the UEFI specification sets
 * (5.3.2, "GPT Header")? Both copies and their arrays lie outside the
 * usable space and never on each other:
 *
 *   1 main header | main array | first_usable .. last_usable | backup array | backup header
 *
 * The main header is at LBA 1 and names the backup at alternate_lba (not
 * itself, inside the disk, after the usable space); its array starts at 2
 * or later and ends before first_usable. The backup header names LBA 1
 * back; its array lies after last_usable and ends before the header. Both
 * leave room before first_usable for the main header and an array (a
 * backup must describe a table its main copy could be rebuilt from).
 * The backup need not be at the disk's very end: an image written to a
 * bigger disk keeps it where the image ended (read_gpt, backup_moved).
 * Nor need it be on the disk at all: an image written to a SMALLER disk
 * names a backup past the end, and its usable space may run past the end
 * too. Such a main copy is still read (read_gpt, backup_past_end: read
 * only; partitions past the end are marked bad by check_entries), as
 * Linux only warns about a misplaced alternate header - losing a good
 * table is worse than a read-only view of it. Its usable space must still
 * start on the disk.
 * Every comparison is written so that nothing can overflow.
 */
static bool gpt_layout_ok(const struct gpt_header *h, bool primary, uint64_t disk_sectors)
{
    uint64_t array = gpt_array_sectors(h);
    if (h->first_usable > h->last_usable || h->first_usable >= disk_sectors ||
        h->first_usable < 2 + array)
        return false;
    if (primary) {
        bool truncated = h->alternate_lba >= disk_sectors;
        if (!truncated && h->last_usable >= disk_sectors)
            return false;
        return h->my_lba == 1 && h->alternate_lba != 1 && h->alternate_lba > h->last_usable &&
               h->entries_lba >= 2 && h->entries_lba <= h->first_usable - array;
    }
    /* The backup: my_lba > last_usable >= first_usable > array, so
     * my_lba - array cannot wrap. */
    return h->last_usable < disk_sectors && h->alternate_lba == 1 &&
           h->my_lba > h->last_usable && h->entries_lba > h->last_usable &&
           h->entries_lba <= h->my_lba - array;
}

/* Read and check the header at `lba` (the main copy at 1 if `primary`,
 * else a backup) and its entry array. On success the array is returned in
 * *entries (kmalloc'ed). */
static bool read_gpt_copy(struct block_device *disk, uint64_t lba, bool primary,
                          struct gpt_header *h, uint8_t **entries)
{
    *entries = NULL;
    uint8_t *s = kmalloc(SECTOR_SIZE);
    if (s == NULL)
        return false;
    bool ok = lba < disk->sectors && block_read(disk, lba, 1, s) == 0 &&
              memcmp(s, "EFI PART", 8) == 0;
    uint32_t size = ok ? get32(s + 12) : 0;
    if (ok && (size < GPT_HEADER_SIZE || size > SECTOR_SIZE))
        ok = false;
    if (ok) {
        uint32_t stored = get32(s + 16);
        put32(s + 16, 0);
        ok = crc32(0, s, size) == stored;
    }
    if (ok) {
        h->my_lba = get64(s + 24);
        h->alternate_lba = get64(s + 32);
        h->first_usable = get64(s + 40);
        h->last_usable = get64(s + 48);
        memcpy(h->disk_guid, s + 56, 16);
        h->entries_lba = get64(s + 72);
        h->entry_count = get32(s + 80);
        h->entry_size = get32(s + 84);
        h->entries_crc = get32(s + 88);
        /* The array's size first: gpt_layout_ok counts its sectors. */
        ok = h->my_lba == lba && h->entry_size >= 128 && h->entry_size <= 4096 &&
             h->entry_size % 8 == 0 && h->entry_count > 0 &&
             (uint64_t)h->entry_count * h->entry_size <= GPT_MAX_ARRAY &&
             gpt_layout_ok(h, primary, disk->sectors);
    }
    kfree(s);
    if (!ok)
        return false;
    uint64_t bytes = (uint64_t)h->entry_count * h->entry_size;
    uint64_t sectors = gpt_array_sectors(h);
    if (h->entries_lba >= disk->sectors || sectors > disk->sectors - h->entries_lba)
        return false;
    uint8_t *array = kmalloc(sectors * SECTOR_SIZE);
    if (array == NULL)
        return false;
    if (block_read(disk, h->entries_lba, (size_t)sectors, array) < 0 ||
        crc32(0, array, (size_t)bytes) != h->entries_crc) {
        kfree(array);
        return false;
    }
    *entries = array;
    return true;
}

/* Do two good copies describe the same table? The backup was read where
 * the main header points (so its my_lba is the main's alternate_lba) and
 * points back at 1 (gpt_layout_ok). Everything else must agree too: the
 * disk GUID, the usable space, the array's shape and its contents (the
 * CRCs first, then the bytes: two arrays with equal CRCs can differ). */
static bool gpt_copies_agree(const struct gpt_header *m, const uint8_t *main_e,
                             const struct gpt_header *b, const uint8_t *backup_e)
{
    return b->my_lba == m->alternate_lba && b->alternate_lba == m->my_lba &&
           b->entry_count == m->entry_count && b->entry_size == m->entry_size &&
           b->first_usable == m->first_usable && b->last_usable == m->last_usable &&
           memcmp(b->disk_guid, m->disk_guid, 16) == 0 && b->entries_crc == m->entries_crc &&
           memcmp(main_e, backup_e, (size_t)m->entry_count * m->entry_size) == 0;
}

static void read_gpt(struct block_device *disk, struct ptable *t)
{
    struct gpt_header main_h, backup_h;
    uint8_t *main_e = NULL, *backup_e = NULL;
    bool main_ok = read_gpt_copy(disk, 1, true, &main_h, &main_e);
    /* The backup where the main copy says; with no good main copy, where
     * it belongs (the disk's last sector). */
    uint64_t backup_lba = main_ok ? main_h.alternate_lba : disk->sectors - 1;
    bool past_end = main_ok && backup_lba >= disk->sectors;
    bool backup_ok = !past_end && read_gpt_copy(disk, backup_lba, false, &backup_h, &backup_e);

    const struct gpt_header *use = main_ok ? &main_h : backup_ok ? &backup_h : NULL;
    if (use == NULL) {
        set_state(t, PT_DAMAGED, "the GPT is damaged (both copies)");
        kfree(main_e);
        kfree(backup_e);
        return;
    }
    bool agree = main_ok && backup_ok && gpt_copies_agree(&main_h, main_e, &backup_h, backup_e);
    t->first_usable = use->first_usable;
    t->last_usable = use->last_usable;
    t->entry_count = use->entry_count;
    t->entry_size = use->entry_size;
    memcpy(t->disk_guid, use->disk_guid, 16);
    t->gpt_entries = main_ok ? main_e : backup_e;
    if (main_ok)
        kfree(backup_e);
    else
        kfree(main_e);

    if (!main_ok) {
        set_state(t, PT_PRIMARY_BAD, "the main copy of the GPT is damaged; the backup is used");
    } else if (past_end) {
        /* An image written to a smaller disk (gpt_layout_ok): readable,
         * never written (ptable_editable, ptable_writable). The usable
         * space is cut at the disk's end, so free space is never shown
         * past it; partitions past it are bad (check_entries). */
        set_state(t, PT_BACKUP_BAD, "the GPT's backup lies past the end of the disk (a "
                                    "truncated image?)");
        t->backup_past_end = true;
        if (t->last_usable >= disk->sectors)
            t->last_usable = disk->sectors - 1;
    } else if (!backup_ok) {
        set_state(t, PT_BACKUP_BAD, "the backup copy of the GPT is missing or damaged");
    } else if (!agree) {
        set_state(t, PT_BACKUP_BAD, "the two copies of the GPT differ");
    } else if (backup_lba != disk->sectors - 1) {
        set_state(t, PT_BACKUP_BAD, "the GPT's backup is not at the end of the disk (an "
                                    "image on a bigger disk?); a change moves it there");
        /* Both copies are good and alike, only the backup sits before
         * the end - as on a stick written from Kovalen's ISO, whose
         * backup is at the end of the image. Like `sgdisk -e`, the table
         * may then be changed: the space up to the disk's end becomes
         * usable, and ptable_write puts the backup at the end (the old
         * one is left where it is, no longer pointed at). gpt_layout_ok
         * put the backup inside the disk and after the usable space. */
        uint64_t last = disk->sectors - 2 - gpt_array_sectors(&main_h);
        t->backup_moved = true;
        if (last > t->last_usable)
            t->last_usable = last;
    }
    /* A hybrid MBR (more entries next to the 0xEE one) describes some
     * partitions twice; rewriting it would break the other system's
     * view, so it isn't edited. */
    for (int slot = 0; slot < 4; slot++) {
        uint8_t type = t->mbr[MBR_ENTRIES + slot * 16 + 4];
        if (type != 0 && type != 0xEE)
            set_state(t, PT_UNSUPPORTED, "a hybrid MBR is in use; Kovalen doesn't edit it");
    }
    parse_gpt(t);
}

int ptable_read(struct block_device *disk, struct ptable *t)
{
    memset(t, 0, sizeof *t);
    t->disk_sectors = disk->sectors;
    if (block_read(disk, 0, 1, t->mbr) < 0) {
        t->kind = PT_UNKNOWN;
        set_state(t, PT_IO_ERROR, "the disk's first sector could not be read");
        return 0;
    }
    if (t->mbr[510] != 0x55 || t->mbr[511] != 0xAA) {
        bool blank = true;
        for (size_t i = 0; i < SECTOR_SIZE && blank; i++)
            blank = t->mbr[i] == 0;
        t->kind = blank ? PT_NONE : PT_UNKNOWN;
        if (!blank)
            strlcpy(t->note, "no partition table: the disk holds data Kovalen doesn't "
                    "recognise", sizeof t->note);
        return 0;
    }
    if (looks_like_boot_sector(t->mbr)) {
        t->kind = PT_WHOLE;
        return 0;
    }
    bool protective = false, valid = true;
    for (int slot = 0; slot < 4; slot++) {
        const uint8_t *p = t->mbr + MBR_ENTRIES + slot * 16;
        if (p[4] == 0xEE)
            protective = true;
        if (p[4] != 0 && p[0] != 0x00 && p[0] != 0x80)
            valid = false;              /* not a partition entry at all */
    }
    if (protective) {
        t->kind = PT_GPT;
        read_gpt(disk, t);
    } else if (!valid) {
        t->kind = PT_UNKNOWN;
        strlcpy(t->note, "sector 0 is not a valid MBR", sizeof t->note);
        return 0;
    } else {
        t->kind = PT_MBR;
        uint8_t *sector = kmalloc(SECTOR_SIZE);
        if (sector == NULL)
            return -ENOMEM;
        bool followed = false;
        for (int slot = 0; slot < 4; slot++) {
            const uint8_t *p = t->mbr + MBR_ENTRIES + slot * 16;
            if (!is_extended(p[4]))
                continue;
            if (followed) {
                set_state(t, PT_UNSUPPORTED, "more than one extended partition");
                continue;
            }
            read_logicals(disk, t, get32(p + 8), get32(p + 12), sector);
            followed = true;
        }
        kfree(sector);
        parse_mbr(t);
    }
    check_entries(t);
    return 0;
}

void ptable_free(struct ptable *t)
{
    kfree(t->gpt_entries);
    t->gpt_entries = NULL;
}

/* ---------------------------------------------------------- changing -- */

static void random_guid(uint8_t guid[16])
{
    random_bytes(guid, 16);
    guid[7] = (uint8_t)((guid[7] & 0x0F) | 0x40);   /* version 4: random  */
    guid[8] = (uint8_t)((guid[8] & 0x3F) | 0x80);   /* the RFC 4122 variant */
}

int ptable_new(struct ptable *t, uint64_t sectors, enum pt_kind kind)
{
    if (kind != PT_MBR && kind != PT_GPT)
        return -EINVAL;
    /* Room for the tables and at least one 1 MiB partition at 1 MiB. */
    if (sectors < 2 * PT_ALIGN + 64)
        return -ENOSPC;
    ptable_free(t);
    memset(t, 0, sizeof *t);
    t->kind = kind;
    t->disk_sectors = sectors;
    t->wipe_old = true;
    if (kind == PT_MBR) {
        uint32_t signature = 0;
        while (signature == 0)
            random_bytes(&signature, sizeof signature);
        put32(t->mbr + 440, signature);
        t->mbr[510] = 0x55;
        t->mbr[511] = 0xAA;
        return 0;
    }
    t->entry_count = PT_GPT_ENTRIES;
    t->entry_size = 128;
    t->gpt_entries = kzalloc(PT_GPT_ENTRIES * 128);
    if (t->gpt_entries == NULL)
        return -ENOMEM;
    uint64_t array_sectors = PT_GPT_ENTRIES * 128 / SECTOR_SIZE;
    t->first_usable = 2 + array_sectors;
    t->last_usable = sectors - 2 - array_sectors;
    random_guid(t->disk_guid);
    return 0;
}

/* The CHS fields of an MBR entry: kept for old software; beyond what CHS
 * can address (8 GiB) the convention is "1023/254/63". */
static void put_chs(uint8_t *p, uint64_t lba)
{
    if (lba >= 1024ull * 255 * 63) {
        p[0] = 0xFE; p[1] = 0xFF; p[2] = 0xFF;
        return;
    }
    uint32_t c = (uint32_t)(lba / (255 * 63));
    uint32_t h = (uint32_t)(lba / 63 % 255);
    uint32_t s = (uint32_t)(lba % 63 + 1);
    p[0] = (uint8_t)h;
    p[1] = (uint8_t)(s | ((c >> 2) & 0xC0));
    p[2] = (uint8_t)c;
}

static void mbr_set(struct ptable *t, int slot, uint8_t status, uint8_t type, uint64_t start,
                    uint64_t sectors)
{
    uint8_t *p = t->mbr + MBR_ENTRIES + slot * 16;
    memset(p, 0, 16);
    if (type == 0)
        return;
    p[0] = status;
    put_chs(p + 1, start);
    p[4] = type;
    put_chs(p + 5, start + sectors - 1);
    put32(p + 8, (uint32_t)start);
    put32(p + 12, (uint32_t)sectors);
}

static uint8_t *gpt_entry(struct ptable *t, uint32_t number)
{
    return t->gpt_entries + (size_t)(number - 1) * t->entry_size;
}

static int set_gpt_name(uint8_t *entry, const char *name)
{
    uint16_t units[PT_NAME_UNITS];
    size_t count = 0;
    memset(units, 0, sizeof units);
    if (name != NULL && name[0] != '\0') {
        int err = utf8_to_utf16(name, strlen(name), units, PT_NAME_UNITS, &count);
        if (err < 0)
            return err;
    }
    memset(entry + 56, 0, PT_NAME_UNITS * 2);
    memcpy(entry + 56, units, count * 2);
    return 0;
}

int ptable_add(struct ptable *t, uint64_t start, uint64_t sectors, uint8_t mbr_type,
               const uint8_t type_guid[16], const char *name, uint32_t *number_out)
{
    if (!ptable_editable(t))
        return -EINVAL;
    if (start % PT_ALIGN != 0 || sectors < PT_ALIGN || sectors % PT_ALIGN != 0)
        return -EINVAL;
    if (!ptable_region_free(t, start, sectors, 0))
        return -EINVAL;
    if (t->kind == PT_MBR) {
        if (mbr_type == 0 || mbr_type == 0xEE || is_extended(mbr_type) || name != NULL)
            return -EINVAL;
        for (int slot = 0; slot < 4; slot++) {
            if (t->mbr[MBR_ENTRIES + slot * 16 + 4] != 0)
                continue;
            mbr_set(t, slot, 0x00, mbr_type, start, sectors);
            reparse(t);
            *number_out = (uint32_t)slot + 1;
            return 0;
        }
        return -ENOSPC;
    }
    if (type_guid == NULL || memcmp(type_guid, GUID_ZERO, 16) == 0)
        return -EINVAL;
    if (t->count >= PT_MAX)
        return -ENOSPC;
    for (uint32_t i = 0; i < t->entry_count; i++) {
        uint8_t *p = t->gpt_entries + (size_t)i * t->entry_size;
        if (memcmp(p, GUID_ZERO, 16) != 0)
            continue;
        uint8_t fresh[16];
        bool unique;
        do {                            /* a unique GUID, also on this disk */
            random_guid(fresh);
            unique = true;
            for (size_t k = 0; k < t->count; k++)
                if (memcmp(t->e[k].unique_guid, fresh, 16) == 0)
                    unique = false;
        } while (!unique);
        /* Built aside first: a bad name must leave the table untouched,
         * including the bytes past 128 of a larger entry (entry_size can
         * be more than 128, and a restore of 128 bytes left them zeroed). */
        uint8_t entry[128];
        memset(entry, 0, sizeof entry);
        memcpy(entry, type_guid, 16);
        memcpy(entry + 16, fresh, 16);
        put64(entry + 32, start);
        put64(entry + 40, start + sectors - 1);
        int err = set_gpt_name(entry, name);
        if (err < 0)
            return err;
        memset(p, 0, t->entry_size);
        memcpy(p, entry, sizeof entry);
        reparse(t);
        *number_out = i + 1;
        return 0;
    }
    return -ENOSPC;
}

/* The entry to change: it must exist and be a primary / GPT partition. */
static struct pt_entry *editable_entry(struct ptable *t, uint32_t number, int *err)
{
    *err = -EINVAL;
    if (!ptable_editable(t))
        return NULL;
    struct pt_entry *e = ptable_find(t, number);
    if (e == NULL) {
        *err = -ENOENT;
        return NULL;
    }
    if (e->logical || e->extended)
        return NULL;                    /* Kovalen doesn't edit those */
    *err = 0;
    return e;
}

int ptable_remove(struct ptable *t, uint32_t number)
{
    int err;
    if (editable_entry(t, number, &err) == NULL)
        return err;
    if (t->kind == PT_MBR)
        mbr_set(t, (int)number - 1, 0, 0, 0, 0);
    else
        memset(gpt_entry(t, number), 0, t->entry_size);
    reparse(t);
    return 0;
}

int ptable_set_size(struct ptable *t, uint32_t number, uint64_t sectors)
{
    int err;
    struct pt_entry *e = editable_entry(t, number, &err);
    if (e == NULL)
        return err;
    if (!ptable_region_free(t, e->start, sectors, number))
        return -EINVAL;
    if (t->kind == PT_MBR) {
        uint8_t *p = t->mbr + MBR_ENTRIES + (number - 1) * 16;
        mbr_set(t, (int)number - 1, p[0], p[4], e->start, sectors);
    } else {
        put64(gpt_entry(t, number) + 40, e->start + sectors - 1);
    }
    reparse(t);
    return 0;
}

int ptable_set_type(struct ptable *t, uint32_t number, uint8_t mbr_type,
                    const uint8_t type_guid[16])
{
    int err;
    struct pt_entry *e = editable_entry(t, number, &err);
    if (e == NULL)
        return err;
    if (t->kind == PT_MBR) {
        if (mbr_type == 0 || mbr_type == 0xEE || is_extended(mbr_type))
            return -EINVAL;
        t->mbr[MBR_ENTRIES + (number - 1) * 16 + 4] = mbr_type;
    } else {
        if (type_guid == NULL || memcmp(type_guid, GUID_ZERO, 16) == 0)
            return -EINVAL;
        memcpy(gpt_entry(t, number), type_guid, 16);
    }
    reparse(t);
    return 0;
}

int ptable_set_name(struct ptable *t, uint32_t number, const char *name)
{
    int err;
    if (editable_entry(t, number, &err) == NULL)
        return err;
    if (t->kind != PT_GPT)
        return -EINVAL;                 /* MBR entries have no names */
    err = set_gpt_name(gpt_entry(t, number), name);
    if (err == 0)
        reparse(t);
    return err;
}

/* ----------------------------------------------------------- writing -- */

/* One range written: kept to read back and compare afterwards. */
struct written {
    uint64_t       lba;
    size_t         count;
    const uint8_t *data;
};

static void say(char *what, size_t size, const char *text)
{
    if (what != NULL)
        strlcpy(what, text, size);
}

/* Read back what was written, from the disk itself. */
static int verify(struct block_device *disk, const struct written *w, size_t n)
{
    int err = 0;
    for (size_t i = 0; i < n && err == 0; i++) {
        uint8_t *back = kmalloc(w[i].count * SECTOR_SIZE);
        if (back == NULL)
            return -ENOMEM;
        err = block_read_device(disk, w[i].lba, w[i].count, back);
        if (err == 0 && memcmp(back, w[i].data, w[i].count * SECTOR_SIZE) != 0)
            err = -EIO;
        kfree(back);
    }
    return err;
}

static int write_ranges(struct block_device *disk, const struct written *w, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int err = block_write(disk, w[i].lba, w[i].count, w[i].data);
        if (err < 0)
            return err;
    }
    return block_sync(disk);
}

/* Does the table on the disk now say what `t` says? */
static bool same_partitions(const struct ptable *a, const struct ptable *b)
{
    if (a->kind != b->kind || b->state != PT_OK || a->count != b->count)
        return false;
    for (size_t i = 0; i < a->count; i++) {
        const struct pt_entry *x = &a->e[i], *y = &b->e[i];
        if (x->number != y->number || x->start != y->start || x->sectors != y->sectors ||
            x->mbr_type != y->mbr_type || memcmp(x->type_guid, y->type_guid, 16) != 0 ||
            memcmp(x->unique_guid, y->unique_guid, 16) != 0 ||
            memcmp(x->name16, y->name16, sizeof x->name16) != 0)
            return false;
    }
    return true;
}

static void build_gpt_header(const struct ptable *t, uint8_t *h, uint64_t my, uint64_t other,
                             uint64_t entries_lba, uint32_t entries_crc)
{
    memset(h, 0, SECTOR_SIZE);
    memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000);
    put32(h + 12, GPT_HEADER_SIZE);
    put64(h + 24, my);
    put64(h + 32, other);
    put64(h + 40, t->first_usable);
    put64(h + 48, t->last_usable);
    memcpy(h + 56, t->disk_guid, 16);
    put64(h + 72, entries_lba);
    put32(h + 80, t->entry_count);
    put32(h + 84, t->entry_size);
    put32(h + 88, entries_crc);
    put32(h + 16, crc32(0, h, GPT_HEADER_SIZE));
}

static int write_mbr_table(struct block_device *disk, struct ptable *t, char *what,
                           size_t size, struct written *w, size_t *n)
{
    t->mbr[510] = 0x55;
    t->mbr[511] = 0xAA;
    *n = 0;
    w[(*n)++] = (struct written){ 0, 1, t->mbr };
    uint8_t *zero = NULL;
    if (t->wipe_old) {
        /* A new MBR: erase what may be left of a GPT (both copies), or
         * tools would still find the old partitions. */
        zero = kzalloc(33 * SECTOR_SIZE);
        if (zero == NULL)
            return -ENOMEM;
        w[(*n)++] = (struct written){ 1, 33, zero };
        w[(*n)++] = (struct written){ disk->sectors - 33, 33, zero };
    }
    int err = write_ranges(disk, w, *n);
    if (err == 0)
        err = verify(disk, w, *n);
    kfree(zero);
    if (err < 0)
        say(what, size, err == -EIO ? "The new MBR did not read back correctly: the disk "
                                      "may be failing. Check what it shows now."
                                    : "Writing the MBR failed; the disk may hold the old "
                                      "or the new table - check what it shows now.");
    return err;
}

/*
 * The boot stick's table while it is read-only (no usbdisk=rw): one
 * partition added in its own space (bootdisk_check_own_table said so, and
 * opened [1, own_table_end)). Different from the usual way:
 *   - the BACKUP first (at the stick's end, in its own space, through the
 *     cache), synced: until the main copy changes, the main copy still
 *     points at the old backup at the image's end, so the old table is
 *     what everyone reads; a cut while the main copy is written leaves the
 *     new backup at the stick's end, where a firmware looks when the main
 *     copy is bad - either way a good table with the boot partitions;
 *   - the main copy as ONE command of exactly sectors 1..n, around the
 *     cache (block_write_own_table): sector 0 shares a cache block with
 *     them and is never written, so the protective MBR stays as the image
 *     has it (its 0xEE entry covers the image, not the whole stick, which
 *     GPT readers accept).
 * Both are read back from the disk afterwards.
 */
static int write_own_gpt(struct block_device *disk, char *what, size_t size,
                         const uint8_t *main_h, const uint8_t *array, size_t array_sectors,
                         const struct written *backup_w)
{
    int err = write_ranges(disk, backup_w, 2);
    if (err < 0) {
        say(what, size, "Writing the backup copy of the GPT failed; the main copy still holds "
                        "the previous table. Nothing else was changed.");
        return err;
    }
    uint8_t *head = kmalloc((1 + array_sectors) * SECTOR_SIZE);
    if (head == NULL)
        return -ENOMEM;
    memcpy(head, main_h, SECTOR_SIZE);
    memcpy(head + SECTOR_SIZE, array, array_sectors * SECTOR_SIZE);
    err = block_write_own_table(disk, 1, 1 + array_sectors, head);
    if (err < 0) {
        say(what, size, "The backup copy of the GPT was written, but writing the main copy "
                        "failed. Check what the stick shows now.");
    } else {
        struct written w[3] = { { 1, 1 + array_sectors, head }, backup_w[0], backup_w[1] };
        err = verify(disk, w, 3);
        if (err < 0)
            say(what, size, "The GPT did not read back correctly from the stick: it may be "
                            "failing. Check what it shows now.");
    }
    kfree(head);
    return err;
}

static int write_gpt_table(struct block_device *disk, struct ptable *t, char *what,
                           size_t size, bool own)
{
    uint64_t bytes = (uint64_t)t->entry_count * t->entry_size;
    uint64_t array_sectors = (bytes + SECTOR_SIZE - 1) / SECTOR_SIZE;
    uint64_t last = disk->sectors - 1;
    if (t->first_usable < 2 + array_sectors)
        t->first_usable = 2 + array_sectors;
    t->last_usable = last - 1 - array_sectors;
    for (size_t i = 0; i < t->count; i++)
        if (t->e[i].start < t->first_usable ||
            t->e[i].start + t->e[i].sectors - 1 > t->last_usable) {
            say(what, size, "A partition lies outside the GPT's usable area; nothing written.");
            return -EINVAL;
        }

    uint8_t *array = kzalloc(array_sectors * SECTOR_SIZE);
    uint8_t *main_h = kmalloc(SECTOR_SIZE), *backup_h = kmalloc(SECTOR_SIZE);
    uint8_t *mbr = kmalloc(SECTOR_SIZE);
    int err = array && main_h && backup_h && mbr ? 0 : -ENOMEM;
    if (err == 0) {
        memcpy(array, t->gpt_entries, (size_t)bytes);
        uint32_t crc = crc32(0, array, (size_t)bytes);
        build_gpt_header(t, main_h, 1, last, 2, crc);
        build_gpt_header(t, backup_h, last, 1, last - array_sectors, crc);
        /* The protective MBR: keep the boot code and signature (an edit),
         * one 0xEE entry over the whole disk (up to what 32 bits hold). */
        memcpy(mbr, t->mbr, SECTOR_SIZE);
        if (t->wipe_old)
            memset(mbr, 0, 446);
        memset(mbr + MBR_ENTRIES, 0, 64);
        uint64_t covered = disk->sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFull : disk->sectors - 1;
        uint8_t *p = mbr + MBR_ENTRIES;
        p[1] = 0x00; p[2] = 0x02; p[3] = 0x00;      /* CHS of LBA 1 */
        p[4] = 0xEE;
        put_chs(p + 5, covered);
        put32(p + 8, 1);
        put32(p + 12, (uint32_t)covered);
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
    }

    /* 1. The main copy (header and array), synced. */
    struct written main_w[2] = { { 1, 1, main_h }, { 2, (size_t)array_sectors, array } };
    struct written backup_w[2] = { { last - array_sectors, (size_t)array_sectors, array },
                                   { last, 1, backup_h } };
    struct written mbr_w[1] = { { 0, 1, mbr } };
    if (own) {
        if (err == 0)
            err = write_own_gpt(disk, what, size, main_h, array, (size_t)array_sectors,
                                backup_w);
        kfree(array);
        kfree(main_h);
        kfree(backup_h);
        kfree(mbr);
        return err;
    }
    if (err == 0 && (err = write_ranges(disk, main_w, 2)) < 0)
        say(what, size, "Writing the main copy of the GPT failed. The backup copy still "
                        "holds the previous table; use \"Repair table\" after checking the disk.");
    /* 2. The backup copy. */
    if (err == 0 && (err = write_ranges(disk, backup_w, 2)) < 0)
        say(what, size, "The main copy of the GPT was written, but writing the backup copy "
                        "failed. The disk works from the main copy; \"Repair table\" can "
                        "try to write the backup again.");
    /* 3. The protective MBR. */
    if (err == 0 && (err = write_ranges(disk, mbr_w, 1)) < 0)
        say(what, size, "Both copies of the GPT were written, but the protective MBR "
                        "could not be; other systems may not see the table.");
    if (err == 0) {
        err = verify(disk, main_w, 2);
        if (err == 0)
            err = verify(disk, backup_w, 2);
        if (err == 0)
            err = verify(disk, mbr_w, 1);
        if (err < 0)
            say(what, size, "The GPT did not read back correctly from the disk: it may be "
                            "failing. Check what it shows now.");
    }
    if (err == 0) {
        memcpy(t->mbr, mbr, SECTOR_SIZE);
    }
    kfree(array);
    kfree(main_h);
    kfree(backup_h);
    kfree(mbr);
    return err;
}

/*
 * May `t` be written? An editable table (a new one, or one read healthy:
 * ptable_editable), or the repair of a GPT one copy of which failed its
 * checks (DISK_OP_REPAIR_TABLE, diskman.c): then the copy in `t` is the
 * good one - read_gpt keeps only a copy that passed every check - and
 * writing it puts both copies back. Never a table read damaged (no good
 * copy: nothing to write), with bad entries (writing them would make
 * them official), with a hybrid MBR (the rewrite would drop the other
 * system's entries), of a truncated image (backup_past_end: a backup
 * written inside the disk would describe partitions that don't fit) or
 * of another kind.
 */
static bool ptable_writable(const struct ptable *t)
{
    if (ptable_editable(t))
        return true;
    return t->kind == PT_GPT && t->gpt_entries != NULL && !t->backup_past_end &&
           (t->state == PT_PRIMARY_BAD || t->state == PT_BACKUP_BAD) && gpt_otherwise_clean(t);
}

int ptable_write(struct block_device *disk, struct ptable *t, char *what, size_t size)
{
    if (disk->parent != NULL || (t->kind != PT_MBR && t->kind != PT_GPT))
        return -EINVAL;
    if (!ptable_writable(t)) {
        say(what, size, "The partition table is damaged or not supported; nothing written.");
        return -EINVAL;
    }
    if (t->disk_sectors != disk->sectors) {
        say(what, size, "The disk changed size; nothing written.");
        return -ESTALE;
    }
    /* A read-only disk: only the boot stick's partition in its own space
     * (bootdisk_check_own_table), nothing else. */
    uint64_t window = 0;
    if (disk->read_only) {
        int err = bootdisk_check_own_table(disk, t, &window, what, size);
        if (err < 0)
            return err;
    }
    int err = bootdisk_check_table(disk, t, what, size);
    if (err < 0)
        return err;
    if (window != 0)
        disk->own_table_end = window;
    else
        disk->table_write_open = true;
    if (t->kind == PT_MBR) {
        struct written w[3];
        size_t n;
        err = window != 0 ? -EROFS : write_mbr_table(disk, t, what, size, w, &n);
    } else {
        err = write_gpt_table(disk, t, what, size, window != 0);
    }
    disk->table_write_open = false;
    disk->own_table_end = 0;
    if (err < 0)
        return err;

    /* Read it again, the way everyone will: it must say what we meant. */
    struct ptable *check = kmalloc(sizeof *check);
    if (check == NULL) {
        say(what, size, "The table was written and read back correctly, but there was no "
                        "memory to parse it again.");
        return -ENOMEM;
    }
    err = ptable_read(disk, check);
    bool same = err == 0 && same_partitions(t, check);
    ptable_free(check);
    kfree(check);
    if (!same) {
        say(what, size, "The table was written, but reading it again gives a different "
                        "result. Check what the disk shows now.");
        return -EIO;
    }
    t->wipe_old = false;
    return 0;
}
