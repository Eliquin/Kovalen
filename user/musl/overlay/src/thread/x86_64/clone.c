/*
 * clone.c - Kovalen's replacement of musl's src/thread/x86_64/clone.s.
 *
 * musl calls __clone to start a thread (pthread_create, with CLONE_VM |
 * CLONE_THREAD | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID
 * ...) and, in posix_spawn, for a CLONE_VM|CLONE_VFORK child - which
 * Kovalen's port replaces with its own spawn (process/posix_spawn.c), so
 * only threads come here. They become SYS_THREAD's THREAD_CREATE_EX
 * (abi/thread.h):
 *   CLONE_SETTLS          tls      = the new thread pointer
 *   CLONE_PARENT_SETTID   set_id   = ptid: the id is there before the call
 *                                    returns (pthread_create's new->tid)
 *   CLONE_CHILD_CLEARTID  clear_id = ctid: zeroed and woken when the
 *                                    thread has left its stack (musl's
 *                                    __thread_list_lock: pthread_exit holds
 *                                    it until the kernel lets go of it)
 * The function and its argument go on the top of the new stack; the
 * thread starts in start_thread, which calls func(arg) and ends the
 * thread with what it returns (as clone.s did with SYS_exit).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <sched.h>

#define KV_SYS_THREAD_N       71
#define KV_THREAD_EXIT_N      1
#define KV_THREAD_CREATE_EX_N 6

struct kv_thread_create {
	uint64_t entry, argument, stack_top, tls, set_id, clear_id;
	uint32_t flags, reserved;
};

struct start {
	int (*func)(void *);
	void *arg;
};

static long kv_syscall3(long n, long a, long b, long c)
{
	unsigned long ret;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c)
	                      : "rcx", "r11", "memory");
	return ret;
}

static _Noreturn void start_thread(struct start *s)
{
	int code = s->func(s->arg);
	for (;;)
		kv_syscall3(KV_SYS_THREAD_N, KV_THREAD_EXIT_N, code & 0xff, 0);
}

#define NEEDED (CLONE_VM | CLONE_THREAD | CLONE_SIGHAND)

__attribute__((__visibility__("hidden")))
int __clone(int (*func)(void *), void *stack, int flags, void *arg, ...)
{
	__builtin_va_list ap;
	__builtin_va_start(ap, arg);
	int *ptid = __builtin_va_arg(ap, int *);
	void *tls = __builtin_va_arg(ap, void *);
	int *ctid = __builtin_va_arg(ap, int *);
	__builtin_va_end(ap);

	/* A new process (fork, vfork): Kovalen starts programs, it does
	 * not copy them. */
	if ((flags & NEEDED) != NEEDED)
		return -ENOSYS;

	uintptr_t top = ((uintptr_t)stack & ~(uintptr_t)15) - sizeof(struct start);
	top &= ~(uintptr_t)15;
	struct start *s = (struct start *)top;
	s->func = func;
	s->arg = arg;

	struct kv_thread_create request = {
		.entry = (uint64_t)(uintptr_t)start_thread,
		.argument = (uint64_t)top,
		.stack_top = (uint64_t)top,
		.tls = (flags & CLONE_SETTLS) ? (uint64_t)(uintptr_t)tls : 0,
		.set_id = (flags & CLONE_PARENT_SETTID) ? (uint64_t)(uintptr_t)ptid : 0,
		.clear_id = (flags & CLONE_CHILD_CLEARTID) ? (uint64_t)(uintptr_t)ctid : 0,
	};
	long id = kv_syscall3(KV_SYS_THREAD_N, KV_THREAD_CREATE_EX_N, (long)&request, 0);
	if (id < 0)
		return (int)id;
	return (int)(id & 0x3fffffff);
}
