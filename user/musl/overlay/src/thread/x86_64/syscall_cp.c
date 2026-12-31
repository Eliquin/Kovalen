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
 * check and the `syscall` can block.
 *
 * Which Kovalen calls are blocking ones only the translation knows, so
 * __syscall_cp_asm notes the thread's cancel flag in a thread-local word
 * while it translates, and the translation's blocking calls (__kv_block,
 * src/kovalen/kovalen_impl.h) go through __kv_cp_syscall while it is
 * set. A cancellation signal that interrupts the wait makes the call
 * return -EINTR with the instruction pointer at __cp_end; the layer's
 * signal trampoline (src/kovalen/signal.c) shows musl's handler the
 * `syscall` instruction instead, so the handler moves the thread to
 * __cp_cancel, as it would a Linux call interrupted there.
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
	/* No longer inside the cancellation point (audit 14): the
	 * cleanup handlers and key destructors pthread_exit runs next, and
	 * the caller that __cancel returns -ECANCELED to with cancellation
	 * masked, must see blocking calls block again - with the flag left
	 * set every __kv_block among them found the cancel and returned
	 * -ECANCELED at once (a contended pthread_mutex_lock in a cleanup
	 * handler returned without the lock). */
"	movq __kv_cp_flag@gottpoff(%rip),%rax\n"
"	movq $0,%fs:(%rax)\n"
"	jmp __cancel\n"
);

hidden long __cancel(void);
hidden long __kv_cp_syscall(volatile int *cancel, long n, long a1, long a2, long a3,
                            long a4, long a5);

/* The cancel flag of the cancellation point this thread is in (0: none). */
hidden __thread volatile int *__kv_cp_flag __attribute__((tls_model("initial-exec")));

hidden long __kv_block(long n, long a, long b, long c, long d, long e)
{
	volatile int *cancel = __kv_cp_flag;
	if (cancel)
		return __kv_cp_syscall(cancel, n, a, b, c, d, e);
	return __kv_raw5(n, a, b, c, d, e);
}

hidden long __syscall_cp_asm(volatile int *cancel, long nr, long u, long v, long w,
                             long x, long y, long z)
{
	if (*cancel) {
		__kv_cp_flag = 0;       /* as at __cp_cancel */
		return __cancel();
	}
	volatile int *outer = __kv_cp_flag;
	__kv_cp_flag = cancel;
	long r = __kv_dispatch(nr, u, v, w, x, y, z);
	__kv_cp_flag = outer;
	return r;
}
