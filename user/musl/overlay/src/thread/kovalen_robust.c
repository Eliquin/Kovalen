/*
 * kovalen_robust.c - get_robust_list for musl's robust mutexes on Kovalen
 * (K234).
 *
 * musl's robust mutexes need nothing from the kernel here:
 *   - a thread that ends normally (returns, pthread_exit, cancellation)
 *     walks its own robust list in __pthread_exit and marks every mutex
 *     it still holds "owner died" (musl does this in user space for every
 *     robust mutex, so as not to depend on the kernel's walk);
 *   - a thread can't end any other way on Kovalen: a fault, a signal's
 *     default action or a kill end the whole program, and with it every
 *     thread that could wait for the mutex. Futex words are private to
 *     the program (dispatch.c __kv_futex), so no other program waits on
 *     one either.
 * What was missing was the probe: pthread_mutexattr_setrobust asks
 * get_robust_list once and refused robust mutexes with ENOSYS. This
 * answers it as Linux does for the calling thread: its list head (musl
 * keeps it in its thread structure; set_robust_list is accepted and needs
 * no copy) and the head's size. Another thread's list: ESRCH (Linux would
 * allow it with ptrace's rights; nothing on Kovalen asks).
 *
 * It lives in src/thread, not src/kovalen: it needs musl's private thread
 * structure (pthread_impl.h), which the layer's host fuzz build doesn't
 * have (tools/fuzz/net/fuzz.mk).
 */
#include "pthread_impl.h"

#define KE_SRCH     3                   /* (kovalen_impl.h's numbers) */
#define KE_FAULT    14

hidden long __kv_get_robust_list(long tid, void **head, size_t *length);

hidden long __kv_get_robust_list(long tid, void **head, size_t *length)
{
	pthread_t self = __pthread_self();
	if (tid != 0 && tid != self->tid)
		return -KE_SRCH;
	if (!head || !length)
		return -KE_FAULT;
	*head = (void *)&self->robust_list;
	*length = sizeof self->robust_list;
	return 0;
}
