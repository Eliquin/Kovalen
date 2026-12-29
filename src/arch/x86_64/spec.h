/*
 * spec.h - the speculative-execution protections (audit 3, K870).
 *
 * A processor runs ahead of itself: it guesses where branches go and
 * executes instructions it may later throw away. What those guesses
 * touched stays in caches and buffers, and a program can measure that.
 * The attacks named Spectre, MDS and their kin turn this into reading
 * memory one may not read: the kernel's, or another program's. spec.c
 * turns on what the processor offers against them, once per CPU, and the
 * entry code (interrupts.asm) and the scheduler use what it decided:
 *
 *   Enhanced IBRS   SPEC_CTRL bit 0, set once on CPUs that have it
 *                   (ARCH_CAPABILITIES IBRS_ALL): a program can't put
 *                   targets in the predictor for the kernel's indirect
 *                   jumps, nor for another thread's. Not against Branch
 *                   History Injection (CPUs without BHI_NO): that gap is
 *                   SPEC_GAP_BHI, open in K870.
 *   IBPB            PRED_CMD, on a switch to a program of another
 *                   account or agent: what one trained in the branch
 *                   predictor can't steer the next (spec_switch_to).
 *   VERW            on every return to a program (also from an NMI),
 *                   when the CPU is affected by MDS or TAA and has
 *                   MD_CLEAR: empties the buffers the kernel's data passed
 *                   through. MMIO stale data alone needs none: it reaches
 *                   data only through virtual machines, which Kovalen
 *                   doesn't run (Linux clears for it only on VM entry).
 *   lfence          after the conditional swapgs on interrupt entry: no
 *                   load through the wrong GS is guessed (interrupts.asm).
 *   spec_index      a table index made safe from a guessed bounds check
 *                   (the system call table, the handle tables).
 *
 * What it can't cover is said, not hidden: the SPEC_GAP_* flags, in the
 * log and in hwinfo for programs.
 *
 * Owner, 29 December 2026: SPEC_CTRL (0x48) and PRED_CMD (0x49) may be
 * written, with their cost measured. What is not done (no eIBRS: the
 * kernel's own indirect jumps; SSBD per program; RSB filling) is K870.
 */
#ifndef ARCH_X86_64_SPEC_H
#define ARCH_X86_64_SPEC_H

#include <stdint.h>
#include <stdbool.h>

struct process;

/* What spec_init found and turned on (hwinfo's HWINFO_SPEC_* bits are
 * the same values, for programs). */
#define SPEC_HAS_SPEC_CTRL  (1u << 0)   /* IBRS/IBPB exist (CPUID 7 EDX 26)  */
#define SPEC_HAS_ARCH_CAPS  (1u << 1)   /* ARCH_CAPABILITIES readable        */
#define SPEC_HAS_MD_CLEAR   (1u << 2)   /* VERW empties the buffers          */
#define SPEC_EIBRS          (1u << 3)   /* Enhanced IBRS on, every CPU       */
#define SPEC_IBPB           (1u << 4)   /* IBPB between accounts and agents  */
#define SPEC_VERW           (1u << 5)   /* VERW on every return to a program */
#define SPEC_NOT_AFFECTED   (1u << 6)   /* nothing to clear on return (MDS, TAA) */
#define SPEC_SWAPGS_FENCE   (1u << 7)   /* lfence after swapgs (always)      */
#define SPEC_GAP_BHI        (1u << 8)   /* Branch History Injection open     */
#define SPEC_GAP_SMT        (1u << 9)   /* a sibling thread is not covered   */
#define SPEC_GAP_GDS        (1u << 10)  /* Gather Data Sampling, no microcode */
#define SPEC_GAP_CLEAR      (1u << 11)  /* must clear on return, can't (microcode) */
/* The same numbers as the ABI's (abi/hwinfo.h), checked in spec.c. */

/* The boot CPU: read the processor's abilities, decide, apply. Before any
 * program runs. Says what it did in the log. */
void spec_init(void);
/* Every other CPU, as it starts: the same choices. */
void spec_init_cpu(void);
/* SPEC_* */
uint32_t spec_flags(void);
/* IA32_ARCH_CAPABILITIES as read (0 if the CPU has none). */
uint64_t spec_arch_capabilities(void);
/* The scheduler, after loading `p`'s address space on this CPU: an IBPB
 * if the last program here belonged to another account or agent. */
void spec_switch_to(const struct process *p);
/* Tests only: VERW on every return to a program even where the CPU
 * doesn't need it (VERW is a valid instruction everywhere), so the entry
 * code's path runs under QEMU; false puts back what spec_init chose. */
void spec_force_verw_for_tests(bool on);
/* The rule spec_switch_to applies, apart (a test checks it): `last` is
 * the CPU's last account and agent (SPEC_NO_DOMAIN: none yet); true when
 * the switch to `next` needs an IBPB. Updates `last`. */
#define SPEC_NO_DOMAIN UINT64_MAX
bool spec_domain_step(uint64_t *last, uint64_t next);
uint64_t spec_domain_of(const struct process *p);
/* How many IBPBs this CPU issued (the tests, the benchmarks). */
uint64_t spec_ibpb_count(void);

/* What spec_init reads from the processor, for spec_decide. */
struct spec_cpu {
    bool     intel, amd;        /* CPUID 0's vendor                         */
    uint32_t edx7, ebx7;        /* CPUID 7.0                                */
    uint32_t amd_ebx;           /* CPUID 0x80000008 EBX (AMD's IBRS/IBPB)   */
    uint64_t caps;              /* ARCH_CAPABILITIES (ignored if absent)    */
    bool     smt;               /* more than one thread per core (CPUID 0xB) */
    bool     gds_mitigated;     /* MCU_OPT_CTRL says the GDS microcode is on */
};
/* The rule spec_init applies, apart (a test checks it): the SPEC_* flags
 * to use on such a processor. */
uint32_t spec_decide(const struct spec_cpu *cpu);

/* interrupts.asm reads it on every return to a program: VERW or not. */
extern uint8_t spec_verw_on_return;

/*
 * `index` if it is below `size`, else 0 - also while the processor is
 * still guessing the bounds check before it: cmp sets the carry flag only
 * for index < size, sbb turns that into a mask of all ones or zero, and no
 * branch is there to guess. Use it after the real check, on the value
 * that indexes the table. (Linux's array_index_nospec does the same.)
 */
static inline uint64_t spec_index(uint64_t index, uint64_t size)
{
    uint64_t mask;
    __asm__ ("cmp %2, %1\n\tsbb %0, %0" : "=r"(mask) : "r"(index), "r"(size) : "cc");
    return index & mask;
}

#endif
