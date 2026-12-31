/*
 * syscall_memory.h - SYS_MEMORY (abi/memory.h), implemented in
 * syscall_memory.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_MEMORY_H
#define PROC_SYSCALL_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

int64_t sys_memory(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* For the tests only (K430 review): `hook` runs in each file map of an
 * agent's program right after it took the file's handle, before the
 * mapping is added (agent_map_lock held). NULL: nothing. */
struct process;
void memory_test_agent_map_hook(void (*hook)(struct process *p));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool memory_test_agent_map_hook_disarm(void);

#endif
