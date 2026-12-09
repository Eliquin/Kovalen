/*
 * __set_thread_area.c - Kovalen's replacement of musl's
 * src/thread/x86_64/__set_thread_area.s (which made Linux's
 * arch_prctl(ARCH_SET_FS)). The thread pointer is the FS base; Kovalen
 * sets it with SYS_THREAD's THREAD_SET_TLS (abi/thread.h) and saves it
 * with each thread. 0 means "threads can be made" to musl's __init_tp.
 */
#include "pthread_impl.h"

int __set_thread_area(void *p)
{
	return (int)__kv_raw3(KV_SYS_THREAD, KV_THREAD_SET_TLS, (long)p, 0);
}
