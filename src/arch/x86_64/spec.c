/*
 * spec.c - the speculative-execution protections. See spec.h.
 *
 * The processor's abilities, from the Intel SDM and Intel's "Speculative
 * Execution Side Channel Mitigations" and "Affected Processors" guidance:
 *
 *   CPUID 7 EDX bit 26  IBRS and IBPB (SPEC_CTRL bit 0, PRED_CMD bit 0)
 *   CPUID 7 EDX bit 29  IA32_ARCH_CAPABILITIES (MSR 0x10A) exists
 *   CPUID 7 EDX bit 10  MD_CLEAR: VERW also empties the CPU's buffers
 *   CPUID 7 EBX bit 11  RTM (TSX), the way into TAA
 *   ARCH_CAPABILITIES   bit 1 IBRS_ALL (Enhanced IBRS), bit 5 MDS_NO,
 *                       bit 8 TAA_NO, bit 20 BHI_NO, bit 25 GDS_CTRL,
 *                       bit 26 GDS_NO
 *   MSR 0x123 bit 4     GDS_MITG_DIS (read only: 0 = the microcode's GDS
 *                       protection is on)
 *   AMD CPUID 0x80000008 EBX  bit 12 IBPB, bit 14 IBRS; AMD is not hit by
 *                       MDS or TAA (AMD's guidance)
 *
 * Linux's arch/x86/kernel/cpu/bugs.c was read to understand the choices
 * (no code taken): Enhanced IBRS is set once and left on; IBPB is issued
 * when the next task may attack the last; VERW goes on the return to user
 * space when MDS or TAA applies and MD_CLEAR is there (for MMIO stale data
 * alone, only on entry to a virtual machine; with MDS_NO, MD_CLEAR alone
 * does not clear for MMIO - that needs FB_CLEAR - so it is not counted).
 *
 * Kovalen's one choice of its own: IBPB is issued when the account or the
 * agent changes (a person's programs and an agent's never share it). Two
 * programs of one account can already read each other's files; when apps
 * get their own rights (ROADMAP's "apps from strangers"), the rule widens
 * to the app (K870).
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/spec.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "proc/process.h"
#include "lib/klog.h"
#include "abi/hwinfo.h"
#include "arch/x86_64/gdt.h"

_Static_assert(SPEC_HAS_SPEC_CTRL == HWINFO_SPEC_HAS_SPEC_CTRL && SPEC_HAS_ARCH_CAPS ==
               HWINFO_SPEC_HAS_ARCH_CAPS && SPEC_HAS_MD_CLEAR == HWINFO_SPEC_HAS_MD_CLEAR &&
               SPEC_EIBRS == HWINFO_SPEC_EIBRS && SPEC_IBPB == HWINFO_SPEC_IBPB &&
               SPEC_VERW == HWINFO_SPEC_VERW && SPEC_NOT_AFFECTED == HWINFO_SPEC_NOT_AFFECTED &&
               SPEC_SWAPGS_FENCE == HWINFO_SPEC_SWAPGS_FENCE && SPEC_GAP_BHI ==
               HWINFO_SPEC_GAP_BHI && SPEC_GAP_SMT == HWINFO_SPEC_GAP_SMT &&
               SPEC_GAP_GDS == HWINFO_SPEC_GAP_GDS && SPEC_GAP_CLEAR == HWINFO_SPEC_GAP_CLEAR,
               "spec.h and abi/hwinfo.h agree");

#define MSR_SPEC_CTRL          0x48
#define MSR_PRED_CMD           0x49
#define MSR_ARCH_CAPABILITIES  0x10A

#define SPEC_CTRL_IBRS         (1ull << 0)
#define PRED_CMD_IBPB          (1ull << 0)

#define CPUID7_EBX_RTM         (1u << 11)
#define CPUID7_EDX_MD_CLEAR    (1u << 10)
#define AMD_EBX_IBPB           (1u << 12)
#define AMD_EBX_IBRS           (1u << 14)
#define MSR_MCU_OPT_CTRL       0x123
#define MCU_GDS_MITG_DIS       (1ull << 4)
#define CPUID7_EDX_SPEC_CTRL   (1u << 26)
#define CPUID7_EDX_ARCH_CAPS   (1u << 29)

#define ARCH_CAP_IBRS_ALL      (1ull << 1)
#define ARCH_CAP_MDS_NO        (1ull << 5)
#define ARCH_CAP_TAA_NO        (1ull << 8)
#define ARCH_CAP_BHI_NO        (1ull << 20)
#define ARCH_CAP_GDS_CTRL      (1ull << 25)
#define ARCH_CAP_GDS_NO        (1ull << 26)

/* No program has run on a CPU yet (no account and agent are these). */
#define NO_DOMAIN SPEC_NO_DOMAIN

static uint32_t flags;
static uint64_t arch_caps;
uint8_t spec_verw_on_return;
/* VERW's operand (interrupts.asm, user_entry.asm): any valid selector
 * empties the buffers with MD_CLEAR; the kernel's data segment, as Intel's
 * guidance shows. */
const uint16_t verw_selector = KERNEL_DATA_SELECTOR;

uint32_t spec_decide(const struct spec_cpu *cpu)
{
    uint32_t f = SPEC_SWAPGS_FENCE;
    if (cpu->amd) {
        /* AMD: IBRS/IBPB in its own leaf; not hit by MDS or TAA (nothing
         * to clear) nor by BHI or GDS. No Enhanced IBRS here (AMD's
         * automatic IBRS is K870). */
        if (cpu->amd_ebx & AMD_EBX_IBRS)
            f |= SPEC_HAS_SPEC_CTRL;
        if (cpu->amd_ebx & AMD_EBX_IBPB)
            f |= SPEC_IBPB;
        f |= SPEC_NOT_AFFECTED;
    } else {
        uint64_t caps = cpu->caps;
        if (!(cpu->edx7 & CPUID7_EDX_ARCH_CAPS))
            caps = 0;                   /* not there: nothing it says holds */
        else
            f |= SPEC_HAS_ARCH_CAPS;
        if (cpu->edx7 & CPUID7_EDX_SPEC_CTRL) {
            f |= SPEC_HAS_SPEC_CTRL | SPEC_IBPB;
            if (caps & ARCH_CAP_IBRS_ALL)
                f |= SPEC_EIBRS;
        }
        if (cpu->edx7 & CPUID7_EDX_MD_CLEAR)
            f |= SPEC_HAS_MD_CLEAR;
        /* What must be cleared on the way back to a program: MDS, or TAA
         * on a CPU that is safe from MDS but has TSX. MD_CLEAR's VERW
         * clears for both; without it, say so (SPEC_GAP_CLEAR). */
        bool mds = !(caps & ARCH_CAP_MDS_NO);
        bool taa = !mds && (cpu->ebx7 & CPUID7_EBX_RTM) && !(caps & ARCH_CAP_TAA_NO);
        if (!mds && !taa)
            f |= SPEC_NOT_AFFECTED;
        else if (cpu->edx7 & CPUID7_EDX_MD_CLEAR)
            f |= SPEC_VERW;
        else
            f |= SPEC_GAP_CLEAR;
        /* Only Intel's own bits can clear these two; without
         * ARCH_CAPABILITIES the CPU is too old to say, and nothing is
         * claimed either way. */
        if ((f & SPEC_HAS_ARCH_CAPS) && (f & SPEC_HAS_SPEC_CTRL) && !(caps & ARCH_CAP_BHI_NO))
            f |= SPEC_GAP_BHI;
        if ((f & SPEC_HAS_ARCH_CAPS) && !(caps & ARCH_CAP_GDS_NO) &&
            !((caps & ARCH_CAP_GDS_CTRL) && cpu->gds_mitigated))
            f |= SPEC_GAP_GDS;
    }
    /* Hyper-Threading: two programs share a core at once. Without
     * Enhanced IBRS the predictor is shared (no STIBP: K870), and a
     * buffer cleared on return can be read by the sibling meanwhile. */
    if (cpu->smt && (!(f & SPEC_EIBRS) || (f & (SPEC_VERW | SPEC_GAP_CLEAR))))
        f |= SPEC_GAP_SMT;
    return f;
}

/* This CPU: SPEC_CTRL as decided, no program run here yet. */
static void apply_here(void)
{
    struct cpu *c = this_cpu();
    if (flags & SPEC_EIBRS)
        wrmsr(MSR_SPEC_CTRL, rdmsr(MSR_SPEC_CTRL) | SPEC_CTRL_IBRS);
    /* Read back, so a test can check every CPU, not only its own. */
    c->spec_ctrl = (flags & SPEC_HAS_SPEC_CTRL) ? rdmsr(MSR_SPEC_CTRL) : 0;
    c->spec_domain = NO_DOMAIN;
}

/* More than one thread per core: CPUID 0xB's first level is the SMT
 * one, and it counts the threads of a core (1 with Hyper-Threading off). */
static bool smt_present(uint32_t max_leaf)
{
    if (max_leaf < 0xB)
        return false;
    uint32_t a, b, c, d;
    cpuid_count(0xB, 0, &a, &b, &c, &d);
    return ((c >> 8) & 0xFF) == 1 && (b & 0xFFFF) > 1;
}

void spec_init(void)
{
    uint32_t a, b, c, d = 0;
    struct spec_cpu cpu = { 0 };
    cpuid(0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    cpu.intel = b == 0x756E6547 && d == 0x49656E69 && c == 0x6C65746E;  /* GenuineIntel */
    cpu.amd = b == 0x68747541 && d == 0x69746E65 && c == 0x444D4163;    /* AuthenticAMD */
    if (max_leaf >= 7) {
        cpuid_count(7, 0, &a, &b, &c, &d);
        cpu.edx7 = d;
        cpu.ebx7 = b;
    }
    if (cpu.amd) {
        cpuid(0x80000000, &a, &b, &c, &d);
        if (a >= 0x80000008) {
            cpuid(0x80000008, &a, &b, &c, &d);
            cpu.amd_ebx = b;
        }
    }
    cpu.smt = smt_present(max_leaf);
    arch_caps = (!cpu.amd && (cpu.edx7 & CPUID7_EDX_ARCH_CAPS)) ? rdmsr(MSR_ARCH_CAPABILITIES) : 0;
    cpu.caps = arch_caps;
    if (arch_caps & ARCH_CAP_GDS_CTRL)      /* a read; nothing is written there */
        cpu.gds_mitigated = !(rdmsr(MSR_MCU_OPT_CTRL) & MCU_GDS_MITG_DIS);
    flags = spec_decide(&cpu);
    __atomic_store_n(&spec_verw_on_return, (flags & SPEC_VERW) ? 1 : 0, __ATOMIC_RELEASE);
    apply_here();
    klog_info("CPU: speculation: %s; %s; %s; lfence after swapgs",
              (flags & SPEC_EIBRS) ? "Enhanced IBRS on"
              : (flags & SPEC_HAS_SPEC_CTRL) ? "no Enhanced IBRS (the kernel's indirect jumps "
                                               "are not protected: K870)"
              : "no IBRS/IBPB on this CPU",
              (flags & SPEC_IBPB) ? "IBPB between accounts and agents" : "no IBPB",
              (flags & SPEC_NOT_AFFECTED) ? "nothing to clear on return (not hit by MDS or TAA)"
              : (flags & SPEC_VERW) ? "VERW on every return to a program"
              : "hit by MDS or TAA with no way to clear (newer microcode may add MD_CLEAR)");
    if (flags & (SPEC_GAP_BHI | SPEC_GAP_SMT | SPEC_GAP_GDS))
        klog_warn("CPU: speculation: not covered:%s%s%s (K870)",
                  (flags & SPEC_GAP_BHI) ? " Branch History Injection (no BHI_NO)" : "",
                  (flags & SPEC_GAP_SMT) ? " the sibling thread with Hyper-Threading on" : "",
                  (flags & SPEC_GAP_GDS) ? " Gather Data Sampling (no microcode fix)" : "");
}

void spec_init_cpu(void)
{
    apply_here();
}

void spec_force_verw_for_tests(bool on)
{
    bool want = on || (flags & SPEC_VERW);
    __atomic_store_n(&spec_verw_on_return, want ? 1 : 0, __ATOMIC_RELEASE);
}

uint32_t spec_flags(void)
{
    return flags;
}

uint64_t spec_arch_capabilities(void)
{
    return arch_caps;
}

uint64_t spec_domain_of(const struct process *p)
{
    return (uint64_t)p->cred.uid << 32 | p->cred.agent;
}

bool spec_domain_step(uint64_t *last, uint64_t next)
{
    /* The first program on a CPU needs none: nothing before it was a
     * program's. After that, one per change of account or agent. */
    if (*last == next)
        return false;
    bool ibpb = *last != NO_DOMAIN;
    *last = next;
    return ibpb;
}

void spec_switch_to(const struct process *p)
{
    if (!(flags & SPEC_IBPB) || p == NULL)
        return;
    struct cpu *c = this_cpu();
    if (spec_domain_step(&c->spec_domain, spec_domain_of(p))) {
        wrmsr(MSR_PRED_CMD, PRED_CMD_IBPB);
        c->spec_ibpbs++;
    }
}

uint64_t spec_ibpb_count(void)
{
    return this_cpu()->spec_ibpbs;
}
