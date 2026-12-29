/*
 * spec_test.c - the speculative-execution protections (spec.c, K870).
 *
 * What spec.c turns on depends on the processor, and QEMU's software CPU
 * offers few of these abilities, so most of it is checked through its two
 * pure parts: the rule that picks the protections from CPUID and
 * ARCH_CAPABILITIES (spec_decide), and the rule for an IBPB on a switch
 * (spec_switch_to, given stand-in programs). What the machine really has
 * is checked against what was turned on: Enhanced IBRS set in SPEC_CTRL,
 * VERW's switch for the entry code, and the same report for programs.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "arch/x86_64/spec.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "proc/process.h"
#include "lib/string.h"
#include "security/agents.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/lapic.h"

#define EBX_RTM        (1u << 11)
#define EDX_MD_CLEAR   (1u << 10)
#define EDX_SPEC_CTRL  (1u << 26)
#define EDX_ARCH_CAPS  (1u << 29)
#define CAP_IBRS_ALL   (1ull << 1)
#define CAP_MDS_NO     (1ull << 5)
#define CAP_TAA_NO     (1ull << 8)
#define CAP_BHI_NO     (1ull << 20)
#define CAP_GDS_CTRL   (1ull << 25)
#define CAP_GDS_NO     (1ull << 26)

static uint32_t intel(uint32_t ebx7, uint32_t edx7, uint64_t caps, bool smt, bool gds_on)
{
    struct spec_cpu c = { .intel = true, .edx7 = edx7, .ebx7 = ebx7, .caps = caps,
                          .smt = smt, .gds_mitigated = gds_on };
    return spec_decide(&c);
}

KTEST(speculation_protections_follow_what_the_cpu_says)
{
    /* Nothing at all (QEMU's qemu64): only the swapgs fence; affected by
     * MDS with no MD_CLEAR - said as a gap, no VERW. */
    KCHECK_EQ(intel(0, 0, 0, false, false), SPEC_SWAPGS_FENCE | SPEC_GAP_CLEAR);
    /* Skylake: IBRS/IBPB and MD_CLEAR, no ARCH_CAPABILITIES: VERW, IBPB,
     * no Enhanced IBRS; BHI and GDS not claimed either way. */
    uint32_t f = intel(0, EDX_SPEC_CTRL | EDX_MD_CLEAR, 0, false, false);
    KCHECK(f & SPEC_VERW);
    KCHECK(f & SPEC_IBPB);
    KCHECK(!(f & (SPEC_EIBRS | SPEC_GAP_BHI | SPEC_GAP_GDS | SPEC_NOT_AFFECTED)));
    /* ARCH_CAPABILITIES' bits mean nothing when CPUID says it isn't there. */
    f = intel(0, EDX_SPEC_CTRL | EDX_MD_CLEAR, CAP_IBRS_ALL | CAP_MDS_NO, false, false);
    KCHECK(!(f & SPEC_EIBRS));
    KCHECK(f & SPEC_VERW);
    /* The Legion's class (Comet Lake H): eIBRS, MDS_NO, MD_CLEAR, no
     * TSX, no BHI_NO, Hyper-Threading, GDS microcode on: no VERW (MMIO
     * stale data alone needs none, and MD_CLEAR doesn't clear for it), a
     * BHI gap, no SMT gap (eIBRS covers the predictor, nothing to clear). */
    uint32_t cml = EDX_SPEC_CTRL | EDX_ARCH_CAPS | EDX_MD_CLEAR;
    f = intel(0, cml, CAP_IBRS_ALL | CAP_MDS_NO | CAP_GDS_CTRL, true, true);
    KCHECK(f & SPEC_EIBRS);
    KCHECK(f & SPEC_NOT_AFFECTED);
    KCHECK(!(f & SPEC_VERW));
    KCHECK(f & SPEC_GAP_BHI);
    KCHECK(!(f & (SPEC_GAP_SMT | SPEC_GAP_GDS | SPEC_GAP_CLEAR)));
    /* The same with the GDS microcode off, or without GDS_CTRL: a gap. */
    KCHECK(intel(0, cml, CAP_IBRS_ALL | CAP_MDS_NO | CAP_GDS_CTRL, true, false) & SPEC_GAP_GDS);
    KCHECK(intel(0, cml, CAP_IBRS_ALL | CAP_MDS_NO, true, true) & SPEC_GAP_GDS);
    KCHECK(!(intel(0, cml, CAP_IBRS_ALL | CAP_MDS_NO | CAP_GDS_NO | CAP_BHI_NO, true, false) &
             (SPEC_GAP_GDS | SPEC_GAP_BHI)));
    /* TAA: safe from MDS, but TSX and no TAA_NO: VERW (with MD_CLEAR), and
     * then Hyper-Threading leaves the sibling open. */
    f = intel(EBX_RTM, cml, CAP_IBRS_ALL | CAP_MDS_NO, true, true);
    KCHECK(f & SPEC_VERW);
    KCHECK(f & SPEC_GAP_SMT);
    KCHECK(!(intel(EBX_RTM, cml, CAP_IBRS_ALL | CAP_MDS_NO | CAP_TAA_NO, false, true) &
             SPEC_VERW));
    /* Hit by MDS, no MD_CLEAR: the gap, and no VERW that would clear nothing. */
    f = intel(0, EDX_SPEC_CTRL | EDX_ARCH_CAPS, CAP_IBRS_ALL, false, true);
    KCHECK(f & SPEC_GAP_CLEAR);
    KCHECK(!(f & SPEC_VERW));
    /* IBRS without IBRS_ALL, Hyper-Threading: no eIBRS, so no STIBP - a gap. */
    f = intel(0, cml, CAP_MDS_NO, true, true);
    KCHECK(f & SPEC_IBPB);
    KCHECK(!(f & SPEC_EIBRS));
    KCHECK(f & SPEC_GAP_SMT);
    /* AMD: its own leaf; nothing to clear; never Intel's gaps. */
    struct spec_cpu amd = { .amd = true, .amd_ebx = (1u << 12) | (1u << 14), .smt = false };
    f = spec_decide(&amd);
    KCHECK(f & SPEC_IBPB);
    KCHECK(f & SPEC_HAS_SPEC_CTRL);
    KCHECK(f & SPEC_NOT_AFFECTED);
    KCHECK(!(f & (SPEC_VERW | SPEC_GAP_BHI | SPEC_GAP_GDS | SPEC_GAP_CLEAR)));
}

KTEST(a_table_index_is_masked_past_the_end)
{
    /* Use volatile inputs, so the compiler can't fold the asm away. */
    volatile uint64_t size = 64, idx;
    idx = 0;          KCHECK_EQ(spec_index(idx, size), 0u);
    idx = 63;         KCHECK_EQ(spec_index(idx, size), 63u);
    idx = 64;         KCHECK_EQ(spec_index(idx, size), 0u);
    idx = 65;         KCHECK_EQ(spec_index(idx, size), 0u);
    idx = UINT64_MAX; KCHECK_EQ(spec_index(idx, size), 0u);
    idx = 1ull << 63; KCHECK_EQ(spec_index(idx, size), 0u);
    size = 0; idx = 0; KCHECK_EQ(spec_index(idx, size), 0u);
}

KTEST(speculation_protections_are_on_as_decided)
{
    uint32_t f = spec_flags();
    KCHECK(f & SPEC_SWAPGS_FENCE);
    KCHECK_EQ(spec_verw_on_return, (f & SPEC_VERW) ? 1 : 0);
    /* Every CPU, as each read SPEC_CTRL back after setting it. */
    for (uint32_t i = 0; i < cpu_count(); i++) {
        struct cpu *c = cpu_at(i);
        KCHECK(c != NULL);
        if (c != NULL && (f & SPEC_EIBRS))
            KCHECK(c->spec_ctrl & 1);
    }
    if (f & SPEC_EIBRS)
        KCHECK(rdmsr(0x48) & 1);
    if (!(f & SPEC_HAS_SPEC_CTRL))
        KCHECK(!(f & (SPEC_EIBRS | SPEC_IBPB)));
}

KTEST(an_ibpb_comes_only_when_the_account_or_agent_changes)
{
    static struct process person, again, other, agent;
    memset(&person, 0, sizeof person);
    person.cred.uid = 1000;
    again = person;
    other = person;
    other.cred.uid = 1001;
    agent = person;
    agent.cred.agent = 7;
    /* The rule, whatever this CPU has. */
    uint64_t last = SPEC_NO_DOMAIN;
    KCHECK(!spec_domain_step(&last, spec_domain_of(&person)));  /* the first */
    KCHECK(!spec_domain_step(&last, spec_domain_of(&again)));   /* same both */
    KCHECK(spec_domain_step(&last, spec_domain_of(&other)));    /* account */
    KCHECK(spec_domain_step(&last, spec_domain_of(&agent)));    /* agent */
    KCHECK(!spec_domain_step(&last, spec_domain_of(&agent)));
    /* And through the scheduler's call on this CPU: IBPBs as the rule
     * says where the CPU has IBPB, none where it hasn't. Interrupts off,
     * so no real switch comes in between. */
    bool has = (spec_flags() & SPEC_IBPB) != 0;
    uint64_t flags = irq_save();
    uint64_t saved = this_cpu()->spec_domain;       /* the real one, put back */
    spec_switch_to(&person);
    uint64_t base = spec_ibpb_count();
    spec_switch_to(&again);
    spec_switch_to(&other);
    spec_switch_to(&agent);
    uint64_t issued = spec_ibpb_count() - base;
    /* The next real switch must see what really ran here last, not a
     * stand-in (it would skip an IBPB it needs). */
    this_cpu()->spec_domain = saved;
    irq_restore(flags);
    KCHECK_EQ(issued, has ? 2u : 0u);
}

/* The VERW path of the return to a program (interrupts.asm, user_entry.asm)
 * runs: forced on, a program starts, makes system calls, takes signals and
 * ends normally (QEMU's CPU has no MD_CLEAR, so it is off by itself). */
KTEST(programs_run_with_verw_on_every_return)
{
    spec_force_verw_for_tests(true);
    KCHECK_EQ(spec_verw_on_return, 1);
    const char *argv[] = { "signaltest" };
    struct process *p = NULL;
    int err = process_spawn_agent(argv[0], argv, 1, NULL, "/", 0, NULL, NULL, NULL, NULL,
                                  AGENT_INHERIT, &p);
    KCHECK_EQ(err, 0);
    int code = -1;
    if (err == 0 && p != NULL) {
        if (process_wait(p, &code, false, timer_deadline_ms(60000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(p);
    }
    spec_force_verw_for_tests(false);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(spec_verw_on_return, (spec_flags() & SPEC_VERW) ? 1 : 0);
}

/* An NMI that comes while a program runs returns through the paranoid
 * path (interrupts.asm), which must clear the buffers too (fresh review,
 * K870). With VERW forced on, busy programs on the other CPUs take NMIs
 * until some arrived in user mode, and keep running. Needs a second CPU. */
KTEST(an_nmi_in_a_program_returns_through_verw)
{
    if (cpu_count() < 2)
        return;                         /* one CPU: the NMI would land here */
    struct process *spin[3] = { NULL, NULL, NULL };
    const char *argv[] = { "spin", "busy" };
    for (int i = 0; i < 3; i++)
        KCHECK_EQ(process_spawn("spin", argv, 2, NULL, &spin[i]), 0);
    spec_force_verw_for_tests(true);
    uint64_t before = idt_user_nmis();
    uint64_t deadline = timer_deadline_ms(20000);
    uint32_t me = this_cpu()->index;
    while (idt_user_nmis() - before < 20 && timer_ticks() < deadline) {
        for (uint32_t i = 0; i < cpu_count(); i++) {
            struct cpu *c = cpu_at(i);
            if (c != NULL && c->index != me)
                lapic_send_nmi(c->apic_id);
        }
        thread_sleep_ms(1);
    }
    uint64_t landed = idt_user_nmis() - before;
    spec_force_verw_for_tests(false);
    for (int i = 0; i < 3; i++) {
        if (spin[i] == NULL)
            continue;
        int code;
        /* Still running: the programs ran on through it all. */
        KCHECK_EQ(process_wait(spin[i], &code, false, timer_ticks()), -ETIMEDOUT);
        process_kill(spin[i]);
        process_wait(spin[i], &code, false, WAIT_FOREVER);
        process_release(spin[i]);
    }
    KCHECK(landed >= 20);
}

