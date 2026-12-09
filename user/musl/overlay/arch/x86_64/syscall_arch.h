/*
 * syscall_arch.h - Kovalen's version of musl's arch/x86_64/syscall_arch.h.
 *
 * musl's own executes the `syscall` instruction with Linux's call numbers.
 * Kovalen's kernel has no Linux system call interface ("No foreign
 * programs as they are", PLAN.md section 5): every call goes to the
 * translation layer inside the C library (src/internal/kovalen_syscall.h,
 * src/kovalen/; docs/MUSL.md). The 64-bit arguments are passed as they
 * are, as on Linux x86-64.
 *
 * No vDSO: musl's clock_gettime then makes the call, which the layer
 * answers (VDSO_* are left undefined on purpose).
 */
#include "kovalen_syscall.h"

#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)

static __inline long __syscall0(long n)
{
	return __kv_syscall(n, 0, 0, 0, 0, 0, 0);
}

static __inline long __syscall1(long n, long a1)
{
	return __kv_syscall(n, a1, 0, 0, 0, 0, 0);
}

static __inline long __syscall2(long n, long a1, long a2)
{
	return __kv_syscall(n, a1, a2, 0, 0, 0, 0);
}

static __inline long __syscall3(long n, long a1, long a2, long a3)
{
	return __kv_syscall(n, a1, a2, a3, 0, 0, 0);
}

static __inline long __syscall4(long n, long a1, long a2, long a3, long a4)
{
	return __kv_syscall(n, a1, a2, a3, a4, 0, 0);
}

static __inline long __syscall5(long n, long a1, long a2, long a3, long a4, long a5)
{
	return __kv_syscall(n, a1, a2, a3, a4, a5, 0);
}

static __inline long __syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6)
{
	return __kv_syscall(n, a1, a2, a3, a4, a5, a6);
}

#define IPC_64 0
