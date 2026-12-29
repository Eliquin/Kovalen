/*
 * spec.c - the speculative-execution protections. See spec.h.
 *
 * The processor's abilities, from the Intel SDM and Intel's "Speculative
 * Execution Side Channel Mitigations" and "Affected Processors" guidance:
 *
 *   CPUID 7 EDX bit 26  IBRS and IBPB (SPEC_CTRL bit 0, PRED_CMD bit 0)
 *   CPUID 7 EDX bit 29  IA32_ARCH_CAPABILITIES (MSR 0x10A) exists
 *   CPUID 7 EDX bit 10  MD_CLEAR: VERW also empties the CPU's buffers
 *   ARCH_CAPABILITIES   bit 1 IBRS_ALL (Enhanced IBRS), bit 5 MDS_NO,
 *                       bits 13-15 SBDR_SSDP_NO, FBSDP_NO, PSDP_NO (not
 *                       affected by MMIO stale data), bit 17 FB_CLEAR
 *
 * Linux's arch/x86/kernel/cpu/bugs.c was read to understand the choices
 * (no code taken): Enhanced IBRS is set once and left on; IBPB is issued
 * when the next task may attack the last; VERW goes on the return to user
 * space when MDS or MMIO stale data applies.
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
               SPEC_SWAPGS_FENCE == HWINFO_SPEC_SWAPGS_FENCE, "spec.h and abi/hwinfo.h agree");

#define MSR_SPEC_CTRL          0x48
#define MSR_PRED_CMD           0x49
#define MSR_ARCH_CAPABILITIES  0x10A

#define SPEC_CTRL_IBRS         (1ull << 0)
#define PRED_CMD_IBPB          (1ull << 0)

#define CPUID7_EDX_MD_CLEAR    (1u << 10)
#define CPUID7_EDX_SPEC_CTRL   (1u << 26)
#define CPUID7_EDX_ARCH_CAPS   (1u << 29)

#define ARCH_CAP_IBRS_ALL      (1ull << 1)
#define ARCH_CAP_MDS_NO        (1ull << 5)
#define ARCH_CAP_SBDR_SSDP_NO  (1ull << 13)
#define ARCH_CAP_FBSDP_NO      (1ull << 14)
#define ARCH_CAP_PSDP_NO       (1ull << 15)
#define ARCH_CAP_FB_CLEAR      (1ull << 17)

/* No program has run on a CPU yet (no account and agent are these). */
#define NO_DOMAIN SPEC_NO_DOMAIN

static uint32_t flags;
static uint64_t arch_caps;
uint8_t spec_verw_on_return;
/* VERW's operand (interrupts.asm, user_entry.asm): any valid selector
 * empties the buffers with MD_CLEAR; the kernel's data segment, as Intel's
 * guidance shows. */
const uint16_t verw_selector = KERNEL_DATA_SELECTOR;

uint32_t spec_decide(uint32_t edx, uint64_t caps)
{
    uint32_t f = SPEC_SWAPGS_FENCE;
    if (!(edx & CPUID7_EDX_ARCH_CAPS))
        caps = 0;                       /* not there: nothing it says holds */
    else
        f |= SPEC_HAS_ARCH_CAPS;
    if (edx & CPUID7_EDX_SPEC_CTRL) {
        f |= SPEC_HAS_SPEC_CTRL | SPEC_IBPB;
        if (caps & ARCH_CAP_IBRS_ALL)
            f |= SPEC_EIBRS;
    }
    /* MDS and MMIO stale data: a CPU says it is safe from both, or VERW
     * (with MD_CLEAR, or FB_CLEAR for the MMIO case) empties the buffers
     * on the way back to a program. Without either, nothing helps. */
    bool mds = !(caps & ARCH_CAP_MDS_NO);
    bool mmio = !((caps & ARCH_CAP_SBDR_SSDP_NO) && (caps & ARCH_CAP_FBSDP_NO) &&
                  (caps & ARCH_CAP_PSDP_NO));
    bool clears = (edx & CPUID7_EDX_MD_CLEAR) || (caps & ARCH_CAP_FB_CLEAR);
    if (edx & CPUID7_EDX_MD_CLEAR)
        f |= SPEC_HAS_MD_CLEAR;
    if (!mds && !mmio)
        f |= SPEC_NOT_AFFECTED;
    else if (clears)
        f |= SPEC_VERW;
    return f;
}

/* This CPU: SPEC_CTRL as decided, no program run here yet. */
static void apply_here(void)
{
    if (flags & SPEC_EIBRS)
        wrmsr(MSR_SPEC_CTRL, rdmsr(MSR_SPEC_CTRL) | SPEC_CTRL_IBRS);
    this_cpu()->spec_domain = NO_DOMAIN;
}

void spec_init(void)
{
    uint32_t a, b, c, d = 0;
    cpuid(0, &a, &b, &c, &d);
    uint32_t edx7 = 0;
    if (a >= 7) {
        cpuid(7, &a, &b, &c, &d);
        edx7 = d;
    }
    arch_caps = (edx7 & CPUID7_EDX_ARCH_CAPS) ? rdmsr(MSR_ARCH_CAPABILITIES) : 0;
    flags = spec_decide(edx7, arch_caps);
    __atomic_store_n(&spec_verw_on_return, (flags & SPEC_VERW) ? 1 : 0, __ATOMIC_RELEASE);
    apply_here();
    klog_info("CPU: speculation: %s; %s; %s; lfence after swapgs",
              (flags & SPEC_EIBRS) ? "Enhanced IBRS on"
              : (flags & SPEC_HAS_SPEC_CTRL) ? "no Enhanced IBRS (the kernel's indirect jumps "
                                               "are not protected: K870)"
              : "no IBRS/IBPB on this CPU",
              (flags & SPEC_IBPB) ? "IBPB between accounts and agents" : "no IBPB",
              (flags & SPEC_NOT_AFFECTED) ? "not affected by MDS or MMIO stale data"
              : (flags & SPEC_VERW) ? "VERW on every return to a program"
              : "affected by MDS or MMIO stale data with no way to clear (newer microcode may "
                "add MD_CLEAR)");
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
