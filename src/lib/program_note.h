/*
 * program_note.h - reading a program file's Kovalen notes (abi/program.h:
 * the mark, KOVALEN_NOTE_PROGRAM, and the minor note, KOVALEN_NOTE_MINOR).
 *
 * One reader for both sides that must agree (review of K889): the kernel's
 * loader (proc/elf.c) and the .kapp installer (user/lib/apppackage.c),
 * which says before unpacking whether this system will run the program.
 * Before, each had its own loop and they could reach different verdicts
 * for the same file (a malformed note after the mark; a second PT_NOTE
 * segment). Pure: no allocation, no kernel or C library calls but
 * memcpy/memcmp, so src/lib builds it into both.
 *
 * The rules, for every PT_NOTE segment of the file:
 *   - notes are walked in order; a note whose sizes run past the segment
 *     ends that segment's walk, and what came before it counts (the
 *     loader always stopped at the mark, so a toolchain's note after it,
 *     well-formed or not, never refused a program);
 *   - the file is marked if any segment holds a mark; all marks must name
 *     the same version (two different ones: not run);
 *   - the minor number is the highest any minor note carries, in any
 *     segment, and must be one this system has.
 */
#ifndef LIB_PROGRAM_NOTE_H
#define LIB_PROGRAM_NOTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct program_note_scan {
    bool     marked;            /* a mark was seen                         */
    bool     conflicting;       /* marks naming different versions         */
    uint32_t abi;               /* the first mark's version (0: none)      */
    uint32_t minor;             /* the highest minor note's M (0: none)    */
};

/* Start a scan (all zero). */
void program_note_scan_start(struct program_note_scan *scan);

/* Add one PT_NOTE segment's bytes to the scan. */
void program_note_scan_segment(struct program_note_scan *scan, const void *notes, size_t size);

/* Does this system run programs of version `abi`, additions `minor`? An
 * older version is frozen whole; the newest only up to the additions this
 * system has (KOVALEN_NOTE_ABI_MINOR). */
bool program_abi_runs(uint32_t abi, uint32_t minor);

/* The verdict on a finished scan: marked, one version, and run here. */
bool program_note_scan_runs(const struct program_note_scan *scan);

#endif
