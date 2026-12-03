/*
 * syscall_input.h - the keyboard/mouse system calls (SYS_INPUT_*),
 * implemented in syscall_input.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_INPUT_H
#define PROC_SYSCALL_INPUT_H

#include <stdint.h>

#define INPUT_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

INPUT_SYSCALL(sys_input_open);
INPUT_SYSCALL(sys_input_read);
INPUT_SYSCALL(sys_input_state);

#endif
