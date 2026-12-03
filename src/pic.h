/* pic.h - the 8259 Programmable Interrupt Controller. See pic.c. */
#ifndef PIC_H
#define PIC_H

#include <stdint.h>

void pic_init(void);
void pic_unmask(int irq);
void pic_send_eoi(int irq);

#endif
