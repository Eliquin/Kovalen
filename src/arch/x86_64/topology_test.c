/*
 * topology_test.c - where each processor sits (topology.h, K108).
 */
#include "test/ktest.h"
#include "arch/x86_64/topology.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "lib/string.h"
#include "lib/kprintf.h"

KTEST(topology_splits_apic_ids_into_package_core_and_thread)
{
    KCHECK_EQ(topology_bits_for(0), 0);
    KCHECK_EQ(topology_bits_for(1), 0);
    KCHECK_EQ(topology_bits_for(2), 1);
    KCHECK_EQ(topology_bits_for(6), 3);
    KCHECK_EQ(topology_bits_for(12), 4);
    KCHECK_EQ(topology_bits_for(16), 4);

    /* The Legion's i7-10750H: 6 cores, 2 threads each; leaf 0x0B says
     * SMT shift 1, core level shift 4; APIC IDs 0-5 and 8-13 in pairs. */
    struct cpu_topology t;
    topology_split(0, 1, 4, &t);
    KCHECK_EQ(t.package, 0); KCHECK_EQ(t.core, 0); KCHECK_EQ(t.thread, 0);
    topology_split(1, 1, 4, &t);
    KCHECK_EQ(t.core, 0); KCHECK_EQ(t.thread, 1);
    topology_split(10, 1, 4, &t);
    KCHECK_EQ(t.core, 5); KCHECK_EQ(t.thread, 0);
    topology_split(11, 1, 4, &t);
    KCHECK_EQ(t.core, 5); KCHECK_EQ(t.thread, 1);
    /* A second package. */
    topology_split(0x13, 1, 4, &t);
    KCHECK_EQ(t.package, 1); KCHECK_EQ(t.core, 1); KCHECK_EQ(t.thread, 1);
    /* No SMT: every ID a core. */
    topology_split(5, 0, 3, &t);
    KCHECK_EQ(t.core, 5); KCHECK_EQ(t.thread, 0); KCHECK_EQ(t.package, 0);
    /* Nonsense shifts are clamped, never shifted by 32 or more. */
    topology_split(0xFFFFFFFFu, 40, 2, &t);
    KCHECK_EQ(t.smt_shift, 31);
    KCHECK_EQ(t.package_shift, 31);
    KCHECK_EQ(t.core, 0);
    KCHECK_EQ(t.thread, 0x7FFFFFFFu);
}

KTEST(topology_names_hybrid_core_types)
{
    KCHECK_EQ(topology_core_type(0x40000001u), CORE_TYPE_PERFORMANCE);
    KCHECK_EQ(topology_core_type(0x20000001u), CORE_TYPE_EFFICIENT);
    KCHECK_EQ(topology_core_type(0x10000000u), CORE_TYPE_OTHER);
}

KTEST(every_processor_has_a_place_of_its_own)
{
    uint32_t n = 0;
    struct smp_topology_counts counts;
    smp_topology_count(&counts);
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *a = cpu_at(i);
        if (a == NULL || (i != 0 && !a->online))
            continue;
        n++;
        KCHECK(a->topology.source != TOPOLOGY_UNKNOWN);
        for (uint32_t j = i + 1; j < MAX_CPUS; j++) {
            struct cpu *b = cpu_at(j);
            if (b == NULL || !b->online)
                continue;
            KCHECK(!(a->topology.package == b->topology.package &&
                     a->topology.core == b->topology.core &&
                     a->topology.thread == b->topology.thread));
        }
    }
    KCHECK_EQ(counts.threads, n);
    KCHECK(counts.cores >= 1 && counts.cores <= n);
    KCHECK(counts.packages >= 1 && counts.packages <= counts.cores);
    char text[128];
    smp_topology_text(text, sizeof text);
    KCHECK(strstr(text, "core") != NULL);
    kprintf("    %s\n", text);
}
