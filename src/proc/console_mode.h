/*
 * console_mode.h - how a console hands typed keys to the programs that
 * read it: its MODE (abi/syscall.h, SYS_CONSOLE_MODE) and the line editing
 * of line mode. See console_mode.c.
 *
 * WHICH CONSOLE
 * There is one console state for the screen's console and one in every
 * terminal window (proc/terminal.h): the mode belongs to the console, so
 * a program that sets raw mode changes it for the programs it starts too,
 * and two terminal windows never share one.
 *
 * WHO PUTS IT BACK
 * The kernel, never the program. Each program that sets a mode has the
 * mode before it kept (a stack, CONSOLE_MODE_DEPTH deep); when that
 * program ends - exit, crash, kill - process_exit puts it back
 * (console_mode_process_ended). And the shell goes back to the default
 * before each prompt (console_mode_reset), so it can never be left in a
 * raw or no-echo mode by anything.
 */
#ifndef PROC_CONSOLE_MODE_H
#define PROC_CONSOLE_MODE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "abi/syscall.h"
#include "sync/spinlock.h"

struct terminal;
struct process;

/* What one program set, and what was there before it. */
struct console_mode_kept {
    int64_t             pid;
    struct console_mode before;
};

struct console_state {
    struct spinlock     lock;
    struct terminal    *terminal;       /* NULL: the screen's console      */
    struct console_mode mode;           /* now (`depth` unused here)       */
    unsigned            depth;          /* kept[0..depth): programs' modes */
    struct console_mode_kept kept[CONSOLE_MODE_DEPTH];
    /* Line mode: the line being typed (line[0..length)), or - when ready
     * is not 0 - a finished one whose first `ready` bytes wait to be read. */
    char                line[CONSOLE_LINE_MAX];
    size_t              length;
    size_t              ready;
    bool                end_of_input;   /* Ctrl+D on an empty line, unread */
};

/* A terminal's state (terminal.c calls it when it makes one); the
 * screen's is set up on first use. */
void console_state_init(struct console_state *s, struct terminal *t);

/* The state of terminal `t`, or of the screen's console for NULL. */
struct console_state *console_state_of(struct terminal *t);

/* The flags in force now (CONSOLE_*), read without the lock: for
 * translating keys as they arrive and for SYS_CONSOLE_INFO. */
uint32_t console_mode_flags(struct console_state *s);

/* The mode now, with `depth`. */
void console_mode_get(struct console_state *s, struct console_mode *out);

/* Program `pid` sets the mode (checked: -EINVAL). The mode before is
 * kept for when it ends, unless it had already set one. `flush`: forget
 * the input not read yet. 0, or -EBUSY (the stack is full). Does not
 * wait for the foreground: the caller does. */
int console_mode_set(struct console_state *s, int64_t pid, const struct console_mode *mode,
                     bool flush);

/* Back to the default with nothing kept (the shell, before a prompt). */
void console_mode_reset(struct console_state *s);

/* Program `p` is ending: if it set a mode on its console, the one before
 * comes back (and any set by programs it started that still run). */
void console_mode_process_ended(struct process *p);
/* The same by pid, on console `s` (for tests). */
void console_mode_pid_ended(struct console_state *s, int64_t pid);

/*
 * Read for SYS_CONSOLE_READ under the mode: line mode edits and hands
 * over lines, raw mode follows min/time; echo either way. `timed`: the
 * caller gave its own deadline (CONSOLE_READ_TIMEOUT), which then
 * replaces min/time. Interruptible. Bytes read (0: nothing in time, or
 * the end of input in line mode), -EINTR, or -EPIPE (the window is gone).
 */
long console_mode_read(struct console_state *s, char *out, size_t max, bool timed,
                       uint64_t deadline, const uint64_t *gate);
/* `gate` above (NULL: none, the kernel's own readers): the number
 * console_wait_for_foreground gave. Once the foreground has changed since
 * then, the read gives back -ESTALE without taking a byte (K1066: a
 * reader that waited for keys while the keyboard went to sudo's password
 * prompt gets none of them); the caller checks the foreground again. */

/* Tests: `hook` runs right after a line-mode read takes an ESC, before
 * the rest of the key's sequence (NULL: none). */
void console_mode_after_escape_for_tests(void (*hook)(void));

/* Wait until `self` may read its console (the screen's or its terminal's
 * foreground, K1066's background rule included): 0, -EINTR or -EPIPE;
 * `gate` (may be NULL) the reading gate's number for console_mode_read. */
int console_wait_for_foreground(struct process *self, uint64_t *gate);

/* SYS_CONSOLE_MODE (abi/syscall.h). */
int64_t sys_console_mode(uint64_t op, uint64_t mode, uint64_t handle, uint64_t a4,
                         uint64_t a5);

#endif
