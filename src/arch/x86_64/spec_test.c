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

#define EDX_MD_CLEAR   (1u << 10)
#define EDX_SPEC_CTRL  (1u << 26)
#define EDX_ARCH_CAPS  (1u << 29)
#define CAP_IBRS_ALL   (1ull << 1)
#define CAP_MDS_NO     (1ull << 5)
#define CAP_MMIO_NO    ((1ull << 13) | (1ull << 14) | (1ull << 15))
#define CAP_FB_CLEAR   (1ull << 17)

KTEST(speculation_protections_follow_what_the_cpu_says)
{
    /* Nothing: only the swapgs fence, which needs nothing. And affected
     * by MDS with no way to clear - so no VERW, and not "not affected". */
    KCHECK_EQ(spec_decide(0, 0), SPEC_SWAPGS_FENCE);
    /* A Comet Lake as Intel lists it: IBRS/IBPB, ARCH_CAPABILITIES with
     * IBRS_ALL and MDS_NO, MD_CLEAR, but affected by MMIO stale data. */
    uint32_t f = spec_decide(EDX_SPEC_CTRL | EDX_ARCH_CAPS | EDX_MD_CLEAR,
                             CAP_IBRS_ALL | CAP_MDS_NO);
    KCHECK(f & SPEC_EIBRS);
    KCHECK(f & SPEC_IBPB);
    KCHECK(f & SPEC_VERW);
    KCHECK(!(f & SPEC_NOT_AFFECTED));
    /* Safe from both: no VERW. */
    f = spec_decide(EDX_SPEC_CTRL | EDX_ARCH_CAPS | EDX_MD_CLEAR,
                    CAP_IBRS_ALL | CAP_MDS_NO | CAP_MMIO_NO);
    KCHECK(f & SPEC_NOT_AFFECTED);
    KCHECK(!(f & SPEC_VERW));
    /* IBRS without IBRS_ALL: IBPB, but no Enhanced IBRS. */
    f = spec_decide(EDX_SPEC_CTRL | EDX_ARCH_CAPS, CAP_MDS_NO | CAP_MMIO_NO);
    KCHECK(f & SPEC_IBPB);
    KCHECK(!(f & SPEC_EIBRS));
    /* ARCH_CAPABILITIES' bits mean nothing when CPUID says it isn't
     * there: an older CPU, affected, cleared by MD_CLEAR. */
    f = spec_decide(EDX_SPEC_CTRL | EDX_MD_CLEAR, CAP_IBRS_ALL | CAP_MDS_NO | CAP_MMIO_NO);
    KCHECK(!(f & SPEC_EIBRS));
    KCHECK(!(f & SPEC_HAS_ARCH_CAPS));
    KCHECK(f & SPEC_VERW);
    /* FB_CLEAR alone clears for MMIO stale data (MDS_NO set). */
    f = spec_decide(EDX_ARCH_CAPS, CAP_MDS_NO | CAP_FB_CLEAR);
    KCHECK(f & SPEC_VERW);
    /* Affected, nothing to clear with: honest - neither flag. */
    f = spec_decide(EDX_ARCH_CAPS, CAP_MDS_NO);
    KCHECK(!(f & SPEC_VERW));
    KCHECK(!(f & SPEC_NOT_AFFECTED));
}

KTEST(speculation_protections_are_on_as_decided)
{
    uint32_t f = spec_flags();
    KCHECK(f & SPEC_SWAPGS_FENCE);
    KCHECK_EQ(spec_verw_on_return, (f & SPEC_VERW) ? 1 : 0);
    if (f & SPEC_EIBRS)
        KCHECK(rdmsr(0x48) & 1);        /* this CPU; spec_init_cpu sets every one */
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
    spec_switch_to(&person);
    uint64_t base = spec_ibpb_count();
    spec_switch_to(&again);
    spec_switch_to(&other);
    spec_switch_to(&agent);
    uint64_t issued = spec_ibpb_count() - base;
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

