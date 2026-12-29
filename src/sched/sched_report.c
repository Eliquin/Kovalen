/*
 * sched_report.c - statistics and snapshots of the scheduler's state:
 * a thread's CPU time, `ps` (thread_snapshot), the kernel threads and the
 * waits for the Task Manager, the CPUs' busy and idle time. It only
 * reads, under sched.c's locks and rules (sched_internal.h); nothing here
 * changes what runs. Moved out of sched.c in G2.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "sched/thread.h"
#include "sched/sched_internal.h"
#include "sched/wait.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "mm/memory.h"
#include "lib/string.h"


uint64_t thread_cpu_time_ns(const struct thread *t)
{
    /* Without a lock: the counters of the CPU it runs on are read inside
     * that CPU's sequence count ("CPU TIME"), and read again if a switch
     * happened meanwhile, or the thread moved. */
    for (unsigned tries = 0;; tries++) {
        int32_t cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        if (cpu < 0 || cpu >= MAX_CPUS || !sched_running)
            return __atomic_load_n(&t->cpu_ns, __ATOMIC_RELAXED);
        struct run_queue *rq = rq_of((uint32_t)cpu);
        struct cpu *c = cpu_at((uint32_t)cpu);
        uint32_t seq = __atomic_load_n(&rq->acct_seq, __ATOMIC_ACQUIRE);
        if ((seq & 1) && tries < 1000000) {
            cpu_relax();
            continue;
        }
        uint64_t charged = __atomic_load_n(&t->cpu_ns, __ATOMIC_RELAXED);
        bool on = c != NULL && __atomic_load_n(&c->current, __ATOMIC_RELAXED) == t;
        uint64_t since = __atomic_load_n(&rq->switched_at_ns, __ATOMIC_RELAXED);
        uint64_t now = timer_uptime_ns();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        bool stable = __atomic_load_n(&rq->acct_seq, __ATOMIC_RELAXED) == seq &&
                      __atomic_load_n(&t->cpu, __ATOMIC_RELAXED) == cpu;
        if (!stable && tries < 1000000)
            continue;
        return charged + (on && now > since ? now - since : 0);
    }
}

/*
 * How deep has this stack ever been? Stacks start out zero-filled
 * (vmm_alloc), so we look for the lowest non-zero word. A rough but
 * useful measure: it shows how close a thread came to overflowing.
 */
static size_t stack_high_water(const struct thread *t)
{
    if (t->stack == NULL)
        return 0;
    const uint64_t *word = (const uint64_t *)t->stack;
    size_t words = t->stack_pages * PAGE_SIZE / sizeof(uint64_t);
    size_t i = 0;
    while (i < words && word[i] == 0)
        i++;
    return (words - i) * sizeof(uint64_t);
}

size_t thread_snapshot(struct thread_info *out, size_t max)
{
    size_t count = 0;
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    list_for_each(node, &sched_all_threads) {
        if (count == max)
            break;
        const struct thread *t = list_entry(node, struct thread, all_node);
        struct thread_info *info = &out[count++];
        info->id = t->id;
        memcpy(info->name, t->name, THREAD_NAME_MAX);
        info->state = t->state;
        info->cpu = t->state == THREAD_RUNNING ? t->cpu : -1;
        info->cpu_ns = thread_cpu_time_ns(t);
        info->cpu_ms = info->cpu_ns / NS_PER_MS;
        info->stack_size = t->stack_pages * PAGE_SIZE;
        info->stack_used = stack_high_water(t);
    }
    raw_spin_unlock(&sched_threads_lock);
    irq_restore(flags);
    return count;
}

size_t thread_kernel_snapshot(struct kernel_thread_info *out, size_t max, size_t *total)
{
    size_t count = 0, all = 0;
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    list_for_each(node, &sched_all_threads) {
        const struct thread *t = list_entry(node, struct thread, all_node);
        /* Programs' threads are in the process list; the idle threads
         * (id 0, one per processor) are the processors' idle time. */
        if (t->process != NULL || t->id == 0 || t->state == THREAD_DEAD)
            continue;
        all++;
        if (count == max)
            continue;
        struct kernel_thread_info *info = &out[count++];
        memset(info, 0, sizeof *info);
        info->id = t->id;
        memcpy(info->name, t->name, THREAD_NAME_MAX);
        info->name[THREAD_NAME_MAX - 1] = '\0';
        info->state = t->state;
        info->cpu = t->state == THREAD_RUNNING ? t->cpu : -1;
        info->cpu_ns = thread_cpu_time_ns(t);
        info->idle_wait = t->idle_wait;
    }
    raw_spin_unlock(&sched_threads_lock);
    irq_restore(flags);
    if (total != NULL)
        *total = all;
    return count;
}

size_t thread_kernel_wakeups(struct kernel_thread_wakeups *out, size_t max, size_t *total)
{
    size_t count = 0, all = 0;
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    list_for_each(node, &sched_all_threads) {
        const struct thread *t = list_entry(node, struct thread, all_node);
        /* The same threads as thread_kernel_snapshot. */
        if (t->process != NULL || t->id == 0 || t->state == THREAD_DEAD)
            continue;
        all++;
        if (count == max)
            continue;
        struct kernel_thread_wakeups *w = &out[count++];
        w->id = t->id;
        memcpy(w->name, t->name, THREAD_NAME_MAX);
        w->name[THREAD_NAME_MAX - 1] = '\0';
        w->wakeups = __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
        w->timer_wakeups = __atomic_load_n(&t->timer_wakeups, __ATOMIC_RELAXED);
    }
    raw_spin_unlock(&sched_threads_lock);
    irq_restore(flags);
    if (total != NULL)
        *total = all;
    return count;
}

size_t thread_wait_snapshot(struct thread_wait_info *out, size_t max)
{
    size_t count = 0;
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_wait_lock);          /* the wait fields...             */
    raw_spin_lock(&sched_threads_lock);       /* ...and the list of threads      */
    list_for_each(node, &sched_all_threads) {
        if (count == max)
            break;
        const struct thread *t = list_entry(node, struct thread, all_node);
        if (t->state != THREAD_BLOCKED)
            continue;
        struct thread_wait_info *info = &out[count++];
        memset(info, 0, sizeof *info);
        info->id = t->id;
        memcpy(info->name, t->name, THREAD_NAME_MAX);
        info->queue = (uintptr_t)t->waiting_on;
        if (t->waiting_on != NULL && t->waiting_on->name != NULL)
            strlcpy(info->wait, t->waiting_on->name, sizeof info->wait);
        info->cpu_ns = t->cpu_ns;       /* charged at switches: a stamp   */
        info->interruptible = t->interruptible;
        info->idle = t->idle_wait;
        info->has_deadline = list_node_linked(&t->sleep_node);
        info->kernel = t->process == NULL;
    }
    raw_spin_unlock(&sched_threads_lock);
    raw_spin_unlock(&sched_wait_lock);
    irq_restore(flags);
    return count;
}

uint64_t sched_dead_threads(void)
{
    return __atomic_load_n(&sched_descriptors_dead, __ATOMIC_ACQUIRE);
}

uint64_t sched_thread_descriptors(void)
{
    return __atomic_load_n(&sched_descriptors_live, __ATOMIC_ACQUIRE);
}

/* One CPU's busy and idle time so far, consistent with each other (its
 * queue lock held). */
static void cpu_times(struct run_queue *rq, struct cpu *c, uint64_t now, uint64_t *total,
                      uint64_t *idle)
{
    uint64_t running_for = now > rq->switched_at_ns ? now - rq->switched_at_ns : 0;
    *idle = rq->idle_ns + (c->current == c->idle ? running_for : 0);
    *total = rq->idle_ns + rq->busy_ns + running_for;
}

void sched_get_stats(struct sched_stats *out)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    out->threads = sched_thread_count;
    raw_spin_unlock(&sched_threads_lock);
    out->context_switches = __atomic_load_n(&sched_context_switches, __ATOMIC_RELAXED);
    out->kicks_saved = sched_kicks_saved();

    /* Idle and total time summed over the CPUs that schedule threads:
     * with 4 CPUs, one second of uptime is 4 seconds of CPU time. */
    uint64_t idle_ns = 0, total_ns = 0;
    uint32_t cpus = 0;
    uint64_t online = sched_running ? smp_online_cpus() : 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & cpu_bit(i)) || c->idle == NULL ||
            __atomic_load_n(&c->current, __ATOMIC_RELAXED) == NULL)
            continue;
        cpus++;
        struct run_queue *rq = rq_of(i);
        raw_spin_lock(&rq->lock);
        uint64_t total, idle;
        cpu_times(rq, c, timer_uptime_ns(), &total, &idle);
        raw_spin_unlock(&rq->lock);
        idle_ns += idle;
        total_ns += total;
    }
    irq_restore(flags);
    out->cpus = cpus;
    out->idle_ms = idle_ns / NS_PER_MS;
    out->total_ms = total_ns / NS_PER_MS;
}

uint64_t sched_busy_ns(void)
{
    uint64_t busy = 0;
    uint64_t online = sched_running ? smp_online_cpus() : 0;
    uint64_t flags = irq_save();
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & cpu_bit(i)) || c->idle == NULL ||
            __atomic_load_n(&c->current, __ATOMIC_RELAXED) == NULL)
            continue;
        struct run_queue *rq = rq_of(i);
        raw_spin_lock(&rq->lock);
        uint64_t total, idle;
        cpu_times(rq, c, timer_uptime_ns(), &total, &idle);
        raw_spin_unlock(&rq->lock);
        busy += total > idle ? total - idle : 0;
    }
    irq_restore(flags);
    return busy;
}

size_t sched_cpu_snapshot(struct cpu_sched_info *out, size_t max)
{
    if (!sched_running)
        return 0;
    uint64_t online = smp_online_cpus();
    size_t count = 0;
    for (uint32_t i = 0; i < MAX_CPUS && count < max; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & cpu_bit(i)) || c->idle == NULL ||
            __atomic_load_n(&c->current, __ATOMIC_RELAXED) == NULL)
            continue;
        struct run_queue *rq = rq_of(i);
        struct cpu_sched_info *info = &out[count++];
        /* Under the CPU's queue lock: its `current` changes only under
         * it, and a thread that is current somewhere can't be freed. */
        uint64_t flags = irq_save();
        raw_spin_lock(&rq->lock);
        info->index = c->index;
        info->apic_id = c->apic_id;
        memcpy(info->running, c->current->name, THREAD_NAME_MAX);
        cpu_times(rq, c, timer_uptime_ns(), &info->total_ns, &info->idle_ns);
        info->ready = rq->ready;
        info->load = rq_load(rq);
        info->stolen = rq->stolen;
        info->pulled = rq->pulled;
        raw_spin_unlock(&rq->lock);
        irq_restore(flags);
        uint64_t total = info->total_ns, idle = info->idle_ns;
        info->busy_percent = total > idle ? (total - idle) * 100 / total : 0;
        /* The ABI's "ticks" are milliseconds of the clock; idle <= total
         * holds after the division too. */
        info->total_ticks = total / NS_PER_MS;
        info->idle_ticks = idle / NS_PER_MS;
        info->online_ms = timer_ticks_to_ms(c->online_since);
        info->timer_ticks = c->timer_ticks;
        info->ipis = c->ipis_received;
        info->shootdowns = c->shootdowns;
    }
    return count;
}
