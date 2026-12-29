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

/* K876: CR4 bits that give programs powers Kovalen never meant to give -
 * FSGSBASE (their own GS base, which the paranoid entry would take for
 * the kernel's), PCE (rdpmc), PKE/PKS (protection keys), CET - are off on
 * every CPU, whatever the firmware left. PCE exists on every x86-64 CPU,
 * so the test turns it on here and has it cleared again. */
#define CR4_NEVER (CR4_FSGSBASE | CR4_PCE | CR4_PKE | CR4_PKS | CR4_CET)

KTEST(cr4_bits_kovalen_does_not_use_are_off_on_every_cpu)
{
    uint32_t checked = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i != 0 && !c->online))
            continue;
        if (c->cr4 & CR4_NEVER)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "CPU %u: CR4 = %#lx has %#lx", i, c->cr4,
                       c->cr4 & CR4_NEVER);
        checked++;
    }
    KCHECK_EQ(checked, cpu_count());
    uint64_t flags = irq_save();        /* this CPU throughout */
    uint64_t before = read_cr4();
    write_cr4(before | CR4_PCE);        /* as a firmware might leave it */
    user_mode_drop_unused_cr4();
    uint64_t after = read_cr4();
    uint64_t noted = this_cpu()->cr4;
    irq_restore(flags);
    KCHECK_EQ(after & CR4_NEVER, 0);
    KCHECK_EQ(after, before);           /* nothing else changed */
    KCHECK_EQ(noted, after);
}
