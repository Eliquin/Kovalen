/*
 * vectors.h - who uses which interrupt vector (IDT entry).
 *
 *     0 - 31   CPU exceptions (fixed by the architecture)
 *    32 - 47   the 16 legacy IRQ lines of the 8259 PIC (pic.c), which
 *              reach the boot CPU only
 *    48 - 50   the local APIC of each CPU (lapic.c, smp.c): its timer and
 *              the messages CPUs send each other ("IPIs")
 *   255        the local APIC's "spurious" vector (nothing to do)
 *
 * Also used by interrupts.asm (via the %define copies there): keep both
 * in sync.
 */
#ifndef ARCH_X86_64_VECTORS_H
#define ARCH_X86_64_VECTORS_H

#define VECTOR_PIC_BASE      32
#define VECTOR_LAPIC_TIMER   48     /* this CPU's own timer tick              */
#define VECTOR_RESCHEDULE    49     /* "a thread is ready for you: look"     */
#define VECTOR_TLB_SHOOTDOWN 50     /* "forget these address translations"   */
#define VECTOR_STUB_COUNT    51     /* vectors 0..50 have assembly stubs      */
#define VECTOR_SPURIOUS      255

#endif
