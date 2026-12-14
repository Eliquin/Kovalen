/* kernel.h - things kernel.c offers to the rest of the kernel. */
#ifndef KERNEL_H
#define KERNEL_H

#include "boot/build_info.h"

/* The kernel's name, e.g. "Helium-166" (see boot/build_info.h). */
#define KOVALEN_VERSION kovalen_kernel_name

/* Print the list of RAM areas that the bootloader gave us (boot/boot_log.c). */
void print_memory_map(void);

#endif
