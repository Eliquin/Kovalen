/*
 * syscall_input.h - the keyboard/mouse system calls (SYS_INPUT_*),
 * implemented in syscall_input.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_INPUT_H
#define PROC_SYSCALL_INPUT_H

#include <stdint.h>
#include <stdbool.h>
#include "proc/cred.h"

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
 * (the secure screen or a lock has the keyboard), or -EPERM; *why (if
 * not NULL) says which rule decided, in words. (The rule is in
 * abi/input.h; here so the tests check exactly it.) */
int input_may_configure(const struct cred *who, bool foreground, const char **why);

/* May program `p` take the input (SYS_INPUT_OPEN)? 0, or -EPERM with
 * *why: not in the foreground, not the secure screen, or barred (it, or
 * a program it descends from, had the input taken back by Ctrl+Alt+
 * Backspace; input.h, "THE BARRIER"). *seen: the barrier's change count
 * this answer was made with (for input_grab_unbarred). */
int input_open_check(struct process *p, bool secure_screen, uint64_t *seen, const char **why);

/* The person handed the foreground to `pid` (0: the shell itself):
 * process_set_foreground, terminal_set_foreground and a SPAWN_FOREGROUND
 * call it, with no lock held. Lifts the input barrier unless `pid` is
 * the barred program or descends from it (a barred shell handing its
 * terminal to its own child is not the person handing it over). */
void input_foreground_handed_over(int64_t pid);

#endif
