/*
 * sys.h - the C library under Kovalen UI, wherever it is built.
 *
 * kui is compiled three ways: into Kovalen's native user library, into
 * the musl bridge (ported programs, Lua, C# later: TOOLKIT.md section 4),
 * and for the build machine's tests and fuzzers (KUI_HOST: tests/host,
 * tools/fuzz/kui). Only the core's own files include this; programs
 * include kui/kui.h. (The same pattern as user/lib/settings_internal.h.)
 */
#ifndef KUI_SYS_H
#define KUI_SYS_H

#ifdef KUI_HOST
#  include <stdarg.h>
#  include <stdint.h>
#  include <stddef.h>
#  include <stdbool.h>
#  include <string.h>
#  include <stdlib.h>
#  include <stdio.h>
#  include <errno.h>
#else
#  include "kovalen.h"
#endif

/* Threads, for kui's task helper (kui_task_start, app.c): pthreads on the
 * build machine and in the musl bridge (a raw Kovalen thread would skip
 * musl's own thread setup), Kovalen's threads in a native program. A
 * worker gets KUI__TASK_STACK bytes of stack. */
#define KUI__TASK_STACK (512u * 1024u)
#if defined(KUI_HOST) || defined(KOVALEN_MUSL)
#  include <pthread.h>
typedef pthread_t kui__thread;
struct kui__thread_start { int (*fn)(void *); void *arg; };
static inline void *kui__thread_trampoline(void *p)
{
    struct kui__thread_start start = *(struct kui__thread_start *)p;
    free(p);
    return (void *)(intptr_t)start.fn(start.arg);
}
/* 0, or a negative error. */
static inline int kui__thread_start(kui__thread *t, int (*fn)(void *), void *arg)
{
    struct kui__thread_start *start = malloc(sizeof *start);
    if (start == NULL)
        return -ENOMEM;
    start->fn = fn;
    start->arg = arg;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        free(start);
        return -ENOMEM;
    }
    pthread_attr_setstacksize(&attr, KUI__TASK_STACK);
    int e = pthread_create(t, &attr, kui__thread_trampoline, start);
    pthread_attr_destroy(&attr);
    if (e != 0) {
        free(start);
        return -e;
    }
    return 0;
}
static inline void kui__thread_join(kui__thread t)
{
    pthread_join(t, NULL);
}
/* The calling thread, as a number that is never 0 (audit 15: kui_post
 * asks which thread posts, to tell whose doing the message is). */
static inline uint64_t kui__thread_me(void)
{
    return (uint64_t)(uintptr_t)pthread_self() | (1ull << 63);
}
#else
typedef thread_t kui__thread;
static inline int kui__thread_start(kui__thread *t, int (*fn)(void *), void *arg)
{
    return thread_create_sized(t, fn, arg, KUI__TASK_STACK);
}
static inline void kui__thread_join(kui__thread t)
{
    thread_join(t, NULL);
}
static inline uint64_t kui__thread_me(void)
{
    return (uint64_t)thread_self() | (1ull << 63);
}
#endif

#endif
