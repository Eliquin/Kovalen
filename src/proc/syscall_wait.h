/*
 * syscall_wait.h - SYS_HANDLE_WAIT (wait for the first of several
 * handles) and SYS_POWER, implemented in syscall_wait.c.
 */
#ifndef PROC_SYSCALL_WAIT_H
#define PROC_SYSCALL_WAIT_H

#include <stdint.h>

#define WAIT_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

WAIT_SYSCALL(sys_handle_wait);
WAIT_SYSCALL(sys_power);

#endif
