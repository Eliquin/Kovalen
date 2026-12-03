/*
 * elf_symbols.c - function names from an ELF file's symbol table.
 * See elf_symbols.h. Field names follow the ELF specification.
 */
#include "lib/elf_symbols.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "boot/boot_info.h"
#include "mm/memory.h"
#include "mm/pmm.h"

struct elf64_header {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf64_section {
    uint32_t sh_name, sh_type;
    uint64_t sh_flags, sh_addr, sh_offset, sh_size;
    uint32_t sh_link, sh_info;
    uint64_t sh_addralign, sh_entsize;
};

struct elf64_symbol {
    uint32_t st_name;           /* offset of the name in the string table */
    uint8_t  st_info;           /* low 4 bits: type (2 = function)        */
    uint8_t  st_other;
    uint16_t st_shndx;          /* 0 = undefined                          */
    uint64_t st_value;          /* the address                            */
    uint64_t st_size;           /* bytes of code (0 = unknown)            */
};

#define SHT_SYMTAB 2
#define STT_NOTYPE 0
#define STT_FUNC   2
#define STB_GLOBAL 1
/* A function of unknown size "contains" at most this many bytes after its
 * start - beyond that, guessing would name the wrong function. */
#define UNSIZED_FUNCTION_SPAN 4096

/* Is [offset, offset + length) inside a file of `size` bytes? */
static bool in_file(uint64_t offset, uint64_t length, size_t size)
{
    return offset <= size && length <= size - offset;
}

/* The symbol table and its string table, checked; false if missing/bad. */
struct symtab {
    const uint8_t *symbols;     /* the entries                           */
    size_t         count;
    const char    *strings;     /* the names                             */
    size_t         strings_size;
};

static bool find_symtab(const void *image, size_t size, struct symtab *t)
{
    const uint8_t *bytes = image;
    if (image == NULL || size < sizeof(struct elf64_header))
        return false;
    struct elf64_header h;
    memcpy(&h, bytes, sizeof h);        /* the image may be unaligned */
    if (memcmp(h.e_ident, "\x7f" "ELF", 4) != 0 || h.e_ident[4] != 2 ||
        h.e_shentsize != sizeof(struct elf64_section) || h.e_shnum == 0 ||
        !in_file(h.e_shoff, (uint64_t)h.e_shnum * sizeof(struct elf64_section), size))
        return false;

    for (unsigned i = 0; i < h.e_shnum; i++) {
        struct elf64_section s;
        memcpy(&s, bytes + h.e_shoff + i * sizeof s, sizeof s);
        if (s.sh_type != SHT_SYMTAB || s.sh_entsize != sizeof(struct elf64_symbol) ||
            !in_file(s.sh_offset, s.sh_size, size) || s.sh_link >= h.e_shnum)
            continue;
        struct elf64_section str;
        memcpy(&str, bytes + h.e_shoff + s.sh_link * sizeof str, sizeof str);
        if (!in_file(str.sh_offset, str.sh_size, size) || str.sh_size == 0)
            continue;
        t->symbols = bytes + s.sh_offset;
        t->count = s.sh_size / sizeof(struct elf64_symbol);
        t->strings = (const char *)bytes + str.sh_offset;
        t->strings_size = str.sh_size;
        return true;
    }
    return false;
}

/*
 * Is this symbol a piece of code we can name? C functions are STT_FUNC;
 * functions written in assembly (crt0's _start, the interrupt stubs) are
 * often plain global labels (STT_NOTYPE). Section 0 means undefined.
 */
static bool names_code(const struct elf64_symbol *s, size_t strings_size)
{
    unsigned type = s->st_info & 0xF, binding = s->st_info >> 4;
    return s->st_shndx != 0 && s->st_name < strings_size && s->st_name != 0 &&
           (type == STT_FUNC || (type == STT_NOTYPE && binding == STB_GLOBAL));
}

static bool table_lookup(const struct symtab *t, uint64_t address, struct elf_symbol *out)
{
    /* The best match: a function whose range holds the address; among
     * those of unknown size, the closest start below it. */
    bool found = false;
    struct elf64_symbol best = { 0 };
    for (size_t i = 0; i < t->count; i++) {
        struct elf64_symbol s;
        memcpy(&s, t->symbols + i * sizeof s, sizeof s);
        if (!names_code(&s, t->strings_size) || s.st_value > address)
            continue;
        uint64_t span = s.st_size != 0 ? s.st_size : UNSIZED_FUNCTION_SPAN;
        if (address - s.st_value >= span)
            continue;
        /* Prefer a sized symbol, then the nearest start. */
        if (!found || (s.st_size != 0 && best.st_size == 0) ||
            ((s.st_size != 0) == (best.st_size != 0) && s.st_value > best.st_value)) {
            best = s;
            found = true;
        }
    }
    if (!found)
        return false;

    out->name = t->strings + best.st_name;
    size_t max = t->strings_size - best.st_name;
    size_t length = 0;
    while (length < max && out->name[length] != '\0')
        length++;
    out->name_length = length;
    out->start = best.st_value;
    out->offset = address - best.st_value;
    return length > 0;
}

bool elf_symbol_lookup(const void *image, size_t size, uint64_t address,
                       struct elf_symbol *out)
{
    struct symtab t;
    return find_symtab(image, size, &t) && table_lookup(&t, address, out);
}

/* ------------------------------------------------- the kernel's table -- */

/*
 * The bootloader's copy of kernel.elf lives in "bootloader reclaimable"
 * memory, which pmm_reclaim() hands out again early in the boot. So we
 * copy just the two parts we need - the symbol table and its names - into
 * pages of our own first, and only ever read that copy.
 */
static struct symtab kernel_table;
static size_t kernel_functions;

size_t elf_symbols_keep_kernel(void)
{
    const struct boot_info *b = boot_info();
    struct symtab t;
    if (b->kernel_file_size == 0 ||
        !find_symtab(phys_to_virt(b->kernel_file_physical), b->kernel_file_size, &t))
        return 0;

    size_t symbols_bytes = t.count * sizeof(struct elf64_symbol);
    size_t pages = (symbols_bytes + t.strings_size + PAGE_SIZE - 1) / PAGE_SIZE;
    phys_addr_t copy = pmm_alloc_pages(pages);
    if (copy == PHYS_NULL)
        return 0;
    uint8_t *to = phys_to_virt(copy);
    memcpy(to, t.symbols, symbols_bytes);
    memcpy(to + symbols_bytes, t.strings, t.strings_size);

    size_t functions = 0;
    for (size_t i = 0; i < t.count; i++) {
        struct elf64_symbol s;
        memcpy(&s, to + i * sizeof s, sizeof s);
        if (names_code(&s, t.strings_size))
            functions++;
    }
    kernel_table.symbols = to;
    kernel_table.count = t.count;
    kernel_table.strings = (const char *)to + symbols_bytes;
    kernel_table.strings_size = t.strings_size;
    kernel_functions = functions;
    return functions;
}

bool kernel_symbol_lookup(uint64_t address, struct elf_symbol *out)
{
    return kernel_table.symbols != NULL && table_lookup(&kernel_table, address, out);
}

size_t kernel_symbol_count(void)
{
    return kernel_functions;
}

void elf_symbol_format(const void *image, size_t image_size, uint64_t address,
                       char *out, size_t size)
{
    struct elf_symbol sym;
    bool found = image == NULL ? kernel_symbol_lookup(address, &sym)
                               : elf_symbol_lookup(image, image_size, address, &sym);
    if (!found) {
        ksnprintf(out, size, "?");
        return;
    }
    /* %.*s: the name is not zero-terminated for us. */
    int length = sym.name_length > 64 ? 64 : (int)sym.name_length;
    ksnprintf(out, size, "%.*s+0x%lx", length, sym.name, sym.offset);
}
