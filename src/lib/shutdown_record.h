/*
 * shutdown_record.h - the record of the last shutdown, as bytes (K1105):
 * how it is written and how it is read back. shell/power_record.c keeps
 * it on the system disk; this file is pure code (no kernel calls, no
 * allocation), so the host tests and the fuzzer (tools/fuzz/boot, target
 * "shutrec") run it as it is.
 *
 * WHY
 * A shutdown can end four ways: clean (every volume written), cut by its
 * deadline (a phase hung: the computer switched off without it), the
 * power lost or the machine reset in the middle of it, or no shutdown at
 * all (a power cut, a crash, the power button held). The next start
 * should be able to say which - in the boot log, in `power state` and to
 * programs (HWINFO_POWER version 4's `shutdown`, abi/hwinfo.h) - so a
 * person, or an agent helping them, knows whether the disks were left
 * clean and what hung.
 *
 * HOW THE STATES FOLLOW EACH OTHER (one file, replaced whole each time:
 * vfs_save_atomic, docs/SAFE_SAVING.md)
 *   RUNNING  written at the start, once the system disk is there: if the
 *            next start still finds it, this start ended without any
 *            shutdown
 *   SAVING   written as the shutdown's save enters each phase up to
 *            STORAGE (`phase`): found at the next start, the save began
 *            and never finished - the power went (or the machine was
 *            reset) during that phase, or its deadline cut it and could
 *            not write CUT
 *   CUT      written by the save's deadline (`phase`: the one that hung,
 *            `waiting_for`: what it waited for), when it could still write
 *   DONE     written when every other volume was written and unmounted,
 *            just before the record's own volume is: `flags` say whether
 *            anything could not be written (UNWRITTEN, the disks named in
 *            `unwritten`) or a volume stayed in use (IN_USE, `busy`)
 *
 * THE FILE (SHUTDOWN_RECORD_SIZE bytes, every number little-endian)
 *     0  magic        "KVSHUTR" and a 0 byte
 *     8  version      1
 *    12  state        SHUTDOWN_RECORD_*
 *    16  action       0 (RUNNING), 1 switch off, 2 restart (abi/syscall.h's
 *                     POWER_OFF, POWER_RESTART)
 *    20  phase        0-8: shell/power.h's phases (abi/hwinfo.h's
 *                     HWINFO_SHUTDOWN_PHASE_*); 0 for RUNNING
 *    24  flags        SHUTDOWN_RECORD_FLAG_*
 *    28  busy         volumes still in use (DONE)
 *    32  uptime_ms    how long that start had run when this was written
 *    40  save_ms      how long its save had run (0 for RUNNING)
 *    48  asked_by     48 bytes: who asked ("initk", "the power policy" ...)
 *    96  waiting_for  48 bytes: what the phase waited for ("")
 *   144  unwritten    44 bytes: the disks that refused writes ("usb0 sata0")
 *   188  check        CRC-32 of bytes 0..187: a torn or damaged file is
 *                     refused, never half used (not a signature: whoever
 *                     can write the disk can write anything)
 * Each text is printable ASCII ending in a 0 byte inside its field, the
 * rest of the field 0; anything else is refused.
 */
#ifndef LIB_SHUTDOWN_RECORD_H
#define LIB_SHUTDOWN_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SHUTDOWN_RECORD_NAME      "shutdown.rec"
#define SHUTDOWN_RECORD_SIZE      192u
#define SHUTDOWN_RECORD_VERSION   1u
#define SHUTDOWN_RECORD_TEXT      48u
#define SHUTDOWN_RECORD_UNWRITTEN 44u
#define SHUTDOWN_RECORD_PHASES    9u            /* 0..8 */

#define SHUTDOWN_RECORD_RUNNING   1u
#define SHUTDOWN_RECORD_SAVING    2u
#define SHUTDOWN_RECORD_CUT       3u
#define SHUTDOWN_RECORD_DONE      4u

#define SHUTDOWN_RECORD_FLAG_URGENT     (1u << 0)   /* the battery empty, heat */
#define SHUTDOWN_RECORD_FLAG_UNWRITTEN  (1u << 1)   /* not everything written  */
#define SHUTDOWN_RECORD_FLAG_IN_USE     (1u << 2)   /* a volume stayed in use  */
#define SHUTDOWN_RECORD_FLAGS           0x7u

struct shutdown_record {
    uint32_t state;
    uint32_t action;
    uint32_t phase;
    uint32_t flags;
    uint32_t busy;
    uint64_t uptime_ms;
    uint64_t save_ms;
    char     asked_by[SHUTDOWN_RECORD_TEXT];
    char     waiting_for[SHUTDOWN_RECORD_TEXT];
    char     unwritten[SHUTDOWN_RECORD_UNWRITTEN];
};

/* Why a file was refused (SHUTDOWN_RECORD_PARSED: it was not). */
enum shutdown_record_parse {
    SHUTDOWN_RECORD_PARSED = 0,
    SHUTDOWN_RECORD_BAD_SIZE,       /* not exactly the file's size        */
    SHUTDOWN_RECORD_BAD_MAGIC,
    SHUTDOWN_RECORD_BAD_VERSION,    /* a version this build doesn't know  */
    SHUTDOWN_RECORD_BAD_CHECK,      /* damaged or torn                    */
    SHUTDOWN_RECORD_BAD_FIELD,      /* a state, action, phase, flag or text
                                     * out of range                       */
};

/* The file's bytes for `r` (exactly SHUTDOWN_RECORD_SIZE). Each text is
 * cut to its field (always ending in a 0 byte), and a character outside
 * printable ASCII becomes '?', so whatever `r` holds, the bytes parse. */
void shutdown_record_encode(const struct shutdown_record *r, uint8_t out[SHUTDOWN_RECORD_SIZE]);
/* Read `size` bytes of a record into *out (untouched on a refusal). */
enum shutdown_record_parse shutdown_record_parse(const void *data, size_t size,
                                                 struct shutdown_record *out);
/* A few words for each refusal, for the log. */
const char *shutdown_record_parse_name(enum shutdown_record_parse p);

#endif
