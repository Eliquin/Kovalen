/* idt.h - the Interrupt Descriptor Table. See idt.c. */
#ifndef ARCH_X86_64_IDT_H
#define ARCH_X86_64_IDT_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Everything on the stack when interrupt_handler() is called, in memory
 * order. It must match the push order in interrupts.asm exactly.
 */
/* The "vector" syscall_entry (user_entry.asm) puts in a system call's
 * frame. Past every real vector (0-255): it once was 0x80, which is also a
 * vector handed to message-signalled interrupts, so an interrupt there
 * that cut into user code with rax == -EINTR looked like an interrupted
 * system call and was "restarted" (audit 3). */
#define INTERRUPT_FRAME_SYSCALL 0x100
_Static_assert(INTERRUPT_FRAME_SYSCALL > 255, "the system call mark must be no vector");

struct interrupt_frame {
    /* pushed by interrupt_common in interrupts.asm (last pushed = first here) */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;

    /* pushed by our stub */
    uint64_t vector;        /* interrupt number 0-239 or 255, or
                               INTERRUPT_FRAME_SYSCALL                  */
    uint64_t error_code;    /* from the CPU, or 0    */

    /* pushed automatically by the CPU */
    uint64_t rip;           /* address of the interrupted instruction */
    uint64_t cs;
    uint64_t rflags;
    /* Always there, from the kernel too: in 64-bit mode the processor
     * pushes SS:RSP on EVERY interrupt and exception, with or without a
     * privilege change or an IST switch (Intel SDM vol. 3A, 6.14.2 "64-Bit
     * Mode Stack Frame"). Only 32-bit mode leaves them out at the same
     * privilege level - a G3 review mixed the two up; nothing to fix. */
    uint64_t rsp;
    uint64_t ss;
};

/* A function that handles one hardware interrupt (IRQ). */
typedef void (*irq_handler_t)(struct interrupt_frame *frame);

/* The first thing kmain does (K139): exceptions reported instead of a
 * silent triple fault, until idt_init. */
void idt_init_early(void);
bool idt_early_mode(void);
void idt_init(void);
/* Load the (shared) table on this CPU: every further CPU at start-up. */
void idt_load(void);

/*
 * Ask for `handler` to be called whenever hardware IRQ number `irq` fires.
 * Each IRQ can have only one handler. The handler runs with interrupts
 * disabled and must be quick. irq_register stops the kernel if the line
 * is taken (two drivers fighting over a line is a configuration bug);
 * irq_try_register returns -EBUSY instead (an exclusive handler, or any
 * shared one, is there). The check and the claim are one step under the
 * handlers' lock (K876: a shared registration in between used to slip
 * through). The driver unmasks the line itself once it is ready (pic_unmask).
 * irq_unregister removes the handler again and masks the line (no one would
 * answer it); when it returns, no CPU is inside the handler any more.
 */
void irq_register(int irq, irq_handler_t handler);
int  irq_try_register(int irq, irq_handler_t handler);
void irq_unregister(int irq, irq_handler_t handler);

/*
 * SHARED interrupt lines. PCI devices often share one IRQ line: when it
 * fires, every handler on the line is asked "was it you?" and returns true
 * if its device really had something to report (and has quietened it).
 *
 * If the line keeps firing and NO handler claims it (a device we have no
 * driver for is stuck signalling), the line would freeze the machine in
 * an endless stream of interrupts. So after many unclaimed interrupts in a
 * row the line is masked, with a warning, and its drivers must manage
 * without it: every driver using a shared line must also notice finished
 * work by itself (with a timeout), never rely only on the interrupt.
 *
 * Returns 0, or -EBUSY (the line has an exclusive handler, or is full).
 */
typedef bool (*shared_irq_handler_t)(void *context);
int  irq_register_shared(int irq, shared_irq_handler_t handler, void *context);
void irq_unregister_shared(int irq, shared_irq_handler_t handler, void *context);

/*
 * Is the CPU running a hardware interrupt handler right now? Code that
 * might sleep (wait for a lock, a key, ...) must never run there: an
 * interrupt handler isn't a thread, so there is nothing to put to sleep.
 */
bool in_interrupt(void);
/* How many NMIs no handler claimed and were let go (the watchdog says). */
uint64_t idt_unclaimed_nmis(void);
/* How many of them came while a program ran (the paranoid return to it). */
uint64_t idt_user_nmis(void);
/* How many returns to a program faulted on their iretq and became the
 * program's own fault (K872: a return address that isn't canonical). */
uint64_t idt_bad_iret_fixups(void);
/* How many NMIs came in the middle of another's handling and were only
 * counted (idt.c, NESTED NMIS; K876). */
uint64_t idt_nested_nmis(void);
/* For the tests: an NMI to this CPU whose handling makes a fixed-up fault
 * and sends itself another NMI; the addresses of the first one's frame
 * and the nested one's (0: it never came). */
void idt_nmi_nest_test(uintptr_t *outer, uintptr_t *inner);
/* The same with no fault: the second NMI is let in by an iretq in the
 * first one's exit stretch, after its handler returned (interrupts.asm,
 * nmi_exit_window). */
void idt_nmi_exit_window_test(uintptr_t *outer, uintptr_t *inner);
/* Does port 0x61's value name a hardware error as an NMI's cause (SERR or
 * IOCHK, each only while its NMI is enabled)? */
bool idt_nmi_reason_is_error(uint8_t reason);

/* Interrupts delivered on each legacy line (IRQ 0-15) since boot, spurious
 * ones, and which lines have a handler (bit = line). Read-only. */
void idt_irq_counts(uint64_t counts[16], uint64_t *spurious, uint32_t *handled_mask);

/* "Page fault", "Divide by zero", ... for a CPU exception number. */
const char *exception_name(uint64_t vector);

#endif
