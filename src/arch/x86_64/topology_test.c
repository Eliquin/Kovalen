/*
 * topology_test.c - where each processor sits (topology.h, K108).
 */
#include "test/ktest.h"
#include "arch/x86_64/topology.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "mm/kheap.h"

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

/*
 * K1076: the boot log's "Logical processors" is the count of processors
 * that run threads - not CPUID leaf 1's EBX[23:16], the APIC id space a
 * package reserves (16 on the Legion's 12 threads). Exactly one such line,
 * after the processors started, with the running count. Skipped when the
 * boot's lines were pushed out of the history by a long run.
 */
KTEST(boot_log_counts_the_processors_that_run)
{
    struct smp_topology_counts counts;
    smp_topology_count(&counts);
    enum { BATCH = 32 };
    struct klog_entry *got = kmalloc(BATCH * sizeof *got);
    KCHECK(got != NULL);
    if (got == NULL)
        return;
    struct klog_entries_info info;
    uint64_t from = 0;
    unsigned lines = 0, value = 0;
    bool layout_after = false, start_seen = false;
    for (;;) {
        size_t n = klog_entries(from, got, BATCH, &info);
        if (n == 0)
            break;
        for (size_t i = 0; i < n; i++) {
            /* The line as logged: klog splits a short name off as the
             * source ("Logical processors" / "4 running"). */
            char line[KLOG_SOURCE_MAX + KLOG_TEXT_MAX + 2];
            if (got[i].source[0] != '\0')
                ksnprintf(line, sizeof line, "%s: %s", got[i].source, got[i].text);
            else
                strlcpy(line, got[i].text, sizeof line);
            const char *t = line;
            if (strstr(t, "Multiprocessing:") != NULL)
                start_seen = true;
            const char *at = strstr(t, "Logical processors:");
            if (at != NULL) {
                lines++;
                KCHECK(start_seen);             /* counted once they started */
                value = 0;
                at += strlen("Logical processors:");
                while (*at == ' ')
                    at++;
                for (; *at >= '0' && *at <= '9'; at++)
                    value = value * 10 + (unsigned)(*at - '0');
            }
            if (lines > 0 && strstr(t, "Processor layout:") != NULL)
                layout_after = true;
        }
        from = got[n - 1].sequence + 1;
    }
    kfree(got);
    if (info.first_kept > 1 && lines == 0) {
        kprintf("    the boot's lines are no longer in the history; skipped\n");
        return;
    }
    KCHECK_EQ(lines, 1u);
    KCHECK_EQ(value, counts.threads);
    KCHECK(layout_after);
}
