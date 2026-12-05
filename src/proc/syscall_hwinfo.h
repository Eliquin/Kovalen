/*
 * syscall_hwinfo.h - SYS_HWINFO (81), see abi/hwinfo.h.
 */
#ifndef PROC_SYSCALL_HWINFO_H
#define PROC_SYSCALL_HWINFO_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

int64_t sys_hwinfo(uint64_t op, uint64_t out, uint64_t size, uint64_t index, uint64_t a5);

/*
 * Build answer `op` (not HWINFO_LOG) into `answer`, which holds the full
 * structure: as seen by root, or masked (serials and UUIDs blanked, with
 * HWINFO_FLAG_MASKED) when `root` is false. 0, -EINVAL (op), -ENODEV (no
 * such NVMe disk). For the kernel tests and the system call.
 */
int hwinfo_fill(uint64_t op, uint64_t index, bool root, void *answer);

#endif
