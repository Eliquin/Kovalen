/*
 * kprintf.h - "kernel printf": print formatted text to screen AND serial port.
 *
 * Supported formats:
 *   %s  text string          %c  one character
 *   %d  signed number        %u  unsigned number
 *   %x  hexadecimal number   %p  pointer (hex with 0x)
 *   %%  a percent sign
 * Add 'l' for 64-bit numbers (long, uint64_t):  %ld  %lu  %lx
 */
#ifndef KPRINTF_H
#define KPRINTF_H

void kputc(char c);
void kprintf(const char *format, ...);

/* Print an error message and stop the computer forever. */
__attribute__((noreturn)) void panic(const char *message);

#endif
