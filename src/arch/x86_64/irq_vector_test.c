/*
 * irq_vector_test.c - tests for the run-time vector pool (irq_vector.h).
 *
 * The interrupts here come from the CPU itself: an IPI a CPU sends to a
 * vector arrives exactly like a device's message would (both are writes
 * that end in the target's local APIC), so the whole path - the IDT stub,
 * idt.c, the dispatch, the EOI - is tested without any device.
 */
#include "test/ktest.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/leakcheck.h"
#include "lib/errno.h"
#include "lib/string.h"

static uint64_t calls[2];

static void count_call(void *context)
{
    __atomic_add_fetch((uint64_t *)context, 1, __ATOMIC_RELAXED);
}

/* Wait (sleeping) until *counter reaches want, at most 1 s. */
static bool wait_for(const uint64_t *counter, uint64_t want)
{
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (__atomic_load_n(counter, __ATOMIC_RELAXED) < want) {
        if (timer_uptime_ms() > deadline)
            return false;
        thread_sleep_ms(1);
    }
    return true;
}

KTEST(irq_vector_alloc_free_and_counts)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;                         /* no local APIC: nothing is handed out */
    size_t before = irq_vector_in_use();
    uint8_t vector;
    uint32_t cpu, apic_id;
    calls[0] = 0;
    KCHECK_EQ(irq_vector_alloc("test vector", IRQ_KIND_OTHER, count_call, &calls[0], -1,
                               &vector, &cpu, &apic_id), 0);
    KCHECK(vector >= VECTOR_DYNAMIC_FIRST && vector <= VECTOR_DYNAMIC_LAST);
    KCHECK(cpu < MAX_CPUS && cpu_at(cpu) != NULL);
    KCHECK_EQ(apic_id, cpu_at(cpu)->apic_id);
    KCHECK_EQ(irq_vector_in_use(), before + 1);
    KCHECK_EQ(irq_vector_count(vector), 0);

    /* Three interrupts to it, one after the other (two sent at once may
     * merge into one in the APIC): three calls, counted. */
    for (int i = 0; i < 3; i++) {
        lapic_send_ipi(apic_id, vector);
        KCHECK(wait_for(&calls[0], (uint64_t)i + 1));
    }
    KCHECK_EQ(irq_vector_count(vector), 3);

    /* The snapshot lists it, with its name, CPU and count. */
    struct irq_stat stats[64];
    size_t n = irq_stats_snapshot(stats, 64);
    bool listed = false;
    for (size_t i = 0; i < n && i < 64; i++)
        if (stats[i].vector == vector && stats[i].kind == IRQ_KIND_OTHER) {
            KCHECK_STR_EQ(stats[i].name, "test vector");
            KCHECK_EQ(stats[i].count, 3);
            KCHECK_EQ(stats[i].cpu, cpu);
            listed = true;
        }
    KCHECK(listed);

    /* Freed: its count reads 0, and a late interrupt is a counted stray,
     * never a call (nor a crash). */
    irq_vector_free(vector);
    KCHECK_EQ(irq_vector_in_use(), before);
    uint64_t strays = irq_vector_stray_count();
    lapic_send_ipi(apic_id, vector);
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (irq_vector_stray_count() == strays && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    KCHECK_EQ(irq_vector_stray_count(), strays + 1);
    KCHECK_EQ(calls[0], 3);
    KCHECK_EQ(irq_vector_count(vector), 0);

    /* Bad requests. */
    KCHECK_EQ(irq_vector_alloc("x", IRQ_KIND_OTHER, NULL, NULL, -1, &vector, &cpu, &apic_id),
              -EINVAL);
    KCHECK_EQ(irq_vector_alloc("x", IRQ_KIND_OTHER, count_call, NULL, MAX_CPUS, &vector, &cpu,
                               &apic_id), -EINVAL);
}

KTEST(irq_vector_pool_runs_out_and_comes_back)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    size_t before = irq_vector_in_use();
    size_t capacity = irq_vector_capacity();
    KCHECK_EQ(capacity, VECTOR_DYNAMIC_LAST - VECTOR_DYNAMIC_FIRST + 1);
    static uint8_t taken[VECTOR_DYNAMIC_LAST - VECTOR_DYNAMIC_FIRST + 1];
    size_t count = 0;
    int err = 0;
    while (count < capacity) {
        uint32_t cpu, apic_id;
        err = irq_vector_alloc("exhaust", IRQ_KIND_OTHER, count_call, &calls[1], -1,
                               &taken[count], &cpu, &apic_id);
        if (err < 0)
            break;
        count++;
    }
    /* Every free vector was given, each one once, then no more. */
    KCHECK_EQ(count, capacity - before);
    uint32_t cpu, apic_id;
    uint8_t one_more;
    KCHECK_EQ(irq_vector_alloc("exhaust", IRQ_KIND_OTHER, count_call, &calls[1], -1, &one_more,
                               &cpu, &apic_id), -ENOSPC);
    KCHECK_EQ(irq_vector_in_use(), capacity);
    for (size_t i = 0; i < count; i++)
        for (size_t j = i + 1; j < count; j++)
            KCHECK(taken[i] != taken[j]);
    for (size_t i = 0; i < count; i++)
        irq_vector_free(taken[i]);
    KCHECK_EQ(irq_vector_in_use(), before);
    /* One can be taken again. */
    KCHECK_EQ(irq_vector_alloc("again", IRQ_KIND_OTHER, count_call, &calls[1], -1, &one_more,
                               &cpu, &apic_id), 0);
    irq_vector_free(one_more);
    KCHECK(mem_settle_like(&mem_before, 5000, &mem_after));
    KCHECK_EQ(mem_after.heap_allocations, mem_before.heap_allocations);
    KCHECK_EQ(mem_after.comparable_pages, mem_before.comparable_pages);
}

KTEST(irq_vectors_spread_over_the_processors)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;
    uint64_t online = smp_active() ? smp_online_cpus() : 1;
    unsigned cpus = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (online & (1ull << i))
            cpus++;
    enum { TAKE = 8 };
    uint8_t vectors[TAKE];
    uint64_t used = 0;
    for (int i = 0; i < TAKE; i++) {
        uint32_t cpu, apic_id;
        KCHECK_EQ(irq_vector_alloc("spread", IRQ_KIND_OTHER, count_call, &calls[1], -1,
                                   &vectors[i], &cpu, &apic_id), 0);
        KCHECK(online & (1ull << cpu));
        used |= 1ull << cpu;
    }
    unsigned distinct = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (used & (1ull << i))
            distinct++;
    for (int i = 0; i < TAKE; i++)
        irq_vector_free(vectors[i]);
    /* With several processors, 8 new vectors don't all land on one. */
    if (cpus > 1)
        KCHECK(distinct > 1);
    else
        KCHECK_EQ(distinct, 1);

    /* Asking for processor 0 gives processor 0, and it is delivered there. */
    uint8_t vector;
    uint32_t cpu, apic_id;
    calls[1] = 0;
    KCHECK_EQ(irq_vector_alloc("cpu0", IRQ_KIND_OTHER, count_call, &calls[1], 0, &vector, &cpu,
                               &apic_id), 0);
    KCHECK_EQ(cpu, 0);
    lapic_send_ipi(apic_id, vector);
    bool arrived = wait_for(&calls[1], 1);
    irq_vector_free(vector);
    KCHECK(arrived);
}

/*
 * K876: a freed vector rests before it is handed out again. A message its
 * old device sent just before it was switched off can arrive after the
 * free; given at once to the next driver, the vector ran the NEW handler
 * for it. Here the "late message" is an IPI to the freed vector right
 * after the next allocation: it must be a counted stray, and the new
 * owner's handler must not run. (Resting slots go only when nothing else
 * is free, which irq_vector_pool_runs_out_and_comes_back covers.)
 */
static uint64_t old_owner_calls, new_owner_calls;

KTEST(a_freed_vector_is_not_handed_straight_to_the_next_driver)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;
    uint8_t first, second;
    uint32_t cpu, apic_id, cpu2, apic_id2;
    old_owner_calls = new_owner_calls = 0;
    KCHECK_EQ(irq_vector_alloc("old owner", IRQ_KIND_OTHER, count_call, &old_owner_calls, 0,
                               &first, &cpu, &apic_id), 0);
    irq_vector_free(first);
    KCHECK_EQ(irq_vector_alloc("new owner", IRQ_KIND_OTHER, count_call, &new_owner_calls, 0,
                               &second, &cpu2, &apic_id2), 0);
    KCHECK(second != first);
    uint64_t strays = irq_vector_stray_count();
    lapic_send_ipi(apic_id, first);                 /* the old device's late message */
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (irq_vector_stray_count() == strays && __atomic_load_n(&new_owner_calls,
           __ATOMIC_RELAXED) == 0 && timer_uptime_ms() < deadline)
        thread_sleep_ms(1);
    KCHECK_EQ(irq_vector_stray_count(), strays + 1);
    KCHECK_EQ(new_owner_calls, 0);
    KCHECK_EQ(old_owner_calls, 0);
    irq_vector_free(second);
}
