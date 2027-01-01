/*
 * cpu.h - instructions that control the CPU itself.
 *
 * THE INTERRUPT FLAG (IF)
 * Bit 9 of the CPU's RFLAGS register decides whether hardware interrupts
 * (timer, keyboard, ...) are allowed in. "cli" clears it (interrupts wait),
 * "sti" sets it (interrupts come in). CPU exceptions ignore this flag.
 *
 * SAVE / RESTORE INSTEAD OF ON / OFF
 * Imagine function A disables interrupts and calls B. If B does "cli ...
 * sti", B would switch interrupts back ON while A still needs them OFF - a
 * nasty bug. So the safe pattern is:
 *
 *     uint64_t flags = irq_save();    // remember old state, then cli
 *     ... critical work ...
 *     irq_restore(flags);             // put back whatever it was before
 */
#ifndef ARCH_X86_64_CPU_H
#define ARCH_X86_64_CPU_H

#include <stdint.h>
#include <stdbool.h>

#define RFLAGS_IF (1ul << 9)    /* the interrupt flag */

/* Allow interrupts (STI = "set interrupt flag"). */
static inline void interrupts_enable(void)  { __asm__ volatile ("sti" ::: "memory"); }

/* Block interrupts (CLI = "clear interrupt flag"). */
static inline void interrupts_disable(void) { __asm__ volatile ("cli" ::: "memory"); }

/* Sleep until the next interrupt arrives (saves CPU power). */
static inline void cpu_halt(void)           { __asm__ volatile ("hlt" ::: "memory"); }

/* Tell the CPU we are in a spin-wait loop: saves power, helps hyperthreads. */
static inline void cpu_relax(void)          { __asm__ volatile ("pause" ::: "memory"); }

static inline uint64_t read_rflags(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq\n"
                      "pop %0" : "=r"(flags) : : "memory");
    return flags;
}

static inline bool interrupts_enabled(void)
{
    return (read_rflags() & RFLAGS_IF) != 0;
}

/* Remember whether interrupts were on, then switch them off. */
static inline uint64_t irq_save(void)
{
    uint64_t flags = read_rflags();
    interrupts_disable();
    return flags;
}

/*
 * Put the interrupt flag back as irq_save() found it: on if it was on, OFF
 * if it was off - even if something in between switched interrupts on
 * (PLAN.md K1732, the outside review's ARCH-01: this used to only switch
 * them on, so a section that enabled interrupts came back from an
 * irq_restore of "off" with them on). Linux's arch_local_irq_restore()
 * only enables, and its lock checker warns when interrupts are on at the
 * restore; here the restore simply does what it promises. The "off" case
 * costs one cli, which takes effect at once (unlike sti, no shadow).
 */
static inline void irq_restore(uint64_t flags)
{
    if (flags & RFLAGS_IF)
        interrupts_enable();
    else
        interrupts_disable();
}

/*
 * Enable interrupts and sleep until one arrives - as ONE atomic step.
 *
 * Why not just "sti" then "hlt"? Consider a driver waiting for a key:
 *     if (buffer is empty)       <- interrupt arrives HERE, adds a key...
 *         hlt;                   <- ...and we sleep anyway, maybe forever
 * The x86 has a special rule: "sti" only takes effect AFTER the next
 * instruction. So "sti; hlt" cannot be interrupted in between: either the
 * interrupt arrives before (interrupts still off -> it waits) or it wakes
 * the hlt. Call this with interrupts DISABLED, right after checking your
 * condition. Interrupts are enabled when it returns.
 */
static inline void cpu_enable_interrupts_and_halt(void)
{
    __asm__ volatile ("sti\n"
                      "hlt" ::: "memory");
}

/* Stop this CPU forever (used after a fatal error). */
__attribute__((noreturn)) static inline void cpu_halt_forever(void)
{
    for (;;) {
        interrupts_disable();
        cpu_halt();
    }
}

/* ------------------------------------------------- control registers -- */
/*
 * The control registers CR0, CR2, CR3, CR4 switch CPU features on and off:
 *   CR0  bit 16 "WP": write-protect - read-only pages are read-only even
 *                     for the kernel (without it, the kernel ignores them!)
 *   CR2  after a page fault: the address that caused it
 *   CR3  the physical address of the active page table (see mm/vmm.c)
 *   CR4  bit 7 "PGE": allow "global" pages that stay in the TLB cache when
 *                     CR3 changes (used for kernel mappings, a speed-up)
 */
#define CR0_MP  (1ul << 1)     /* "monitor coprocessor" (FPU present)        */
#define CR0_EM  (1ul << 2)     /* "emulate FPU": must be 0 to use the FPU    */
#define CR0_TS  (1ul << 3)     /* "task switched": FPU use would trap        */
#define CR0_NE  (1ul << 5)     /* x87 errors raise #MF (not IRQ 13)          */
#define CR0_WP  (1ul << 16)    /* read-only pages are read-only for ring 0   */
#define CR0_NW  (1ul << 29)    /* "not write-through" (only with CD)         */
#define CR0_CD  (1ul << 30)    /* "cache disable": no new cache line fills   */
#define CR4_MCE (1ul << 6)     /* machine-check exception (arch/x86_64/mce.h) */
#define CR4_PGE (1ul << 7)     /* global pages                               */
#define CR4_PCE (1ul << 8)     /* programs may read performance counters
                                  (rdpmc)                                    */
#define CR4_OSFXSR     (1ul << 9)   /* OS saves SSE state with fxsave        */
#define CR4_OSXMMEXCPT (1ul << 10)  /* OS handles SSE exceptions             */
#define CR4_UMIP (1ul << 11)   /* programs may not read the GDT/IDT/... address
                                  (sgdt, sidt, sldt, smsw, str)              */
#define CR4_FSGSBASE (1ul << 16) /* programs may set their FS/GS base
                                  themselves (wrfsbase, wrgsbase)            */
#define CR4_OSXSAVE (1ul << 18) /* OS saves state with XSAVE: xgetbv,
                                  xsetbv and AVX usable (arch/x86_64/fpu.c) */
#define CR4_SMEP (1ul << 20)   /* kernel may not EXECUTE user pages          */
#define CR4_SMAP (1ul << 21)   /* kernel may not ACCESS user pages (unless
                                  it says so with `stac`)                    */
#define CR4_PKE  (1ul << 22)   /* protection keys for user pages (wrpkru)    */
#define CR4_CET  (1ul << 23)   /* control-flow enforcement                   */
#define CR4_PKS  (1ul << 24)   /* protection keys for kernel pages           */

static inline uint64_t read_cr0(void)
{
    uint64_t value;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(value));
    return value;
}

static inline void write_cr0(uint64_t value)
{
    __asm__ volatile ("mov %0, %%cr0" : : "r"(value) : "memory");
}

/* After a page fault, CR2 holds the address that caused it. */
static inline uint64_t read_cr2(void)
{
    uint64_t value;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(value));
    return value;
}

static inline uint64_t read_cr3(void)
{
    uint64_t value;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(value));
    return value;
}

/* Switch to another page table. This also empties the TLB (the CPU's cache
 * of address translations), except for "global" entries. */
static inline void write_cr3(uint64_t value)
{
    __asm__ volatile ("mov %0, %%cr3" : : "r"(value) : "memory");
}

static inline uint64_t read_cr4(void)
{
    uint64_t value;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(value));
    return value;
}

static inline void write_cr4(uint64_t value)
{
    __asm__ volatile ("mov %0, %%cr4" : : "r"(value) : "memory");
}

/* Remove one page's translation from the TLB. Needed after changing or
 * removing a mapping, or the CPU may keep using the old one. */
static inline void invlpg(uintptr_t address)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(address) : "memory");
}

/* Write all modified cache lines back to RAM and empty the caches. Slow;
 * only needed when changing memory caching types (the PAT, see vmm.c). */
static inline void wbinvd(void)
{
    __asm__ volatile ("wbinvd" ::: "memory");
}

/*
 * CPUID asks the CPU about itself: its features, vendor, cache sizes...
 * `leaf` selects the question; the answer comes back in four registers.
 */
static inline void cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                         uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile ("cpuid"
                      : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                      : "a"(leaf), "c"(0));
}

/* The same for a leaf with sub-leaves (ECX = subleaf), e.g. 0Dh. */
static inline void cpuid_count(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx,
                               uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile ("cpuid"
                      : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                      : "a"(leaf), "c"(subleaf));
}

/* The extended control registers (XCR0: which state components XSAVE
 * manages and AVX may use). Only with CR4.OSXSAVE set. xsetbv is not an
 * MSR write: it changes nothing but this register. */
static inline uint64_t xgetbv(uint32_t index)
{
    uint32_t low, high;
    __asm__ volatile ("xgetbv" : "=a"(low), "=d"(high) : "c"(index));
    return ((uint64_t)high << 32) | low;
}

static inline void xsetbv(uint32_t index, uint64_t value)
{
    __asm__ volatile ("xsetbv" : : "c"(index), "a"((uint32_t)value),
                      "d"((uint32_t)(value >> 32)) : "memory");
}

/* ------------------------------------------------- model-specific regs -- */
/*
 * MSRs ("model-specific registers") are hundreds of extra CPU settings,
 * each with a number. rdmsr/wrmsr read and write them; the 64-bit value is
 * split across EDX (high half) and EAX (low half).
 */
#define MSR_EFER 0xC0000080     /* "extended features": bit 11 = NX enable */
#define MSR_PAT  0x277          /* page attribute table: cache types       */
#define EFER_NXE (1ul << 11)
#define EFER_SCE (1ul << 0)     /* enable the syscall instruction          */
#define MSR_STAR   0xC0000081   /* segment selectors for syscall           */
#define MSR_LSTAR  0xC0000082   /* address of the syscall entry point      */
#define MSR_FMASK  0xC0000084   /* RFLAGS bits cleared on syscall          */
#define MSR_FS_BASE 0xC0000100  /* FS base: a program thread's TLS pointer */

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void wrmsr(uint32_t msr, uint64_t value)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value),
                      "d"((uint32_t)(value >> 32)) : "memory");
}

#endif
