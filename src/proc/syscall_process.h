/*
 * syscall_process.h - SYS_PROCESS and SYS_INIT (abi/process.h),
 * implemented in syscall_process.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_PROCESS_H
#define PROC_SYSCALL_PROCESS_H

#include <stdint.h>

int64_t sys_process(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
int64_t sys_init(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* Process handles that exist right now (for the leak tests). */
uint64_t process_objects_live(void);

#endif
