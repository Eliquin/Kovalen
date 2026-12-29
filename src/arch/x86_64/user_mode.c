/*
 * user_mode.c - prepare the CPU for user programs.
 *
 * THREE THINGS
 *
 * 1. THE FPU / SSE / AVX UNIT
 *    The kernel is compiled without floating point or SSE instructions
 *    (see GNUmakefile), but user programs use them: the compiler emits SSE
 *    for floating point and for fast copying, and video decoders want AVX2.
 *    Those registers (x87, xmm/ymm/zmm, MXCSR) are part of a program's
 *    state just like rax is, so the scheduler must save and restore them
 *    when switching between programs. fpu.c switches the unit on (with
 *    XSAVE where the processor has it) and records what a freshly reset
 *    unit looks like, as the starting state for new programs.
 *
 * 2. SMEP AND SMAP (if the CPU has them)
 *    Two cheap but powerful protections against kernel bugs:
 *      SMEP: the kernel may never EXECUTE code in user pages. A classic
 *            attack makes the kernel jump to code a program prepared.
 *      SMAP: the kernel may not READ or WRITE user pages, except inside
 *            the copy functions (see user_access_begin in user_mode.h).
 *
 * 3. THE SYSCALL INSTRUCTION
 *    Four MSRs configure it:
 *      EFER.SCE  switch the instruction on
 *      STAR      which segment selectors to load. syscall sets CS to
 *                STAR[47:32] and SS to that + 8: 0x08 and 0x10, our kernel
 *                code and data. (sysret would use STAR[63:48] + 16 and + 8
 *                for user code/data - which is why gdt.c orders the user
 *                entries data-then-code.)
 *      LSTAR     the address to jump to: syscall_entry
 *      FMASK     RFLAGS bits to clear on entry: IF (no interrupts until we
 *                are on a kernel stack), DF (C expects it clear), TF (no
 *                single-stepping into the kernel), AC (SMAP stays active)
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/user_mode.h"
#include "arch/x86_64/spec.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/percpu.h"
#include "lib/string.h"
#include "lib/klog.h"

/* In user_entry.asm. */
extern void syscall_entry(void);

#define RFLAGS_TF (1ul << 8)
#define RFLAGS_DF (1ul << 10)
#define RFLAGS_AC (1ul << 18)
#define RFLAGS_NT (1ul << 14)    /* "nested task": legacy, never valid in 64-bit mode */

bool smap_enabled;
static bool smep_enabled;
static bool umip_enabled;

bool cpu_has_smep(void) { return smep_enabled; }
bool cpu_has_smap(void) { return smap_enabled; }
bool cpu_has_umip(void) { return umip_enabled; }

/*
 * CR4 BITS THE FIRMWARE MAY LEAVE ON (K876). Kovalen sets the CR4 bits it
 * uses and keeps the rest as the boot loader handed them over - but some
 * it does not use must be OFF, or a program gets powers nobody gave it:
 *   FSGSBASE  wrgsbase in ring 3 could set GS to a kernel-looking address,
 *             and interrupt_paranoid takes such a GS for the kernel's -
 *             an NMI would then run on the program's GS
 *   PCE       rdpmc in ring 3: the performance counters, a timing side
 *             channel (Kovalen programs none)
 *   PKE, PKS  protection keys: wrpkru in ring 3 changes access the page
 *             tables don't know of; PKS is the kernel's version (its key
 *             register is never set up here)
 *   CET       control-flow enforcement, set up by nothing in Kovalen
 * (CR4 is a control register, not an MSR: the MSR rule doesn't apply.)
 */
#define CR4_UNUSED (CR4_FSGSBASE | CR4_PCE | CR4_PKE | CR4_PKS | CR4_CET)

void user_mode_drop_unused_cr4(void)
{
    uint64_t cr4 = read_cr4();
    if (cr4 & CR4_UNUSED)
        write_cr4(cr4 & ~CR4_UNUSED);
    this_cpu()->cr4 = read_cr4();
}

static void protections_setup(void)
{
    user_mode_drop_unused_cr4();
    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax < 7)
        return;
    cpuid(7, &eax, &ebx, &ecx, &edx);   /* leaf 7, sub-leaf 0 (ecx = 0) */
    uint64_t cr4 = read_cr4();
    if (ebx & (1u << 7)) {
        cr4 |= CR4_SMEP;
        smep_enabled = true;
    }
    if (ebx & (1u << 20)) {
        cr4 |= CR4_SMAP;
        smap_enabled = true;
    }
    /* UMIP: sgdt, sidt, sldt, smsw and str work only in the kernel. In
     * ring 3 they would tell a program where the kernel keeps its tables
     * - a first step to attacking them. */
    if (ecx & (1u << 2)) {
        cr4 |= CR4_UMIP;
        umip_enabled = true;
    }
    write_cr4(cr4);
    this_cpu()->cr4 = read_cr4();
}

static void syscall_setup(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
    wrmsr(MSR_STAR, ((uint64_t)(USER_DATA_SELECTOR & ~3) - 8) << 48 |
                    (uint64_t)KERNEL_CODE_SELECTOR << 32);
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    /* NT must be cleared too: ring 3 can set it with popf, `syscall` (unlike
     * an interrupt gate) does not clear it, and an iretq with NT=1 in
     * 64-bit mode is a #GP - in the KERNEL, i.e. a panic any program could
     * trigger. (Linux fixed the same hole in 2014.) */
    wrmsr(MSR_FMASK, RFLAGS_IF | RFLAGS_TF | RFLAGS_DF | RFLAGS_AC | RFLAGS_NT);
}

void user_mode_init(void)
{
    fpu_init_boot();
    protections_setup();
    /* Kovalen runs without them, but a kernel bug then becomes much easier
     * to exploit from a program: say so loudly, once (audit MM-18). */
    if (!smep_enabled)
        klog_warn("CPU: no SMEP - the kernel may run code from program memory");
    if (!smap_enabled)
        klog_warn("CPU: no SMAP - the kernel may read program memory by mistake");
    spec_init();
    syscall_setup();
}

void user_mode_init_cpu(void)
{
    /* The same as the boot CPU, minus what is decided once for all: the
     * clean FPU image, XCR0, and whether SMEP/SMAP/UMIP are in use (every
     * CPU of a machine has the same features). */
    fpu_init_cpu();
    user_mode_drop_unused_cr4();
    uint64_t cr4 = read_cr4();
    if (smep_enabled)
        cr4 |= CR4_SMEP;
    if (smap_enabled)
        cr4 |= CR4_SMAP;
    if (umip_enabled)
        cr4 |= CR4_UMIP;
    write_cr4(cr4);
    this_cpu()->cr4 = read_cr4();
    spec_init_cpu();
    syscall_setup();
}

void user_mode_set_kernel_stack(uint64_t stack_top)
{
    gdt_set_kernel_stack(stack_top);
    this_cpu()->syscall_stack = stack_top;
}
