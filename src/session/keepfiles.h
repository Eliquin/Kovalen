/*
 * keepfiles.h - "Keep your files on this stick?": the encrypted homes
 * (session/vault.h) in a partition of the stick Kovalen started from,
 * set up by Kovalen itself (PLAN.md, "After Stage F: a persistent
 * partition", step 2).
 *
 * WHAT IT DOES
 * Nothing new: it is `disk create STICK SIZE raw` followed by `homes setup
 * PARTITION`, the same code paths (the disk manager's DISK_OP_CREATE job,
 * vault_setup), on a disk the KERNEL chooses - never one a program or a
 * person names:
 *   - the one whole disk the boot loader said Kovalen started from
 *     (block/bootdisk.c: disk->boot_end != 0), on USB, with a GPT. Two
 *     sticks written from the same ISO both look like it: then nothing is
 *     offered. NVMe never (vault.c refuses it too);
 *   - in its free space after the boot partitions (diskman and ptable
 *     refuse anything among them: the same checks as for `disk`);
 *   - the partition is named "Kovalen homes" (GPT name), so a setup cut
 *     between the new partition and a READY volume is recognised at the
 *     next start and offered again ("finish setting up"): the partition
 *     is used as it is then (vault_setup writes it from its first sector).
 * Started with the normal boot entries (no usbdisk=rw) the stick is
 * read-only but for its OWN SPACE: from the first whole MiB after the boot
 * partitions to its end (block.h, "THE BOOT STICK'S OWN SPACE", K171).
 * That is decided by the block layer for every write, not here: the
 * partition, the table change that adds it (the main GPT only, never
 * sector 0: bootdisk_check_own_table), the "don't ask again" sector and the
 * encrypted homes all lie there. Every other USB disk, the NVMe SSD and
 * the boot partitions stay as read-only as before; when another disk
 * looks like the stick (K173) there is no exception and nothing is
 * offered.
 *
 * WHEN IT IS OFFERED (DISK_KEEP_ASK)
 * At root's login (the desktop starts `keepfiles --login`, which asks
 * KEEP_INFO with at_login), when there is room (at least
 * KEEPFILES_MIN_SECTORS after the boot partitions, or an interrupted
 * setup's partition), no encrypted homes, the stick writable, not in the
 * rescue console, and root chose neither "not now" during this boot nor
 * "don't ask again".
 *
 * "DON'T ASK AGAIN" - WHERE IT IS KEPT
 * Before the partition exists nothing on the stick holds files: the boot
 * partitions are never written and homes are in memory. So the choice is
 * one sector on the stick itself, outside every partition: the last
 * sector a standard GPT (128 entries) leaves usable before its backup at
 * the stick's end (disk sectors - 34). Partitions Kovalen makes end on a
 * whole MiB, the GPT's backup (at the image's end before the first change,
 * at the stick's end after it) is never there, and it is written only
 * when no partition covers it and it lies after the boot partitions. It
 * holds a magic, the stick's GPT disk GUID (a stick written again from a
 * newer ISO asks again) and a CRC. "Not now" writes nothing: it holds
 * until the next start.
 */
#ifndef SESSION_KEEPFILES_H
#define SESSION_KEEPFILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/disk.h"
#include "proc/cred.h"

#define KEEPFILES_MIN_SECTORS   (256ull * 2048)     /* 256 MiB             */
#define KEEPFILES_TEST_MIN_SECTORS (16ull * 2048)  /* keepfiles_test_mode */
#define KEEPFILES_PART_NAME     "Kovalen homes"

/* What can be done on this computer now. `at_login`: the desktop asks at
 * root's login (said in the log). */
void keepfiles_info(struct disk_keep_info *out, const struct cred *who, bool at_login);

/* choose, start, setup_partition and status are the person's: an agent's
 * cred gets -EACCES before anything else (docs/AGENTS.md), on top of the
 * agent gate that shuts SYS_DISK. */

/* DISK_KEEP_NOT_NOW / _NEVER / _ASK_AGAIN, as `who` (root only: -EPERM).
 * NEVER and ASK_AGAIN write the stick: -EROFS, -ENODEV (no stick). */
int  keepfiles_choose(uint32_t choice, const struct cred *who);

/* Start the setup in the background (DISK_KEEP_START). The password is
 * checked first (-EACCES wrong, -EAGAIN wait after wrong ones, -EIO the
 * account service didn't answer); -EBUSY while one runs; -EINVAL/-ENOSPC for a
 * size that doesn't fit; -ENODEV when nothing may be set up. */
int  keepfiles_start(const struct disk_keep_request *req, const struct cred *who);
/* How it goes; the recovery key is given once (then wiped). */
/* DISK_HOMES_SETUP: the encrypted homes on a named partition, in the same
 * background job; followed with keepfiles_status. */
int  keepfiles_setup_partition(const struct disk_homes_request *req, const struct cred *who);
int  keepfiles_status(struct disk_keep_status *out, const struct cred *who);
/* The status (with its recovery key) reached the program: the key is
 * wiped from the kernel now, never before (G8). */
void keepfiles_recovery_key_delivered(const struct disk_keep_status *given);
/* For tests: the status's recovery key ("" or NULL: none). */
void keepfiles_test_set_recovery_key(const char *key);
/* For tests (K1447): a setup that FINISHED with `key` never handed out;
 * NULL: back to no setup (IDLE, nothing kept). */
void keepfiles_test_set_finished(const char *key);

/*
 * The setup itself, synchronously (the background thread, `homes stick
 * setup`, the tests): a new partition of `sectors` (0: all the free
 * space) in the free space after the boot partitions, or the existing
 * one (`use_existing`), then vault_setup on it with `rounds` PBKDF2
 * rounds (0: the normal count). `progress` hears each step; the
 * partition's name goes to `device_out` (BLOCK_NAME_MAX), the recovery key
 * to `recovery_out` (CRYPT_RECOVERY_TEXT). 0 or an error (vault_setup's,
 * or -ENODEV: nothing may be set up now).
 */
typedef void (*keepfiles_progress)(const char *line, void *arg);
int  keepfiles_run(uint64_t sectors, bool use_existing, const char *root_password,
                   uint32_t rounds, char *device_out, char *recovery_out,
                   keepfiles_progress progress, void *arg);

/* account_check_password's answer for root as START tells it: 0,
 * -EACCES, -EAGAIN or -EIO. */
int  keepfiles_password_answer(int checked);

/* The sector "don't ask again" is kept in, for a disk of `sectors`. */
uint64_t keepfiles_marker_sector(uint64_t disk_sectors);

/* Tests: RAM disks count as USB sticks, 16 MiB is enough, the homes are
 * taken as in memory (vault_test_setup); forget "not now". */
void keepfiles_test_mode(bool on);

#endif
