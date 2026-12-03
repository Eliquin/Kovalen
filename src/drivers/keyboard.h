/* keyboard.h - the PS/2 keyboard driver. See keyboard.c. */
#ifndef DRIVERS_KEYBOARD_H
#define DRIVERS_KEYBOARD_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void keyboard_init(void);

/* Wait until a key is pressed and return its character. The calling
 * thread sleeps meanwhile; other threads keep running. */
char keyboard_getc(void);

/* Take up to `max` waiting characters, sleeping until there is at least
 * one. Interruptible waits end with -EINTR when the thread is killed. */
long keyboard_read(char *out, size_t max, bool interruptible);

/* How many times Ctrl+C has been pressed since boot. Ctrl+C never appears
 * as a character; the shell watches this count instead, to stop the
 * program running in the foreground. */
uint64_t keyboard_interrupt_count(void);

#endif
