/*
 * cpu_use.c - how busy the processors are (cpu_use.h): the Task
 * Manager's counter arithmetic, moved here from its model.c so the
 * `status` command measures the same way (K1785).
 */
#include "kovalen.h"
#include "cpu_use.h"
#include "lib/errno.h"

uint64_t cpu_max_ticks(uint64_t elapsed_ms, uint32_t per_second)
{
    if (per_second == 0)
        per_second = 1000;              /* a nonsense rate: assume the usual */
    /* Twice what the clock allows, plus a second's worth: a sample that
     * came late, or a timer a little fast, must not look like a reset.
     * Only a truly impossible jump (a counter restarted) exceeds this. */
    return elapsed_ms * per_second / 1000 * 2 + per_second;
}

enum cpu_delta_result cpu_delta(uint64_t old_total, uint64_t old_idle, uint64_t new_total,
                                uint64_t new_idle, uint64_t max_ticks, struct cpu_delta *out)
{
    /* Unsigned subtraction is modulo 2^64: if a counter wrapped from near
     * UINT64_MAX to a small number, new - old is still the right number
     * of ticks. A counter that went BACKWARDS (restarted) shows up as an
     * enormous difference instead, which max_ticks catches. */
    uint64_t total = new_total - old_total;
    uint64_t idle = new_idle - old_idle;
    if (total == 0)
        return CPU_DELTA_STALE;
    if (total > max_ticks || idle > max_ticks)
        return CPU_DELTA_RESET;
    if (idle > total)
        idle = total;                   /* can't be idle more than all the time */
    out->total = total;
    out->idle = idle;
    return CPU_DELTA_OK;
}

uint32_t cpu_busy_permille(const struct cpu_delta *d)
{
    if (d->total == 0)
        return 0;
    uint64_t idle = d->idle > d->total ? d->total : d->idle;
    /* Rounded to the nearest tenth of a percent. The operands are at most
     * max_ticks (a few thousand), so * 1000 can't overflow. */
    return (uint32_t)(((d->total - idle) * CPU_USE_PERMILLE_MAX + d->total / 2) / d->total);
}

int cpu_use_sample(uint32_t sample_ms, uint32_t *permille, uint32_t *processors)
{
    static struct cpu_stats before[CPU_STATS_MAX], after[CPU_STATS_MAX];
    if (sample_ms == 0 || sample_ms > CPU_USE_SAMPLE_MAX_MS)
        return -EINVAL;
    long n = cpu_stats(before, CPU_STATS_MAX);
    if (n <= 0)
        return n < 0 ? (int)n : -EIO;
    uint64_t start = uptime_ms();
    int err = sleep_ms(sample_ms);
    if (err < 0)
        return err;
    long m = cpu_stats(after, CPU_STATS_MAX);
    if (m <= 0)
        return m < 0 ? (int)m : -EIO;
    uint64_t elapsed = uptime_ms() - start;
    size_t count = (size_t)(n < m ? n : m);
    if (count > CPU_STATS_MAX)
        count = CPU_STATS_MAX;
    uint64_t sum_total = 0, sum_idle = 0;
    uint32_t measured = 0;
    for (size_t i = 0; i < count; i++) {
        if (before[i].index != after[i].index)
            continue;                   /* the list changed: not this one */
        struct cpu_delta d;
        if (cpu_delta(before[i].total_ticks, before[i].idle_ticks, after[i].total_ticks,
                      after[i].idle_ticks, cpu_max_ticks(elapsed, after[i].ticks_per_second),
                      &d) != CPU_DELTA_OK)
            continue;
        sum_total += d.total;
        sum_idle += d.idle;
        measured++;
    }
    if (measured == 0)
        return -EAGAIN;
    struct cpu_delta all = { .total = sum_total, .idle = sum_idle };
    *permille = cpu_busy_permille(&all);
    *processors = measured;
    return 0;
}
