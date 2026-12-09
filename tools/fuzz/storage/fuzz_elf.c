/*
 * fuzz_elf.c - fuzz the ELF program loader's checks (proc/elf.c).
 *
 * A program file comes from a disk, maybe from a USB stick (PLAN threat
 * 2), and the kernel reads its header and program headers before anything
 * runs. elf_check must refuse every file whose numbers would make
 * elf_load write outside the program's own part of user memory, read
 * outside the file, or map a page writable and executable. The loader is
 * run against a fake process that checks exactly that for every segment.
 * The Kovalen mark's note parser (elf_note_is_kovalen) is fuzzed too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "proc/elf.h"
#include "proc/process.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/errno.h"
#include "lib/panic.h"

static const uint8_t *image_start;
static size_t image_size;
static uint64_t mapped[ELF_MAX_SEGMENTS][2];
static size_t mapped_count;

int process_map_fixed(struct process *p, uintptr_t start, size_t pages, unsigned flags,
                      enum region_kind kind)
{
    (void)p; (void)kind;
    if (start % PAGE_SIZE || start < USER_IMAGE_START || pages == 0 ||
        pages > (USER_MAP_START - start) / PAGE_SIZE)
        panic("segment mapped outside the program area: %lx + %lu pages",
              (unsigned long)start, (unsigned long)pages);
    if ((flags & VMM_WRITE) && (flags & VMM_EXEC))
        panic("a writable and executable segment");
    for (size_t i = 0; i < mapped_count; i++)
        if (start < mapped[i][1] && mapped[i][0] < start + pages * PAGE_SIZE)
            return -EEXIST;             /* what the real one says: refused */
    if (mapped_count == ELF_MAX_SEGMENTS)
        panic("more segments than elf_check allows");
    mapped[mapped_count][0] = start;
    mapped[mapped_count][1] = start + pages * PAGE_SIZE;
    mapped_count++;
    return 0;
}

int process_write_memory(struct process *p, uintptr_t address, const void *data, size_t size)
{
    (void)p;
    const uint8_t *bytes = data;
    if (bytes < image_start || size > image_size || bytes - image_start > (ptrdiff_t)(image_size - size))
        panic("segment data from outside the file");
    bool inside = false;
    for (size_t i = 0; i < mapped_count; i++)
        if (address >= mapped[i][0] && size <= mapped[i][1] - address)
            inside = true;
    if (!inside)
        panic("segment data written outside its mapping");
    /* Touch every byte, so a bad pointer is caught by the sanitizer. */
    volatile uint8_t sum = 0;
    for (size_t i = 0; i < size; i++)
        sum += bytes[i];
    (void)sum;
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* Exactly the input's size: reading one byte past it is caught. */
    uint8_t *copy = malloc(size ? size : 1);
    if (copy == NULL)
        return 0;
    memcpy(copy, data, size);
    image_start = copy;
    image_size = size;
    mapped_count = 0;
    /* The loader that reads only the header and its table (elf_file.c)
     * must decide exactly as the whole-file check does. */
    struct elf_info whole, parts;
    memset(&whole, 0, sizeof whole);   /* unused entries and padding compare equal */
    memset(&parts, 0, sizeof parts);
    int whole_err = elf_check(copy, size, &whole);
    int parts_err = -ENOEXEC;
    uint64_t table_offset, table_size;
    if (elf_header_table(copy, size < ELF_HEADER_SIZE ? size : ELF_HEADER_SIZE, size,
                         &table_offset, &table_size) == 0)
        parts_err = elf_check_parts(copy, ELF_HEADER_SIZE, copy + table_offset,
                                    (size_t)table_size, size, &parts);
    if (whole_err != parts_err ||
        (whole_err == 0 && memcmp(&whole, &parts, sizeof whole) != 0))
        panic("the two ways of checking an ELF file disagree");
    /* The Kovalen mark's note parser (abi/program.h), on the whole input
     * and on the notes the check found. */
    (void)elf_note_is_kovalen(copy, size);
    if (whole_err == 0)
        (void)elf_marked(copy, size, &whole);
    uint64_t entry;
    if (elf_load(NULL, copy, size, &entry) == 0) {
        bool ok = false;
        for (size_t i = 0; i < mapped_count; i++)
            if (entry >= mapped[i][0] && entry < mapped[i][1])
                ok = true;
        if (!ok)
            panic("the entry point is outside every segment");
    }
    free(copy);
    return 0;
}
