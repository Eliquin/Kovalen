/*
 * cpu_use.h - how busy the processors are, from the kernel's tick
 * counters (SYS_CPU_STATS: anyone may read them). Shared by the Task
 * Manager (user/programs/taskmgr, its graphs) and the `status` command
 * (K1785), so the two measure the same way.
 */
#ifndef USER_CPU_USE_H
#define USER_CPU_USE_H

#include <stdint.h>

#define CPU_USE_PERMILLE_MAX 1000       /* shares are kept in tenths of a % */

/*
 * The difference between two samples of a processor's counters. Counters
 * are unsigned and only grow, so new - old is right even across a
 * wrap-around (modular arithmetic). What can go wrong:
 *   CPU_DELTA_STALE   no tick at all in between (the counter didn't move:
 *                     a stalled timer, or two samples too close together)
 *   CPU_DELTA_RESET   more ticks than could possibly have happened
 *                     (`max_ticks`): the counter started again - a new
 *                     baseline, not a measurement
 * Only CPU_DELTA_OK fills in a usable delta. Idle is clamped to total, so
 * a damaged sample can never give a negative busy time.
 */
enum cpu_delta_result { CPU_DELTA_OK, CPU_DELTA_STALE, CPU_DELTA_RESET };
struct cpu_delta {
    uint64_t total;
    uint64_t idle;
};
enum cpu_delta_result cpu_delta(uint64_t old_total, uint64_t old_idle, uint64_t new_total,
                                uint64_t new_idle, uint64_t max_ticks, struct cpu_delta *out);
/* How busy, 0..1000 (tenths of a percent), from a delta. */
uint32_t cpu_busy_permille(const struct cpu_delta *d);
/* The most ticks a processor can count in `elapsed_ms` at `per_second`
 * ticks a second, with generous slack (late samples, fast timers). */
uint64_t cpu_max_ticks(uint64_t elapsed_ms, uint32_t per_second);

/*
 * The whole machine's busy share over `sample_ms` (1 to 5000): the
 * counters read, a wait, read again; each processor's ticks compared as
 * cpu_delta does, summed over those that reported (one that stalled or
 * restarted is left out, not counted as 0% or 100%). 0 with *permille
 * (0..1000) and *processors (how many were measured), or an error: the
 * kernel's, -EINVAL for a sample out of range, -EAGAIN when no counter
 * moved in the wait (try a longer one).
 */
#define CPU_USE_SAMPLE_MAX_MS 5000u
int cpu_use_sample(uint32_t sample_ms, uint32_t *permille, uint32_t *processors);

#endif
