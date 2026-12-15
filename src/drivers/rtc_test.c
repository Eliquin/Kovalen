/*
 * rtc_test.c - the real-time clock's time limits and its alignment's
 * wake-ups (rtc.c, G6).
 *
 *   rtc_read_gives_up_within_its_deadline
 *       a chip stuck "updating" makes rtc_read fail with -EIO within a
 *       few milliseconds (it runs under resync_lock, a spinlock: before
 *       G6 it polled up to a million times); time_now() keeps counting;
 *       the chip answers again afterwards.
 *   rtc_alignment_watches_only_near_the_boundary
 *       once aligned, a pass sleeps to just before the predicted second
 *       boundary and finds it within its window: tens of 1 ms looks, not
 *       up to 1,200.
 */
#include "test/ktest.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "lib/errno.h"

KTEST(rtc_read_gives_up_within_its_deadline)
{
    struct date_time dt;
    KCHECK_EQ(rtc_read(&dt), 0);
    int64_t before = 0, after = 0;
    KCHECK(time_now(&before));
    rtc_test_stuck(true);
    uint64_t start = timer_uptime_ns();
    int err = rtc_read(&dt);
    uint64_t took = timer_uptime_ns() - start;
    rtc_test_stuck(false);
    KCHECK_EQ(err, (uint64_t)-EIO);
    /* 10 ms, with room for an emulator that was descheduled meanwhile. */
    KCHECK(took < 60ull * 1000 * 1000);
    KCHECK(time_now(&after));
    KCHECK(after >= before);
    KCHECK_EQ(rtc_read(&dt), 0);
}

KTEST(rtc_alignment_watches_only_near_the_boundary)
{
    uint64_t polls = 0;
    if (!rtc_aligned())
        KCHECK(rtc_test_align_once(&polls));        /* the full watch, once */
    if (!rtc_aligned())
        return;
    /* Predicted passes: each finds the boundary inside its window. One
     * may miss it (a host that paused the machine): then the full watch
     * runs, and the next is predicted again. */
    unsigned near = 0;
    for (int i = 0; i < 3; i++) {
        KCHECK(rtc_test_align_once(&polls));
        if (polls <= 80)
            near++;
    }
    KCHECK(near >= 2);
    KCHECK(rtc_aligned());
}
