/*
 * tty.h - the console's keyboard side: key events -> the bytes that the
 * shell and programs read (SYS_CONSOLE_READ). See tty.c.
 */
#ifndef INPUT_TTY_H
#define INPUT_TTY_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "abi/input.h"

/* The longest byte sequence one key press can produce. */
#define TTY_SEQUENCE_MAX 16

/* From the input hub (interrupts off): an event for the console. */
void tty_deliver(const struct input_event *event);

/*
 * The bytes a key event means for a program reading the console (0 or
 * more, at most TTY_SEQUENCE_MAX). Sets *interrupt for Ctrl+C, which
 * produces no bytes. Pure: no side effects, so it can be tested.
 */
size_t tty_translate(const struct input_event *event, char *out, bool *interrupt);

/* Take up to `max` bytes, sleeping until there is at least one. With
 * `interruptible`, a kill request ends the wait with -EINTR. */
long tty_read(char *out, size_t max, bool interruptible);
/* The same, but gives up at tick `deadline` (timer_deadline_ms()):
 * then 0 - nothing was typed in time. */
long tty_read_until(char *out, size_t max, bool interruptible, uint64_t deadline);

/* One byte (waits; not interruptible). */
char tty_getc(void);

/* Forget everything typed but not yet read. */
void tty_discard_input(void);

/* How many times Ctrl+C was pressed since boot. Ctrl+C never appears as
 * a byte; the shell watches this count to stop the foreground program. */
uint64_t tty_interrupt_count(void);

#endif
