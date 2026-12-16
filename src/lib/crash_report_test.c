/*
 * crash_report_test.c - tests for the pieces crash reports are made of:
 * function names from ELF symbol tables (lib/elf_symbols.h), the "what
 * kind of address is this" decoder (lib/crash_report.h) and the memory
 * statistics (mm/mem_stats.h). A crash report that is wrong or crashes
 * itself is worse than none, so these run on every test boot.
 */
#include "test/ktest.h"
#include "lib/elf_symbols.h"
#include "lib/crash_report.h"
#include "lib/string.h"
#include "mm/mem_stats.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "proc/programs.h"

/* A function with a known name, to look up. noinline: it must exist. */
__attribute__((noinline)) static int crash_report_test_marker(int x)
{
    __asm__ volatile("" ::: "memory");
    return x * 3 + 1;
}

static bool name_is(const struct elf_symbol *s, const char *expected)
{
    return s->name_length == strlen(expected) &&
           memcmp(s->name, expected, s->name_length) == 0;
}

KTEST(kernel_symbols_name_kernel_functions)
{
    KCHECK(kernel_symbol_count() > 100);

    struct elf_symbol s;
    uint64_t address = (uint64_t)&crash_report_test_marker + 2;
    KCHECK(crash_report_test_marker(1) == 4);
    KCHECK(kernel_symbol_lookup(address, &s));
    KCHECK(name_is(&s, "crash_report_test_marker"));
    KCHECK_EQ(s.offset, 2);
    KCHECK_EQ(s.start, (uint64_t)&crash_report_test_marker);

    /* The formatted form, as stack traces print it. */
    char text[96];
    elf_symbol_format(NULL, 0, address, text, sizeof text);
    KCHECK_STR_EQ(text, "crash_report_test_marker+0x2");

    /* Not code: no name, and the format says so. */
    KCHECK(!kernel_symbol_lookup(0x1000, &s));
    elf_symbol_format(NULL, 0, 0x1000, text, sizeof text);
    KCHECK_STR_EQ(text, "?");
}

KTEST(elf_symbols_reject_damaged_files)
{
    struct elf_symbol s;
    /* Nothing, too short, not ELF: never found, never a fault. */
    KCHECK(!elf_symbol_lookup(NULL, 0, 0x401000, &s));
    static const uint8_t tiny[16] = { 0x7f, 'E', 'L', 'F', 2 };
    KCHECK(!elf_symbol_lookup(tiny, sizeof tiny, 0x401000, &s));
    static uint8_t junk[512];
    memset(junk, 0xA5, sizeof junk);
    KCHECK(!elf_symbol_lookup(junk, sizeof junk, 0x401000, &s));

    /* A real program, cut short: its section table is gone. */
    const void *image;
    size_t size;
    KCHECK(program_find("hello", &image, &size));
    KCHECK(!elf_symbol_lookup(image, 256, 0x401000, &s));
}

KTEST(elf_symbols_name_user_program_functions)
{
    const void *image;
    size_t size;
    KCHECK(program_find("hello", &image, &size));
    /* User programs are built with symbols; their entry is _start (an
     * assembly label in crt0.asm: a symbol without a type). */
    struct elf_symbol s;
    const uint8_t *bytes = image;
    uint64_t entry;
    memcpy(&entry, bytes + 24, sizeof entry);     /* e_entry */
    KCHECK(elf_symbol_lookup(image, size, entry, &s));
    KCHECK(name_is(&s, "_start"));
    KCHECK_EQ(s.offset, 0);
}

KTEST(crash_reports_describe_addresses)
{
    char text[128];
    crash_describe_address(0x14, text, sizeof text);
    KCHECK(strstr(text, "NULL pointer") != NULL);
    crash_describe_address(0x0000000000401000ull, text, sizeof text);
    KCHECK(strstr(text, "user memory") != NULL);
    crash_describe_address(0x0000900000000000ull, text, sizeof text);
    KCHECK(strstr(text, "canonical") != NULL);
    crash_describe_address((uint64_t)&crash_report_test_marker, text, sizeof text);
    KCHECK(strstr(text, "crash_report_test_marker") != NULL);
    crash_describe_address((uint64_t)phys_to_virt(0x100000), text, sizeof text);
    KCHECK(strstr(text, "direct map") != NULL);

    /* A heap block lives in the kernel allocation area. */
    void *block = kmalloc(3 * PAGE_SIZE);
    KCHECK(block != NULL);
    crash_describe_address((uint64_t)block, text, sizeof text);
    kfree(block);
    KCHECK(strstr(text, "allocation area") != NULL);
}

KTEST(memory_statistics_track_peaks_and_classes)
{
    struct kheap_stats before, during, after;
    kheap_get_stats(&before);
    void *small[10];
    for (int i = 0; i < 10; i++) {
        small[i] = kmalloc(40);                 /* the 64-byte class */
        KCHECK(small[i] != NULL);
    }
    void *large = kmalloc(64 * 1024);
    KCHECK(large != NULL);
    kheap_get_stats(&during);
    for (int i = 0; i < 10; i++)
        kfree(small[i]);
    kfree(large);
    kheap_get_stats(&after);

    KCHECK_EQ(during.class_size[2], 64);
    KCHECK_EQ(during.class_live[2], before.class_live[2] + 10);
    KCHECK_EQ(during.large_live, before.large_live + 1);
    KCHECK(during.peak_bytes >= during.live_bytes);
    /* Freed: the counts drop back, the peak stays. */
    KCHECK_EQ(after.class_live[2], before.class_live[2]);
    KCHECK_EQ(after.large_live, before.large_live);
    KCHECK(after.peak_bytes >= during.live_bytes);

    struct mem_summary m;
    mem_stats_summary(&m);
    KCHECK(m.ram_managed > 0 && m.ram_available <= m.ram_managed);
    KCHECK(m.ram_peak_used >= m.ram_managed - m.ram_available);
    /* The page allocator manages only RAM the map reports; the kernel image
     * is reserved RAM; nothing is counted twice. */
    KCHECK(m.ram_managed + m.ram_reserved <= m.ram_reported);

    struct mem_map_summary map;
    mem_map_summarize(&map);
    KCHECK_EQ(map.reported_ram, m.ram_reported);
    KCHECK(map.kernel_and_modules > 0);
    KCHECK_EQ(map.reported_ram, map.usable + map.bootloader + map.kernel_and_modules +
                                map.acpi_tables + map.acpi_nvs + map.bad);
    KCHECK(m.heap_peak >= m.heap_live);
}

/* G8c: the kernel's symbols are sorted at boot, and the binary search
 * gives exactly what the walk over the whole table gives - same name,
 * same start - for addresses all over the kernel's code (every 61st
 * byte: inside functions, at their starts, between them), and for
 * addresses outside it (none). */
extern const char __kernel_text_start[], __kernel_text_end[];

KTEST(kernel_symbols_sorted_lookup_matches_the_walk)
{
    KCHECK(kernel_symbols_sorted());
    uint64_t start = (uint64_t)__kernel_text_start, end = (uint64_t)__kernel_text_end;
    unsigned checked = 0, differ = 0, found = 0;
    for (uint64_t address = start; address < end; address += 61) {
        struct elf_symbol fast, slow;
        bool a = kernel_symbol_lookup(address, &fast);
        bool b = kernel_symbol_lookup_linear(address, &slow);
        checked++;
        found += a ? 1 : 0;
        if (a != b || (a && (fast.start != slow.start || fast.name != slow.name ||
                             fast.name_length != slow.name_length || fast.offset != slow.offset)))
            differ++;
        /* The walk costs ~150 us a time under QEMU: a sample of the
         * kernel is enough, spread over all of it. */
        if (checked > 4000)
            address += 61 * 7;
    }
    KCHECK_EQ(differ, 0);
    KCHECK(found > checked / 2);
    struct elf_symbol s;
    KCHECK(!kernel_symbol_lookup(0, &s));
    KCHECK(!kernel_symbol_lookup(start - 1, &s) || s.start < start);
    KCHECK(!kernel_symbol_lookup(UINT64_MAX, &s));
}
