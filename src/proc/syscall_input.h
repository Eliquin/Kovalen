/*
 * syscall_input.h - the keyboard/mouse system calls (SYS_INPUT_*),
 * implemented in syscall_input.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_INPUT_H
#define PROC_SYSCALL_INPUT_H

#include <stdint.h>
#include <stdbool.h>
#include "proc/cred.h"
#include "abi/input.h"

#define INPUT_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

INPUT_SYSCALL(sys_input_open);
INPUT_SYSCALL(sys_input_read);
INPUT_SYSCALL(sys_input_state);
INPUT_SYSCALL(sys_input_config);

struct process;

/* May a program running as `who` change the pointer's configuration or
 * the layout? `foreground`: is it the foreground program (or started by
 * it; the shell's own `keymap`: true, the person typed it). 0, -EBUSY
 * (the secure screen or a lock has the keyboard), or -EPERM; *reason (if
 * not NULL) says which rule decided (INPUT_REASON_*; input_reason_text
 * has the words). (The rule is in abi/input.h; here so the tests check
 * exactly it.) */
int input_may_configure(const struct cred *who, bool foreground, uint32_t *reason);

/* May a program running as `who` switch the keyboard LAYOUT (SET_LAYOUT;
 * K770, owner, 25 December 2026)? input_may_configure's rule, with one
 * narrow addition: while nobody is logged in, the session's login screen
 * itself (`login_screen`: session_is_login_screen(pid), which the caller
 * asks) running as `nobody` in the foreground may switch it, so a person
 * can type their password in their own layout. Nothing else is widened:
 * not the pointer or the key repeat (INPUT_CONFIG_SET), not any other
 * program of `nobody`, not the login screen once someone is logged in,
 * never under the secure screen or a lock (-EBUSY first, as before). */
int input_may_set_layout(const struct cred *who, bool foreground, bool login_screen,
                         uint32_t *reason);

/* May program `p` take the input (SYS_INPUT_OPEN)? 0, or -EPERM with
 * *reason (if not NULL; INPUT_REASON_*): not in the foreground, not the
 * secure screen, or barred (it, or
 * a program it descends from, had the input taken back by Ctrl+Alt+
 * Backspace; input.h, "THE BARRIER"). *seen: the barrier's change count
 * this answer was made with (for input_grab_unbarred). */
int input_open_check(struct process *p, bool secure_screen, uint64_t *seen, uint32_t *reason);

/* An INPUT_REASON_*'s words (abi/input.h); "unknown reason" for a
 * number this kernel doesn't have. Never NULL. */
const char *input_reason_text(uint32_t reason);

/* INPUT_CONFIG_EXPLAIN for program `p` (K436): reads io->question and
 * io->reserved, fills in the answer. 0, or -EINVAL for an unknown
 * question or reserved not 0 (io is then untouched). */
int input_explain_for(struct process *p, struct input_explain *io);

/* The person handed the foreground to `pid` (0: the shell itself):
 * process_set_foreground, terminal_set_foreground and a SPAWN_FOREGROUND
 * call it, with no lock held. Lifts the input barrier unless `pid` is
 * the barred program or descends from it (a barred shell handing its
 * terminal to its own child is not the person handing it over). */
void input_foreground_handed_over(int64_t pid);

#endif
