/* gdt.h - the Global Descriptor Table and Task State Segment. See gdt.c. */
#ifndef ARCH_X86_64_GDT_H
#define ARCH_X86_64_GDT_H

/* "Selectors": the byte offset of each entry inside the table. */
#define KERNEL_CODE_SELECTOR 0x08
#define KERNEL_DATA_SELECTOR 0x10
#define USER_DATA_SELECTOR   (0x18 | 3)     /* | 3 = "ring 3"   */
#define USER_CODE_SELECTOR   (0x20 | 3)
#define TSS_SELECTOR         0x28

/*
 * Interrupt Stack Table slots (1-7). Interrupts listed here always run on
 * their own, known-good emergency stack - see the TSS explanation in gdt.c.
 */
#define IST_DOUBLE_FAULT   1
#define IST_NMI            2
#define IST_MACHINE_CHECK  3

#include <stdint.h>

void gdt_init(void);

/* The stack the CPU switches to on an interrupt from user mode. */
void gdt_set_kernel_stack(uint64_t stack_top);

#endif
