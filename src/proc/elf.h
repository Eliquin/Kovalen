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
#include <stdbool.h>

struct process;

#define ELF_MAX_SEGMENTS 16
/* PT_NOTE segments looked at for the Kovalen mark (abi/program.h): the
 * first few, of at most ELF_NOTE_MAX bytes each; others are ignored. */
#define ELF_MAX_NOTES    4
#define ELF_NOTE_MAX     512

struct elf_segment {
    uint64_t address;       /* where in the process's memory     */
    uint64_t memory_size;   /* bytes there (the rest is zeros)   */
    uint64_t file_offset;   /* where the bytes are in the file   */
    uint64_t file_size;     /* how many bytes come from the file */
    unsigned vmm_flags;     /* VMM_WRITE / VMM_EXEC              */
};

struct elf_note {
    uint64_t file_offset;   /* inside the file, checked              */
    uint64_t file_size;     /* 1..ELF_NOTE_MAX                       */
};

struct elf_info {
    uint64_t           entry;
    size_t             segment_count;
    struct elf_segment segments[ELF_MAX_SEGMENTS];
    /* The program header table: where it is in the file, how many
     * entries, and its address in the program's memory if a loaded
     * segment holds it (0: it isn't loaded; the start code gets a copy,
     * abi/program.h's AT_PHDR). */
    uint64_t           phdr_offset;
    uint64_t           phdr_count;
    uint64_t           phdr_address;
    /* The candidate notes for the Kovalen mark (at least one, or the
     * file is refused). Their CONTENTS are checked by elf_marked. */
    size_t             note_count;
    struct elf_note    notes[ELF_MAX_NOTES];
    /* The main stack the program gets, in pages (PLAN.md K232): what
     * its PT_GNU_STACK asks for (the GNU linker's `-z stack-size=N`),
     * rounded up to whole pages and to at least USER_STACK_PAGES; just
     * USER_STACK_PAGES when it asks for nothing. A request above
     * USER_STACK_MAX_PAGES makes the file refused (proc/process.h). */
    uint64_t           stack_pages;
};

/* Validate a program file's structure: header, segments, at least one
 * PT_NOTE inside the file. 0, or -ENOEXEC (with no side effects). Whether
 * it is a Kovalen program is elf_marked's question (the loaders ask it). */
int elf_check(const void *image, size_t size, struct elf_info *info);

/* The same check from the parts a loader reads first, for a file of
 * `file_size` bytes it doesn't hold whole (elf_load_file): its header
 * (elf_header_table says where the program header table is) and then
 * that table. 0, or -ENOEXEC. */
#define ELF_HEADER_SIZE 64
int elf_header_table(const void *header, size_t header_size, uint64_t file_size,
                     uint64_t *table_offset, uint64_t *table_size);
int elf_check_parts(const void *header, size_t header_size, const void *table,
                    size_t table_size, uint64_t file_size, struct elf_info *info);

/* Do these note bytes (one PT_NOTE segment's contents) hold the Kovalen
 * mark - "Kovalen", KOVALEN_NOTE_PROGRAM, an ABI number this kernel
 * runs, with additions it has (abi/program.h)? Every note's sizes are checked; a
 * malformed one ends the walk, and what came before it counts
 * (lib/program_note.h has the rules, shared with the installer). */
bool elf_note_is_kovalen(const void *notes, size_t size);

/* The same, also giving the mark's ABI number and the minor note's M (0
 * without one; both 0 without a mark), from every note of the segment.
 * True only if this kernel runs that version and its additions (K889):
 * a program of the newest version with M above KOVALEN_NOTE_ABI_MINOR is
 * not. Either pointer may be NULL. */
bool elf_note_mark(const void *notes, size_t size, uint32_t *abi_out, uint32_t *minor_out);

/* Does this kernel run programs of version `abi`, additions `minor`? */
bool elf_abi_runs(uint32_t abi, uint32_t minor);

/* Is the checked file `image` (info from elf_check) a Kovalen program this
 * kernel runs? Every PT_NOTE segment is read: marked in one, all marks of
 * one version, and the highest minor note one this kernel has. */
bool elf_marked(const void *image, size_t size, const struct elf_info *info);

/* Check (structure and mark), then create the segments in `p` and copy
 * the program in.
 * Returns 0 with *entry_out set, -ENOEXEC or -ENOMEM. */
int elf_load(struct process *p, const void *image, size_t size, uint64_t *entry_out);

/*
 * Load a program from its open file (proc/elf_file.c; debt K90), the
 * file's writing denied by the caller (exec_policy_open_image) for as
 * long as the program runs. A segment whose address and file offset are
 * page-aligned is MAPPED from the file's page cache: its whole pages
 * shared with every other copy of the program (text and constants read
 * only; data copy-on-write, so each program's writes stay its own); the
 * last, partial page of its file bytes and the zeroes after them (.bss)
 * get the program's own pages, so the file's bytes after the segment
 * never show. Other segments are copied, as elf_load does.
 * The file must carry the Kovalen mark (elf_note_is_kovalen). Returns 0
 * with *info_out filled in, -ENOEXEC, -ENOMEM or a read error.
 */
struct vfs_file;
int elf_load_file(struct process *p, struct vfs_file *file, uint64_t size,
                  struct elf_info *info_out);

#endif
