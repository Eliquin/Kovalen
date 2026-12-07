/*
 * bench - what the basic things cost (PLAN Foundation 2 item 5:
 * "measuring before optimising"). Each number is the median of ROUNDS
 * timed runs, so a timer tick or another program in the middle of one
 * doesn't decide it:
 *
 *   system call     SYS_GETPID: into the kernel and back, nothing else
 *   thread switch   two threads hand a futex word back and forth; one
 *                   hand-over is a wake, a switch, a wait - half a round
 *   page fault      the first write to a fresh page of anonymous memory:
 *                   the fault, a zeroed page, the mapping
 *   thread start    thread_create + thread_join of a thread that returns
 *   boot            when the boot reached each step (HWINFO_SYSTEM)
 *
 * `bench` prints them; `bench --quick` does fewer rounds (the tests).
 * The numbers to beat are in PLAN.md (item 5); compare like with like:
 * the same machine, nothing else busy, QEMU's numbers are not the
 * Legion's.
 */
#include "kovalen.h"

#define ROUNDS 5

static bool quick;

static uint64_t median(uint64_t *v, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
            uint64_t t = v[j];
            v[j] = v[j - 1];
            v[j - 1] = t;
        }
    return v[n / 2];
}

static void report(const char *what, uint64_t total_ns, uint64_t count)
{
    uint64_t per = count ? total_ns / count : 0;
    uint64_t tenths = count ? (total_ns * 10 / count) % 10 : 0;
    printf("bench: %-15s %8lu.%lu ns  (%lu times)\n", what, (unsigned long)per,
           (unsigned long)tenths, (unsigned long)count);
}

/* ------------------------------------------------------- system call -- */

static void system_call(void)
{
    uint64_t n = quick ? 20000 : 200000, runs[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t start = uptime_ns();
        for (uint64_t i = 0; i < n; i++)
            getpid();
        runs[r] = uptime_ns() - start;
    }
    report("system call", median(runs, ROUNDS), n);
}

/* ---------------------------------------------------- thread switch -- */

static volatile uint32_t turn;          /* 0: main's turn, 1: the other's */
static uint64_t hand_overs;

static int partner(void *unused)
{
    (void)unused;
    for (uint64_t i = 0; i < hand_overs; i++) {
        while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != 1)
            futex_wait(&turn, 0, 1000);
        __atomic_store_n(&turn, 0, __ATOMIC_RELEASE);
        futex_wake(&turn, 1);
    }
    return 0;
}

static void thread_switch(void)
{
    hand_overs = quick ? 2000 : 20000;
    uint64_t runs[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        turn = 0;
        thread_t t;
        if (thread_create(&t, partner, NULL) < 0) {
            printf("bench: thread switch: can't start a thread\n");
            return;
        }
        uint64_t start = uptime_ns();
        for (uint64_t i = 0; i < hand_overs; i++) {
            __atomic_store_n(&turn, 1, __ATOMIC_RELEASE);
            futex_wake(&turn, 1);
            while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != 0)
                futex_wait(&turn, 1, 1000);
        }
        runs[r] = uptime_ns() - start;
        thread_join(t, NULL);
    }
    report("thread switch", median(runs, ROUNDS), hand_overs * 2);
}

/* ------------------------------------------------------- page fault -- */

static void page_fault(void)
{
    const size_t pages = quick ? 256 : 4096, page = 4096;
    uint64_t runs[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        int err = 0;
        volatile uint8_t *p = memory_map(pages * page, &err);
        if (p == NULL) {
            printf("bench: page fault: no memory (%d)\n", err);
            return;
        }
        uint64_t start = uptime_ns();
        for (size_t i = 0; i < pages; i++)
            p[i * page] = 1;
        runs[r] = uptime_ns() - start;
        memory_unmap((void *)p);
    }
    report("page fault", median(runs, ROUNDS), pages);
}

/* ----------------------------------------------------- thread start -- */

static int nothing(void *unused)
{
    (void)unused;
    return 0;
}

static void thread_start(void)
{
    uint64_t n = quick ? 50 : 500, runs[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t start = uptime_ns();
        for (uint64_t i = 0; i < n; i++) {
            thread_t t;
            if (thread_create(&t, nothing, NULL) < 0) {
                printf("bench: thread start: can't start a thread\n");
                return;
            }
            thread_join(t, NULL);
        }
        runs[r] = uptime_ns() - start;
    }
    report("thread start", median(runs, ROUNDS), n);
}

/* ------------------------------------------------------------- boot -- */

static void boot(void)
{
    static struct hwinfo_system sys;
    static const char *const names[HWINFO_BOOT_STEPS] = {
        [HWINFO_BOOT_STEP_KERNEL_READY]      = "kernel ready",
        [HWINFO_BOOT_STEP_LOGIN_SHOWN]       = "login shown",
        [HWINFO_BOOT_STEP_PASSWORD_ACCEPTED] = "password taken",
        [HWINFO_BOOT_STEP_DESKTOP_STARTED]   = "desktop started",
        [HWINFO_BOOT_STEP_DESKTOP_FRAME]     = "desktop drawn",
        [HWINFO_BOOT_STEP_DESKTOP_READY]     = "desktop ready",
    };
    if (hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0) < 0) {
        printf("bench: boot: no HWINFO_SYSTEM\n");
        return;
    }
    for (unsigned i = 0; i < HWINFO_BOOT_STEPS; i++)
        if (names[i] != NULL && sys.boot_step_ms[i] != 0)
            printf("bench: boot: %-15s at %6lu ms\n", names[i],
                   (unsigned long)sys.boot_step_ms[i]);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quick") == 0) {
            quick = true;
        } else {
            printf("Usage: bench [--quick]\n");
            return 2;
        }
    }
    system_call();
    thread_switch();
    page_fault();
    thread_start();
    boot();
    printf("bench: done\n");
    return 0;
}
