/*
 * syscall_hwinfo.h - SYS_HWINFO (81), see abi/hwinfo.h.
 */
#ifndef PROC_SYSCALL_HWINFO_H
#define PROC_SYSCALL_HWINFO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/hwinfo.h"

int64_t sys_hwinfo(uint64_t op, uint64_t out, uint64_t size, uint64_t index, uint64_t a5);
/* SYS_POWER_POLICY (88): see abi/syscall.h. */
int64_t sys_power_policy(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/*
 * Build answer `op` (not HWINFO_LOG) into `answer`, which holds the full
 * structure: as seen by root, or masked (serials and UUIDs blanked, with
 * HWINFO_FLAG_MASKED) when `root` is false. 0, -EINVAL (op), -ENODEV (no
 * such NVMe disk). For the kernel tests and the system call.
 */
int hwinfo_fill(uint64_t op, uint64_t index, bool root, void *answer);

/* The layout version to report when `written` bytes of answer `op` go
 * out (abi/hwinfo.h, VERSIONS): an old program's shorter structure gets
 * the old version. */
uint32_t hwinfo_answer_version(uint64_t op, size_t written);

/* For the kernel tests: drop the kept idle copies (HWINFO_INTERRUPTS'
 * cpu_idle[], K494; HWINFO_POWER's idle counts, K508; anyone but root's),
 * so the next such answers read afresh. */
void hwinfo_idle_kept_forget(void);

#endif
