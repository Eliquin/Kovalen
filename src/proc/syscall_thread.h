/*
 * syscall_thread.h - SYS_THREAD, SYS_FUTEX and SYS_SCHED (abi/thread.h),
 * implemented in syscall_thread.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_THREAD_H
#define PROC_SYSCALL_THREAD_H

#include <stdint.h>

int64_t sys_thread(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
int64_t sys_futex(uint64_t op, uint64_t address, uint64_t a, uint64_t b, uint64_t a5);
int64_t sys_sched(uint64_t op, uint64_t pid, uint64_t a, uint64_t a4, uint64_t a5);

/* Live thread handle objects, system-wide (the K6 leak tests). */
uint64_t thread_objects_live(void);

#endif
