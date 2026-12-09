/*
 * clone.c - Kovalen's replacement of musl's src/thread/x86_64/clone.s.
 *
 * musl calls __clone only to start a thread (pthread_create, with
 * CLONE_VM | CLONE_THREAD | CLONE_SETTLS | CLONE_PARENT_SETTID |
 * CLONE_CHILD_CLEARTID ...) and, in posix_spawn, a CLONE_VM|CLONE_VFORK
 * child - which Kovalen replaces with its own spawn (no fork, no exec).
 *
 * Phase 1 of the port (docs/MUSL.md): no threads yet. -ENOSYS makes
 * pthread_create fail with EAGAIN. Phase 2 maps the thread case onto
 * SYS_THREAD's THREAD_CREATE_EX (the parent-set id and the cleared-at-exit
 * id word musl's pthread_join and thread list need).
 */
#include <errno.h>

__attribute__((__visibility__("hidden")))
int __clone(int (*func)(void *), void *stack, int flags, void *arg, ...)
{
	(void)func; (void)stack; (void)flags; (void)arg;
	return -ENOSYS;
}
