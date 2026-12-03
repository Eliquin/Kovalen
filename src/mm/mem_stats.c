/*
 * mem_stats.c - the memory summary. See mem_stats.h.
 */
#include "mm/mem_stats.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"

/* "512 MiB", "1.2 MiB", "640 KiB", "12 bytes" - into out[size]. */
static void format_size(uint64_t bytes, char *out, size_t size)
{
    const uint64_t KiB = 1024, MiB = 1024 * 1024;
    if (bytes >= 10 * MiB)
        ksnprintf(out, size, "%lu MiB", bytes / MiB);
    else if (bytes >= MiB)
        ksnprintf(out, size, "%lu.%lu MiB", bytes / MiB, (bytes % MiB) * 10 / MiB);
    else if (bytes >= KiB)
        ksnprintf(out, size, "%lu KiB", bytes / KiB);
    else
        ksnprintf(out, size, "%lu bytes", bytes);
}

void mem_stats_summary(struct mem_summary *out)
{
    struct pmm_stats p;
    struct kheap_stats h;
    pmm_get_stats(&p);
    kheap_get_stats(&h);
    out->ram_total = p.total_pages * PAGE_SIZE;
    out->ram_free = p.free_pages * PAGE_SIZE;
    out->ram_peak_used = p.peak_used_pages * PAGE_SIZE;
    out->heap_live = h.live_bytes;
    out->heap_peak = h.peak_bytes;
    out->failed_allocations = p.failed_requests + h.failed_allocations;
}

void mem_stats_print(mem_stats_printer print, const char *indent)
{
    struct pmm_stats p;
    struct kheap_stats h;
    struct vmm_stats v;
    pmm_get_stats(&p);
    kheap_get_stats(&h);
    vmm_get_stats(&v);

    char total[24], free_[24], used[24], peak[24];
    format_size(p.total_pages * PAGE_SIZE, total, sizeof total);
    format_size(p.free_pages * PAGE_SIZE, free_, sizeof free_);
    format_size((p.total_pages - p.free_pages) * PAGE_SIZE, used, sizeof used);
    format_size(p.peak_used_pages * PAGE_SIZE, peak, sizeof peak);
    print("%sPhysical RAM:  %s managed, %s free; in use %s, peak %s", indent, total, free_,
          used, peak);
    if (p.failed_requests > 0)
        print(", %lu request(s) refused", p.failed_requests);
    print("\n");

    char live[24], hpeak[24];
    format_size(h.live_bytes, live, sizeof live);
    format_size(h.peak_bytes, hpeak, sizeof hpeak);
    print("%sKernel heap:   %s in %lu objects (peak %s), %lu failure(s)\n", indent, live,
          h.live_allocations, hpeak, h.failed_allocations);
    print("%s  by size:    ", indent);
    for (int i = 0; i < KHEAP_CLASS_COUNT; i++)
        print(" %u:%lu", h.class_size[i], h.class_live[i]);
    print("  large:%lu (%lu pages)\n", h.large_live, h.large_pages);

    print("%sKernel space:  %lu of %lu pages in %lu allocations (with guard pages)\n",
          indent, v.kva_used_pages, v.kva_total_pages, v.kva_allocations);
}
