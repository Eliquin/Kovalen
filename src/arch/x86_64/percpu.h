/*
 * percpu.h - data that every CPU has its own copy of.
 *
 * WHY PER-CPU DATA
 * With several CPUs, some things exist once PER CPU, not once for the
 * whole machine: the thread running right now, the "don't switch threads"
 * counter, the stack the CPU jumps to on a system call, its Task State
 * Segment, whose FPU registers it holds, which address space it has
 * loaded. A plain global variable can't hold them - every CPU would
 * overwrite the others'. So each CPU gets a `struct cpu`, and code asks
 * "which one is mine?".
 *
 * HOW A CPU FINDS ITS OWN: THE GS REGISTER
 * x86-64 keeps one leftover of segmentation alive for exactly this: the
 * GS segment has a 64-bit BASE address, set with an MSR, and an access
 * like `mov rax, gs:[24]` reads address GS.base + 24. Each CPU points its
 * GS base at its own struct cpu, so the SAME instruction reads a
 * different variable on each CPU - one instruction, no lookup, no lock.
 *
 * USER PROGRAMS AND `swapgs`
 * User programs can change GS too (loading a segment selector into GS sets
 * its base to 0). So the kernel's value can't simply stay in GS: the CPU
 * keeps a SECOND, hidden base (MSR_KERNEL_GS_BASE), and the `swapgs`
 * instruction exchanges the two. The rule, kept by the entry code
 * (interrupts.asm, user_entry.asm):
 *   - while the CPU runs kernel code, GS.base = this CPU's struct cpu
 *   - while it runs a user program, the kernel's value waits in
 *     MSR_KERNEL_GS_BASE
 *   - every entry from user mode starts with swapgs, every return to user
 *     mode ends with one.
 *
 * MIGRATION: A WORD OF WARNING
 * A thread can be moved to another CPU at any moment when preemption is
 * allowed. A POINTER to "my" struct cpu taken at that moment may then
 * point at another CPU's. So:
 *   - single-instruction accesses (this_cpu_preempt_count, ...) are always
 *     safe: they are atomic with respect to interrupts and switches;
 *   - this_cpu() may only be used with interrupts off or preemption
 *     disabled (holding a spinlock), and the pointer only until then.
 */
#ifndef ARCH_X86_64_PERCPU_H
#define ARCH_X86_64_PERCPU_H

#include "arch/x86_64/topology.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/tlb_stats.h"
#include "sync/sync_stats.h"

/* Upper limit of CPUs used. The CPU sets used for TLB shootdowns are
 * 64-bit masks; more CPUs than this are left unused (see smp.c). */
#define MAX_CPUS 64

#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

struct thread;
struct address_space;

struct cpu {
    /* ---- read and written by assembly code at FIXED offsets (below) ---- */
    struct cpu        *self;            /*  0: this struct, for this_cpu()     */
    uint64_t           syscall_stack;   /*  8: kernel stack top for `syscall`  */
    uint64_t           user_rsp;        /* 16: the program's rsp during entry  */
    volatile uint32_t  preempt_count;   /* 24: see sched/preempt.h             */
    volatile uint32_t  irq_nesting;     /* 28: >0 inside an interrupt handler  */
    volatile uint8_t   need_resched;    /* 32: a thread switch is due here     */
    uint8_t            padding[7];
    uint64_t           boot_stack_top;  /* 40: where a starting CPU's code runs */
    struct thread     *current;         /* 48: the thread running here         */

    /* ---- C only ---- */
    uint32_t           index;           /* 0 = the boot CPU, then 1, 2, ...    */
    uint32_t           apic_id;         /* its local APIC's ID (lapic.c)       */
    /* Where it sits: package, core, thread, core type (topology.h, K108).
     * Written once by the processor itself as it starts, before it parks
     * (the boot processor in kmain), read-only after. */
    struct cpu_topology topology;
    struct thread     *idle;            /* runs when nothing else can          */
    struct thread     *switching_from;  /* sched.c: the thread just left       */
    uint64_t           fpu_owner_id;    /* whose FPU registers are loaded: a
                                           thread id (never reused), 0 = none  */
    struct address_space *active_space; /* loaded in CR3 (mm/vmm.c)           */

    /* Its stacks: the one it started on (which becomes its idle thread's)
     * and its emergency stacks (gdt.c). Set up by smp.c. */
    uint8_t           *boot_stack;
    size_t             boot_stack_pages;
    uint64_t           ist_tops[3];
    /* A second NMI stack (K876): while an NMI is handled, the TSS's NMI
     * slot names this one, so an NMI that comes in the middle - a fault
     * fixed up inside the first one ends with iretq, which lets NMIs in
     * again - doesn't land on the first one's frame (idt.c, NESTED NMIS).
     * nmi_depth: NMIs being handled on this CPU now (only it writes). */
    uint64_t           nmi_nested_top;
    uint32_t           nmi_depth;

    /* Start-up hand-shake (smp.c). */
    volatile bool      parked;          /* reached the kernel, waiting         */
    const char *volatile start_refused; /* why it stopped instead of running   */
    volatile bool      go;              /* the boot CPU says: start            */
    volatile bool      online;          /* scheduling threads                  */
    uint64_t           online_since;    /* timer tick it began scheduling      */

    /* Statistics, for `cpus`. Written only by this CPU. */
    volatile uint64_t  timer_ticks;     /* local timer interrupts              */
    volatile uint64_t  ipis_received;   /* inter-processor interrupts          */
    volatile uint64_t  kicks_received;  /* of them, reschedule IPIs (smp_kick) */
    volatile uint8_t   kick_owed;       /* a reschedule IPI to this CPU could
                                           not be sent (its sender's ICR stayed
                                           busy): the next kick sends one even
                                           if need_resched is set (sched.c)  */
    volatile uint64_t  shootdowns;      /* TLB invalidation requests served    */
    volatile uint64_t  tlb_lazy_flushes;/* whole-TLB flushes on waking from a
                                           lazy sleep (tlb.h, LAZY CPUS)       */

    /* LAZY CPUS (tlb.h): TLB_LAZY_ASLEEP while this CPU sleeps in its idle
     * thread, plus TLB_LAZY_STALE once another CPU changed a mapping
     * instead of interrupting it. Set and cleared by this CPU; others
     * only add STALE, with a compare-and-swap. */
    volatile uint64_t  tlb_lazy;
    /* The invalidations this CPU asked for, by cause (tlb_stats.h). */
    struct tlb_cause_counts tlb_counts[TLB_CAUSES];
    /* Lock contention on this CPU (sync/sync_stats.h): written only by
     * this CPU, with this_cpu_add_u64 / this_cpu_max_u64 below. */
    struct sync_cpu_counts sync;

    /* Its time-stamp counter, compared with the boot CPU's at start-up
     * (tsc.c): the difference to add to its own counter, the error of
     * that measurement, and the hand-shake's two shared words. */
    int64_t            tsc_offset;
    uint64_t           tsc_sync_error;  /* in counts: half a round trip    */
    volatile uint32_t  tsc_sync_state;  /* enum tsc_sync_state             */
    volatile uint64_t  tsc_sync_seq;
    volatile uint64_t  tsc_sync_value;
    /* IA32_TSC_ADJUST (tsc.c, K83): how far the start-up moved the
     * counter through it (0: not), what was decided (enum
     * tsc_adjust_choice), and the value left there, which
     * tsc_adjust_check() compares once a minute. */
    int64_t            tsc_adjusted;
    uint32_t           tsc_adjust_choice;
    bool               tsc_adjust_watched;
    uint64_t           tsc_adjust_value;
    uint64_t           tsc_adjust_next_check;  /* uptime ms */
    uint64_t           tsc_adjust_repairs;     /* times it was put back */

    /* CR4 as this CPU left user_mode_init(_cpu): which protections (SMEP,
     * SMAP, UMIP) it really has on. For the tests and crash reports. */
    uint64_t           cr4;

    /* Speculation (spec.c): the account and agent of the last program run
     * here (uid << 32 | agent; UINT64_MAX none yet), and IBPBs issued. */
    uint64_t           spec_domain;
    uint64_t           spec_ctrl;    /* SPEC_CTRL as read back after spec.c set it */
    uint64_t           spec_ibpbs;

    /* Its own segment tables (gdt.c): the TSS holds this CPU's kernel stack
     * for interrupts from user mode and its emergency stacks, and every
     * CPU's GDT needs its own TSS entry (loading a TSS marks the entry
     * "busy", so two CPUs can't share one). */
    uint64_t           gdt[GDT_ENTRIES];
    struct tss         tss __attribute__((aligned(16)));
};

/* The assembly code relies on these offsets: keep them in sync with
 * PERCPU_* in interrupts.asm, user_entry.asm and ap_entry.asm. */
_Static_assert(offsetof(struct cpu, self) == 0, "percpu layout");
_Static_assert(offsetof(struct cpu, syscall_stack) == 8, "percpu layout");
_Static_assert(offsetof(struct cpu, user_rsp) == 16, "percpu layout");
_Static_assert(offsetof(struct cpu, preempt_count) == 24, "percpu layout");
_Static_assert(offsetof(struct cpu, irq_nesting) == 28, "percpu layout");
_Static_assert(offsetof(struct cpu, need_resched) == 32, "percpu layout");
_Static_assert(offsetof(struct cpu, boot_stack_top) == 40, "percpu layout");
_Static_assert(offsetof(struct cpu, current) == 48, "percpu layout");

/* GS-relative accesses. %c prints the constant offset without the '$'. */
#define PERCPU_OFFSET(field) offsetof(struct cpu, field)

/* This CPU's struct (see MIGRATION above). */
static inline struct cpu *this_cpu(void)
{
    struct cpu *c;
    __asm__ volatile ("mov %%gs:0, %0" : "=r"(c));
    return c;
}

/* The counters below are read or changed with ONE instruction each: an
 * interrupt (and so a thread switch) can't fall in the middle. */
static inline uint32_t this_cpu_preempt_count(void)
{
    uint32_t value;
    __asm__ volatile ("movl %%gs:%c1, %0"
                      : "=r"(value) : "i"(PERCPU_OFFSET(preempt_count)));
    return value;
}

static inline void this_cpu_preempt_inc(void)
{
    __asm__ volatile ("incl %%gs:%c0" : : "i"(PERCPU_OFFSET(preempt_count)) : "memory");
}

static inline void this_cpu_preempt_dec(void)
{
    __asm__ volatile ("decl %%gs:%c0" : : "i"(PERCPU_OFFSET(preempt_count)) : "memory");
}

static inline bool this_cpu_need_resched(void)
{
    uint8_t value;
    __asm__ volatile ("movb %%gs:%c1, %0"
                      : "=q"(value) : "i"(PERCPU_OFFSET(need_resched)));
    return value != 0;
}

static inline void this_cpu_set_need_resched(bool value)
{
    __asm__ volatile ("movb %0, %%gs:%c1"
                      : : "q"((uint8_t)value), "i"(PERCPU_OFFSET(need_resched)) : "memory");
}

static inline uint32_t this_cpu_irq_nesting(void)
{
    uint32_t value;
    __asm__ volatile ("movl %%gs:%c1, %0"
                      : "=r"(value) : "i"(PERCPU_OFFSET(irq_nesting)));
    return value;
}

static inline void this_cpu_irq_enter(void)
{
    __asm__ volatile ("incl %%gs:%c0" : : "i"(PERCPU_OFFSET(irq_nesting)) : "memory");
}

static inline void this_cpu_irq_exit(void)
{
    __asm__ volatile ("decl %%gs:%c0" : : "i"(PERCPU_OFFSET(irq_nesting)) : "memory");
}

/*
 * Read, add to or raise a 64-bit counter of THIS CPU's struct (`field` names it:
 * sync.spin_contended). One instruction each (cmpxchg in a loop for the
 * maximum, without the lock prefix: no other CPU writes it), so an
 * interrupt on this CPU that counts too can't fall in the middle, and a
 * thread moved to another CPU right before counts on that one - either
 * way the count is right, and no cache line is shared.
 */
#define this_cpu_add_u64(field, value)                                         \
    __asm__ volatile ("addq %0, %%gs:%c1"                                      \
                      : : "er"((uint64_t)(value)), "i"(PERCPU_OFFSET(field)) : "cc")

#define this_cpu_read_u64(field)                                               \
    ({ uint64_t read_;                                                         \
       __asm__ volatile ("movq %%gs:%c1, %0" : "=r"(read_) : "i"(PERCPU_OFFSET(field))); \
       read_; })

#define this_cpu_max_u64(field, value)                                         \
    do {                                                                       \
        uint64_t max_new_ = (value), max_old_;                                 \
        __asm__ volatile ("movq %%gs:%c1, %0"                                  \
                          : "=r"(max_old_) : "i"(PERCPU_OFFSET(field)));       \
        while (max_new_ > max_old_) {                                          \
            bool max_done_;                                                    \
            __asm__ volatile ("cmpxchgq %2, %%gs:%c3"                          \
                              : "=@ccz"(max_done_), "+a"(max_old_)             \
                              : "r"(max_new_), "i"(PERCPU_OFFSET(field))       \
                              : "memory");                                     \
            if (max_done_)                                                     \
                break;                                                         \
        }                                                                      \
    } while (0)

/* The thread running on this CPU - which is always the caller itself, so
 * this is safe at any time: one instruction, and whichever CPU executes
 * it, the answer is the thread that executed it. */
static inline struct thread *this_cpu_current(void)
{
    struct thread *t;
    __asm__ volatile ("movq %%gs:%c1, %0" : "=r"(t) : "i"(PERCPU_OFFSET(current)));
    return t;
}

/* This CPU's index (a CPU never changes its own index, but the CALLER may
 * move to another CPU right after reading it - see MIGRATION above). */
static inline uint32_t this_cpu_index(void)
{
    uint32_t value;
    __asm__ volatile ("movl %%gs:%c1, %0"
                      : "=r"(value) : "i"(PERCPU_OFFSET(index)));
    return value;
}

/* ------------------------------------------------------------- setup -- */

/* The boot CPU's struct: static, because it is needed before any memory
 * allocator exists (the very first spinlock in kmain uses it). */
extern struct cpu boot_cpu;

/* Point this CPU's GS base at `c` (and the hidden user value at 0). The
 * first thing every CPU does, before it takes any lock. */
void percpu_install(struct cpu *c);

/* How many CPUs are in use (1 until the others have started), and the
 * struct of CPU number `index` (0 .. MAX_CPUS-1; NULL if there is none). */
uint32_t    cpu_count(void);
struct cpu *cpu_at(uint32_t index);

/* For smp.c, while bringing up the others: make `c` known as CPU c->index. */
void percpu_register(struct cpu *c);

#endif
