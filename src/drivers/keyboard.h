/*
 * keyboard.h - the PS/2 keyboard driver. See keyboard.c.
 *
 * The driver only reports which keys go down and up; what they mean (the
 * layout, Shift, the text the shell reads) is the business of the input
 * hub (input/input.h) and the console (input/tty.h).
 */
#ifndef DRIVERS_KEYBOARD_H
#define DRIVERS_KEYBOARD_H

#include <stdbool.h>

/* Set up the keyboard on PS/2 port 1 (after ps2_init, before ps2_start).
 * false if there is none. */
bool keyboard_init(void);

#endif
