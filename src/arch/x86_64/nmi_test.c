/*
 * nmi_test.c - what an NMI does that no handler claims, and which CPU an
 * NMI during a panic stops (audit 3).
 *
 * An NMI nobody claimed (two that came together are delivered as one; a
 * watcher's and the HPET watchdog's at once) used to stop the machine
 * with "EXCEPTION 2". It is now counted and let go unless the chipset
 * flags a bus or memory error. And during a panic only the CPUs NOT
 * printing the report halt on an NMI: the printing one ignores it (it
 * used to halt itself on the HPET watchdog's NMI, cutting the report
 * off). A real panic ends the test run, so the second part checks the
 * rule that decides it (panic_owner_is) and that no panic is claimed.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sched/preempt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/gdt.h"
#include "mm/vmm.h"
#include "lib/kprintf.h"

KTEST(an_nmi_nobody_claims_is_counted_and_let_go)
{
    KCHECK(lapic_ready());
    uint64_t before = idt_unclaimed_nmis();
    /* An NMI to this very CPU, which nothing asked for. */
    uint64_t flags = irq_save();
    lapic_send_nmi(lapic_id());
    irq_restore(flags);
    /* It arrives at once; allow a moment for the IPI. */
    for (int i = 0; i < 100 && idt_unclaimed_nmis() == before; i++)
        thread_sleep_ms(1);
    KCHECK(idt_unclaimed_nmis() >= before + 1);
}

KTEST(an_nmi_during_a_panic_stops_only_the_other_cpus)
{
    KCHECK(!panic_in_progress());
    KCHECK(!panic_here());
    KCHECK(!panic_owner_is(0, 1));                  /* nobody panics */
    KCHECK(panic_owner_is(4, 4));                   /* APIC id 3: this one */
    KCHECK(!panic_owner_is(4, 5));                  /* another CPU's */
    KCHECK(panic_owner_is(PANIC_OWNER_EARLY, 1));   /* before the APIC: one CPU */
    KCHECK(panic_owner_is(PANIC_OWNER_EARLY, 9));
}

/* Port 0x61 names a hardware error only for a status bit whose NMI is
 * enabled: SERR (bit 7) while bit 2 is clear, IOCHK (bit 6) while bit 3
 * is clear. A latched bit with its NMI disabled made every harmless NMI
 * fatal (review of audit 3). Bits 4 and 5 (refresh, PIT 2) mean nothing. */
KTEST(an_nmi_is_a_hardware_error_only_when_its_cause_is_enabled)
{
    KCHECK(!idt_nmi_reason_is_error(0x00));
    KCHECK(!idt_nmi_reason_is_error(0x30));
    KCHECK(idt_nmi_reason_is_error(0x80));
    KCHECK(!idt_nmi_reason_is_error(0x80 | 0x04));
    KCHECK(idt_nmi_reason_is_error(0x40));
    KCHECK(!idt_nmi_reason_is_error(0x40 | 0x08));
    KCHECK(idt_nmi_reason_is_error(0x40 | 0x04));   /* IOCHK on, SERR's off */
}


/* K876: every CPU's emergency stacks - the boot CPU's too, which began on
 * stacks in the kernel image - and its second NMI stack lie behind an
 * unmapped guard page, and the TSS names the guarded ones. */
static bool guarded(uint64_t top)
{
    uintptr_t bottom = (uintptr_t)top - IST_STACK_SIZE;
    return vmm_query(vmm_kernel_space(), bottom, NULL, NULL) &&
           vmm_query(vmm_kernel_space(), top - PAGE_SIZE, NULL, NULL) &&
           !vmm_query(vmm_kernel_space(), bottom - PAGE_SIZE, NULL, NULL) &&
           vmm_is_guard_page(bottom - PAGE_SIZE);
}

KTEST(every_cpus_emergency_stacks_have_guard_pages)
{
    uint32_t checked = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i != 0 && !c->online))
            continue;
        for (int s = 0; s < 3; s++)
            if (!guarded(c->ist_tops[s]))
                ktest_fail(ktest_ctx, __FILE__, __LINE__, "CPU %u: IST stack %d (top %#lx) unguarded",
                           i, s + 1, c->ist_tops[s]);
        if (!guarded(c->nmi_nested_top))
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "CPU %u: second NMI stack unguarded", i);
        KCHECK_EQ(c->tss.ist[IST_DOUBLE_FAULT - 1], c->ist_tops[0]);
        /* One of its two NMI stacks: they take turns (idt.c). */
        KCHECK(c->tss.ist[IST_NMI - 1] == c->ist_tops[1] ||
               c->tss.ist[IST_NMI - 1] == c->nmi_nested_top);
        KCHECK_EQ(c->tss.ist[IST_MACHINE_CHECK - 1], c->ist_tops[2]);
        KCHECK_EQ(c->nmi_depth, 0);
        checked++;
    }
    KCHECK_EQ(checked, cpu_count());
}

/*
 * K876: an NMI let in by a fault fixed up inside another NMI's handling
 * (its iretq unblocks NMIs) runs on the second NMI stack, not on top of
 * the first one's frame. The test NMI (idt_nmi_nest_test) makes such a
 * fault, then sends itself an NMI and waits for it: the two frames must
 * be on the two different stacks, and the machine must go on.
 */
static bool on_stack(uintptr_t at, uint64_t top)
{
    return at < top && at >= top - IST_STACK_SIZE;
}

/* The NMI stack an NMI's frame at `at` is on, and the other one. */
static bool split_stacks(struct cpu *c, uintptr_t at, uint64_t *mine, uint64_t *other)
{
    if (on_stack(at, c->ist_tops[1])) {
        *mine = c->ist_tops[1];
        *other = c->nmi_nested_top;
        return true;
    }
    if (on_stack(at, c->nmi_nested_top)) {
        *mine = c->nmi_nested_top;
        *other = c->ist_tops[1];
        return true;
    }
    return false;
}

static void nest_rounds(struct ktest_context *ktest_ctx, void (*drive)(uintptr_t *, uintptr_t *))
{
    KCHECK(lapic_ready());
    for (int round = 0; round < 4; round++) {
        uint64_t nested = idt_nested_nmis();
        preempt_disable();              /* this CPU's stacks, read on this CPU */
        uintptr_t outer, inner;
        drive(&outer, &inner);
        struct cpu *c = this_cpu();
        uint64_t mine = 0, other = 0;
        bool known = split_stacks(c, outer, &mine, &other);
        uint64_t slot = c->tss.ist[IST_NMI - 1];
        preempt_enable();
        if (inner == outer)
            kprintf("[the nested NMI's frame overwrote the first one's at %#lx] ", outer);
        KCHECK(outer != 0 && inner != 0);
        KCHECK(known);
        KCHECK(on_stack(inner, other));
        KCHECK_EQ(slot, other);         /* the next NMI starts on the other one */
        KCHECK(idt_nested_nmis() >= nested + 1);
    }
}

KTEST(an_nmi_nested_after_a_fixed_up_fault_gets_a_stack_of_its_own)
{
    nest_rounds(ktest_ctx, idt_nmi_nest_test);
}

/* The first NMI's handler has returned and nmi_depth is down, but its
 * frame is still on its stack until the iretq: an NMI let in there (by a
 * fixed-up fault earlier) must not land on it, and must be taken for a
 * nested one (the review of K876's fix). */
KTEST(an_nmi_in_the_first_ones_exit_stays_off_its_frame)
{
    nest_rounds(ktest_ctx, idt_nmi_exit_window_test);
}

/*
 * K1735 (the outside review's ARCH-03): an NMI that finds ring 0 running
 * on the PROGRAM's GS. That is the state of every return to a program
 * between interrupt_return's swapgs and its iretq, and of a system call
 * between `syscall` and its swapgs - a few instructions each, which an
 * NMI can hit on real hardware but QEMU's emulator almost never does (it
 * takes interrupts only between its translated blocks). So the test makes
 * the state itself: the kernel's page tables (nothing in the lower half),
 * a program-like GS base in MSR_KERNEL_GS_BASE, swapgs, an NMI to itself,
 * and back. The paranoid entry (interrupts.asm) must see by the base that
 * GS is not the kernel's and swap - if it did not, the handler would read
 * its per-CPU data at 0x1000 + offset, unmapped: a fault in the NMI, the
 * run lost - and must swap back on its way out: after the NMI the base
 * is still the program's (checked before this code swaps it back itself).
 * Between the two swapgs the code reads nothing through GS: no this_cpu(),
 * only globals, MSRs and the local APIC's registers
 * (lapic_test_send_nmi_raw).
 */
#define FAKE_PROGRAM_GS 0x1000ull       /* user half, never mapped here */

KTEST(an_nmi_on_the_programs_gs_in_ring_0_swaps_and_puts_it_back)
{
    KCHECK(lapic_ready());
    bool ok = true;
    uint64_t nmis = 0, base_after = 0;
    for (int round = 0; round < 50 && ok; round++) {
        preempt_disable();
        uint64_t flags = irq_save();
        vmm_activate(NULL);             /* the lower half empty */
        uint32_t apic = lapic_id();
        uint64_t saved = rdmsr(MSR_KERNEL_GS_BASE);
        uint64_t kernel_gs = rdmsr(MSR_GS_BASE);
        wrmsr(MSR_KERNEL_GS_BASE, FAKE_PROGRAM_GS);
        uint64_t before = idt_unclaimed_nmis();
        __asm__ volatile ("swapgs" ::: "memory");
        /* ---- GS is the "program's" from here ---- */
        lapic_test_send_nmi_raw(apic);
        uint64_t seen = before;
        for (uint64_t spins = 0; spins < (1ull << 26) && seen == before; spins++) {
            cpu_relax();
            seen = idt_unclaimed_nmis();
        }
        base_after = rdmsr(MSR_GS_BASE);
        __asm__ volatile ("swapgs" ::: "memory");
        /* ---- the kernel's again ---- */
        uint64_t kernel_after = rdmsr(MSR_GS_BASE);
        wrmsr(MSR_KERNEL_GS_BASE, saved);
        irq_restore(flags);
        preempt_enable();
        if (seen == before || base_after != FAKE_PROGRAM_GS || kernel_after != kernel_gs)
            ok = false;
        else
            nmis++;
    }
    kprintf("(%lu NMIs on a program's GS; the base after the last: %#lx) ", nmis, base_after);
    KCHECK(ok);
    KCHECK_EQ(nmis, 50);
}
