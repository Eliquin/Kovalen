/* kernel.h - things kernel.c offers to the rest of the kernel. */
#ifndef KERNEL_H
#define KERNEL_H

#define LEARNOS_VERSION "0.1-dev (stage 4)"

/* Print the list of RAM areas that the bootloader gave us. */
void print_memory_map(void);

#endif
