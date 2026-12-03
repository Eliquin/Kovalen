/* keyboard.h - the PS/2 keyboard driver. See keyboard.c. */
#ifndef DRIVERS_KEYBOARD_H
#define DRIVERS_KEYBOARD_H

void keyboard_init(void);

/* Wait until a key is pressed and return its character. The calling
 * thread sleeps meanwhile; other threads keep running. */
char keyboard_getc(void);

#endif
