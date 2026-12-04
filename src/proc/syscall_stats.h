/*
 * syscall_stats.h - SYS_STATS (abi/stats.h), implemented in
 * syscall_stats.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_STATS_H
#define PROC_SYSCALL_STATS_H

#include <stdint.h>
#include "abi/stats.h"

int64_t sys_stats(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

/* The memory breakdown itself, for the kernel tests (the same numbers a
 * program gets). */
void stats_memory(struct memory_stats *out);

#endif
