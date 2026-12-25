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
 *   rtc_alignment_does_not_anchor_at_a_late_look
 *       K589: a look that takes 500 ms (a busy machine, or a thread
 *       preempted inside rtc_read after it read the chip) lets the chip's
 *       second change somewhere in that gap; anchoring after it put the
 *       wall clock half a second late, and the next good look stepped it
 *       forward. The change is not used: the anchor moves by no more than
 *       the timer's drift and a normal look's lateness. The delay comes
 *       after the read, so a gap measured between the looks' starts
 *       alone would miss it.
 */
#include "test/ktest.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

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

KTEST(rtc_alignment_does_not_anchor_at_a_late_look)
{
    uint64_t polls = 0;
    if (!rtc_aligned())
        KCHECK(rtc_test_align_once(&polls));
    if (!rtc_aligned())
        return;
    KCHECK(rtc_test_align_once(&polls));        /* a fresh anchor first */
    struct rtc_align_report before, after;
    rtc_align_report(&before);
    /* The pass sleeps to 30 ms before the predicted boundary; its first
     * look reads the old second, then takes 500 ms more before it notes
     * the time - across the boundary. */
    rtc_test_delay_next_look(500);
    KCHECK(rtc_test_align_once(&polls));
    rtc_test_delay_next_look(0);
    rtc_align_report(&after);
    kprintf("(moved %ld ms; %lu late looks set aside; %lu looks) ", (long)after.last_move_ms,
            (unsigned long)(after.late_looks - before.late_looks), (unsigned long)polls);
    KCHECK(after.aligned);
    /* Drift is about 1 ms a minute here; a good look is at most 5 ms
     * late, and the emulator may add a little. Anchoring at the late
     * look would move it by about 470 ms. */
    KCHECK(after.last_move_ms <= 20 && after.last_move_ms >= -20);
}
