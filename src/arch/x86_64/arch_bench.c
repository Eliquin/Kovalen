/*
 * arch_bench.c - benchmarks for src/arch (G3, the gardening pass): what
 * the processor-level mechanisms cost, measured before the pass changes
 * them (docs/BENCHMARKS.md).
 *
 *   arch.irq   an interrupt a CPU sends itself, and one sent to another
 *              CPU, each until its handler has run (entry, the handler,
 *              EOI, exit - and the wire for the other CPU)
 *   arch.tlb   invalidations: one page and the whole TLB on this CPU;
 *              a kernel page invalidated everywhere, with the others
 *              asleep (lazy notes, tlb.h) and with them busy (IPIs)
 *   arch.fpu   one save and restore of the vector registers: the mode in
 *              use (XSAVEOPT / XSAVE) and the legacy FXSAVE
 *
 * The context switch is measured by sched.switch (sched_bench.c). The
 * idle states' residency needs real C-states: the Legion, not QEMU.
 */
#include "test/kbench.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/tlb.h"
#include "arch/x86_64/fpu.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/bits.h"

/* ---------------------------------------------------------------- irq -- */

#define BENCH_CPUS 8                    /* vectors for the first 8 CPUs */

struct irq_bench {
    uint32_t cpus;                      /* online CPUs with a vector */
    uint8_t vector[BENCH_CPUS];
    uint32_t apic_id[BENCH_CPUS];
    volatile uint64_t calls[BENCH_CPUS];
};

static void irq_bench_handler(void *context)
{
    __atomic_add_fetch((volatile uint64_t *)context, 1, __ATOMIC_RELEASE);
}

/* Send to the vector of CPU (this CPU + `offset`), and wait for it. The
 * sender is fixed with interrupts off; a self-sent one arrives when they
 * come back on. */
static void irq_round_trip(struct irq_bench *b, uint32_t offset, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = irq_save();
        uint32_t me = this_cpu_index();
        uint32_t to = me < b->cpus ? (me + offset) % b->cpus : 0;
        uint64_t before = __atomic_load_n(&b->calls[to], __ATOMIC_ACQUIRE);
        lapic_send_ipi(b->apic_id[to], b->vector[to]);
        irq_restore(flags);
        while (__atomic_load_n(&b->calls[to], __ATOMIC_ACQUIRE) == before)
            cpu_relax();
    }
}

static void irq_self(void *arg, uint64_t n)  { irq_round_trip(arg, 0, n); }
static void irq_other(void *arg, uint64_t n) { irq_round_trip(arg, 1, n); }

KBENCH(arch_irq)
{
    static struct irq_bench b;
    memset((void *)&b, 0, sizeof b);
    const char *why;
    if (!irq_vector_usable(&why)) {
        kbench_fail(kb, "no message vectors: %s", why);
        return;
    }
    uint64_t online = smp_online_cpus();
    uint32_t want = 0;
    for (uint32_t i = 0; i < BENCH_CPUS; i++)
        if (online & (1ull << i))
            want = i + 1;
    for (uint32_t i = 0; i < want; i++) {
        uint32_t cpu;
        if (irq_vector_alloc("bench", IRQ_KIND_OTHER, irq_bench_handler, (void *)&b.calls[i],
                             (int)i, &b.vector[i], &cpu, &b.apic_id[i]) < 0) {
            kbench_fail(kb, "no vector for CPU %u", i);
            for (uint32_t k = 0; k < i; k++)
                irq_vector_free(b.vector[k]);
            return;
        }
        b.cpus = i + 1;
    }
    kbench_time(kb, "self_ipi_round_trip", irq_self, &b);
    if (b.cpus > 1)
        kbench_time(kb, "ipi_to_other_cpu", irq_other, &b);
    for (uint32_t i = 0; i < b.cpus; i++)
        irq_vector_free(b.vector[i]);
}

/* ---------------------------------------------------------------- tlb -- */

static uint64_t tlb_target;             /* a kernel page that never changes */

static void tlb_invlpg_one(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        invlpg((uintptr_t)&tlb_target);
        __atomic_load_n(&tlb_target, __ATOMIC_RELAXED);    /* and the refill */
    }
}

static void tlb_flush_all(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = irq_save();
        tlb_flush_local_everything();
        irq_restore(flags);
    }
}

/* Invalidate a kernel page on every CPU, as vmm does after a change (the
 * mapping itself stays: only the cost of telling the others). */
static void tlb_everywhere(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = irq_save();
        tlb_invalidate_page((uintptr_t)&tlb_target & ~(uintptr_t)(TLB_PAGE_SIZE - 1), true,
                            NULL, TLB_CAUSE_KERNEL_OTHER, false);
        irq_restore(flags);
    }
}

static volatile bool spinners_stop;

static int spinner(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&spinners_stop, __ATOMIC_ACQUIRE))
        cpu_relax();
    return 0;
}

KBENCH(arch_tlb)
{
    kbench_time(kb, "invlpg_and_refill", tlb_invlpg_one, NULL);
    kbench_time(kb, "flush_everything_local", tlb_flush_all, NULL);
    if (!smp_active())
        return;
    /* The others idle: asleep, so they get lazy notes (unless lazytlb=off). */
    kbench_time(kb, "page_everywhere_others_asleep", tlb_everywhere, NULL);

    /* The others busy: awake, so each gets an interrupt and answers it. */
    uint32_t others = popcount64(smp_online_cpus()) - 1;
    struct thread *t[BENCH_CPUS];
    uint32_t started = 0;
    __atomic_store_n(&spinners_stop, false, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < others && i < BENCH_CPUS; i++) {
        t[i] = thread_create("bench spinner", spinner, NULL);
        if (t[i] == NULL)
            break;
        started++;
    }
    if (started == others)
        kbench_time(kb, "page_everywhere_others_busy", tlb_everywhere, NULL);
    else
        kbench_fail(kb, "only %u of %u spinner threads", started, others);
    __atomic_store_n(&spinners_stop, true, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < started; i++)
        thread_join(t[i]);
}

/* ---------------------------------------------------------------- fpu -- */

static void fpu_mode_pair(void *state, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = irq_save();    /* no switch between the two */
        fpu_save(state);
        fpu_restore(state);
        irq_restore(flags);
    }
}

static void fpu_legacy_pair(void *state, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = irq_save();
        fpu_save_legacy(state);
        fpu_restore_legacy(state);
        irq_restore(flags);
    }
}

KBENCH(arch_fpu)
{
    void *raw;
    void *state = fpu_state_alloc(&raw);
    if (state == NULL) {
        kbench_fail(kb, "no memory for a save image");
        return;
    }
    fpu_init_state(state);
    kbench_value(kb, "state_bytes", "bytes", fpu_state_size());
    kbench_time(kb, "save_restore_in_use", fpu_mode_pair, state);
    kbench_time(kb, "save_restore_fxsave", fpu_legacy_pair, state);
    fpu_state_free(raw);
}
