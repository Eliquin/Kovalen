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

/* The exact layout the CPU expects (Intel SDM vol. 3, "64-bit TSS"). */
struct __attribute__((packed)) tss {
    uint32_t reserved0;
    uint64_t rsp[3];        /* stacks for switching from ring 3             */
    uint64_t reserved1;
    uint64_t ist[7];        /* the 7 emergency stacks, IST slots 1-7        */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;    /* offset of the I/O permission map (unused)    */
};

/* null, kernel code, kernel data, user data, user code, TSS (two slots) */
#define GDT_ENTRIES 7

/* Size of each emergency (IST) stack. */
#define IST_STACK_SIZE (16 * 1024)

struct cpu;

/* The boot CPU: its tables, with emergency stacks from the kernel image
 * (no memory allocator exists yet). */
void gdt_init(void);

/* Once vmm_alloc works: the boot CPU's emergency stacks (and its second
 * NMI stack) move to ones behind guard pages, as the other CPUs' are
 * (K876). On no memory it keeps the image's, and the log says so. */
void gdt_guard_boot_stacks(void);

/* One emergency stack (IST_STACK_SIZE) behind a guard page, or NULL. */
uint8_t *gdt_alloc_ist_stack(void);

/*
 * Any CPU: build and load `c`'s own GDT and TSS. ist_tops[i] is the top of
 * the emergency stack for IST slot i + 1 (double fault, NMI, machine
 * check). Keeps the CPU's GS base (loading the segment registers may
 * clear it).
 */
void gdt_init_cpu(struct cpu *c, const uint64_t ist_tops[3]);

/* The stack THIS CPU switches to on an interrupt from user mode. Call
 * with interrupts off (the caller must not move to another CPU). */
void gdt_set_kernel_stack(uint64_t stack_top);

#endif
