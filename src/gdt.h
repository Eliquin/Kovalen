/* gdt.h - the Global Descriptor Table. See gdt.c. */
#ifndef GDT_H
#define GDT_H

/* "Selectors": the byte offset of each entry inside the table. */
#define KERNEL_CODE_SELECTOR 0x08
#define KERNEL_DATA_SELECTOR 0x10

void gdt_init(void);

#endif
