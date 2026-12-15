/*
 * power_bench.c - the power kit's costs (KBENCH drivers.power;
 * docs/BENCHMARKS.md). Measuring power must not cost power: these say
 * what each part adds.
 *
 *   activity_add        one power_activity() - the line a driver adds to
 *                       every command or frame (a relaxed atomic add into
 *                       this processor's own cache line)
 *   activity_add_4      the same from 4 threads at once (no shared line:
 *                       should scale)
 *   activity_read       summing every processor's counters
 *   meter_poll          one read of the meters (5 RAPL registers and MSR
 *                       0xE2 where they exist; in QEMU none - the lock and
 *                       the bookkeeping)
 *   estimate_round      one per-program estimate round (every process's
 *                       CPU time, twice, under the process lock): what the
 *                       watchdog adds once a second
 *   answer_energy, answer_wakeups, answer_apps, answer_devices
 *                       each SYS_HWINFO answer built (as root)
 *   wake_pair           a wake-up and its wait between two threads (a
 *                       semaphore ping-pong; two make_ready each round):
 *                       what the per-thread wake-up counters add, compared
 *                       before/after with tools/bench_ab.sh
 */
#include "test/kbench.h"
#include "drivers/power/power_meter.h"
#include "drivers/power/power_activity.h"
#include "proc/syscall_hwinfo.h"
#include "sched/thread.h"
#include "sync/semaphore.h"
#include "mm/kheap.h"

static void activity_add(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        power_activity(HWINFO_ACT_AUDIO_PERIODS, 1);
}

static void activity_add_parallel(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    (void)thread;
    for (uint64_t i = 0; i < n; i++)
        power_activity(HWINFO_ACT_AUDIO_PERIODS, 1);
}

static void activity_read(void *arg, uint64_t n)
{
    uint64_t *out = arg;
    for (uint64_t i = 0; i < n; i++)
        power_activity_read(out);
}

static void meter_poll(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        power_meter_poll(false);
}

static void estimate_round(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        power_meter_test_round(0);
}

struct answer {
    uint64_t op;
    void    *buffer;
};

static void answer(void *arg, uint64_t n)
{
    struct answer *a = arg;
    for (uint64_t i = 0; i < n; i++)
        hwinfo_fill(a->op, 0, true, a->buffer);
}

/* The ping-pong: the bench thread ups `ping` and downs `pong`; the
 * partner the other way round. One round = two wake-ups. */
static struct semaphore ping = SEMAPHORE_INIT(ping, 0, "bench ping");
static struct semaphore pong = SEMAPHORE_INIT(pong, 0, "bench pong");
static volatile bool partner_stop;

static int partner(void *arg)
{
    (void)arg;
    for (;;) {
        semaphore_down(&ping);
        if (__atomic_load_n(&partner_stop, __ATOMIC_ACQUIRE))
            break;
        semaphore_up(&pong);
    }
    return 0;
}

static void wake_pair(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        semaphore_up(&ping);
        semaphore_down(&pong);
    }
}

KBENCH(drivers_power)
{
    kbench_time(kb, "activity_add", activity_add, NULL);
    kbench_parallel(kb, "activity_add_4_threads", 4, activity_add_parallel, NULL);
    static uint64_t sums[HWINFO_ACT_MAX];
    kbench_time(kb, "activity_read", activity_read, sums);
    kbench_time(kb, "meter_poll", meter_poll, NULL);
    kbench_time(kb, "estimate_round", estimate_round, NULL);

    static const struct { uint64_t op; size_t size; const char *label; } answers[] = {
        { HWINFO_ENERGY, sizeof(struct hwinfo_energy), "answer_energy" },
        { HWINFO_WAKEUPS, sizeof(struct hwinfo_wakeups), "answer_wakeups" },
        { HWINFO_APP_ENERGY, sizeof(struct hwinfo_app_energy), "answer_apps" },
        { HWINFO_DEVICE_POWER, sizeof(struct hwinfo_device_power), "answer_devices" },
    };
    for (size_t i = 0; i < sizeof answers / sizeof answers[0]; i++) {
        struct answer a = { answers[i].op, kmalloc(answers[i].size) };
        if (a.buffer == NULL) {
            kbench_fail(kb, "no memory for %s", answers[i].label);
            return;
        }
        kbench_time(kb, answers[i].label, answer, &a);
        kfree(a.buffer);
    }

    partner_stop = false;
    struct thread *t = thread_create("bench partner", partner, NULL);
    if (t == NULL) {
        kbench_fail(kb, "could not start the ping-pong partner");
        return;
    }
    kbench_time(kb, "wake_pair", wake_pair, NULL);
    __atomic_store_n(&partner_stop, true, __ATOMIC_RELEASE);
    semaphore_up(&ping);
    thread_join(t);
}
