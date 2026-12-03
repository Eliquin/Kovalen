/* idt.h - the Interrupt Descriptor Table. See idt.c. */
#ifndef ARCH_X86_64_IDT_H
#define ARCH_X86_64_IDT_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Everything on the stack when interrupt_handler() is called, in memory
 * order. It must match the push order in interrupts.asm exactly.
 */
struct interrupt_frame {
    /* pushed by interrupt_common in interrupts.asm (last pushed = first here) */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;

    /* pushed by our stub */
    uint64_t vector;        /* interrupt number 0-47 */
    uint64_t error_code;    /* from the CPU, or 0    */

    /* pushed automatically by the CPU */
    uint64_t rip;           /* address of the interrupted instruction */
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

/* A function that handles one hardware interrupt (IRQ). */
typedef void (*irq_handler_t)(struct interrupt_frame *frame);

void idt_init(void);

/*
 * Ask for `handler` to be called whenever hardware IRQ number `irq` fires.
 * Each IRQ can have only one handler. The handler runs with interrupts
 * disabled and must be quick.
 */
void irq_register(int irq, irq_handler_t handler);

/*
 * Is the CPU running a hardware interrupt handler right now? Code that
 * might sleep (wait for a lock, a key, ...) must never run there: an
 * interrupt handler isn't a thread, so there is nothing to put to sleep.
 */
bool in_interrupt(void);

/* "Page fault", "Divide by zero", ... for a CPU exception number. */
const char *exception_name(uint64_t vector);

#endif
