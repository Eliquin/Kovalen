/*
 * terminal.h - a terminal: the console of a terminal WINDOW.
 *
 * WHAT IT IS
 * The real console is the screen and the keyboard (drivers/screen.c,
 * input/tty.c). A terminal window on the desktop needs the same thing
 * without either: a place where a shell and the programs it starts
 * write their text, and where the window puts what is typed. This is
 * that - a "pseudo-terminal", as Unix calls it:
 *
 *     terminal window (a program)                kernel
 *     ---------------------------                ------
 *     SYS_TERMINAL_READ   <---- output ring <---- the shell (kprintf),
 *                                                 its programs (printf)
 *     SYS_TERMINAL_WRITE  ----> input ring  ----> shell_read_line,
 *       (keys -> bytes, as tty.c does)            programs (SYS_CONSOLE_READ)
 *
 * WHO USES WHICH
 * A kernel thread uses thread->terminal; a program uses its process's
 * (inherited from whoever started it). NULL means the real console, so
 * everything that existed before terminals works exactly as it did.
 * terminal_current() answers "where does my console text go?".
 *
 * A terminal has its own Ctrl+C count, its own FOREGROUND program
 * (the one the shell waits for; only it may read input), like the
 * console's (proc/process.h), and its own console MODE (line or raw,
 * echo or not; proc/console_mode.h): the window's keys are translated by
 * it as they come in.
 *
 * THE END
 * Closing the window's handle "hangs up" the terminal: input readers get
 * -EPIPE (the shell ends its session and stops its programs), output is
 * thrown away. When the shell ends first (`exit`), the window's handle
 * reports HUNG_UP and the window closes itself. The object is freed when
 * the last of the window, the shell and the programs lets go.
 */
#ifndef PROC_TERMINAL_H
#define PROC_TERMINAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>

#define TERMINAL_OUTPUT_SIZE  (64 * 1024)   /* text not yet shown by the window */
#define TERMINAL_INPUT_SIZE   1024          /* typed, not yet read              */

struct terminal;
struct process;

/* The calling thread's terminal (its process's, for a program), or NULL
 * for the real console. No reference is taken: it stays valid while the
 * caller runs. Never NULL-safe to call from an interrupt: returns NULL. */
struct terminal *terminal_current(void);

/* SYS_CONSOLE_INFO's answer for the calling thread's console: the
 * screen's text window (its size; the default without a screen) or a
 * terminal window (the default size, CONSOLE_INFO_SIZE_GUESSED). */
struct console_info;
void console_info_fill(struct console_info *out);

void terminal_get(struct terminal *t);
void terminal_put(struct terminal *t);
/* Kernel tests only: a terminal with no window and no shell (owner the
 * kernel, counted against root), one reference: terminal_put it. */
struct terminal *terminal_test_make(void);
/* Kernel tests only: `n` bytes typed into t's input, as the window
 * would (whole or nothing: false when they don't fit). */
bool terminal_test_type(struct terminal *t, const char *bytes, size_t n);

/* Output. Waits while the output ring is full (the window will make
 * room), unless the terminal is hung up (the text is then dropped) or
 * the caller may not sleep (holding a spinlock: what doesn't fit is
 * dropped). Interruptible waits end with -EINTR (a killed program or a
 * signal); the others (kernel prints) only when the thread is asked to
 * stop (audit 7, K963). Returns the bytes taken. */
long terminal_write(struct terminal *t, const char *data, size_t length, bool interruptible);
/* kprintf into a terminal. */
void terminal_vprintf(struct terminal *t, const char *format, va_list args);

/* Input: up to `max` bytes, waiting for at least one. -EPIPE when hung
 * up, -EINTR if interrupted (interruptible only). */
long terminal_read(struct terminal *t, char *out, size_t max, bool interruptible);
/* The same, giving up at tick `deadline`: 0 if nothing came in time. */
long terminal_read_until(struct terminal *t, char *out, size_t max, bool interruptible,
                         uint64_t deadline);

/* Forget the input typed but not read yet (SYS_CONSOLE_MODE's flush). */
void terminal_discard_input(struct terminal *t);

/* The terminal's console mode and line editing (proc/console_mode.h). */
struct console_state;
struct console_state *terminal_console(struct terminal *t);

/* Ctrl+C presses so far, and whether the window is gone. */
uint64_t terminal_interrupts(struct terminal *t);
/* The program that had the keyboard when Ctrl+C was last pressed (0: the
 * shell itself, or never pressed; K892). */
int64_t  terminal_interrupt_holder(struct terminal *t);
bool     terminal_hung_up(struct terminal *t);

/* The program the shell waits for (0: the shell itself). */
void terminal_set_foreground(struct terminal *t, int64_t pid);
/* The same, handed over by program `by` (SYS_CONSOLE_MODE's
 * CONSOLE_FOREGROUND_SET, checked there): when `pid` ends, the foreground
 * goes back to `by` (terminal_process_ended). */
void terminal_hand_foreground(struct terminal *t, int64_t pid, int64_t by);
/* The foreground pid now (0: the kernel shell), and who handed it over. */
int64_t terminal_foreground(struct terminal *t, int64_t *handed_by);
/* Program `pid`, which runs in `t`, is ending (process_exit). */
void terminal_process_ended(struct terminal *t, int64_t pid);
/* Wait until `p` (or an ancestor, up to a background job: process_in_job,
 * K1066) is the foreground of `t`. 0, -EINTR or -EPIPE (hung up).
 * `gate` (may be NULL): the foreground's generation the answer was given
 * under, for terminal_read_gated. */
int  terminal_wait_for_foreground(struct terminal *t, struct process *p, uint64_t *gate);
/* As terminal_read_until (interruptible), but -ESTALE - before taking a
 * byte - once the foreground has changed since `gate` (K1066: a reader
 * that waited for keys while the keyboard went to another program takes
 * none of them; the caller checks again). */
long terminal_read_gated(struct terminal *t, char *out, size_t max, uint64_t deadline,
                         uint64_t gate);
/* Something that decides who is in front changed (a parent in its tree
 * ended): readers and foreground waiters look again (K1066). */
void terminal_gate_changed(struct terminal *t);
/* The foreground's generation now (moved on by every change; read
 * without the terminal's lock). */
uint64_t terminal_gate_generation(struct terminal *t);

/* The program whose window shows this terminal (for the "is it in the
 * foreground?" question of process.c). */
int64_t terminal_owner(const struct terminal *t);

/* The shell of `t` has ended: the window's handle reports HUNG_UP. */
void terminal_shell_ended(struct terminal *t);

/* Terminals that exist now, and of them those of accounts other than
 * root (K153; for tests). */
void terminal_counts(unsigned *all, unsigned *others);

/* System calls (abi/syscall.h). */
int64_t sys_terminal_open(uint64_t cwd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int64_t sys_terminal_read(uint64_t handle, uint64_t buffer, uint64_t capacity, uint64_t a4,
                          uint64_t a5);
int64_t sys_terminal_write(uint64_t handle, uint64_t data, uint64_t size, uint64_t kind,
                           uint64_t a5);

#endif
