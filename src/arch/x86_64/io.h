/*
 * io.h - talking to hardware through "I/O ports".
 *
 * On x86 PCs, many old devices (keyboard controller, serial port, timer,
 * interrupt controller) are not reached through normal memory. Instead the
 * CPU has a separate set of 65536 "ports", each with a number (0x0000-0xFFFF).
 *
 *   outb(port, value)  sends one byte TO a device
 *   inb(port)          reads one byte FROM a device
 *   outw/inw, outl/inl the same for 16-bit and 32-bit values
 *
 * C has no way to express this, so we use tiny pieces of inline assembly.
 * "static inline" means: copy this code wherever it is used (no function call).
 *
 * (Instructions that control the CPU itself - interrupts on/off, halt - are
 * in cpu.h.)
 */
#ifndef ARCH_X86_64_IO_H
#define ARCH_X86_64_IO_H

#include <stdint.h>

/* 16-bit and 32-bit versions, used by e.g. PCI and disk controllers. */
static inline void outw(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t value;
    __asm__ volatile ("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outl(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t value;
    __asm__ volatile ("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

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

#endif
