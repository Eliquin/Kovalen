/*
 * syscall_lock.h - SYS_LOCK (86): advisory file locks, see abi/file.h
 * (FILE LOCKS) and fs/lock.h.
 */
#ifndef PROC_SYSCALL_LOCK_H
#define PROC_SYSCALL_LOCK_H

#include <stdint.h>

int64_t sys_lock(uint64_t op, uint64_t handle, uint64_t lock, uint64_t timeout_ms, uint64_t a5);

#endif
