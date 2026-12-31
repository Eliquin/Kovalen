/*
 * logkeep.h - the kernel's log kept on the system disk across reboots
 * (PLAN Foundation 2 item 5).
 *
 * WHAT IS KEPT
 * Every message of this boot, as the serial port has it, appended to
 * Kovalen/Logs/kernel.log on the system disk (the first writable FAT32
 * volume: on the Legion, the stick) every FLUSH_MS and at shutdown. The
 * boot's first messages, from before the disk was there, are in it too
 * (klog's stream keeps the newest 128 KiB). At the first look at a disk,
 * the logs of the two boots before move along:
 *     kernel.log    this boot
 *     kernel.1.log  the boot before (read this after a crash or a hang)
 *     kernel.2.log  the one before that
 * Each file stops at LOG_MAX bytes with a note saying so.
 *
 * WHO CAN READ IT
 * Kovalen/Logs belongs to root, rwx------ (fat.c's ownership rules for a
 * system volume): the log names accounts, disks and addresses. `log
 * previous` (root) shows the last boot's.
 *
 * WHAT IT NEVER DOES
 * It writes only to the system disk, which the kernel already writes to
 * (the accounts): never to the NVMe or a disk the gates keep read-only.
 * The file is open only while a flush runs, so a disk can leave between
 * two flushes; homes_detach tells it first (logkeep_detach) and waits for
 * a flush in progress. A crash loses at most the last FLUSH_MS.
 *
 * THE SHUTDOWN RECORD (K1105): beside the logs, Kovalen/Logs/shutdown.rec
 * says how the last shutdown ended; it is read at the first attach of a
 * start, before this start's first lines are written (shell/power_record.h).
 */
#ifndef FS_LOGKEEP_H
#define FS_LOGKEEP_H

#include <stdbool.h>
#include <stddef.h>

#define LOGKEEP_FOLDER   "Kovalen/Logs"
#define LOGKEEP_CURRENT  "kernel.log"
#define LOGKEEP_PREVIOUS "kernel.1.log"

/* Start the keeper's thread (normal boots only: the test kernel's disks
 * come and go under the tests). */
void logkeep_start(void);

/* The system disk is mounted at `mount` ("/disk") / is leaving. Back at
 * the same place later in the boot (the encrypted homes after a logout),
 * this boot's file goes on where it stopped. */
void logkeep_attach(const char *mount);
void logkeep_detach(void);

/* Write everything up to now (shutdown; and the thread's own beat). */
void logkeep_flush(void);

/* Where the kept log's volume is mounted ("/disk") into out[size]; false
 * without one (the shutdown unmounts it last: storage_shutdown_end). */
bool logkeep_mount_path(char *out, size_t size);

/* Where the previous boot's log is ("/disk/Kovalen/Logs/kernel.1.log"),
 * into out[size]; false without a system disk. */
bool logkeep_previous_path(char *out, size_t size);

#endif
