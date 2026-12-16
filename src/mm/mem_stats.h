/*
 * mem_stats.h - one place that sums up the memory, for the boot log, the
 * `mem` command, crash reports and programs (SYS_SYSTEM_INFO).
 *
 * FIVE DIFFERENT QUESTIONS
 * "How much RAM is there?" has no single answer, so we never pretend it
 * has. These are kept apart, each with its own name everywhere:
 *
 *   REPORTED   what the firmware's memory map describes as RAM (usable,
 *              bootloader data, kernel and modules, ACPI tables and
 *              storage, broken RAM). Close to, but NOT the same as,
 *              the installed RAM: firmware keeps some RAM for itself in
 *              areas marked plain "reserved" (which also cover device
 *              address ranges, so we can't simply add those in).
 *   MANAGED    the pages the page allocator (mm/pmm.c) hands out: usable
 *              RAM, plus the bootloader's data once it is given back.
 *   AVAILABLE  managed pages free right now.
 *   RESERVED   RAM never managed: the kernel image and its modules, the
 *              firmware's storage (ACPI NVS), broken RAM. Separately, the
 *              map's other reserved areas and the screen's memory, which
 *              are mostly not RAM at all - shown as such, never added to
 *              the RAM figures.
 *   RECLAIMABLE RAM that could become managed: the bootloader's data
 *              (until pmm_reclaim() takes it, early in the boot) and the
 *              ACPI tables (which we KEEP: power-off needs them).
 *
 *   Memory map:    511 MiB reported as RAM by the firmware
 *     managed:     505 MiB by the page allocator; 489 MiB available
 *     reclaimable: 0 bytes of bootloader data waiting; 128 KiB ACPI tables (kept)
 *     reserved:    6.2 MiB kernel and modules, 128 KiB firmware storage
 *     not RAM:     12 other reserved area(s), 264 MiB; screen memory 4 MiB
 *   Page allocator: 505 MiB managed, 489 MiB available; in use 16 MiB, peak 16 MiB
 *   Kernel heap:   1.2 MiB in 3021 objects (peak 1.9 MiB), 0 failures
 *     by size:     16:812  32:401  64:977  128:301  256:44  512:12  1024:9  large:465
 *   Kernel space:  1203 of 262144 pages in 211 allocations
 *   CPU caches:    pages 98.1% served (...hits, misses; refills, drains)
 *                  heap 99.2% served (...)
 *
 * The numbers come from the boot memory map and from the allocators
 * themselves (pmm, kheap, vmm); each keeps its counters under its own lock
 * and hands out a consistent copy. During a panic they are read WITHOUT
 * those locks (the crash may have happened while one was held): possibly
 * a little stale, never a hang.
 */
#ifndef MM_MEM_STATS_H
#define MM_MEM_STATS_H

#include <stdbool.h>
#include <stdint.h>

/* A printf-like function to print with: kprintf normally, kprintf_unlocked
 * in a crash report. */
typedef void (*mem_stats_printer)(const char *format, ...);

/* The firmware's memory map, summed up by kind (bytes). Fixed at boot. */
struct mem_map_summary {
    uint64_t reported_ram;          /* every RAM-type region (see above)    */
    uint64_t usable;                /* free RAM at boot                     */
    uint64_t bootloader;            /* the bootloader's data (reclaimable)  */
    uint64_t kernel_and_modules;    /* our image and the boot files         */
    uint64_t acpi_tables;           /* ACPI reclaimable (we keep it)        */
    uint64_t acpi_nvs;              /* firmware storage: never touched      */
    uint64_t bad;                   /* broken RAM                           */
    uint64_t other_reserved;        /* plain "reserved": mostly NOT RAM     */
    uint64_t other_reserved_areas;  /* how many such areas                  */
    uint64_t framebuffer;           /* the screen's memory                  */
    uint64_t unknown;               /* types we don't know                  */
};
void mem_map_summarize(struct mem_map_summary *out);

/*
 * Print the summary above, each line starting with `indent`. With
 * `with_map`, the memory-map lines and the CPU caches' counters too
 * (crash reports leave them out: they must stay short).
 */
void mem_stats_print(mem_stats_printer print, const char *indent, bool with_map);

/* The headline numbers, in bytes (for programs and the About box). */
struct mem_summary {
    uint64_t ram_reported;      /* REPORTED as RAM by the firmware's map  */
    uint64_t ram_managed;       /* MANAGED by the page allocator          */
    uint64_t ram_available;     /* AVAILABLE: managed and free now        */
    uint64_t ram_peak_used;     /* the most managed RAM in use at once    */
    uint64_t ram_reserved;      /* RESERVED RAM: kernel, firmware, broken */
    uint64_t ram_reclaimable;   /* RECLAIMABLE: bootloader data waiting + ACPI tables */
    uint64_t heap_live;         /* kernel heap in use                     */
    uint64_t heap_peak;
    uint64_t failed_allocations;/* page + heap requests refused           */
};
void mem_stats_summary(struct mem_summary *out);

#endif
