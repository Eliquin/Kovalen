/*
 * clock.h - the clocks of SYS_CLOCK (abi/clock.h) for the kernel: reading
 * them, their resolution, and sleeping on them. See clock.c.
 */
#ifndef SCHED_CLOCK_H
#define SCHED_CLOCK_H

#include <stdint.h>
#include <stdbool.h>

/* Read clock `id` (CLOCK_ID_*) for the calling thread: 0, -EINVAL (no such
 * clock, or a program's CPU time asked by a kernel thread), -EIO (the date
 * is unknown). */
int clock_read(uint64_t id, uint64_t *now);

/* The wall clock in ns since 1970 (false: the date is unknown). */
bool clock_realtime_ns(uint64_t *now);
/* The first nanosecond of Unix second `seconds` (>= 0), held at
 * CLOCK_REALTIME_MAX_SECONDS (2262) so that it never overflows. */
int64_t clock_realtime_second_ns(int64_t seconds);
/* For the kernel tests only: the step that keeps the wall clock inside
 * the date chip's second (clock.c, realtime_clamp), on made-up times. */
int64_t clock_realtime_clamp_for_tests(int64_t monotonic, int64_t low, int64_t *offset);

/*
 * Sleep on clock `id` (REALTIME or MONOTONIC) for `ns`, or until the moment
 * `ns` with CLOCK_SLEEP_ABSOLUTE in `flags`. Interruptible: -EINTR when the
 * thread is asked to stop, with what was left of a relative sleep in
 * *remaining (if not NULL). 0 when the time has come; -EINVAL for a bad
 * clock or flag; -EIO for REALTIME while the date is unknown.
 */
int clock_sleep(uint64_t id, uint64_t flags, uint64_t ns, uint64_t *remaining);

/* SYS_CLOCK's handler (syscall.c's table). */
int64_t sys_clock(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* Set the clock to `when` (Unix seconds, local time as the RTC keeps it)
 * for CLOCK_OP_SET and the console's `date set`: the RTC, the kernel log
 * and the security log (audit 13). The caller checked the rights. */
int clock_set_time(int64_t when);

/* The time zone (abi/clock.h, CLOCK_OP_ZONE / CLOCK_OP_SET_ZONE). */
struct clock_zone;
void clock_get_zone(struct clock_zone *out);
int  clock_set_zone(const struct clock_zone *zone);
/* The kernel tests: no zone chosen, and its file gone. */
void clock_forget_zone(void);
/* Tests only (K860): make saving the zone file fail. */
void clock_zone_save_fails_for_tests(bool fail);
/* The zone's file (clock.conf) written at `path`, safely (vfs_save_atomic:
 * the whole old file or the whole new one after a power cut) - what
 * clock_set_zone saves with, and what the power-cut test drives. */
int  clock_zone_write(const char *path, const struct clock_zone *zone);

#endif
