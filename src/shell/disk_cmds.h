/*
 * shell/disk_cmds.h - `disk`: the partition editor of the console, what
 * the Disks app (user/programs/disks/) does, typed.
 *
 *   disk list                        the disks: size, table, state
 *   disk show DISK                   its partitions and free space
 *   disk new-table DISK gpt|mbr      a new, empty table (erases the disk)
 *   disk create DISK SIZE|all [fat32|raw] [LABEL]
 *                                    a partition in the first free space
 *                                    that fits (formatted FAT32 unless raw)
 *   disk delete PART                 delete a partition ("usb0p2")
 *   disk format PART [LABEL]         erase it, a new FAT32 volume
 *   disk merge PART NEXT             NEXT is deleted, PART grows into it
 *   disk resize PART SIZE            grow or shrink a FAT32 partition, grow an
 *                                    ext4 one
 *   disk grow PART                   an ext4 volume grows to fill its partition
 *   disk label PART TEXT             the FAT32 label
 *   disk name PART TEXT              the GPT partition name
 *   disk type PART TYPE              basic, linux, efi, ntfs or 0xNN (MBR)
 *   disk check PART [repair]         check (and fix) a FAT32 volume
 *   disk repair DISK                 rewrite a GPT from its one good copy
 *   disk retry DISK                  write the data a failing disk refused,
 *                                    kept in memory, once more
 *   disk discard DISK                drop that data (it is lost)
 *   disk jobs, disk cancel [JOB]     the disk jobs; stop one
 *
 * Every change is a job of the kernel's disk manager (fs/diskman.c), the
 * same the Disks app starts: the kernel checks it against the disk as it
 * is (root only, read-only disks never written, protected partitions only
 * with their name typed) and runs it in the background. The command says
 * first what will be lost, asks for the disk's name to be typed back for
 * anything that destroys data, then follows the job to its end; Ctrl+C
 * stops it if it can be stopped safely, or leaves it running ('disk jobs').
 */
#ifndef SHELL_DISK_CMDS_H
#define SHELL_DISK_CMDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void cmd_disk(const char *args);
/* The console's `format DEVICE [LABEL] [--ext4]` (files.c), through the
 * disk manager like the Disks app (audit 13: it once wrote the disk
 * itself, past the protected-partition question and the job rules): a
 * partition is formatted as it is; a whole disk gets a new table with
 * one partition over all of it. Every job is bound to the disk that was
 * asked about (diskman_start_on). Asks for the names to be typed back. */
void disk_format_device(const char *device, const char *label, bool ext4);

/* The subcommands. */
enum disk_subcommand {
    DISK_SUB_UNKNOWN, DISK_SUB_HELP, DISK_SUB_LIST, DISK_SUB_SHOW, DISK_SUB_NEW_TABLE,
    DISK_SUB_CREATE, DISK_SUB_DELETE, DISK_SUB_FORMAT, DISK_SUB_MERGE, DISK_SUB_RESIZE,
    DISK_SUB_LABEL, DISK_SUB_NAME, DISK_SUB_TYPE, DISK_SUB_CHECK, DISK_SUB_REPAIR,
    DISK_SUB_JOBS, DISK_SUB_CANCEL, DISK_SUB_GROW, DISK_SUB_RETRY, DISK_SUB_DISCARD,
};
enum disk_subcommand disk_parse_subcommand(const char *word);
/* Does it change a disk (root only)? */
bool disk_subcommand_changes(enum disk_subcommand sub);

/* "512M", "512MiB", "2G", "1.5G", "1T", "300" (MiB) -> sectors, a whole
 * number of MiB. false: not a size, under 1 MiB, or absurdly big. */
bool disk_parse_size(const char *text, uint64_t *sectors);

/* "usb0p2" -> disk "usb0", number 2. false: not a partition's name. */
bool disk_split_part(const char *device, char *disk, size_t size, uint32_t *number);

/* A partition type by word: basic (or data, fat32), linux, efi, ntfs
 * (MBR only, also exfat), or 0xNN (an MBR type byte). For a GPT, the type
 * GUID goes to `guid`; for an MBR, the byte to *mbr_type. false: unknown,
 * or not for that kind of table. */
bool disk_parse_type(const char *word, bool gpt, uint32_t *mbr_type, uint8_t guid[16]);

/* Stop job `id` (0: the running one), saying what happened. 0, or
 * -ENOENT (no such job running), -EBUSY (it can't be stopped safely now),
 * -EPERM (not root). */
int disk_cancel_job(uint64_t id);

#endif
