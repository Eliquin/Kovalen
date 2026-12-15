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
#include <stdint.h>

/* Set up the keyboard on PS/2 port 1 (after ps2_init, before ps2_start).
 * false if there is none. */
bool keyboard_init(void);

/* The PS/2 "typematic" byte (command 0xF3) closest to a repeat delay in
 * ms and a rate in repeats per second (input_set_repeat_handler). */
uint8_t keyboard_typematic_byte(uint32_t delay_ms, uint32_t rate);

/* For the benchmark (netaudio_bench.c): when (timer_uptime_ns) the last
 * key change was handed to the input hub, and how many changes so far. */
uint64_t keyboard_last_report_ns(uint64_t *count);

/* The driver's decoding of one byte (keyboard.c, A LOST BYTE): the
 * scancode decoder, with a prefix dropped when its code is late. */
#include "input/scancode.h"
int keyboard_decode(struct scancode_decoder *d, uint64_t *last_ms, uint8_t byte,
                    uint64_t now_ms, struct key_change out[2]);

#endif
