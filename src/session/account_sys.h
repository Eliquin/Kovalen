/*
 * session/account_sys.h - SYS_ACCOUNT (abi/syscall.h, G8d stage 4): the
 * kernel shell's `users` and `passwd NAME` as a system call, for the
 * programs users and passwd and for Settings.
 */
#ifndef SESSION_ACCOUNT_SYS_H
#define SESSION_ACCOUNT_SYS_H

#include <stddef.h>
#include <stdint.h>

struct process;

/* The call, for `me` (NULL: a kernel thread, refused). */
int64_t account_sys(struct process *me, uint32_t op, uint64_t request_user, uint64_t out_user,
                    uint64_t out_size);

#endif
