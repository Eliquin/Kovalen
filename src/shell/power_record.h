/*
 * power_record.h - the record of the last shutdown, kept on the system
 * disk (K1105; lib/shutdown_record.h has the bytes and the states).
 *
 * WHERE: Kovalen/Logs/shutdown.rec on the kept log's volume (fs/logkeep.h:
 * the first writable FAT32 volume, root's folder, rwx------), replaced
 * whole each time (vfs_save_atomic: after a power cut it holds the old
 * record or the new one). Never on a disk the gates keep read-only: the
 * kept log's volume is always a writable one.
 *
 * WHEN
 *   the first look at the system disk this start (logkeep's attach): the
 *     last record is read, kept for HWINFO_POWER's `shutdown` and `power
 *     state`, and said in the boot log; then RUNNING is written
 *   the shutdown's save (shell/power.c): SAVING as it enters each phase up
 *     to STORAGE, then DONE once every other volume is written and
 *     unmounted - or CUT from the save's deadline
 * The save never waits for the record's writes but at DONE (bounded,
 * POWER_RECORD_MS) and CUT (POWER_RECORD_CUT_MS): one writer thread does
 * them in order, so a system disk that hangs holds up only the record.
 *
 * Normal starts only: the test kernel never calls power_record_boot (its
 * disks come and go under the tests), and power.c's tests give a folder
 * of their own (struct power_test_hooks' record_folder).
 */
#ifndef SHELL_POWER_RECORD_H
#define SHELL_POWER_RECORD_H

#include <stdbool.h>
#include <stdint.h>
#include "abi/hwinfo.h"
#include "lib/shutdown_record.h"

#define POWER_RECORD_MS         2000u   /* DONE: the save waits at most this  */
#define POWER_RECORD_URGENT_MS  500u
#define POWER_RECORD_CUT_MS     1000u   /* CUT: the deadline waits at most this */

/* The kept log's volume is there for the first time this start, mounted
 * at `mount` (fs/logkeep.c, its keeper's thread, as root): read the last
 * record, keep and log it, then write RUNNING. Once per start; later
 * calls do nothing. */
void power_record_boot(const char *mount);
/* The same at any folder, every time (the tests: their own folder). */
void power_record_boot_at(const char *folder);

/* HWINFO_POWER's last_* fields (struct hwinfo_shutdown): what
 * power_record_boot found. */
void power_record_last(struct hwinfo_shutdown *out);

/* The save's writer. power_record_start: a thread that writes what is
 * posted, in order, into `folder` (NULL: the kept log's volume's
 * Kovalen/Logs, looked up at each write; none there: nothing written).
 * False (said) without one: posts are then dropped. power_record_post:
 * the newest record to write (one not written yet is replaced by it);
 * `final`: the last one of this save - the thread ends after writing it,
 * and later posts are dropped (a cut that comes after DONE must not
 * overwrite it). power_record_wait: until everything posted is written
 * (or failed), at most `ms`; true if it was. */
bool power_record_start(const char *folder);
void power_record_post(const struct shutdown_record *r, bool final);
bool power_record_wait(uint32_t ms);
/* No writer thread is running (the tests' reset waits for this). */
bool power_record_idle(void);
/* The last write's result (0, or its error), for the log and the tests. */
int  power_record_last_error(void);

/* Tests: forget what power_record_boot found (back to NOT_READ). */
void power_record_test_reset(void);

#endif
