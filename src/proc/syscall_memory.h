/*
 * syscall_memory.h - SYS_MEMORY (abi/memory.h), implemented in
 * syscall_memory.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_MEMORY_H
#define PROC_SYSCALL_MEMORY_H

#include <stdint.h>

int64_t sys_memory(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

#endif
