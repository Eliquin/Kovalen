/*
 * elf_file.c - loading a program from its open file (debt K90; see
 * elf_load_file in elf.h). Kept apart from elf.c, whose checks the host
 * fuzzer builds without the file system.
 *
 * Every program used to be read whole into the kernel and copied into
 * its own pages: two copies of a program held two copies of its code,
 * and a big program cost its whole size in RAM before its first
 * instruction. Now the whole pages of a page-aligned segment come from
 * the file's page cache on first touch: text and constants are the same
 * frames in every process running the program, and data pages are copied
 * only when written. Our linker script page-aligns every segment, so in
 * practice everything but each segment's last partial page is mapped.
 *
 * The file can't change under the mapping: exec_policy_open_image denies
 * writing it (-ETXTBSY) until the process's memory is gone, and opens
 * that write are refused while it runs.
 */
#include "proc/elf.h"
#include "lib/program_note.h"
#include "proc/process.h"
#include "fs/vfs.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define COPY_CHUNK (16 * 1024)

/* Read exactly `size` bytes at `offset`: 0, -ENOEXEC (the file is
 * shorter than it said), or the read's error. */
static int read_exact(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    size_t got = 0;
    while (got < size) {
        long n = vfs_pread(file, offset + got, (uint8_t *)buffer + got, size - got);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -ENOEXEC;
        got += (size_t)n;
    }
    return 0;
}

/* Copy `size` bytes of the file at `offset` into p's memory at `address`. */
static int copy_in(struct process *p, struct vfs_file *file, uint64_t offset,
                   uintptr_t address, uint64_t size)
{
    if (size == 0)
        return 0;
    uint8_t *buffer = kmalloc(size < COPY_CHUNK ? (size_t)size : COPY_CHUNK);
    if (buffer == NULL)
        return -ENOMEM;
    int err = 0;
    for (uint64_t done = 0; err == 0 && done < size;) {
        size_t n = size - done < COPY_CHUNK ? (size_t)(size - done) : COPY_CHUNK;
        err = read_exact(file, offset + done, buffer, n);
        if (err == 0)
            err = process_write_memory(p, address + done, buffer, n);
        done += n;
    }
    kfree(buffer);
    return err;
}

static int load_segment(struct process *p, struct vfs_file *file, const struct elf_segment *s)
{
    uint64_t start = ALIGN_DOWN(s->address, PAGE_SIZE);
    uint64_t end = ALIGN_UP(s->address + s->memory_size, PAGE_SIZE);
    uint64_t mapped = 0;                /* bytes from the start, mapped */
    if (IS_ALIGNED(s->address, PAGE_SIZE) && IS_ALIGNED(s->file_offset, PAGE_SIZE))
        mapped = ALIGN_DOWN(s->file_size, PAGE_SIZE);
    if (mapped > 0) {
        int err = process_map_image_file(p, start, mapped / PAGE_SIZE, s->vmm_flags, file,
                                         s->file_offset / PAGE_SIZE);
        if (err < 0)
            return err;
    }
    /* The rest: the program's own zeroed pages, with the file's bytes
     * that don't fill a page (or the whole segment, if not aligned)
     * copied in. */
    if (start + mapped < end) {
        int err = process_map_fixed(p, start + mapped, (end - start - mapped) / PAGE_SIZE,
                                    s->vmm_flags, REGION_IMAGE);
        if (err == 0 && s->file_size > mapped)
            err = copy_in(p, file, s->file_offset + mapped, s->address + mapped,
                          s->file_size - mapped);
        if (err < 0)
            return err;
    }
    return 0;
}

/* Do the note segments, all of them, make this a Kovalen program this
 * kernel runs (lib/program_note.h, as elf_marked)? 0, -ENOEXEC or a read
 * error. */
static int check_mark(struct vfs_file *file, const struct elf_info *info)
{
    uint8_t *buffer = kmalloc(ELF_NOTE_MAX);
    if (buffer == NULL)
        return -ENOMEM;
    struct program_note_scan scan;
    program_note_scan_start(&scan);
    int err = 0;
    for (size_t i = 0; err == 0 && i < info->note_count; i++) {
        const struct elf_note *n = &info->notes[i];
        err = read_exact(file, n->file_offset, buffer, (size_t)n->file_size);
        if (err == 0)
            program_note_scan_segment(&scan, buffer, (size_t)n->file_size);
    }
    kfree(buffer);
    if (err < 0)
        return err;
    return program_note_scan_runs(&scan) ? 0 : -ENOEXEC;
}

int elf_load_file(struct process *p, struct vfs_file *file, uint64_t size,
                  struct elf_info *info_out)
{
    uint8_t header[ELF_HEADER_SIZE];
    if (size < sizeof header)
        return -ENOEXEC;
    int err = read_exact(file, 0, header, sizeof header);
    uint64_t table_offset = 0, table_size = 0;
    if (err == 0)
        err = elf_header_table(header, sizeof header, size, &table_offset, &table_size);
    if (err < 0)
        return err;
    /* At most 64 entries of 56 bytes (elf.c). */
    uint8_t *table = kmalloc((size_t)table_size);
    if (table == NULL)
        return -ENOMEM;
    struct elf_info *info = kmalloc(sizeof *info);
    if (info == NULL) {
        kfree(table);
        return -ENOMEM;
    }
    err = read_exact(file, table_offset, table, (size_t)table_size);
    if (err == 0)
        err = elf_check_parts(header, sizeof header, table, (size_t)table_size, size, info);
    kfree(table);
    if (err == 0)
        err = check_mark(file, info);   /* not a Kovalen program: refused */
    for (size_t i = 0; err == 0 && i < info->segment_count; i++)
        err = load_segment(p, file, &info->segments[i]);
    /* (On failure the caller destroys the half-built process, which
     * frees whatever was already mapped.) */
    if (err == 0)
        *info_out = *info;
    kfree(info);
    if (err == -EEXIST || err == -EINVAL)
        err = -ENOEXEC;
    return err;
}
