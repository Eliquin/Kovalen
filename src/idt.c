/*
 * idt.c - set up the Interrupt Descriptor Table (IDT) and handle interrupts.
 *
 * The IDT is a table with up to 256 entries. Entry N tells the CPU: "when
 * interrupt number N happens, jump to THIS address". We fill in entries 0-47
 * with the stubs from interrupts.asm. All of them end up calling
 * interrupt_handler() below, which decides what to do based on the number.
 */
#include <stdint.h>
#include "idt.h"
#include "gdt.h"
#include "pic.h"
#include "kprintf.h"
#include "screen.h"

/*
 * One IDT entry is 16 bytes. The handler address is split into three parts
 * (low 16 bits, middle 16 bits, high 32 bits) - again for backwards
 * compatibility with older CPUs.
 */
struct __attribute__((packed)) idt_entry {
    uint16_t offset_low;    /* handler address bits 0-15                      */
    uint16_t selector;      /* code segment to use: our kernel code (0x08)    */
    uint8_t  ist;           /* alternative stack number (0 = don't switch)    */
    uint8_t  type_attr;     /* entry type + who may trigger it (see below)    */
    uint16_t offset_mid;    /* handler address bits 16-31                     */
    uint32_t offset_high;   /* handler address bits 32-63                     */
    uint32_t zero;          /* reserved, must be 0                            */
};

/* The structure for the LIDT instruction, just like for the GDT. */
struct __attribute__((packed)) idt_pointer {
    uint16_t limit;
    uint64_t base;
};

/* The table itself: 256 entries, but we only fill in 48. */
static struct idt_entry idt[256];

/* The stub addresses, defined at the end of interrupts.asm. */
extern uint64_t isr_stub_table[48];

/* For each hardware IRQ (0-15): which C function to call, if any. */
static irq_handler_t irq_handlers[16];

/* Names for the CPU exceptions, for nice error messages. */
static const char *exception_names[32] = {
    "Divide by zero", "Debug", "Non-maskable interrupt", "Breakpoint",
    "Overflow", "Bound range exceeded", "Invalid opcode", "Device not available",
    "Double fault", "Coprocessor segment overrun", "Invalid TSS",
    "Segment not present", "Stack-segment fault", "General protection fault",
    "Page fault", "Reserved", "x87 floating point", "Alignment check",
    "Machine check", "SIMD floating point", "Virtualization", "Control protection",
    "Reserved", "Reserved", "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor injection", "VMM communication", "Security", "Reserved",
};

static void set_entry(int number, uint64_t handler_address)
{
    struct idt_entry *e = &idt[number];
    e->offset_low  = handler_address & 0xFFFF;
    e->offset_mid  = (handler_address >> 16) & 0xFFFF;
    e->offset_high = (handler_address >> 32) & 0xFFFFFFFF;
    e->selector    = KERNEL_CODE_SELECTOR;
    e->ist         = 0;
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
        set_entry(i, isr_stub_table[i]);

    struct idt_pointer ptr = {
        .limit = sizeof(idt) - 1,
        .base  = (uint64_t)&idt,
    };
    __asm__ volatile ("lidt %0" : : "m"(ptr));
}

void irq_register(int irq, irq_handler_t handler)
{
    irq_handlers[irq] = handler;
}

/* Show the registers when something went wrong - very useful for debugging. */
static void dump_registers(struct interrupt_frame *f)
{
    kprintf("  RIP=%lx  RSP=%lx  RFLAGS=%lx\n", f->rip, f->rsp, f->rflags);
    kprintf("  RAX=%lx  RBX=%lx  RCX=%lx  RDX=%lx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  RSI=%lx  RDI=%lx  RBP=%lx\n", f->rsi, f->rdi, f->rbp);
    kprintf("  error code=%lx\n", f->error_code);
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
         * A CPU exception. In a real OS, some of these are normal (a page
         * fault might just mean "load this page from disk"). For us, every
         * exception is a bug, so we show what happened and stop.
         */
        screen_set_color(COLOR_RED);
        kprintf("\nCPU EXCEPTION %lu: %s\n", n, exception_names[n]);
        if (n == 14) {
            /* For page faults, register CR2 holds the address that failed. */
            uint64_t cr2;
            __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
            kprintf("  tried to access address %lx\n", cr2);
        }
        dump_registers(frame);
        panic("unhandled CPU exception");
    }

    if (n >= 32 && n < 48) {
        /* A hardware interrupt. Call whoever registered for it. */
        int irq = (int)(n - 32);
        if (irq_handlers[irq])
            irq_handlers[irq](frame);

        /* Tell the interrupt controller we are done (see pic.c). */
        pic_send_eoi(irq);
    }
}
