/*
 * diskman.h - the disk manager: describes the disks and changes their
 * partition tables and volumes, safely, in the background. What SYS_DISK
 * (abi/disk.h, proc/syscall_disk.c) and the Disks app are built on.
 *
 * TWO KERNEL THREADS
 *   "disk watcher"  keeps a DESCRIPTION of every disk (struct disk_layout).
 *                   While somebody looks (asked in the last 3 seconds), it
 *                   is rebuilt within a quarter of a second of any change
 *                   the block layer reports (block_generation: hot-plug,
 *                   mount, rescan) and every 10 seconds for the fill
 *                   levels; with nobody looking it does nothing. A program
 *                   asking for it only copies memory - it never waits for
 *                   a disk, so the Disks app can't freeze on one.
 *   "disk worker"   runs the JOBS: one at a time, each checked completely
 *                   against the disk as it is right then, before a single
 *                   sector is written (the rules are in abi/disk.h).
 * While a job changes a disk, the disk is CLAIMED (block_claim): nothing
 * can mount it, format it from the shell or unregister it, and the watcher
 * shows its last description, marked busy, instead of reading a table
 * that is being rewritten.
 */
#ifndef FS_DISKMAN_H
#define FS_DISKMAN_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/disk.h"
#include "proc/cred.h"

struct block_device;

/* Start the two threads (at boot, after the disks are mounted). */
void   diskman_init(void);

/* The description (copies; never touch a disk). */
void   diskman_status(struct disk_status *out);
size_t diskman_list(struct disk_info *out, size_t max);
int    diskman_layout(const char *disk, struct disk_layout *out);   /* -ENODEV */
/* Describe everything again now (the watcher does it soon). */
void   diskman_refresh(void);
/* Wait (up to timeout_ms) until the description reflects every change
 * made so far. For tests. 0 or -ETIMEDOUT. */
int    diskman_settle(uint64_t timeout_ms);

/* Describe one disk right now, reading it (tests; the watcher). */
int    diskman_describe(const char *disk, struct disk_layout *out);

/*
 * Queue a job as `who`. Only the request's form is checked here (and the
 * rights: root only, -EPERM); `reply` (may be NULL) says why it was
 * refused. -EBUSY while another job is queued or running.
 */
int    diskman_start(const struct disk_request *req, const struct cred *who, uint64_t *id,
                     char *reply, size_t reply_size);
/* The same, for that very disk only: `plug` is its block_device's plug
 * number when the person was asked (0: any disk of that name). A disk
 * that has the name by the time the job runs but another plug - the
 * stick was swapped - fails the job, -ESTALE, nothing written (audit 13:
 * the console's questions are by device name). Kernel callers only: the
 * request a program sends has no plug. */
int    diskman_start_on(const struct disk_request *req, const struct cred *who,
                        uint64_t plug, uint64_t *id, char *reply, size_t reply_size);
/* A job's state (the last 16 jobs are remembered). -ENOENT. */
int    diskman_job(uint64_t id, struct disk_job *out);
/* Stop a job that can be stopped safely (a check without repair).
 * -EBUSY if it can't be, -ENOENT if it doesn't exist or has ended,
 * -EPERM if `who` isn't root. */
int    diskman_cancel(uint64_t id, const struct cred *who);
/* Wait for a job to end (tests), then return its state in *out. */
int    diskman_wait(uint64_t id, uint64_t timeout_ms, struct disk_job *out);
/* diskman_start as root + diskman_wait: the job's result (tests). */
int    diskman_run(const struct disk_request *req, struct disk_job *out);

/* The shutdown (shell/power.h, its WORK phase; audit 13): no new job from
 * now on (diskman_start says the computer is shutting down), a queued job
 * or one that can stop safely (a check without repair) is cancelled, and
 * nothing is mounted after a job. A repair (DISK_OP_CHECK with
 * DISK_REQ_REPAIR, FAT or exFAT) stops at its next safe point, what it
 * fixed written, and ends cancelled with a message saying so (K1212).
 * Any other job that writes runs to its end: it holds a power hold
 * (power_hold), which the shutdown waits for. */
void   diskman_shutdown(void);
/* Tests only: take diskman_shutdown back. */
void   diskman_test_reopen(void);

#endif
