/* gdt.h - the Global Descriptor Table and Task State Segment. See gdt.c. */
#ifndef ARCH_X86_64_GDT_H
#define ARCH_X86_64_GDT_H

/* "Selectors": the byte offset of each entry inside the table. */
#define KERNEL_CODE_SELECTOR 0x08
#define KERNEL_DATA_SELECTOR 0x10
#define TSS_SELECTOR         0x18

/*
 * Interrupt Stack Table slots (1-7). Interrupts listed here always run on
 * their own, known-good emergency stack - see the TSS explanation in gdt.c.
 */
#define IST_DOUBLE_FAULT   1
#define IST_NMI            2
#define IST_MACHINE_CHECK  3

void gdt_init(void);

#endif
