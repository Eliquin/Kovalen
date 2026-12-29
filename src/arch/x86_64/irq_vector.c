/*
 * irq_vector.c - the pool of run-time interrupt vectors and the interrupt
 * counts (see irq_vector.h).
 *
 * THE TABLE
 * One slot per dynamic vector (64-239): its handler, context, CPU, name
 * and count. `table_lock` guards changes; the interrupt path takes it
 * only to read the handler and context, and marks the slot "running"
 * before letting go. irq_vector_free() clears the handler under the lock
 * and then waits for "running" to drop to zero, so after it returns no
 * CPU is inside the handler - the caller may free the context.
 *
 * A FREED VECTOR RESTS (K876)
 * Its owner switched its device off first (pci_msi.c), but a message the
 * device had already sent may still be on its way through the fabric, or
 * waiting in the target CPU's request register until that CPU next takes
 * interrupts. Handed straight to the next driver, the vector would run
 * the new handler for the old device's message. So a freed slot is not
 * handed out again for VECTOR_REST_NS: a late message finds no handler
 * and is counted as a stray. Only when every free slot is resting does
 * the one freed longest ago go (the pool is 176 vectors; a machine uses
 * a few dozen).
 *
 * COUNTS
 * A count is a plain 64-bit counter bumped with an atomic add on the CPU
 * that took the interrupt; the snapshot reads them without stopping
 * anyone (a count read a moment early is still a correct count).
 */
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "lib/kprintf.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/panic.h"
#include "drivers/timer.h"

#define DYNAMIC_COUNT (VECTOR_DYNAMIC_LAST - VECTOR_DYNAMIC_FIRST + 1)

struct slot {
    bool                 used;
    irq_vector_handler_t handler;       /* NULL while being freed            */
    void                *context;
    enum irq_kind        kind;
    uint32_t             cpu;
    uint32_t             running;       /* CPUs inside the handler now        */
    uint64_t             count;
    uint64_t             freed_ns;      /* when it was last freed (0: never) */
    char                 name[IRQ_NAME_MAX];
};

/* How long a freed vector rests before it is handed out again (the top). */
#define VECTOR_REST_NS (100ull * 1000 * 1000)

static struct slot slots[DYNAMIC_COUNT];
static struct spinlock table_lock = SPINLOCK_INIT("irq vectors");
static uint64_t legacy_counts[16];
static uint64_t stray;

bool irq_vector_usable(const char **reason)
{
    if (!lapic_enabled_on_boot_cpu()) {
        *reason = "the local APIC is not in use (no APIC, or switched off by the firmware)";
        return false;
    }
    return true;
}

/* The online CPUs that can be named in a message (APIC id < 256: the
 * plain MSI format has 8 bits for it). */
static uint64_t eligible_cpus(void)
{
    uint64_t mask = smp_active() ? smp_online_cpus() : 1;
    mask |= 1;                                  /* the boot CPU always is */
    uint64_t result = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!(mask & (1ull << i)))
            continue;
        struct cpu *c = cpu_at(i);
        if (c != NULL && c->apic_id < 256)
            result |= 1ull << i;
    }
    return result;
}

int irq_vector_alloc(const char *name, enum irq_kind kind, irq_vector_handler_t handler,
                     void *context, int cpu, uint8_t *vector, uint32_t *cpu_out,
                     uint32_t *apic_id)
{
    if (handler == NULL || name == NULL || cpu >= MAX_CPUS)
        return -EINVAL;
    const char *reason;
    if (!irq_vector_usable(&reason))
        return -ENODEV;
    uint64_t cpus = eligible_cpus();
    if (cpu >= 0 && !(cpus & (1ull << cpu)))
        return -EINVAL;

    uint64_t now = timer_uptime_ns();
    uint64_t flags = spin_lock_irqsave(&table_lock);
    int free_slot = -1, oldest_resting = -1;
    uint32_t load[MAX_CPUS];
    memset(load, 0, sizeof load);
    for (int i = 0; i < DYNAMIC_COUNT; i++) {
        if (slots[i].used) {
            load[slots[i].cpu]++;
        } else if (slots[i].freed_ns != 0 && now - slots[i].freed_ns < VECTOR_REST_NS) {
            if (oldest_resting < 0 || slots[i].freed_ns < slots[oldest_resting].freed_ns)
                oldest_resting = i;     /* resting (the top) */
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0)
        free_slot = oldest_resting;     /* every free one rests: the longest */
    if (free_slot < 0) {
        spin_unlock_irqrestore(&table_lock, flags);
        return -ENOSPC;
    }
    uint32_t target = (uint32_t)cpu;
    if (cpu < 0) {
        target = 0;
        for (uint32_t i = 0; i < MAX_CPUS; i++)
            if ((cpus & (1ull << i)) && load[i] < load[target])
                target = i;
    }
    struct slot *s = &slots[free_slot];
    s->used = true;
    s->handler = handler;
    s->context = context;
    s->kind = kind;
    s->cpu = target;
    s->running = 0;
    __atomic_store_n(&s->count, 0, __ATOMIC_RELAXED);
    strlcpy(s->name, name, sizeof s->name);
    spin_unlock_irqrestore(&table_lock, flags);

    *vector = (uint8_t)(VECTOR_DYNAMIC_FIRST + free_slot);
    if (cpu_out != NULL)
        *cpu_out = target;
    if (apic_id != NULL)
        *apic_id = cpu_at(target)->apic_id;
    return 0;
}

static struct slot *slot_of(uint8_t vector)
{
    if (vector < VECTOR_DYNAMIC_FIRST || vector > VECTOR_DYNAMIC_LAST)
        return NULL;
    return &slots[vector - VECTOR_DYNAMIC_FIRST];
}

void irq_vector_free(uint8_t vector)
{
    KASSERT(!in_interrupt());
    struct slot *s = slot_of(vector);
    KASSERT(s != NULL);
    uint64_t flags = spin_lock_irqsave(&table_lock);
    KASSERT(s->used);
    s->handler = NULL;
    spin_unlock_irqrestore(&table_lock, flags);
    /* A CPU that read the handler before we cleared it may still be in
     * it: wait until it is out (handlers are short). */
    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
    uint64_t now = timer_uptime_ns();
    flags = spin_lock_irqsave(&table_lock);
    s->used = false;
    s->context = NULL;
    s->freed_ns = now != 0 ? now : 1;   /* resting from now (the top) */
    spin_unlock_irqrestore(&table_lock, flags);
}

uint64_t irq_vector_count(uint8_t vector)
{
    struct slot *s = slot_of(vector);
    if (s == NULL)
        return 0;
    /* `used` changes under the lock (alloc, free): read it there too, as
     * every other reader does, so a slot being freed or handed out is
     * seen whole (G3 review). Not on a hot path: statistics and tests. */
    uint64_t flags = spin_lock_irqsave(&table_lock);
    uint64_t count = s->used ? __atomic_load_n(&s->count, __ATOMIC_RELAXED) : 0;
    spin_unlock_irqrestore(&table_lock, flags);
    return count;
}

uint64_t irq_vector_stray_count(void)
{
    return __atomic_load_n(&stray, __ATOMIC_RELAXED);
}

size_t irq_vector_in_use(void)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&table_lock);
    for (int i = 0; i < DYNAMIC_COUNT; i++)
        if (slots[i].used)
            n++;
    spin_unlock_irqrestore(&table_lock, flags);
    return n;
}

size_t irq_vector_capacity(void)
{
    return DYNAMIC_COUNT;
}

void irq_vector_dispatch(uint8_t vector)
{
    struct slot *s = slot_of(vector);
    if (s == NULL)
        return;
    raw_spin_lock(&table_lock);                 /* interrupts are off here */
    irq_vector_handler_t handler = s->handler;
    void *context = s->context;
    if (handler != NULL) {
        __atomic_add_fetch(&s->running, 1, __ATOMIC_ACQUIRE);
        __atomic_add_fetch(&s->count, 1, __ATOMIC_RELAXED);
    }
    raw_spin_unlock(&table_lock);
    if (handler == NULL) {
        /* Freed (or never given): a message still on its way when its
         * owner gave up. Harmless; counted so a stuck device shows. */
        __atomic_add_fetch(&stray, 1, __ATOMIC_RELAXED);
        return;
    }
    handler(context);
    __atomic_sub_fetch(&s->running, 1, __ATOMIC_RELEASE);
}

void irq_vector_count_legacy(int irq)
{
    if (irq >= 0 && irq < 16)
        __atomic_add_fetch(&legacy_counts[irq], 1, __ATOMIC_RELAXED);
}

size_t irq_stats_snapshot(struct irq_stat *out, size_t max)
{
    size_t n = 0;
    for (int line = 0; line < 16; line++) {
        uint64_t count = __atomic_load_n(&legacy_counts[line], __ATOMIC_RELAXED);
        if (count == 0)
            continue;
        if (n < max) {
            struct irq_stat *e = &out[n];
            memset(e, 0, sizeof *e);
            e->kind = IRQ_KIND_LEGACY;
            e->vector = (uint8_t)(VECTOR_PIC_BASE + line);
            e->line = (uint8_t)line;
            e->cpu = 0;
            e->count = count;
            ksnprintf(e->name, sizeof e->name, "IRQ %d", line);
        }
        n++;
    }
    uint64_t flags = spin_lock_irqsave(&table_lock);
    for (int i = 0; i < DYNAMIC_COUNT; i++) {
        const struct slot *s = &slots[i];
        if (!s->used)
            continue;
        if (n < max) {
            struct irq_stat *e = &out[n];
            e->kind = s->kind;
            e->vector = (uint8_t)(VECTOR_DYNAMIC_FIRST + i);
            e->line = 0xFF;
            e->cpu = s->cpu;
            e->count = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
            memcpy(e->name, s->name, sizeof e->name);
        }
        n++;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return n;
}
