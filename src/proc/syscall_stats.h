/*
 * syscall_stats.h - SYS_STATS (abi/stats.h), implemented in
 * syscall_stats.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_STATS_H
#define PROC_SYSCALL_STATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/stats.h"

int64_t sys_stats(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

/* The memory breakdown itself, for the kernel tests (the same numbers a
 * program gets). */
void stats_memory(struct memory_stats *out);

/* The kernel's threads as STATS_THREADS gives them to a caller who is
 * root (`root`) or not: up to `max` into out; returns how many there are
 * (0 and nothing copied when out of memory). */
size_t stats_kernel_threads(struct kernel_thread_entry *out, size_t max, bool root);

#endif
