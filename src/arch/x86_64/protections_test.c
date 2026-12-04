/*
 * protections_test.c - every processor has the CPU's protections on, not
 * just the one that booted. (Until this test, the others were set up
 * before the boot CPU had decided which protections exist, and had none.)
 */
#include "test/ktest.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/user_mode.h"

KTEST(every_cpu_has_smep_smap_and_umip_when_the_machine_does)
{
    uint64_t wanted = (cpu_has_smep() ? CR4_SMEP : 0) |
                      (cpu_has_smap() ? CR4_SMAP : 0) |
                      (cpu_has_umip() ? CR4_UMIP : 0);
    uint32_t checked = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i != 0 && !c->online))     /* CPU 0: the boot CPU */
            continue;
        if ((c->cr4 & wanted) != wanted)
            ktest_fail(ktest_ctx, __FILE__, __LINE__,
                       "CPU %u: CR4 = %#lx, missing %#lx", i, c->cr4,
                       wanted & ~c->cr4);
        checked++;
    }
    KCHECK_EQ(checked, cpu_count());
    /* And the one running this test, read now (not what it recorded). */
    KCHECK_EQ(read_cr4() & wanted, wanted);
}
