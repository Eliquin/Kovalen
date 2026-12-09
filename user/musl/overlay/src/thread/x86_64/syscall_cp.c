/*
 * syscall_cp.c - Kovalen's replacement of musl's
 * src/thread/x86_64/syscall_cp.s: system calls that are cancellation
 * points (read, write, nanosleep, futex waits...).
 *
 * musl's design: the blocking `syscall` instruction sits between the
 * labels __cp_begin and __cp_end; the cancellation signal's handler
 * (pthread_cancel.c) moves a thread interrupted there to __cp_cancel,
 * which ends it. In Kovalen the Linux call is translated first, so the
 * labels mark __kv_cp_syscall, the stub through which the translation
 * makes its ONE blocking Kovalen call:
 *
 *   long __kv_cp_syscall(volatile int *cancel, long kovalen_number,
 *                        long a1, long a2, long a3, long a4, long a5)
 *
 * It checks the cancel flag, then makes the call; nothing between the
 * check and the `syscall` can block. (Phase 2 routes the translation's
 * blocking calls through it; in Phase 1 __syscall_cp_asm checks the flag
 * once and translates - correct, only not interruptible mid-wait.)
 */
#include "pthread_impl.h"

__asm__(
".text\n"
".global __cp_begin\n.hidden __cp_begin\n"
".global __cp_end\n.hidden __cp_end\n"
".global __cp_cancel\n.hidden __cp_cancel\n"
".hidden __cancel\n"
".global __kv_cp_syscall\n.hidden __kv_cp_syscall\n"
".type __kv_cp_syscall,@function\n"
"__kv_cp_syscall:\n"
"__cp_begin:\n"
"	mov (%rdi),%eax\n"
"	test %eax,%eax\n"
"	jnz __cp_cancel\n"
"	mov %rsi,%rax\n"            /* the Kovalen call number */
"	mov %rdx,%rdi\n"
"	mov %rcx,%rsi\n"
"	mov %r8,%rdx\n"
"	mov %r9,%r10\n"
"	mov 8(%rsp),%r8\n"
"	syscall\n"
"__cp_end:\n"
"	ret\n"
"__cp_cancel:\n"
"	jmp __cancel\n"
);

hidden long __cancel(void);

hidden long __syscall_cp_asm(volatile int *cancel, long nr, long u, long v, long w,
                             long x, long y, long z)
{
	if (*cancel)
		return __cancel();
	return __kv_syscall(nr, u, v, w, x, y, z);
}
