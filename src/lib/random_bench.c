/*
 * random_bench.c - the kernel's random generator (lib/random.h), before
 * and after G4's rework (docs/BENCHMARKS.md):
 *
 *   lib.random   32 bytes (a key, a salt), 4 KiB (a page), and 32 bytes
 *                from 1, 2 and 4 threads at once (one lock today)
 */
#include "test/kbench.h"
#include "lib/random.h"
#include "lib/string.h"

static void random_n(void *arg, uint64_t n)
{
    size_t size = (size_t)(uintptr_t)arg;
    static uint8_t out[4096];
    for (uint64_t i = 0; i < n; i++)
        random_bytes(out, size);
}

static void random_par(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    (void)thread;
    uint8_t out[32];
    for (uint64_t i = 0; i < n; i++)
        random_bytes(out, sizeof out);
}

KBENCH(lib_random)
{
    kbench_time(kb, "bytes_32", random_n, (void *)(uintptr_t)32);
    kbench_time(kb, "bytes_4096", random_n, (void *)(uintptr_t)4096);
    kbench_parallel(kb, "bytes_32_1_thread", 1, random_par, NULL);
    kbench_parallel(kb, "bytes_32_2_threads", 2, random_par, NULL);
    kbench_parallel(kb, "bytes_32_4_threads", 4, random_par, NULL);
}
