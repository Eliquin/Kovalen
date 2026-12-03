/*
 * sample.c - measuring: once a second, ask the kernel how things are and
 * turn the answers into the tables and histories the pages draw.
 *
 * Three system calls, each answered from a consistent snapshot:
 *   SYS_PROCESS_LIST  every program: name, memory, handles, CPU time...
 *   SYS_CPU_STATS     every processor's tick counters (total and idle)
 *   SYS_SYSTEM_INFO   memory: managed, available, kernel heap...
 *
 * The kernel only gives COUNTERS that grow; percentages need two samples
 * (taskmgr.h explains why). So the previous sample is kept, and each new
 * one is compared with it. Each of the three keeps its own baseline and
 * its own time stamp: if one call fails for a while (say the kernel is out
 * of memory for a moment), the others carry on, and when it works again
 * its next percentage covers the real time since its last good sample.
 *
 * Nothing here allocates memory: every buffer is a static array sized by
 * the kernel's limits, so sampling can't fail for lack of memory in this
 * program - only the kernel's answer can be an error, which is recorded
 * for the window to show while the old numbers stay up.
 */
#include "taskmgr.h"

/* The raw answers (static: 32 KiB is too much for the stack). */
static struct process_entry raw_list[PROCESS_LIST_MAX];
static struct cpu_stats     raw_cpus[CPU_STATS_MAX];

/* When each kind was last read successfully (0 = never). */
static uint64_t list_ms, cpus_ms;

/* ------------------------------------------------------------ programs -- */

static void sample_programs(struct monitor *m, uint64_t now)
{
    long n = process_list(raw_list, PROCESS_LIST_MAX);
    if (n < 0) {
        m->list_error = (int)n;         /* keep showing the last good list */
        return;
    }
    m->list_error = 0;
    if (n > PROCESS_LIST_MAX)
        n = PROCESS_LIST_MAX;           /* never, but never trust a count */

    /* The current table becomes the baseline for CPU %. */
    bool have_old = list_ms != 0;
    memcpy(m->old_rows, m->rows, m->row_count * sizeof m->rows[0]);
    m->old_count = m->row_count;

    m->running = 0;
    m->threads = 0;
    for (long i = 0; i < n; i++) {
        const struct process_entry *e = &raw_list[i];
        struct proc_row *r = &m->rows[i];
        r->pid = e->pid;
        r->parent_pid = e->parent_pid;
        /* The kernel terminates names, but a program never relies on
         * another party for that: copy with a guaranteed terminator. */
        memcpy(r->name, e->name, sizeof r->name);
        r->name[sizeof r->name - 1] = '\0';
        r->finished = e->state == PROCESS_ENTRY_FINISHED;
        r->exit_code = e->exit_code;
        r->flags = e->flags;
        r->memory_bytes = e->memory_bytes;
        r->threads = e->threads;
        r->handles = e->handles;
        r->cpu_time_ms = e->cpu_time_ms;
        r->start_ms = e->start_ms;
        if (!r->finished)
            m->running++;
        m->threads += e->threads;
    }
    m->row_count = (size_t)n;
    m->list_full = n >= PROCESS_LIST_MAX;

    uint32_t cpus = m->cpu_count > 0 ? (uint32_t)m->cpu_count : 1;
    rows_compute_cpu(m->rows, m->row_count, have_old ? m->old_rows : NULL, m->old_count,
                     have_old ? now - list_ms : 0, cpus);
    list_ms = now;
}

/* ---------------------------------------------------------- processors -- */

/* Did the set of processors change (one came online)? Then the old
 * counters can't be compared position by position. */
static bool same_processors(const struct monitor *m, size_t count)
{
    if (count != m->old_cpu_count)
        return false;
    for (size_t i = 0; i < count; i++)
        if (raw_cpus[i].index != m->old_cpus[i].index)
            return false;
    return true;
}

static void sample_processors(struct monitor *m, uint64_t now)
{
    long n = cpu_stats(raw_cpus, CPU_STATS_MAX);
    if (n <= 0) {
        /* No answer: the graphs keep moving with the last values, so time
         * on the screen stays honest; the window shows the error. */
        m->cpu_error = n < 0 ? (int)n : -EIO;
        if (cpus_ms != 0) {
            for (size_t i = 0; i < m->cpu_count; i++)
                ring_push(&m->cpu_history[i], m->cpu_permille[i]);
            ring_push(&m->total_history, m->total_permille);
        }
        return;
    }
    m->cpu_error = 0;
    size_t count = (size_t)n > CPU_STATS_MAX ? CPU_STATS_MAX : (size_t)n;

    bool comparable = cpus_ms != 0 && same_processors(m, count);
    if (!comparable) {
        /* A new baseline. Nothing to measure yet: no history either, the
         * graphs start filling from the next sample. */
        for (size_t i = 0; i < CPU_STATS_MAX; i++) {
            ring_clear(&m->cpu_history[i]);
            m->cpu_permille[i] = 0;
        }
        ring_clear(&m->total_history);
        m->total_permille = 0;
    } else {
        uint64_t elapsed = now - cpus_ms;
        uint64_t sum_total = 0, sum_idle = 0;
        for (size_t i = 0; i < count; i++) {
            struct cpu_delta d;
            enum cpu_delta_result result = cpu_delta(
                m->old_cpus[i].total_ticks, m->old_cpus[i].idle_ticks,
                raw_cpus[i].total_ticks, raw_cpus[i].idle_ticks,
                cpu_max_ticks(elapsed, raw_cpus[i].ticks_per_second), &d);
            if (result == CPU_DELTA_OK) {
                m->cpu_permille[i] = (uint16_t)cpu_busy_permille(&d);
                sum_total += d.total;
                sum_idle += d.idle;
            }
            /* STALE (its counter didn't move) or RESET (it restarted):
             * no measurement for this processor this time. It keeps its
             * last value on its own graph and is left out of the total,
             * which is then the average of the processors that did report
             * - better than counting a silent processor as 0% or 100%. */
            ring_push(&m->cpu_history[i], m->cpu_permille[i]);
        }
        if (sum_total > 0) {
            struct cpu_delta all = { .total = sum_total, .idle = sum_idle };
            m->total_permille = cpu_busy_permille(&all);
        }
        ring_push(&m->total_history, m->total_permille);
    }
    memcpy(m->old_cpus, raw_cpus, count * sizeof raw_cpus[0]);
    m->old_cpu_count = count;
    memcpy(m->cpus, raw_cpus, count * sizeof raw_cpus[0]);
    m->cpu_count = count;
    cpus_ms = now;
}

/* -------------------------------------------------------------- memory -- */

static void sample_memory(struct monitor *m)
{
    struct system_info info;
    int err = system_info(&info);
    if (err < 0) {
        m->system_error = err;
        if (m->samples > 0)
            ring_push(&m->memory_history, m->memory_permille);
        return;
    }
    m->system_error = 0;
    m->system = info;
    /* Available can't exceed managed in a consistent snapshot; if it ever
     * did, show 0 in use rather than a wrapped-around enormous number. */
    m->memory_used = info.ram_managed > info.ram_available
                   ? info.ram_managed - info.ram_available : 0;
    m->memory_permille = info.ram_managed > 0
        ? (uint32_t)(m->memory_used * PERMILLE_MAX / info.ram_managed) : 0;
    ring_push(&m->memory_history, m->memory_permille);
}

void monitor_sample(struct monitor *m)
{
    uint64_t now = uptime_ms();
    /* Processors first: the program table's CPU % divides by their count. */
    sample_processors(m, now);
    sample_programs(m, now);
    sample_memory(m);
    m->sample_ms = now;
    m->samples++;
}
