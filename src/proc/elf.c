/*
 * elf.c - the ELF program loader. See elf.h.
 * (Field names follow the ELF specification, so they can be looked up.)
 */
#include "proc/elf.h"
#include "proc/process.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/errno.h"

/* The file header. */
struct elf64_header {
    uint8_t  e_ident[16];       /* magic "\x7fELF", class, byte order, ...  */
    uint16_t e_type;            /* 2 = executable                           */
    uint16_t e_machine;         /* 62 = x86-64                              */
    uint32_t e_version;
    uint64_t e_entry;           /* where to start running                   */
    uint64_t e_phoff;           /* where the program headers are            */
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;       /* size of one program header               */
    uint16_t e_phnum;           /* how many                                 */
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

/* One program header ("segment"). */
struct elf64_program_header {
    uint32_t p_type;            /* 1 = LOAD: put this in memory             */
    uint32_t p_flags;           /* 1 = execute, 2 = write, 4 = read         */
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

#define ELFCLASS64   2
#define ELFDATA2LSB  1          /* little-endian, like x86 */
#define ET_EXEC      2
#define EM_X86_64    62
#define PT_LOAD      1
#define PT_DYNAMIC   2
#define PT_INTERP    3
#define PF_X         1
#define PF_W         2

/* The file header: an x86-64 executable whose program header table lies
 * inside a file of `size` bytes. Its table's place and size on success. */
static int check_header(const void *header, uint64_t size, uint64_t *table_offset,
                        uint64_t *table_size)
{
    if (size < sizeof(struct elf64_header))
        return -ENOEXEC;
    /* Copy the header out: the image might not be suitably aligned. */
    struct elf64_header h;
    memcpy(&h, header, sizeof h);
    if (memcmp(h.e_ident, "\x7f" "ELF", 4) != 0 || h.e_ident[4] != ELFCLASS64 ||
        h.e_ident[5] != ELFDATA2LSB || h.e_type != ET_EXEC || h.e_machine != EM_X86_64 ||
        h.e_phentsize != sizeof(struct elf64_program_header) ||
        h.e_phnum == 0 || h.e_phnum > 64)
        return -ENOEXEC;

    /* The program header table must lie inside the file. Written so it
     * can't overflow: e_phnum * 56 is small, e_phoff is checked first. */
    uint64_t length = (uint64_t)h.e_phnum * sizeof(struct elf64_program_header);
    if (h.e_phoff > size || length > size - h.e_phoff)
        return -ENOEXEC;
    *table_offset = h.e_phoff;
    *table_size = length;
    return 0;
}

int elf_header_table(const void *header, size_t header_size, uint64_t file_size,
                     uint64_t *table_offset, uint64_t *table_size)
{
    if (header_size < sizeof(struct elf64_header))
        return -ENOEXEC;
    return check_header(header, file_size, table_offset, table_size);
}

/* The segments, from the header and its table (already found inside the
 * file by check_header). */
static int check_segments(const void *header, const uint8_t *table, uint64_t size,
                          struct elf_info *info)
{
    struct elf64_header h;
    memcpy(&h, header, sizeof h);
    info->entry = h.e_entry;
    info->segment_count = 0;
    bool entry_ok = false;

    for (uint16_t i = 0; i < h.e_phnum; i++) {
        struct elf64_program_header ph;
        memcpy(&ph, table + i * sizeof ph, sizeof ph);

        /* Programs that need a "dynamic linker" (shared libraries) are
         * not supported: all our programs are linked statically. */
        if (ph.p_type == PT_INTERP || ph.p_type == PT_DYNAMIC)
            return -ENOEXEC;
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;               /* notes etc.: nothing to load */

        if (info->segment_count == ELF_MAX_SEGMENTS)
            return -ENOEXEC;
        /* The bytes must be inside the file... */
        if (ph.p_filesz > ph.p_memsz || ph.p_offset > size ||
            ph.p_filesz > size - ph.p_offset)
            return -ENOEXEC;
        /* ...and the segment inside the program area of user memory. */
        if (ph.p_vaddr < USER_IMAGE_START || ph.p_vaddr >= USER_MAP_START ||
            ph.p_memsz > USER_MAP_START - ph.p_vaddr)
            return -ENOEXEC;
        /* W^X for programs too: never writable AND executable. */
        if ((ph.p_flags & PF_W) && (ph.p_flags & PF_X))
            return -ENOEXEC;

        struct elf_segment *s = &info->segments[info->segment_count];
        s->address = ph.p_vaddr;
        s->memory_size = ph.p_memsz;
        s->file_offset = ph.p_offset;
        s->file_size = ph.p_filesz;
        s->vmm_flags = ((ph.p_flags & PF_W) ? VMM_WRITE : 0) |
                       ((ph.p_flags & PF_X) ? VMM_EXEC : 0);

        /* Segments may not share a page: each page has ONE set of
         * permissions. (Our linker script page-aligns them.) */
        uint64_t start = ALIGN_DOWN(s->address, PAGE_SIZE);
        uint64_t end = ALIGN_UP(s->address + s->memory_size, PAGE_SIZE);
        for (size_t j = 0; j < info->segment_count; j++) {
            const struct elf_segment *o = &info->segments[j];
            uint64_t o_start = ALIGN_DOWN(o->address, PAGE_SIZE);
            uint64_t o_end = ALIGN_UP(o->address + o->memory_size, PAGE_SIZE);
            if (start < o_end && o_start < end)
                return -ENOEXEC;
        }

        if ((ph.p_flags & PF_X) && h.e_entry >= s->address &&
            h.e_entry < s->address + s->memory_size)
            entry_ok = true;
        info->segment_count++;
    }

    /* The program must start inside its own executable code. */
    if (info->segment_count == 0 || !entry_ok)
        return -ENOEXEC;
    return 0;
}

int elf_check(const void *image, size_t size, struct elf_info *info)
{
    uint64_t table_offset, table_size;
    int err = check_header(image, size, &table_offset, &table_size);
    if (err < 0)
        return err;
    return check_segments(image, (const uint8_t *)image + table_offset, size, info);
}

int elf_check_parts(const void *header, size_t header_size, const void *table,
                    size_t table_size, uint64_t file_size, struct elf_info *info)
{
    uint64_t offset, length;
    int err = elf_header_table(header, header_size, file_size, &offset, &length);
    if (err < 0)
        return err;
    if (table_size != length)
        return -ENOEXEC;
    return check_segments(header, table, file_size, info);
}

int elf_load(struct process *p, const void *image, size_t size, uint64_t *entry_out)
{
    struct elf_info info;
    int err = elf_check(image, size, &info);
    if (err < 0)
        return err;

    for (size_t i = 0; i < info.segment_count; i++) {
        const struct elf_segment *s = &info.segments[i];
        uint64_t start = ALIGN_DOWN(s->address, PAGE_SIZE);
        uint64_t end = ALIGN_UP(s->address + s->memory_size, PAGE_SIZE);
        /* The pages start out zeroed, which also provides the part of the
         * segment beyond file_size (uninitialised variables, ".bss"). */
        err = process_map_fixed(p, start, (end - start) / PAGE_SIZE, s->vmm_flags,
                                REGION_IMAGE);
        if (err == 0 && s->file_size > 0)
            err = process_write_memory(p, s->address,
                                       (const uint8_t *)image + s->file_offset,
                                       s->file_size);
        if (err < 0)
            return err == -EEXIST || err == -EINVAL ? -ENOEXEC : err;
        /* (On failure the caller destroys the half-built process, which
         * frees whatever was already mapped.) */
    }
    *entry_out = info.entry;
    return 0;
}
