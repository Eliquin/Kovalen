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

/*
 * The same under a console mode's flags (abi/syscall.h, CONSOLE_*):
 * without CONSOLE_SIGNALS Ctrl+C is the byte 3 and never an interrupt;
 * with CONSOLE_ENTER_CR, Enter is '\r'. Pure, like tty_translate.
 */
size_t tty_translate_mode(const struct input_event *event, char *out, bool *interrupt,
                          uint32_t modes);

/* The real console's mode flags, used as keys arrive (proc/console_mode.c
 * sets them; CONSOLE_MODE_DEFAULT at boot). */
void tty_set_modes(uint32_t modes);

/* Take up to `max` bytes, sleeping until there is at least one. With
 * `interruptible`, a kill request ends the wait with -EINTR. */
long tty_read(char *out, size_t max, bool interruptible);
/* The same, but gives up at tick `deadline` (timer_deadline_ms()):
 * then 0 - nothing was typed in time. */
long tty_read_until(char *out, size_t max, bool interruptible, uint64_t deadline);

/*
 * THE READING GATE (K1066). Only the foreground program may read the
 * console, but the check (process_wait_for_foreground) comes before the
 * read, and a reader then sleeps here for keys: without a second look it
 * kept taking keys after the foreground moved on - to sudo's password
 * prompt, say. So every change of who may read (a hand-over, a
 * foreground program's end, a parent's end that cuts a reader off) moves
 * a number on and wakes the readers: tty_gate_changed, called AFTER the
 * change. A reader takes the number BEFORE its check
 * (tty_gate_generation) and passes it to tty_read_gated, which gives
 * back -ESTALE - before taking a single byte - once the number has
 * moved; the caller checks again (and waits if it is no longer in
 * front). Interruptible; 0 at `deadline`.
 */
void     tty_gate_changed(void);
uint64_t tty_gate_generation(void);
long     tty_read_gated(char *out, size_t max, uint64_t deadline, uint64_t gate);

/* One byte (waits; not interruptible). */
char tty_getc(void);

/* Forget everything typed but not yet read. */
void tty_discard_input(void);

/* Ctrl+C always an interrupt (on), or as the mode says (off): the input
 * hub's barrier (input.h). Any context. */
void tty_force_signals(bool on);

/* Put one whole sequence of n bytes (at most TTY_SEQUENCE_MAX) in the
 * buffer, or - if it doesn't fit - none of it, counted as dropped. True
 * if it went in. (tty_deliver's last step; the tests fill the buffer
 * with it.) */
bool tty_push(const char *bytes, size_t n);

/* Whole sequences dropped since boot because the buffer was full. */
uint64_t tty_dropped_count(void);

/* How many times Ctrl+C was pressed since boot. Ctrl+C appears as a byte
 * only in a mode without CONSOLE_SIGNALS; otherwise the shell watches
 * this count to stop the foreground program. */
uint64_t tty_interrupt_count(void);
/* The poll key (sched/poll.h) announced when the screen console's Ctrl+C
 * count, its key mode or its foreground changes (K1081): what a waiting
 * shell sleeps on (CONSOLE_INTERRUPT_WATCH, shell/jobs.c). */
const void *tty_state_key(void);
/* The program that had the console's keyboard (process_foreground) when
 * Ctrl+C was last pressed (0: the shell itself, or never pressed; K892). */
int64_t tty_interrupt_holder(void);
/* Is Ctrl+C a plain byte now (no CONSOLE_SIGNALS, not forced on)? */
bool tty_interrupt_is_a_byte(void);

#endif
