/*
 * ptable.h - partition tables in memory: read one completely, check it,
 * change it, and write it back safely.
 *
 * partition.c only needs to know WHERE the partitions are, to register a
 * device for each. A disk manager needs much more: every field of every
 * entry (types, GUIDs, names, flags), whether the table is healthy, the
 * free space between partitions - and a way to change one entry while
 * keeping everything else exactly as it was. That is this module.
 *
 * THE MODEL
 * struct ptable holds the RAW table as read - sector 0 (the MBR), and for
 * a GPT the whole entry array - plus a parsed list of the partitions.
 * Changes (ptable_add, ptable_remove, ...) edit the raw bytes of exactly
 * the entries concerned and parse again, so whatever we do not understand
 * (boot code, unknown attribute bits, entries of unusual size) is kept
 * byte for byte. ptable_write then puts the raw table on the disk.
 *
 * WRITING SAFELY (ptable_write)
 *  - MBR: one sector. A sector write is all-or-nothing on real disks, so
 *    the disk always holds either the old or the new table.
 *  - GPT: there are two copies. The main one (sectors 1..33) is written
 *    and SYNCED first, then the backup (the last 33 sectors), then the
 *    protective MBR. A power cut at any moment leaves at least one copy
 *    with correct checksums - the new or the old one - which is what a
 *    reader uses (and what DISK_OP_REPAIR_TABLE copies over the other).
 *  - The boot stick started without usbdisk=rw (read-only but for its own
 *    space, block.h): only one partition added there, checked by
 *    bootdisk_check_own_table; the backup first, then the main copy in one
 *    command around the cache, and never sector 0 (write_own_gpt).
 *  - Afterwards every sector written is read back from the disk itself,
 *    around the block cache (block_read_device), and compared; then the
 *    table is read again (ptable_read) and must describe exactly the
 *    partitions we meant to write.
 * Each step that fails stops the rest and says what was done.
 *
 * Everything read from a disk is distrusted: sizes, counts and offsets are
 * checked before use, so a damaged or malicious table can neither crash
 * us nor make us read outside the disk.
 */
#ifndef BLOCK_PTABLE_H
#define BLOCK_PTABLE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct block_device;

#define PT_MAX          128         /* partitions kept (GPT's usual entry count) */
#define PT_ALIGN        2048u       /* 1 MiB, in sectors                    */
#define PT_GPT_ENTRIES  128u        /* entries in a GPT we create           */
#define PT_MBR_LIMIT    0x100000000ull  /* MBR's 32-bit sector numbers: 2 TiB */
#define PT_NAME_UNITS   36          /* UTF-16 units in a GPT name           */

enum pt_kind {
    PT_NONE,                        /* blank: no table, nothing recognised  */
    PT_MBR,
    PT_GPT,
    PT_WHOLE,                       /* a file system on the whole disk      */
    PT_UNKNOWN,                     /* data we don't recognise              */
};

/* The same numbers as DISK_STATE_* (abi/disk.h). */
enum pt_state {
    PT_OK,
    PT_PRIMARY_BAD,                 /* GPT: main copy damaged, backup used  */
    PT_BACKUP_BAD,                  /* GPT: backup damaged, missing or moved */
    PT_DAMAGED,                     /* nothing usable                       */
    PT_BAD_ENTRIES,                 /* entries overlap or leave the disk    */
    PT_UNSUPPORTED,                 /* hybrid MBR, too many entries, ...    */
    PT_IO_ERROR,
};

struct pt_entry {
    uint32_t number;                /* GPT: index + 1; MBR: slot + 1; logical 5+ */
    uint64_t start, sectors;
    bool     logical;               /* MBR: inside the extended partition   */
    bool     extended;              /* MBR: the extended container itself   */
    bool     active;                /* MBR: the "bootable" flag             */
    bool     bad;                   /* outside the disk or overlapping: ignored */
    uint8_t  mbr_type;
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t attributes;
    uint16_t name16[PT_NAME_UNITS];
};

struct ptable {
    enum pt_kind  kind;
    enum pt_state state;
    char          note[128];        /* the state in words ("" when OK)      */
    uint64_t      disk_sectors;

    uint8_t       mbr[512];         /* sector 0, as read (or to be written) */

    /* GPT, from the copy that was used. */
    uint8_t       disk_guid[16];
    uint64_t      first_usable, last_usable;
    uint32_t      entry_count, entry_size;
    uint8_t      *gpt_entries;      /* entry_count * entry_size bytes       */
    bool          backup_moved;     /* both copies good, but the backup is
                                     * before the disk's end (an image on a
                                     * bigger disk): still editable, and
                                     * last_usable already reaches the end;
                                     * ptable_write moves the backup there */
    bool          backup_past_end;  /* the main copy names a backup past the
                                     * disk's end (an image written to a
                                     * smaller disk): read from the main
                                     * copy, never written - not even by
                                     * the repair, which would squeeze a
                                     * backup into a disk the partitions
                                     * may not fit */

    /* MBR logical partitions (read from the EBR chain, never changed). */
    struct pt_entry logicals[24];
    size_t          logical_count;

    /* Every partition (and the extended container), in table order. */
    struct pt_entry e[PT_MAX];
    size_t          count;

    bool            wipe_old;       /* ptable_write: also erase the other
                                     * kind's leftovers (a new table)       */
};

/* Read the table of whole disk `disk` into `t` (allocated by the caller,
 * zeroed or freed before). Never fails for a bad table - that is in
 * t->state; only -ENOMEM. Free with ptable_free. */
int  ptable_read(struct block_device *disk, struct ptable *t);
void ptable_free(struct ptable *t);

/* The parsed entry with that number, or NULL. */
struct pt_entry *ptable_find(struct ptable *t, uint32_t number);

/* Where partitions may be: [*first, *end). MBR: from sector 1 to the disk
 * end or 2 TiB; GPT: the header's usable area. */
void ptable_usable(const struct ptable *t, uint64_t *first, uint64_t *end);

/* May the table be changed (a healthy MBR or GPT, or a GPT whose only
 * fault is a good backup before the disk's end: backup_moved, with no bad
 * entry and no hybrid MBR)? */
bool ptable_editable(const struct ptable *t);

/* Is [start, start + sectors) inside the usable area and clear of every
 * entry except `ignore` (0: none)? Logical partitions and the extended
 * container count as occupied; entries marked bad do not (as in
 * ptable_gaps). */
bool ptable_region_free(const struct ptable *t, uint64_t start, uint64_t sectors,
                        uint32_t ignore);

/* Free space: up to `max` gaps of at least 1 MiB, aligned to 1 MiB, by
 * start. Returns how many. */
struct pt_gap { uint64_t start, sectors; };
size_t ptable_gaps(const struct ptable *t, struct pt_gap *out, size_t max);

/* Is there a free entry for one more partition? */
bool ptable_has_free_entry(const struct ptable *t);
/* How many entries the table has, and how many are used. */
void ptable_entry_counts(const struct ptable *t, uint32_t *max, uint32_t *used);

/* ------------------------------------------------------------ changing -- */

/* Start a new, empty table of `kind` (PT_MBR or PT_GPT) for a disk of
 * `sectors`, with fresh random identifiers. Replaces what `t` held. */
int  ptable_new(struct ptable *t, uint64_t sectors, enum pt_kind kind);

/*
 * The edits. Each checks everything (alignment to 1 MiB, inside the
 * usable area, no overlap, a free entry) and returns -EINVAL / -ENOSPC /
 * -ENOENT without changing anything if it isn't right.
 * `name` may be NULL; `type_guid` is for GPT, `mbr_type` for MBR.
 */
int  ptable_add(struct ptable *t, uint64_t start, uint64_t sectors, uint8_t mbr_type,
                const uint8_t type_guid[16], const char *name, uint32_t *number_out);
int  ptable_remove(struct ptable *t, uint32_t number);
int  ptable_set_size(struct ptable *t, uint32_t number, uint64_t sectors);
int  ptable_set_type(struct ptable *t, uint32_t number, uint8_t mbr_type,
                     const uint8_t type_guid[16]);
int  ptable_set_name(struct ptable *t, uint32_t number, const char *name);

/*
 * Write `t` to `disk` (see the top), verify it and read it back. 0, or an
 * error with `what` (may be NULL) telling exactly how far it got. Only an
 * editable table is written (ptable_editable), or for the repair
 * (DISK_OP_REPAIR_TABLE) a GPT with one good copy, otherwise clean: a
 * damaged table, bad entries, a hybrid MBR or a truncated image's GPT
 * (backup_past_end) are refused (-EINVAL).
 * The partition devices are not touched: a caller that removed them
 * scans the disk again after any attempt (block_create_single_partition,
 * diskman's write_table), so they match what the disk holds even when
 * the write failed half-way.
 */
int  ptable_write(struct block_device *disk, struct ptable *t, char *what, size_t size);

/* ---------------------------------------------------------- describing -- */

/* "Microsoft basic data", "EFI system", "FAT32 (LBA)", ... */
void ptable_type_name(const struct ptable *t, const struct pt_entry *e, char *out, size_t size);
/* The GPT name in UTF-8 ("" if none, or too long for `out`); control
 * characters read from the disk come out as U+FFFD. */
void ptable_entry_name(const struct pt_entry *e, char *out, size_t size);
/*
 * Does the entry's TYPE say it belongs to another system (EFI, Microsoft
 * reserved/recovery, Linux, Apple, BIOS boot, unknown types)? Returns the
 * reason, or NULL. File-system based reasons (NTFS, BitLocker on a basic
 * data partition) are added by the caller, which can look inside.
 */
const char *ptable_protected_type(const struct ptable *t, const struct pt_entry *e);
/* Is it a "basic data" (GPT) or NTFS/exFAT (MBR 0x07) entry, whose
 * protection depends on the file system inside? */
bool ptable_type_is_windows_data(const struct ptable *t, const struct pt_entry *e);

#endif
