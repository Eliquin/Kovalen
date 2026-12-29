/*
 * gdt.c - set up the Global Descriptor Table (GDT) and the Task State
 *         Segment (TSS).
 *
 * ============================================================== THE GDT ===
 * A leftover from the 1980s. On old x86 CPUs, memory was split into
 * "segments", and the GDT was a table describing each one (start, size,
 * permissions). In 64-bit mode segmentation is almost completely switched
 * off: start and size are ignored. But the CPU STILL requires a GDT, because
 * each entry also says:
 *   - is this code or data?
 *   - is it for the kernel (ring 0) or user programs (ring 3)?
 *   - is it 64-bit code?
 *
 * Our entries (each "selector" is the entry's byte offset in the table):
 *   0x00  the "null" entry - must exist, must be all zeros
 *   0x08  kernel code      - ring 0, executable, 64-bit
 *   0x10  kernel data      - ring 0, writable
 *   0x18  user data        - ring 3, writable
 *   0x20  user code        - ring 3, executable, 64-bit
 *   0x28  the TSS          - 16 bytes, so it uses two slots
 * The order kernel code, kernel data, user data, user code is NOT a free
 * choice: the `syscall` instruction computes the selectors from one base
 * number, assuming exactly this order (see syscall.c).
 *
 * A selector's lowest two bits are the "requested privilege level": user
 * code runs with CS = 0x20 | 3 = 0x23 and SS = 0x18 | 3 = 0x1B.
 *
 * ============================================================== THE TSS ===
 * The Task State Segment was once used for hardware task switching. In
 * 64-bit mode it has one important job left: it holds the addresses of
 * EMERGENCY STACKS (the "Interrupt Stack Table", IST).
 *
 * Why do we need them? When an interrupt happens, the CPU pushes the return
 * information onto the current stack. Now imagine a kernel bug overflowed
 * the stack, so the stack pointer points at invalid memory:
 *   1. the CPU tries to push -> page fault
 *   2. the CPU tries to push the page fault info -> fails again -> DOUBLE FAULT
 *   3. the CPU tries to push the double fault info -> fails -> TRIPLE FAULT:
 *      the computer instantly resets. No message, no clue.
 * If the double fault handler is told to ALWAYS switch to a separate,
 * known-good stack (IST slot 1), step 3 never happens: we get a proper
 * error report instead. NMI and machine check get their own stacks too,
 * because they can arrive at any moment, even in the middle of a stack
 * switch.
 *
 * The TSS has a second job since Stage 4: RSP0, the stack the CPU switches
 * to when an interrupt arrives while a USER program runs. A user program's
 * stack can't be trusted (it may point anywhere), so the CPU always moves
 * to a kernel stack first. Every thread has its own kernel stack, so the
 * scheduler updates RSP0 on every thread switch (gdt_set_kernel_stack).
 *
 * ========================================================== SEVERAL CPUS ===
 * Each CPU has its own GDT and TSS (in its struct cpu, see percpu.h): its
 * own RSP0 (it runs its own thread), its own emergency stacks (two CPUs
 * can fault at the same time), and its own TSS entry, because loading a
 * TSS marks its GDT entry "busy" - a second CPU loading the same entry
 * would get a general protection fault.
 */
#include <stdint.h>
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "mm/vmm.h"

/* ------------------------------------------------------------- the TSS -- */

STATIC_ASSERT(sizeof(struct tss) == 104, "the CPU requires a 104-byte TSS");

/* The BOOT CPU's first emergency stacks, in the kernel image: the GDT
 * and TSS are loaded before any memory allocator exists. Nothing guards
 * their ends, so as soon as vmm_alloc works the boot CPU moves to stacks
 * behind guard pages like every other CPU's (gdt_guard_boot_stacks, K876);
 * these stay only if that allocation fails. 16 KiB each is plenty for
 * printing an error report; 16-byte alignment is required by the calling
 * convention. The fourth is the second NMI stack (percpu.h). */
static uint8_t double_fault_stack[IST_STACK_SIZE]  __attribute__((aligned(16)));
static uint8_t nmi_stack[IST_STACK_SIZE]           __attribute__((aligned(16)));
static uint8_t machine_check_stack[IST_STACK_SIZE] __attribute__((aligned(16)));
static uint8_t nmi_nested_stack[IST_STACK_SIZE]    __attribute__((aligned(16)));

/* ------------------------------------------------------------- the GDT -- */

/*
 * Code and data entries, pre-computed. Broken down for the code entry
 * 0x00AF9B000000FFFF:
 *   0xFFFF / 0x0000 ......... limit and base (ignored in 64-bit mode)
 *   0x9B = 1001 1011 ........ present, ring 0, code, executable, readable,
 *                             and "accessed" (bit 0) already set
 *   0xA  = 1010 ............. "granularity" + "L" bit: L means 64-bit code
 * The data entry has 0x93 = present, ring 0, data, writable, accessed.
 * User entries: the same, but with privilege level 3 in the access byte:
 * 0xF3 = 1111 0011 (present, ring 3, data, writable, accessed),
 * 0xFB = 1111 1011 (present, ring 3, code, readable, accessed).
 *
 * Every CPU gets a COPY of this table in its struct cpu (with its own TSS
 * entry). Lesson learned the hard way: the copy must be writable memory -
 * when the CPU loads a segment register it may WRITE the "accessed" bit
 * into the entry, and loading the TSS writes a "busy" bit into its entry.
 * In read-only memory that write is a page fault... before the IDT
 * exists: a double, then triple fault, and the computer resets.
 */
static const uint64_t gdt_template[GDT_ENTRIES] = {
    [0] = 0x0000000000000000,   /* 0x00: null                               */
    [1] = 0x00AF9B000000FFFF,   /* 0x08: kernel code                        */
    [2] = 0x00CF93000000FFFF,   /* 0x10: kernel data                        */
    [3] = 0x00CFF3000000FFFF,   /* 0x18: user data                          */
    [4] = 0x00AFFB000000FFFF,   /* 0x20: user code                          */
    /* [5] and [6]: the TSS entry, filled in per CPU (it contains the TSS's
     * address). */
};

/* The structure for the LGDT instruction: table size - 1, and address. */
struct __attribute__((packed)) gdt_pointer {
    uint16_t limit;
    uint64_t base;
};

/*
 * A TSS entry is 16 bytes. It holds the TSS address scattered over several
 * fields (again, for compatibility with 1980s CPUs):
 *   low  8 bytes: limit[0:15] | base[0:23] | type | limit[16:19] | base[24:31]
 *   high 8 bytes: base[32:63] | reserved
 */
static void set_tss_entry(uint64_t *gdt, const struct tss *tss)
{
    uint64_t base = (uint64_t)tss;
    uint64_t limit = sizeof(*tss) - 1;

    uint64_t low = 0;
    low |= limit & 0xFFFF;                      /* limit bits 0-15         */
    low |= (base & 0xFFFFFF) << 16;             /* base bits 0-23          */
    low |= 0x89ull << 40;                       /* present, "64-bit TSS,
                                                   available" (type 0x9)   */
    low |= ((limit >> 16) & 0xF) << 48;         /* limit bits 16-19        */
    low |= ((base >> 24) & 0xFF) << 56;         /* base bits 24-31         */

    gdt[5] = low;
    gdt[6] = base >> 32;                        /* base bits 32-63         */
}

void gdt_set_kernel_stack(uint64_t stack_top)
{
    this_cpu()->tss.rsp[0] = stack_top;
}

void gdt_init_cpu(struct cpu *c, const uint64_t ist_tops[3])
{
    /* Fill in the TSS: the emergency stacks. A stack grows DOWN, so the
     * pointer we give is the END of the area, not the start. */
    memset(&c->tss, 0, sizeof c->tss);
    c->tss.ist[IST_DOUBLE_FAULT - 1]  = ist_tops[0];
    c->tss.ist[IST_NMI - 1]           = ist_tops[1];
    c->tss.ist[IST_MACHINE_CHECK - 1] = ist_tops[2];
    /* An iomap_base beyond the TSS's end means "no I/O permission map":
     * user programs may not touch any I/O port. */
    c->tss.iomap_base = sizeof(c->tss);

    memcpy(c->gdt, gdt_template, sizeof c->gdt);
    set_tss_entry(c->gdt, &c->tss);

    struct gdt_pointer ptr = {
        .limit = sizeof(c->gdt) - 1,
        .base  = (uint64_t)c->gdt,
    };

    /* Loading GS with a selector may reset its base (CPUs differ in what
     * they do with a null selector): keep the per-CPU pointer across. */
    uint64_t gs_base = rdmsr(MSR_GS_BASE);

    __asm__ volatile (
        /* Tell the CPU where the new table is. */
        "lgdt %0\n"

        /*
         * The data segment registers must be reloaded with the new data
         * selector (0x10). They are just loaded with a normal "mov".
         */
        "mov %1, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%ss\n"
        "xor %%ax, %%ax\n"          /* fs and gs hold no selector: 0       */
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"

        /*
         * The code segment register CS cannot be set with "mov". The trick:
         * push the new CS and a return address on the stack, then do a "far
         * return" (lretq). It pops both, loading CS = 0x08 and jumping to
         * label 1 just below - so execution continues normally.
         */
        "pushq %2\n"
        "lea 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"

        /* Load the Task Register: "the TSS is at GDT entry 0x28". */
        "mov %3, %%ax\n"
        "ltr %%ax\n"
        :
        : "m"(ptr), "i"(KERNEL_DATA_SELECTOR), "i"(KERNEL_CODE_SELECTOR),
          "i"(TSS_SELECTOR)
        : "rax", "memory"
    );

    wrmsr(MSR_GS_BASE, gs_base);
}

void gdt_init(void)
{
    boot_cpu.ist_tops[0] = (uint64_t)(double_fault_stack + IST_STACK_SIZE);
    boot_cpu.ist_tops[1] = (uint64_t)(nmi_stack + IST_STACK_SIZE);
    boot_cpu.ist_tops[2] = (uint64_t)(machine_check_stack + IST_STACK_SIZE);
    boot_cpu.nmi_nested_top = (uint64_t)(nmi_nested_stack + IST_STACK_SIZE);
    gdt_init_cpu(&boot_cpu, boot_cpu.ist_tops);
}

uint8_t *gdt_alloc_ist_stack(void)
{
    return vmm_alloc(IST_STACK_SIZE / PAGE_SIZE, VMM_WRITE);
}

void gdt_guard_boot_stacks(void)
{
    uint8_t *stacks[4];
    for (int i = 0; i < 4; i++) {
        stacks[i] = gdt_alloc_ist_stack();
        if (stacks[i] == NULL) {
            for (int j = 0; j < i; j++)
                vmm_free(stacks[j], IST_STACK_SIZE / PAGE_SIZE);
            klog_warn("boot CPU: no memory for guarded emergency stacks; "
                      "it keeps the unguarded ones in the kernel image");
            return;
        }
    }
    /* The CPU reads a slot when the interrupt comes, so each switch is one
     * store. Interrupts are off meanwhile, and no NMI source is armed this
     * early in the boot. */
    uint64_t flags = irq_save();
    for (int i = 0; i < 3; i++)
        boot_cpu.ist_tops[i] = (uint64_t)(stacks[i] + IST_STACK_SIZE);
    boot_cpu.nmi_nested_top = (uint64_t)(stacks[3] + IST_STACK_SIZE);
    boot_cpu.tss.ist[IST_DOUBLE_FAULT - 1]  = boot_cpu.ist_tops[0];
    boot_cpu.tss.ist[IST_NMI - 1]           = boot_cpu.ist_tops[1];
    boot_cpu.tss.ist[IST_MACHINE_CHECK - 1] = boot_cpu.ist_tops[2];
    irq_restore(flags);
}
