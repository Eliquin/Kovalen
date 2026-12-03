/*
 * syscall_display.h - the screen system calls (SYS_DISPLAY_*), implemented
 * in syscall_display.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_DISPLAY_H
#define PROC_SYSCALL_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#define DISPLAY_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

/* Set up (after the scheduler and the input devices): starts the thread
 * behind Ctrl+Alt+Backspace. Without a screen, the calls give -ENODEV. */
void display_init(void);

/* True if graphical programs can have the screen (display_init worked). */
bool display_available(void);

DISPLAY_SYSCALL(sys_display_open);
DISPLAY_SYSCALL(sys_display_info);
DISPLAY_SYSCALL(sys_display_present);

#endif
