/*
 * bootdisk.h - which disk is the stick Kovalen started from, and how much
 * of its start holds the boot partitions (never written).
 */
#ifndef KOVALEN_BLOCK_BOOTDISK_H
#define KOVALEN_BLOCK_BOOTDISK_H

#include <stdint.h>
#include <stdbool.h>
#include "block/block.h"
#include "block/ptable.h"

/* What the bootloader said about the disk it read the kernel from. */
struct bootdisk_media {
    uint32_t media_type;            /* 0 disk, 1 optical, 2 network          */
    uint32_t partition_index;       /* 1-based; 0 = the whole disk           */
    uint32_t mbr_disk_id;           /* 0 = not given                         */
    uint8_t  gpt_disk_uuid[16];     /* all zero = not given                  */
};

/* Why the boot partitions can't be written, for people. */
#define BOOTDISK_REASON "it holds the system Kovalen started from"

/* The sectors [0, end) of the disk to keep: 0 when the disk isn't the one
 * described by `m`. `sector0` is the disk's first sector, `gpt_header` its
 * second (may be NULL), `pvd` the 2048 bytes at byte 32768 (an ISO 9660
 * volume descriptor on a stick written from an ISO; may be NULL), `t` its
 * table. A pure function, for tests. */
uint64_t bootdisk_end(const struct bootdisk_media *m, const uint8_t *sector0,
                      const uint8_t *gpt_header, const uint8_t *pvd,
                      const struct ptable *t, uint64_t disk_sectors);

/* Set disk->boot_end from the real disk and the bootloader's answer
 * (called when its partitions are scanned; `t` read from it). */
void bootdisk_mark(struct block_device *disk, const struct ptable *t);

/* The same before `disk` goes on the device list (block_register reads
 * its table for it): a disk is never seen registered but unmarked. */
void bootdisk_premark(struct block_device *disk);

/* May table `t` be written on `disk`? It must keep the boot partitions
 * and the boot code exactly as they are. 0, or -EROFS with the reason in
 * `what` (may be NULL). */
int bootdisk_check_table(struct block_device *disk, const struct ptable *t,
                         char *what, size_t size);

/* May table `t` be written on `disk` although the disk is read-only (no
 * usbdisk=rw)? Only as the one change that makes Kovalen's partition in
 * the stick's own space (block.h, "THE BOOT STICK'S OWN SPACE"): the
 * exception holds for the disk, its GPT's main copy is good with its
 * entries at sector 2, nothing lies after the boot partitions yet, and
 * `t` is the table on the disk with exactly ONE entry added, in an empty
 * slot, entirely in the own space - every other byte of the entries, the
 * GUID and the sizes as they are. Then *window_end is where the main
 * copy ends (header and entries: [1, *window_end)), the only sectors
 * below the own space ptable_write may write. 0, or -EROFS with the
 * reason in `what` (may be NULL). */
int bootdisk_check_own_table(struct block_device *disk, const struct ptable *t,
                             uint64_t *window_end, char *what, size_t size);

/* What the bootloader said Kovalen started from: what decides which disk
 * may hold the system disk (fs/storage.c, "THE SYSTEM DISK"). */
enum bootdisk_origin {
    BOOTDISK_FROM_UNKNOWN,          /* not said, or no id to know the disk by */
    BOOTDISK_FROM_DISK,             /* a disk, known by its MBR id or GPT GUID */
    BOOTDISK_FROM_OPTICAL,          /* a CD/DVD (or an ISO a VM gives as one) */
    BOOTDISK_FROM_NETWORK,          /* the network (TFTP)                      */
};

/* The bootloader's answer (or the one a test pretends). */
enum bootdisk_origin bootdisk_origin(void);

/* For people: "a disk", "a CD or DVD", ... */
const char *bootdisk_origin_name(enum bootdisk_origin origin);

/* Tests: take `m` as the bootloader's answer (NULL: the real one again). */
void bootdisk_pretend(const struct bootdisk_media *m);

#endif
