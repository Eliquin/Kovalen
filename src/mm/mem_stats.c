/*
 * mem_stats.c - the memory summary. See mem_stats.h for what each figure
 * means; the definitions there are the point of this file.
 */
#include "mm/mem_stats.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "boot/boot_info.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* "512 MiB", "1.2 MiB", "640 KiB", "12 bytes" - into out[size]. */
static void format_size(uint64_t bytes, char *out, size_t size)
{
    const uint64_t KiB = 1024, MiB = 1024 * 1024, GiB = MiB * 1024;
    if (bytes >= 10 * GiB)
        ksnprintf(out, size, "%lu GiB", bytes / GiB);
    else if (bytes >= 10 * MiB)
        ksnprintf(out, size, "%lu MiB", bytes / MiB);
    else if (bytes >= MiB)
        ksnprintf(out, size, "%lu.%lu MiB", bytes / MiB, (bytes % MiB) * 10 / MiB);
    else if (bytes >= KiB)
        ksnprintf(out, size, "%lu KiB", bytes / KiB);
    else
        ksnprintf(out, size, "%lu bytes", bytes);
}

void mem_map_summarize(struct mem_map_summary *out)
{
    memset(out, 0, sizeof *out);
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        switch (r->type) {
        case BOOT_MEMORY_USABLE:                 out->usable += r->length;             break;
        case BOOT_MEMORY_BOOTLOADER_RECLAIMABLE: out->bootloader += r->length;         break;
        case BOOT_MEMORY_KERNEL:                 out->kernel_and_modules += r->length; break;
        case BOOT_MEMORY_ACPI_RECLAIMABLE:       out->acpi_tables += r->length;        break;
        case BOOT_MEMORY_ACPI_NVS:               out->acpi_nvs += r->length;           break;
        case BOOT_MEMORY_BAD:                    out->bad += r->length;                break;
        case BOOT_MEMORY_FRAMEBUFFER:            out->framebuffer += r->length;        break;
        case BOOT_MEMORY_RESERVED:
            out->other_reserved += r->length;
            out->other_reserved_areas++;
            break;
        default:                                 out->unknown += r->length;            break;
        }
    }
    /* RAM by the map's own word for it; "reserved", the screen and unknown
     * types are left out on purpose (mostly device ranges, not RAM). */
    out->reported_ram = out->usable + out->bootloader + out->kernel_and_modules +
                        out->acpi_tables + out->acpi_nvs + out->bad;
}

void mem_stats_summary(struct mem_summary *out)
{
    struct mem_map_summary map;
    struct pmm_stats p;
    struct kheap_stats h;
    mem_map_summarize(&map);
    pmm_get_stats(&p);
    kheap_get_stats(&h);
    out->ram_reported = map.reported_ram;
    out->ram_managed = p.total_pages * PAGE_SIZE;
    out->ram_available = p.free_pages * PAGE_SIZE;
    out->ram_peak_used = p.peak_used_pages * PAGE_SIZE;
    out->ram_reserved = map.kernel_and_modules + map.acpi_nvs + map.bad;
    out->ram_reclaimable = p.waiting_pages * PAGE_SIZE + map.acpi_tables;
    out->heap_live = h.live_bytes;
    out->heap_peak = h.peak_bytes;
    out->failed_allocations = p.failed_requests + h.failed_allocations;
}

/* "97.3" of hits out of hits + misses, into out (no floating point). */
static void format_hit_rate(uint64_t hits, uint64_t misses, char *out, size_t size)
{
    uint64_t all = hits + misses;
    uint64_t tenths = all != 0 ? (hits * 1000 + all / 2) / all : 0;
    ksnprintf(out, size, "%lu.%lu%%", tenths / 10, tenths % 10);
}

/* The CPUs' own caches of the page allocator and the heap (pmm.c, kheap.c
 * PER-CPU CACHES; G1b): how often they served an allocation alone, and
 * how often they went to the shared allocator for a batch. For tuning
 * the cache sizes; only in the full summary (`mem`), not in crash
 * reports, which must stay short. */
static void print_cpu_caches(mem_stats_printer print, const char *indent,
                             const struct pmm_stats *p, const struct kheap_stats *h)
{
    char pages[16], heap[16];
    format_hit_rate(p->cpu_cache_hits, p->cpu_cache_misses, pages, sizeof pages);
    format_hit_rate(h->cpu_cache_hits, h->cpu_cache_misses, heap, sizeof heap);
    print("%sCPU caches:    pages %s served (%lu hits, %lu misses; %lu refills, %lu drains)\n",
          indent, pages, p->cpu_cache_hits, p->cpu_cache_misses, p->cpu_cache_refills,
          p->cpu_cache_drains);
    print("%s               heap %s served (%lu hits, %lu misses; %lu refills, %lu drains)\n",
          indent, heap, h->cpu_cache_hits, h->cpu_cache_misses, h->cpu_cache_refills,
          h->cpu_cache_drains);
}

/* The memory-map part of the summary. */
static void print_map(mem_stats_printer print, const char *indent, const struct pmm_stats *p)
{
    struct mem_map_summary m;
    mem_map_summarize(&m);
    char a[24], b[24], c[24];

    format_size(m.reported_ram, a, sizeof a);
    print("%sMemory map:    %s reported as RAM by the firmware (installed RAM may be "
          "a little more)\n", indent, a);
    format_size(p->total_pages * PAGE_SIZE, a, sizeof a);
    format_size(p->free_pages * PAGE_SIZE, b, sizeof b);
    print("%s  managed:     %s by the page allocator; %s available\n", indent, a, b);
    format_size(p->waiting_pages * PAGE_SIZE, a, sizeof a);
    format_size(m.acpi_tables, b, sizeof b);
    print("%s  reclaimable: %s of bootloader data waiting; %s ACPI tables (kept: "
          "power-off needs them)\n", indent, a, b);
    format_size(m.kernel_and_modules, a, sizeof a);
    format_size(m.acpi_nvs, b, sizeof b);
    format_size(m.bad, c, sizeof c);
    print("%s  reserved:    %s kernel and modules, %s firmware storage, %s broken\n",
          indent, a, b, c);
    format_size(m.other_reserved, a, sizeof a);
    format_size(m.framebuffer, b, sizeof b);
    print("%s  not RAM:     %lu other reserved area(s), %s (device and firmware ranges, "
          "mostly not RAM); screen memory %s", indent, m.other_reserved_areas, a, b);
    if (m.unknown > 0) {
        format_size(m.unknown, c, sizeof c);
        print("; %s of unknown type", c);
    }
    print("\n");
}

void mem_stats_print(mem_stats_printer print, const char *indent, bool with_map)
{
    struct pmm_stats p;
    struct kheap_stats h;
    struct vmm_stats v;
    pmm_get_stats(&p);
    kheap_get_stats(&h);
    vmm_get_stats(&v);

    if (with_map)
        print_map(print, indent, &p);

    char total[24], free_[24], used[24], peak[24];
    format_size(p.total_pages * PAGE_SIZE, total, sizeof total);
    format_size(p.free_pages * PAGE_SIZE, free_, sizeof free_);
    format_size((p.total_pages - p.free_pages) * PAGE_SIZE, used, sizeof used);
    format_size(p.peak_used_pages * PAGE_SIZE, peak, sizeof peak);
    print("%sPage allocator: %s managed, %s available; in use %s, peak %s", indent, total,
          free_, used, peak);
    if (p.failed_requests > 0)
        print(", %lu request(s) refused", p.failed_requests);
    print("\n");

    char live[24], asked[24], hpeak[24];
    format_size(h.live_bytes, live, sizeof live);
    format_size(h.live_requested, asked, sizeof asked);
    format_size(h.peak_bytes, hpeak, sizeof hpeak);
    print("%sKernel heap:   %s in %lu objects (%s requested; peak %s), %lu failure(s)\n",
          indent, live, h.live_allocations, asked, hpeak, h.failed_allocations);
    print("%s  by size:    ", indent);
    for (int i = 0; i < KHEAP_CLASS_COUNT; i++)
        print(" %u:%lu", h.class_size[i], h.class_live[i]);
    print("  large:%lu (%lu pages; %lu kept for reuse)\n", h.large_live, h.large_pages,
          h.large_kept_pages);

    print("%sKernel space:  %lu of %lu pages in %lu allocations (with guard pages)\n",
          indent, v.kva_used_pages, v.kva_total_pages, v.kva_allocations);
    if (with_map)
        print_cpu_caches(print, indent, &p, &h);
}
