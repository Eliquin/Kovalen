/*
 * syscall_spawn.h - starting programs from a program: SYS_SPAWN, and the
 * shared part PIPE_SPAWN (proc/pipe.c) uses to start one with chosen
 * standard handles.
 */
#ifndef PROC_SYSCALL_SPAWN_H
#define PROC_SYSCALL_SPAWN_H

#include <stdint.h>

struct spawn_std;

/* Copy the program name and its arguments from the calling program and
 * start it as the caller's child (process_spawn_with; `std` NULL: the
 * caller's own redirections are passed on). The child's pid, or an
 * error (abi/syscall.h, SYS_SPAWN). */
int64_t spawn_from_user(uint64_t program, uint64_t argv, uint64_t argc,
                        const struct spawn_std *std);

int64_t sys_spawn(uint64_t program, uint64_t argv, uint64_t argc, uint64_t a4, uint64_t a5);

#endif
