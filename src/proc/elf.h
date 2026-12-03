/*
 * elf.h - reading program files in the ELF format.
 *
 * ELF ("Executable and Linkable Format") is the file format of programs on
 * Linux and most other Unix-like systems - and of our own kernel.elf. A
 * program file contains:
 *   - a HEADER: "this is a 64-bit x86 program, start running at address X"
 *   - PROGRAM HEADERS: a list of "segments", each saying "copy these bytes
 *     of the file to this address, this many bytes long, with these
 *     permissions (read / write / execute)"
 *   - the bytes themselves (code, constants, initial values of variables)
 * Loading a program means: create the segments in the new process's
 * memory, copy the bytes in, and jump to the entry address.
 *
 * TRUST NOTHING
 * A program file may be damaged or crafted to attack the kernel: sizes
 * that overflow, segments that point into kernel memory or outside the
 * file. elf_check() validates every number before elf_load() uses any.
 */
#ifndef PROC_ELF_H
#define PROC_ELF_H

#include <stdint.h>
#include <stddef.h>

struct process;

#define ELF_MAX_SEGMENTS 16

struct elf_segment {
    uint64_t address;       /* where in the process's memory     */
    uint64_t memory_size;   /* bytes there (the rest is zeros)   */
    uint64_t file_offset;   /* where the bytes are in the file   */
    uint64_t file_size;     /* how many bytes come from the file */
    unsigned vmm_flags;     /* VMM_WRITE / VMM_EXEC              */
};

struct elf_info {
    uint64_t           entry;
    size_t             segment_count;
    struct elf_segment segments[ELF_MAX_SEGMENTS];
};

/* Validate a program file. 0, or -ENOEXEC (with no side effects). */
int elf_check(const void *image, size_t size, struct elf_info *info);

/* Check, then create the segments in `p` and copy the program in.
 * Returns 0 with *entry_out set, -ENOEXEC or -ENOMEM. */
int elf_load(struct process *p, const void *image, size_t size, uint64_t *entry_out);

#endif
