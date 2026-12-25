/*
 * pthread_getname_np.c - Kovalen's replacement of musl's (which read
 * /proc/self/task/TID/comm for another thread): the name the kernel
 * keeps (SYS_THREAD's THREAD_GET_NAME, abi/thread.h; K587), of a thread
 * of this program. As on Linux, `len` must hold at least 16 bytes
 * (ERANGE); a Kovalen name longer than `len` holds is ERANGE too.
 */
#define _GNU_SOURCE
#include <errno.h>

#include "pthread_impl.h"

hidden long __kv_thread_get_name(long tid, char *out, unsigned long size);

int pthread_getname_np(pthread_t thread, char *name, size_t len)
{
	if (len < 16)
		return ERANGE;
	long tid = thread == pthread_self() ? 0 : (long)(unsigned)thread->tid;
	if (tid == 0 && thread != pthread_self())
		return ESRCH;
	long r = __kv_thread_get_name(tid, name, len);
	return r < 0 ? (int)-r : 0;
}
