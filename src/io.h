/*
 * io.h - talking to hardware through "I/O ports".
 *
 * On x86 PCs, many old devices (keyboard controller, serial port, timer,
 * interrupt controller) are not reached through normal memory. Instead the
 * CPU has a separate set of 65536 "ports", each with a number (0x0000-0xFFFF).
 *
 *   outb(port, value)  sends one byte TO a device
 *   inb(port)          reads one byte FROM a device
 *
 * C has no way to express this, so we use tiny pieces of inline assembly.
 * "static inline" means: copy this code wherever it is used (no function call).
 */
#ifndef IO_H
#define IO_H

#include <stdint.h>

/* Send one byte to an I/O port. */
static inline void outb(uint16_t port, uint8_t value)
{
    /* "a" = put value in register AL, "Nd" = port in DX (or a constant). */
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

/* Read one byte from an I/O port. */
static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/*
 * Wait a tiny moment. Very old hardware needs a short pause between
 * commands. Writing to port 0x80 (an unused "debug" port) takes about 1
 * microsecond and does nothing else, so it is a classic way to wait.
 */
static inline void io_wait(void)
{
    outb(0x80, 0);
}

/* Allow interrupts (STI = "set interrupt flag"). */
static inline void interrupts_enable(void)  { __asm__ volatile ("sti"); }

/* Block interrupts (CLI = "clear interrupt flag"). */
static inline void interrupts_disable(void) { __asm__ volatile ("cli"); }

/* Sleep until the next interrupt arrives (saves CPU power). */
static inline void cpu_halt(void)           { __asm__ volatile ("hlt"); }

#endif
