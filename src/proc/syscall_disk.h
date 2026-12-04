/*
 * syscall_disk.h - SYS_DISK (abi/disk.h), implemented in syscall_disk.c
 * and called from syscall.c's table. The work is fs/diskman.c's.
 */
#ifndef PROC_SYSCALL_DISK_H
#define PROC_SYSCALL_DISK_H

#include <stdint.h>

int64_t sys_disk(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

#endif
