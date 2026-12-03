/*
 * idt.c - set up the Interrupt Descriptor Table (IDT) and handle interrupts.
 *
 * The IDT is a table with up to 256 entries. Entry N tells the CPU: "when
 * interrupt number N happens, jump to THIS address". We fill in entries 0-47
 * with the stubs from interrupts.asm. All of them end up calling
 * interrupt_handler() below, which decides what to do based on the number.
 */
#include <stdint.h>
#include "arch/x86_64/idt.h"
#include "abi/exceptions.h"
#include "lib/errno.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/stacktrace.h"
#include "arch/x86_64/probe.h"
#include "mm/vmm.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "lib/kprintf.h"
#include "lib/panic.h"

/*
 * One IDT entry is 16 bytes. The handler address is split into three parts
 * (low 16 bits, middle 16 bits, high 32 bits) - again for backwards
 * compatibility with older CPUs.
 */
struct __attribute__((packed)) idt_entry {
    uint16_t offset_low;    /* handler address bits 0-15                      */
    uint16_t selector;      /* code segment to use: our kernel code (0x08)    */
    uint8_t  ist;           /* emergency stack number, 0 = don't switch       */
    uint8_t  type_attr;     /* entry type + who may trigger it (see below)    */
    uint16_t offset_mid;    /* handler address bits 16-31                     */
    uint32_t offset_high;   /* handler address bits 32-63                     */
    uint32_t zero;          /* reserved, must be 0                            */
};
STATIC_ASSERT(sizeof(struct idt_entry) == 16, "the CPU requires 16-byte IDT entries");

/* The structure for the LIDT instruction, just like for the GDT. */
struct __attribute__((packed)) idt_pointer {
    uint16_t limit;
    uint64_t base;
};

/* The table itself: 256 entries, but we only fill in 48. The rest stay
 * "not present"; if one is ever triggered, the CPU raises a general
 * protection fault, which we DO handle and report. */
static struct idt_entry idt[256];

/* The stub addresses, defined at the end of interrupts.asm. */
extern uint64_t isr_stub_table[48];

/* For each hardware IRQ (0-15): which C function to call, if any. */
static irq_handler_t irq_handlers[16];

/* Shared lines: up to 4 handlers each (see irq_register_shared). */
#define SHARED_PER_LINE      4
#define UNCLAIMED_LIMIT      10000   /* in a row, before the line is masked */
static struct {
    shared_irq_handler_t handler;
    void                *context;
} shared_handlers[16][SHARED_PER_LINE];
static uint32_t unclaimed_streak[16];

/* How many hardware interrupt handlers are running (0 or 1: handlers run
 * with interrupts off, so they never nest). */
static volatile uint32_t irq_nesting;

bool in_interrupt(void)
{
    return irq_nesting != 0;
}

/* Names for the CPU exceptions, for nice error messages. */

#define EXCEPTION_NMI           2
#define EXCEPTION_DOUBLE_FAULT  8
#define EXCEPTION_MACHINE_CHECK 18

const char *exception_name(uint64_t vector)
{
    return exception_name_of(vector);
}

static void set_entry(int number, uint64_t handler_address, uint8_t ist)
{
    struct idt_entry *e = &idt[number];
    e->offset_low  = handler_address & 0xFFFF;
    e->offset_mid  = (handler_address >> 16) & 0xFFFF;
    e->offset_high = (handler_address >> 32) & 0xFFFFFFFF;
    e->selector    = KERNEL_CODE_SELECTOR;
    e->ist         = ist;
    /*
     * 0x8E = 1000 1110:
     *   bit 7    = 1    present (this entry is valid)
     *   bits 5-6 = 00   ring 0: only the kernel may trigger it with "int"
     *   bits 0-3 = 1110 "interrupt gate": the CPU automatically disables
     *                   further interrupts while our handler runs
     */
    e->type_attr   = 0x8E;
    e->zero        = 0;
}

void idt_init(void)
{
    for (int i = 0; i < 48; i++)
        set_entry(i, isr_stub_table[i], 0);

    /* These three always run on their own emergency stack (see gdt.c). */
    set_entry(EXCEPTION_DOUBLE_FAULT,  isr_stub_table[EXCEPTION_DOUBLE_FAULT],  IST_DOUBLE_FAULT);
    set_entry(EXCEPTION_NMI,           isr_stub_table[EXCEPTION_NMI],           IST_NMI);
    set_entry(EXCEPTION_MACHINE_CHECK, isr_stub_table[EXCEPTION_MACHINE_CHECK], IST_MACHINE_CHECK);

    struct idt_pointer ptr = {
        .limit = sizeof(idt) - 1,
        .base  = (uint64_t)&idt,
    };
    __asm__ volatile ("lidt %0" : : "m"(ptr));
}

void irq_register(int irq, irq_handler_t handler)
{
    KASSERT(irq >= 0 && irq < 16);
    KASSERT(handler != NULL);
    /* Two drivers fighting over one IRQ line is a configuration bug. */
    KASSERT(irq_handlers[irq] == NULL);
    for (int i = 0; i < SHARED_PER_LINE; i++)
        KASSERT(shared_handlers[irq][i].handler == NULL);

    uint64_t flags = irq_save();     /* don't let the IRQ fire mid-update */
    irq_handlers[irq] = handler;
    irq_restore(flags);
}

int irq_register_shared(int irq, shared_irq_handler_t handler, void *context)
{
    KASSERT(irq >= 0 && irq < 16 && handler != NULL);
    uint64_t flags = irq_save();
    int result = -EBUSY;
    if (irq_handlers[irq] == NULL) {
        for (int i = 0; i < SHARED_PER_LINE; i++) {
            if (shared_handlers[irq][i].handler == NULL) {
                shared_handlers[irq][i].context = context;
                shared_handlers[irq][i].handler = handler;
                unclaimed_streak[irq] = 0;
                result = 0;
                break;
            }
        }
    }
    irq_restore(flags);
    if (result == 0)
        pic_unmask(irq);
    return result;
}

void irq_unregister_shared(int irq, shared_irq_handler_t handler, void *context)
{
    KASSERT(irq >= 0 && irq < 16);
    uint64_t flags = irq_save();
    bool any_left = false;
    for (int i = 0; i < SHARED_PER_LINE; i++) {
        if (shared_handlers[irq][i].handler == handler &&
            shared_handlers[irq][i].context == context)
            shared_handlers[irq][i].handler = NULL;
        else if (shared_handlers[irq][i].handler != NULL)
            any_left = true;
    }
    if (!any_left)
        pic_mask(irq);
    irq_restore(flags);
}

/* Ask every handler on a shared line; mask the line if it's stuck. */
static void dispatch_shared(int irq)
{
    bool claimed = false;
    bool any = false;
    for (int i = 0; i < SHARED_PER_LINE; i++) {
        shared_irq_handler_t handler = shared_handlers[irq][i].handler;
        if (handler != NULL) {
            any = true;
            claimed |= handler(shared_handlers[irq][i].context);
        }
    }
    if (!any || claimed) {
        unclaimed_streak[irq] = 0;
        return;
    }
    if (++unclaimed_streak[irq] == UNCLAIMED_LIMIT) {
        pic_mask(irq);
        kprintf_unlocked("\n[warn] IRQ %d keeps firing but no driver claims it; "
                         "masked it (its devices continue without interrupts)\n", irq);
    }
}

/*
 * Explain a page fault's error code. Each bit answers a question:
 *   bit 0: was the page present?    (0 = page not mapped at all)
 *   bit 1: was it a write?          (0 = read)
 *   bit 2: from user mode?          (0 = kernel)
 *   bit 4: an instruction fetch?    (= tried to EXECUTE non-executable memory)
 */
static void explain_page_fault(uint64_t error_code)
{
    kprintf_unlocked("  cause: %s %s %s of address %p\n",
                     (error_code & 0x4) ? "user-mode" : "kernel",
                     (error_code & 0x10) ? "instruction fetch"
                         : (error_code & 0x2) ? "write" : "read",
                     (error_code & 0x1) ? "(page protection violation)"
                                        : "(page not mapped)",
                     (void *)read_cr2());
}

/* A CPU exception: print a full report and stop. */
__attribute__((noreturn)) static void handle_exception(struct interrupt_frame *f)
{
    if (!panic_begin())
        cpu_halt_forever();

    uint64_t n = f->vector;
    kprintf_unlocked("\n*** CPU EXCEPTION %lu: %s ***\n", n, exception_name(n));
    kprintf_unlocked("  in thread '%s'%s\n", thread_current_name(),
                     in_interrupt() ? ", inside an interrupt handler" : "");

    if (n == EXCEPTION_PAGE_FAULT)
        explain_page_fault(f->error_code);
    if (n == EXCEPTION_DOUBLE_FAULT)
        kprintf_unlocked("  (often caused by a stack overflow or a corrupted stack pointer)\n");
    if ((n == EXCEPTION_PAGE_FAULT || n == EXCEPTION_DOUBLE_FAULT) &&
        vmm_is_guard_page(read_cr2()))
        kprintf_unlocked("  >>> %p is a GUARD PAGE: a kernel stack overflowed, or code\n"
                         "  >>> ran past the end of a memory block.\n", (void *)read_cr2());

    kprintf_unlocked("  RIP=%016lx  RSP=%016lx  RFLAGS=%016lx\n", f->rip, f->rsp, f->rflags);
    kprintf_unlocked("  RAX=%016lx  RBX=%016lx  RCX=%016lx\n", f->rax, f->rbx, f->rcx);
    kprintf_unlocked("  RDX=%016lx  RSI=%016lx  RDI=%016lx\n", f->rdx, f->rsi, f->rdi);
    kprintf_unlocked("  RBP=%016lx  R8 =%016lx  R9 =%016lx\n", f->rbp, f->r8, f->r9);
    kprintf_unlocked("  R10=%016lx  R11=%016lx  R12=%016lx\n", f->r10, f->r11, f->r12);
    kprintf_unlocked("  R13=%016lx  R14=%016lx  R15=%016lx\n", f->r13, f->r14, f->r15);
    kprintf_unlocked("  CS=%lx  SS=%lx  error code=%lx\n\n", f->cs, f->ss, f->error_code);

    /* The faulting instruction itself, then the functions that called it. */
    kprintf_unlocked("Faulting instruction: %p\n", (void *)f->rip);
    stacktrace_print(f->rbp);

    panic_finish();
}

/*
 * Called from interrupts.asm for EVERY interrupt.
 * Interrupts are switched off while we are in here (interrupt gate, see
 * above), so we do not have to worry about being interrupted again.
 */
void interrupt_handler(struct interrupt_frame *frame)
{
    uint64_t n = frame->vector;

    if (n < 32) {
        /*
         * Was it a fault in one of the "risky" instructions that are
         * allowed to fault (see probe.asm)? Then don't crash: continue at
         * its fixup code, which reports the error to the caller. Only for
         * kernel code (CS ring 0) and memory faults.
         */
        if ((n == EXCEPTION_PAGE_FAULT || n == EXCEPTION_GENERAL_PROTECTION) &&
            (frame->cs & 3) == 0) {
            uint64_t fixup = extable_find_fixup(frame->rip);
            if (fixup != 0) {
                frame->rip = fixup;
                return;
            }
        }

        /*
         * An exception in a USER PROGRAM (the saved CS has privilege level
         * 3): the program did something illegal. That's the program's
         * problem, not the kernel's: end the process, keep everything
         * else running. (NMI and machine check are hardware events, not
         * the program's fault; they stay fatal.)
         */
        if ((frame->cs & 3) == 3 && n != EXCEPTION_NMI && n != EXCEPTION_MACHINE_CHECK) {
            interrupts_enable();
            process_crash(frame);
        }

        /*
         * A CPU exception in the KERNEL. In a real OS, some of these are
         * normal (a page fault might just mean "load this page from
         * disk"). In LearnOS every exception in the kernel is a bug, so
         * we report it and stop.
         */
        handle_exception(frame);
    }

    if (n >= 32 && n < 48) {
        int irq = (int)(n - 32);

        /* An electrical glitch can make the PIC signal an IRQ that isn't
         * real. pic.c recognises those; they must be ignored. */
        if (pic_is_spurious(irq))
            return;

        irq_nesting++;
        if (irq_handlers[irq])
            irq_handlers[irq](frame);
        else
            dispatch_shared(irq);

        /* Tell the interrupt controller we are done (see pic.c). This
         * must happen BEFORE a possible thread switch below: the other
         * thread may run for a long time, and until the EOI the PIC
         * delivers no more interrupts of this kind - not even the timer. */
        pic_send_eoi(irq);
        irq_nesting--;

        /*
         * PREEMPTION. If the handler decided another thread should run
         * (the timer ended the time slice, or the keyboard woke a waiting
         * thread), switch now. This thread's registers stay saved on its
         * stack in `frame`; when the scheduler switches back to it, we
         * return from here and "iretq" continues it exactly where it was
         * interrupted - it never notices it was paused.
         */
        sched_irq_exit();

        /* Going back to a user program? If it was killed meanwhile, end
         * it now instead. */
        if ((frame->cs & 3) == 3)
            process_return_to_user_check();
        return;
    }

    /* Only 0-47 have entries, so this can't happen unless the IDT or the
     * assembly stubs are broken. */
    panic("interrupt with impossible vector %lu", n);
}
