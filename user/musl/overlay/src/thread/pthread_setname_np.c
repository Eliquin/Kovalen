/*
 * pthread_setname_np.c - Kovalen's replacement of musl's (which wrote
 * /proc/self/task/TID/comm for another thread, and has no /proc here).
 * The kernel keeps every thread's name (SYS_THREAD's THREAD_SET_NAME,
 * abi/thread.h; K587): crash reports, the kernel's thread lists and the
 * wake-up list show it. Only threads of this program can be named - the
 * kernel answers ESRCH for any other.
 *
 * Linux allows 15 bytes (ERANGE beyond); Kovalen keeps 31, so a longer
 * name is accepted up to that (Rust's std cuts its names to 15 itself).
 * Characters the kernel won't show as they are (controls, broken UTF-8)
 * are kept as '?'.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <string.h>

#include "pthread_impl.h"

#define KOVALEN_THREAD_NAME_LENGTH_MAX 31   /* THREAD_NAME_LENGTH_MAX, abi/thread.h */

hidden long __kv_thread_set_name(long tid, const char *name);

int pthread_setname_np(pthread_t thread, const char *name)
{
	if (strnlen(name, KOVALEN_THREAD_NAME_LENGTH_MAX + 1) > KOVALEN_THREAD_NAME_LENGTH_MAX)
		return ERANGE;
	long tid = thread == pthread_self() ? 0 : (long)(unsigned)thread->tid;
	if (tid == 0 && thread != pthread_self())
		return ESRCH;                   /* a thread that has ended (tid cleared) */
	long r = __kv_thread_set_name(tid, name);
	return r < 0 ? (int)-r : 0;
}
