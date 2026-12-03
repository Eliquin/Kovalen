/* pic.h - the 8259 Programmable Interrupt Controller. See pic.c. */
#ifndef ARCH_X86_64_PIC_H
#define ARCH_X86_64_PIC_H

#include <stdint.h>
#include <stdbool.h>

void pic_init(void);
void pic_unmask(int irq);
void pic_mask(int irq);
void pic_send_eoi(int irq);

/* True if this IRQ was a hardware glitch and must be ignored. */
bool pic_is_spurious(int irq);

#endif
