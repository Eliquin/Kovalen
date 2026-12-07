/*
 * profile_test.c - the sampling profiler (profile.h) and the bench
 * program (user/programs/bench.c) together: bench runs while a profile
 * samples, so the profile has a program to find, and bench's numbers go
 * to the test log for the record.
 */
#include "test/ktest.h"
#include "sched/profile.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"

KTEST(profile_finds_a_busy_program_and_bench_runs)
{
    KCHECK_EQ(profile_run(0, NULL), -EINVAL);
    KCHECK_EQ(profile_run((PROFILE_SECONDS_MAX + 1) * 1000ull, NULL), -EINVAL);

    struct profile_result *r = kzalloc(sizeof *r);
    KCHECK(r != NULL);
    if (r == NULL)
        return;
    const char *argv[] = { "bench", "--quick" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("bench", argv, 2, NULL, "/", 0, &user, &p), 0);
    int err = profile_run(1500, r);
    KCHECK_EQ(err, 0);
    int code = -1;
    if (p != NULL) {
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
    }
    KCHECK_EQ(code, 0);
    if (err == 0) {
        profile_print(r);
        KCHECK(r->samples > 0);
        KCHECK(r->cpus >= 1);
        /* One sample per tick (TIMER_HZ, 1 ms) and processor - not one
         * per timer interrupt, which also come for sleepers' deadlines,
         * and not two for the boot processor (its clock and its own
         * timer both interrupt it). */
        KCHECK(r->samples <= (r->ms + 20) * r->cpus);
        KCHECK_EQ(r->idle + r->kernel + r->user, r->samples);
        KCHECK(r->kernel_count > 0);
        bool found = false;
        for (size_t i = 0; i < r->user_count; i++)
            found |= strcmp(r->user_top[i].name, "bench") == 0;
        KCHECK(found);
        for (size_t i = 1; i < r->kernel_count; i++)
            KCHECK(r->kernel_top[i].samples <= r->kernel_top[i - 1].samples);
    }
    kfree(r);
}
