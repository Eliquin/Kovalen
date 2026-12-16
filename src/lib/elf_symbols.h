/*
 * elf_symbols.h - turn a code address into a function name, for crash
 * reports: "#3 0xffffffff80012345  vfs_open+0x45".
 *
 * WHERE THE NAMES COME FROM
 * An ELF file normally carries a SYMBOL TABLE (.symtab): for every
 * function, its name, start address and size. The loaded program in
 * memory does not include it (it isn't part of any segment), but the
 * FILE still does - and we have the files in memory anyway:
 *   - the kernel: the bootloader hands us kernel.elf as it was on disk
 *     (boot/boot_info.c: the kernel file request); we keep a copy of its
 *     symbol table before that memory is reused;
 *   - user programs: they are boot modules (proc/programs.c), the very
 *     images they were loaded from.
 * So no extra build step, and the names can never belong to a different
 * build than the code they describe.
 *
 * SAFE TO USE WHILE CRASHING
 * Lookups allocate nothing, take no locks and check every offset and size
 * against the file before reading it: a damaged or hostile file gives
 * "not found", never a fault. That makes them usable from panic() and the
 * exception handler. A lookup in a file is a linear scan (a few thousand
 * symbols); the kernel's own are sorted once at boot (G8c) and found by
 * binary search - elf_symbols.c says how a crash during the sort is
 * still answered.
 */
#ifndef LIB_ELF_SYMBOLS_H
#define LIB_ELF_SYMBOLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct elf_symbol {
    const char *name;           /* NOT zero-terminated reliably: use length */
    size_t      name_length;
    uint64_t    start;          /* the function's first address              */
    uint64_t    offset;         /* address - start                           */
};

/*
 * Find the function containing `address` in the ELF file image[0..size).
 * True with *out filled in; false if the file has no symbol table, is
 * malformed, or no function contains the address.
 */
bool elf_symbol_lookup(const void *image, size_t size, uint64_t address,
                       struct elf_symbol *out);

/*
 * Keep the kernel's own symbol table: copy it out of kernel.elf (which
 * the bootloader gave us in memory that gets reclaimed) into pages of
 * our own. Call once, before pmm_reclaim(). Returns the number of
 * functions it names (0: crash reports will show bare addresses).
 */
size_t elf_symbols_keep_kernel(void);

/* The same lookup for the kernel itself (false before
 * elf_symbols_keep_kernel, or if the bootloader didn't give us kernel.elf). */
bool kernel_symbol_lookup(uint64_t address, struct elf_symbol *out);

/* How many functions elf_symbols_keep_kernel() found. */
size_t kernel_symbol_count(void);

/* Is the kernel's sorted table in use (else lookups walk the table)?
 * And the walk itself, for the tests that compare the two. */
bool kernel_symbols_sorted(void);
bool kernel_symbol_lookup_linear(uint64_t address, struct elf_symbol *out);

/*
 * Write "name+0x1a" (or "?" if unknown) for `address` into out[size],
 * using `image` (NULL = the kernel). Always zero-terminates.
 */
void elf_symbol_format(const void *image, size_t image_size, uint64_t address,
                       char *out, size_t size);

#endif
