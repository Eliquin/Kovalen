/*
 * abiv1threads - an "old" v1 program (tests/abi-v1/abiv1.h says why):
 * threads with handles, a futex wait and wake, joins and their codes.
 * Exit code: the number of failed checks. Run by the kernel test
 * `abi_v1_old_binaries_still_run` (src/proc/abi_probe_test.c).
 */
#include "abiv1.h"

#define THREADS 4
#define STACK   16384

static u8 stacks[THREADS][STACK] __attribute__((aligned(16)));
static volatile u32 started, gate;

/* A thread: count itself in, sleep on the gate until it opens, end with
 * its number + 10. No TLS (v1 threads may start without one). */
__attribute__((noreturn)) static void worker(u64 n)
{
    __atomic_add_fetch(&started, 1, __ATOMIC_RELEASE);
    V1(V1_SYS_FUTEX, V1_FUTEX_WAKE, &started, 1, 0, 0);
    while (__atomic_load_n(&gate, __ATOMIC_ACQUIRE) == 0)
        V1(V1_SYS_FUTEX, V1_FUTEX_WAIT, &gate, 0, 5000, 0);
    V1(V1_SYS_THREAD, V1_THREAD_EXIT, n + 10, 0, 0, 0);
    __builtin_unreachable();
}

int v1_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    i64 handles[THREADS];
    for (u64 i = 0; i < THREADS; i++) {
        handles[i] = V1(V1_SYS_THREAD, V1_THREAD_CREATE, worker, i, stacks[i] + STACK, 0);
        V1_CHECK("thread create", handles[i] >= 0);
    }
    V1_CHECK("thread create bad stack",
             V1(V1_SYS_THREAD, V1_THREAD_CREATE, worker, 0, stacks[0] + 7, 0) == -V1_EINVAL);
    u64 end = (u64)V1(V1_SYS_UPTIME, 0, 0, 0, 0, 0) + 10000;
    for (;;) {
        u32 n = __atomic_load_n(&started, __ATOMIC_ACQUIRE);
        if (n == THREADS || (u64)V1(V1_SYS_UPTIME, 0, 0, 0, 0, 0) > end)
            break;
        V1(V1_SYS_FUTEX, V1_FUTEX_WAIT, &started, n, 100, 0);
    }
    V1_CHECK("all started", started == THREADS);
    V1_CHECK("futex changed", V1(V1_SYS_FUTEX, V1_FUTEX_WAIT, &gate, 1, 0, 0) == -V1_EAGAIN);
    __atomic_store_n(&gate, 1, __ATOMIC_RELEASE);
    V1(V1_SYS_FUTEX, V1_FUTEX_WAKE, &gate, THREADS, 0, 0);
    for (u64 i = 0; i < THREADS; i++) {
        i32 code = -1;
        if (handles[i] < 0)
            continue;
        V1_CHECK("thread join", V1(V1_SYS_THREAD, V1_THREAD_JOIN, handles[i], &code, 10000, 0)
                                == 0 && code == (i32)(i + 10));
        V1_CHECK("joined handle closed", V1(V1_SYS_HANDLE_CLOSE, handles[i], 0, 0, 0, 0) ==
                                         -V1_EBADF);
    }
    if (v1_failures == 0)
        v1_say("abiv1threads: a version 1 program still runs\n");
    return v1_failures;
}
