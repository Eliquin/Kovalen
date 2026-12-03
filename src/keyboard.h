/* keyboard.h - the PS/2 keyboard driver. See keyboard.c. */
#ifndef KEYBOARD_H
#define KEYBOARD_H

void keyboard_init(void);

/* Wait until a key is pressed and return its character. */
char keyboard_getc(void);

#endif
