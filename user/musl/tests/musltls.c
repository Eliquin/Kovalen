/*
 * musltls.c - a musl program whose thread-local storage is too big for
 * musl's built-in block starts, and its threads too (audit 14, stack
 * canaries; docs/MUSL.md "Building").
 *
 * musl's __init_tls maps a block of its own when the program's TLS does
 * not fit in builtin_tls - an mmap that, on Kovalen, goes through the
 * translation layer's C (src/kovalen/dispatch.c), which is built with
 * -fstack-protector-strong and so reads the canary at %fs:0x28 before the
 * main thread has its real thread pointer. Kovalen's _start gives it a
 * temporary one (user/musl/overlay/arch/x86_64/crt_arch.h); without it this
 * program faults before main. Then it checks:
 *
 *   - the big TLS block starts zeroed and the initialised variable holds
 *     its value, in the main thread and in a new thread;
 *   - each thread's copy is its own (a write in one is not seen in the
 *     other);
 *   - the canary was set (from AT_RANDOM, by __init_ssp): not 0, the
 *     temporary block's value.
 *
 * Exits 0 only if everything holds.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BIG (128 * 1024)                /* far past builtin_tls */

static __thread unsigned char big[BIG];
static __thread int initialised = 1234;
static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("musltls: FAILED line %d: %s\n", __LINE__, #cond);        \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* The whole block zero, and the initialised one right; then make it ours. */
static void check_fresh(unsigned char mark)
{
    size_t nonzero = 0;
    for (size_t i = 0; i < BIG; i++)
        nonzero += big[i] != 0;
    CHECK(nonzero == 0);
    CHECK(initialised == 1234);
    memset(big, mark, BIG);
    initialised = mark;
}

static void *thread_main(void *arg)
{
    (void)arg;
    check_fresh(0x5a);
    return NULL;
}

int main(void)
{
    check_fresh(0xa5);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, thread_main, NULL) == 0);
    CHECK(pthread_join(t, NULL) == 0);
    /* The thread's writes went to its own copy. */
    CHECK(big[0] == 0xa5 && big[BIG - 1] == 0xa5);
    CHECK(initialised == 0xa5);
    /* The canary (the thread's copy at %fs:0x28): set from AT_RANDOM. */
    uint64_t canary;
    __asm__ volatile("mov %%fs:0x28, %0" : "=r"(canary));
    CHECK(canary != 0);
    printf("musltls: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures != 0;
}
