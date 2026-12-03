/*
 * mem_stats.h - one place that sums up how the memory is being used, for
 * the `mem` command, for crash reports and for programs (SYS_SYSTEM_INFO).
 *
 *   Physical RAM:  512 MiB managed, 431 MiB free; in use 81 MiB, peak 96 MiB
 *   Kernel heap:   1.2 MiB in 3021 objects (peak 1.9 MiB), 0 failures
 *     by size:     16:812  32:401  64:977  128:301  256:44  512:12  1024:9  large:465
 *   Kernel space:  1203 of 262144 pages in 211 allocations
 *
 * The numbers come from the allocators themselves (pmm, kheap, vmm); each
 * keeps its counters under its own lock and hands out a consistent copy.
 * During a panic they are read WITHOUT those locks (the crash may have
 * happened while one was held): possibly a little stale, never a hang.
 */
#ifndef MM_MEM_STATS_H
#define MM_MEM_STATS_H

#include <stdbool.h>
#include <stdint.h>

/* A printf-like function to print with: kprintf normally, kprintf_unlocked
 * in a crash report. */
typedef void (*mem_stats_printer)(const char *format, ...);

/* Print the summary above, each line starting with `indent`. */
void mem_stats_print(mem_stats_printer print, const char *indent);

/* The headline numbers, in bytes (for programs and the About box). */
struct mem_summary {
    uint64_t ram_total;         /* RAM the kernel manages              */
    uint64_t ram_free;
    uint64_t ram_peak_used;     /* the most in use at once since boot  */
    uint64_t heap_live;         /* kernel heap in use                  */
    uint64_t heap_peak;
    uint64_t failed_allocations;/* page + heap requests refused        */
};
void mem_stats_summary(struct mem_summary *out);

#endif
