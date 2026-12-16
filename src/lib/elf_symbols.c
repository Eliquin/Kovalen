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
 *
 * SORTED ONCE (G8c). A lookup used to walk all of the kernel's ~7,000
 * symbols - about 150 us under QEMU per address, paid by every frame of
 * a crash report, every sample the profiler names and every watchdog
 * report. Now, once the table is copied, the functions are also put in
 * an array of their own sorted by start address (heap sort: in place,
 * no recursion, no allocation besides the array's pages), and a lookup is
 * a binary search plus a short walk back.
 *
 * The crash path stays as it was: no allocation, no lock, every index
 * checked. The sorted array is published with a release store once it
 * is complete, and a lookup that comes before that (a crash during the
 * sort, or a lookup on another CPU meanwhile) uses the linear walk over
 * the copied table, which is published first.
 */
static struct symtab kernel_table;
static size_t kernel_functions;

struct sorted_symbol {
    uint64_t start;
    uint64_t size;                      /* 0: unknown                      */
    uint32_t name;                      /* offset in kernel_table.strings  */
    uint32_t order;                     /* its place in the ELF table      */
};
static struct sorted_symbol *sorted;   /* NULL until complete (atomic)    */
static size_t sorted_count;            /* set before `sorted` is published */
static uint64_t sorted_span;           /* the widest function, at least
                                        * UNSIZED_FUNCTION_SPAN             */

/* a before b: by start, then by place in the table (the linear walk's
 * tie-break is the table's order). */
static bool sorted_before(const struct sorted_symbol *a, const struct sorted_symbol *b)
{
    return a->start < b->start || (a->start == b->start && a->order < b->order);
}

static void sift_down(struct sorted_symbol *v, size_t root, size_t count)
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= count)
            return;
        if (child + 1 < count && sorted_before(&v[child], &v[child + 1]))
            child++;
        if (!sorted_before(&v[root], &v[child]))
            return;
        struct sorted_symbol t = v[root];
        v[root] = v[child];
        v[child] = t;
        root = child;
    }
}

static void heap_sort(struct sorted_symbol *v, size_t count)
{
    if (count < 2)
        return;
    for (size_t i = count / 2; i-- > 0;)
        sift_down(v, i, count);
    for (size_t end = count - 1; end > 0; end--) {
        struct sorted_symbol t = v[0];
        v[0] = v[end];
        v[end] = t;
        sift_down(v, 0, end);
    }
}

/* Build the sorted array from the copied table; false (and nothing
 * published: lookups keep walking) if its pages can't be had. */
static bool sort_kernel_table(size_t functions)
{
    if (functions == 0)
        return false;
    size_t pages = (functions * sizeof(struct sorted_symbol) + PAGE_SIZE - 1) / PAGE_SIZE;
    phys_addr_t copy = pmm_alloc_pages(pages);
    if (copy == PHYS_NULL)
        return false;
    struct sorted_symbol *v = phys_to_virt(copy);
    size_t n = 0;
    uint64_t span = UNSIZED_FUNCTION_SPAN;
    for (size_t i = 0; i < kernel_table.count && n < functions; i++) {
        struct elf64_symbol sym;
        memcpy(&sym, kernel_table.symbols + i * sizeof sym, sizeof sym);
        if (!names_code(&sym, kernel_table.strings_size) || i > UINT32_MAX)
            continue;
        v[n++] = (struct sorted_symbol){ sym.st_value, sym.st_size, sym.st_name, (uint32_t)i };
        if (sym.st_size > span)
            span = sym.st_size;
    }
    heap_sort(v, n);
    sorted_count = n;
    sorted_span = span;
    __atomic_store_n(&sorted, v, __ATOMIC_RELEASE);
    return true;
}

/*
 * The same answer as table_lookup's walk, from the sorted array: the
 * candidates are the functions starting at or below the address and
 * holding it (a sized one within its size, an unsized one within
 * UNSIZED_FUNCTION_SPAN); a sized one beats an unsized one, then the
 * nearest start, then the earlier in the table. Every candidate starts
 * within sorted_span below the address, so the walk back from the last
 * start <= address stops there.
 */
static bool sorted_lookup(const struct sorted_symbol *v, size_t count, uint64_t address,
                          struct elf_symbol *out)
{
    /* The first entry starting above the address. */
    size_t low = 0, high = count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (v[mid].start <= address)
            low = mid + 1;
        else
            high = mid;
    }
    const struct sorted_symbol *best = NULL;
    for (size_t i = low; i-- > 0;) {
        const struct sorted_symbol *s = &v[i];
        if (address - s->start >= sorted_span)
            break;                      /* nothing further back can hold it */
        uint64_t span = s->size != 0 ? s->size : UNSIZED_FUNCTION_SPAN;
        if (address - s->start >= span)
            continue;
        /* Walking back: starts only fall, and among equal starts the
         * earlier in the table comes later - so a later find wins ties. */
        if (best == NULL || (s->size != 0 && best->size == 0) ||
            ((s->size != 0) == (best->size != 0) && s->start == best->start))
            best = s;
    }
    if (best == NULL || best->name >= kernel_table.strings_size)
        return false;
    out->name = kernel_table.strings + best->name;
    size_t max = kernel_table.strings_size - best->name, length = 0;
    while (length < max && out->name[length] != '\0')
        length++;
    out->name_length = length;
    out->start = best->start;
    out->offset = address - best->start;
    return length > 0;
}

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
    kernel_table.count = t.count;
    kernel_table.strings = (const char *)to + symbols_bytes;
    kernel_table.strings_size = t.strings_size;
    kernel_functions = functions;
    /* The table complete before its pointer is seen: the linear walk. */
    __atomic_store_n(&kernel_table.symbols, to, __ATOMIC_RELEASE);
    if (!sort_kernel_table(functions))
        kprintf("Symbols: no memory to sort them; crash reports look names up "
                "the slow way\n");
    return functions;
}

bool kernel_symbol_lookup(uint64_t address, struct elf_symbol *out)
{
    const struct sorted_symbol *v = __atomic_load_n(&sorted, __ATOMIC_ACQUIRE);
    if (v != NULL)
        return sorted_lookup(v, sorted_count, address, out);
    const uint8_t *symbols = __atomic_load_n(&kernel_table.symbols, __ATOMIC_ACQUIRE);
    return symbols != NULL && table_lookup(&kernel_table, address, out);
}

bool kernel_symbol_lookup_linear(uint64_t address, struct elf_symbol *out)
{
    const uint8_t *symbols = __atomic_load_n(&kernel_table.symbols, __ATOMIC_ACQUIRE);
    return symbols != NULL && table_lookup(&kernel_table, address, out);
}

size_t kernel_symbol_count(void)
{
    return kernel_functions;
}

bool kernel_symbols_sorted(void)
{
    return __atomic_load_n(&sorted, __ATOMIC_ACQUIRE) != NULL;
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
