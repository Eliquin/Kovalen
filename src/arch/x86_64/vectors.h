/*
 * vectors.h - who uses which interrupt vector (IDT entry).
 *
 *     0 - 31   CPU exceptions (fixed by the architecture)
 *    32 - 47   the 16 legacy IRQ lines of the 8259 PIC (pic.c), which
 *              reach the boot CPU only
 *    48 - 50   the local APIC of each CPU (lapic.c, smp.c): its timer and
 *              the messages CPUs send each other ("IPIs")
 *    51 - 63   free, for future fixed vectors
 *    64 - 239  handed out at run time (irq_vector.c) to devices that
 *              interrupt by message: MSI and MSI-X (drivers/pci_msi.c),
 *              the IOMMU's fault interrupt. A vector number is used on
 *              one CPU only, so a number names one handler.
 *   240 - 254  free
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
#define VECTOR_DYNAMIC_FIRST 64     /* irq_vector.c's range, inclusive         */
#define VECTOR_DYNAMIC_LAST  239
#define VECTOR_STUB_COUNT    240    /* vectors 0..239 have assembly stubs     */
#define VECTOR_SPURIOUS      255

#endif
