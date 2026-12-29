/*
 * syscall_process.h - SYS_PROCESS and SYS_INIT (abi/process.h),
 * implemented in syscall_process.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_PROCESS_H
#define PROC_SYSCALL_PROCESS_H

#include <stdint.h>

int64_t sys_process(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
int64_t sys_init(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* A process handle to `p` in the calling process's table, taking over the
 * caller's reference to `p` (on failure it is dropped): the handle, or
 * -ENOMEM / -EMFILE. */
struct process;
int64_t process_handle_adopt(struct process *p);

/* INIT_LOG's line made safe in place (the SYS_LOG rule: controls, DEL,
 * C1 and malformed UTF-8 become '?', a '\0' ends it); terminated at the
 * returned length, so `line` needs length + 1 bytes. */
#include <stddef.h>
size_t init_log_text(char *line, size_t length);

/* Process handles that exist right now (for the leak tests). */
uint64_t process_objects_live(void);

#endif
