/*
 * kovalen_impl.h - shared by the translation layer's files (src/kovalen/):
 * Kovalen's ABI headers, raw system calls, the descriptor table's
 * internal functions. Included only by src/kovalen/*.c, never by musl's
 * own sources (see the note at the top of kovalen_syscall.h).
 */
#ifndef KOVALEN_IMPL_H
#define KOVALEN_IMPL_H

#include <stdint.h>
#include <stddef.h>
#include "kovalen_syscall.h"
#include "abi/syscall.h"
#include "abi/file.h"
#include "abi/pipe.h"
#include "abi/clock.h"
#include "abi/memory.h"
#include "abi/thread.h"
#include "abi/socket.h"

#define hidden __attribute__((__visibility__("hidden")))

/* Kovalen system calls with any number of arguments (all 64-bit). */
#define KV0(n)               __kv_raw5((n), 0, 0, 0, 0, 0)
#define KV1(n, a)            __kv_raw5((n), (long)(a), 0, 0, 0, 0)
#define KV2(n, a, b)         __kv_raw5((n), (long)(a), (long)(b), 0, 0, 0)
#define KV3(n, a, b, c)      __kv_raw5((n), (long)(a), (long)(b), (long)(c), 0, 0)
#define KV4(n, a, b, c, d)   __kv_raw5((n), (long)(a), (long)(b), (long)(c), (long)(d), 0)
#define KV5(n, a, b, c, d, e) __kv_raw5((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))

/* Linux's error numbers this file uses (the same as Kovalen's, which is
 * checked in dispatch.c; spelled out so musl's <errno.h> isn't needed
 * next to the ABI headers). */
#define KE_PERM     1
#define KE_NOENT    2
#define KE_INTR     4
#define KE_IO       5
#define KE_BADF     9
#define KE_AGAIN    11
#define KE_NOMEM    12
#define KE_ACCES    13
#define KE_FAULT    14
#define KE_EXIST    17
#define KE_NOTDIR   20
#define KE_ISDIR    21
#define KE_INVAL    22
#define KE_MFILE    24
#define KE_NOTTY    25
#define KE_SPIPE    29
#define KE_RANGE    34
#define KE_NOSYS    38
#define KE_OPNOTSUPP 95

/* One descriptor table entry (kovalen_syscall.h). */
static inline unsigned long long kv_fd_entry(int handle, unsigned kind, unsigned flags)
{
	return (unsigned long long)(unsigned)handle | ((unsigned long long)kind << 32) |
	       ((unsigned long long)(flags & 0xff) << 40);
}

/* The entry of `fd`, with descriptors 0-2 resolved on first use; 0 if
 * fd is not open (or out of range). */
hidden unsigned long long __kv_fd_get(long fd);
/* A new descriptor (the lowest free one at or above `minimum`) for an
 * entry; -EMFILE when none is free. Takes a reference on the handle. */
hidden int __kv_fd_install(unsigned long long entry, int minimum);
hidden long __kv_close(long fd);
hidden long __kv_dup3(long old, long new_fd, long flags);
hidden long __kv_fcntl(long fd, long cmd, long arg);
hidden long __kv_ioctl(long fd, long request, long arg);
hidden long __kv_lseek(long fd, long offset, long whence);
hidden long __kv_readv(long fd, const void *iov, long count);
hidden long __kv_writev(long fd, const void *iov, long count);

hidden long __kv_munmap(long address, long length);
hidden long __kv_mprotect(long address, long length, long prot);
hidden long __kv_madvise(long address, long length, long advice);
hidden long __kv_msync(long address, long length, long flags);

hidden long __kv_clock_getres(long clock, void *ts);
hidden long __kv_nanosleep(const void *request, void *remaining);
hidden long __kv_clock_nanosleep(long clock, long flags, const void *request, void *remaining);
hidden long __kv_getrandom(void *buffer, long size, long flags);

#endif
