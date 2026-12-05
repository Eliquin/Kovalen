/*
 * abi/clock.h - clocks in nanoseconds and precise sleeps: the operations
 * of SYS_CLOCK (77). Shared by the kernel and the user library.
 *
 * WHY A NEW CALL
 * SYS_UPTIME and SYS_SLEEP count in milliseconds, SYS_TIME in seconds.
 * A video player timing frames, a game loop or a benchmark needs better,
 * and the C library to come (musl: clock_gettime, clock_getres,
 * clock_nanosleep, nanosleep) asks for nanoseconds. Its clock numbers are
 * Linux's, so the layer that turns musl's calls into ours passes them
 * through unchanged. The old calls keep working as before.
 *
 * THE CLOCKS
 *   CLOCK_ID_REALTIME (0)   the wall clock: nanoseconds since 1970-01-01
 *       00:00:00 (Unix time). It comes from the real-time clock chip,
 *       which only knows whole seconds, plus the monotonic clock in
 *       between; it agrees with SYS_TIME's second. It can step: when the
 *       chip is read again (every 10 s) and says the monotonic clock ran
 *       fast, it holds still or steps back by that much. -EIO if the
 *       chip could not be read at boot.
 *   CLOCK_ID_MONOTONIC (1)  nanoseconds since boot: never goes backwards,
 *       on any CPU, and never jumps. The clock SYS_UPTIME reads.
 *   CLOCK_ID_PROCESS_CPU (2) CPU time used by all threads of the calling
 *       program (those that have ended included), in ns.
 *   CLOCK_ID_THREAD_CPU (3) CPU time used by the calling thread, in ns.
 * CPU time is measured with the monotonic clock at every thread switch,
 * so it is as fine as that clock; time spent in interrupts counts for the
 * thread they interrupted.
 *
 * THE OPERATIONS (all return 0 or a negative error)
 *   CLOCK_OP_GET (clock, uint64_t *now)
 *       Read a clock into *now.
 *   CLOCK_OP_RESOLUTION (clock, uint64_t *ns)
 *       How fine the clock is, in ns: the step of the counter it is read
 *       from (1 for the TSC, 10 for a 100 MHz HPET, ...). The same for
 *       all four clocks.
 *   CLOCK_OP_SLEEP (clock, flags, uint64_t ns, uint64_t *remaining)
 *       Sleep. Without CLOCK_SLEEP_ABSOLUTE `ns` is a duration (from now;
 *       the clock then only says which one measures it, and REALTIME and
 *       MONOTONIC are the same). With it, `ns` is a moment on that clock
 *       to sleep until; a moment already past returns at once. Only
 *       REALTIME and MONOTONIC can be slept on. An absolute REALTIME
 *       moment is turned into a monotonic one when the call starts: if
 *       the wall clock steps meanwhile, the sleep does not follow it.
 *       The sleep ends at the moment (a one-shot timer event, not the
 *       next 1 ms tick, where the CPU has one), never before; under load
 *       it can end later. -EINTR: the program is being ended (and, with
 *       signals, a signal came); then a relative sleep stores what was
 *       left in *remaining if `remaining` is not 0 (an absolute one
 *       doesn't: the caller just sleeps again until the same moment). A
 *       duration larger than the clock can hold is the same as "until
 *       the program is ended".
 *
 * ERRORS
 *   -EINVAL  unknown operation or clock, unknown flag bits, sleeping on a
 *            CPU-time clock
 *   -EFAULT  `now`, `ns` or `remaining` is not writable memory of the
 *            program (checked before sleeping)
 *   -EIO     CLOCK_ID_REALTIME while the date is unknown
 *   -EINTR   see CLOCK_OP_SLEEP
 *
 * The user library's wrappers are clock_get_ns, clock_resolution_ns and
 * clock_sleep_ns (user/include/kovalen.h).
 */
#ifndef ABI_CLOCK_H
#define ABI_CLOCK_H

#include <stdint.h>

#define CLOCK_OP_GET          0u
#define CLOCK_OP_RESOLUTION   1u
#define CLOCK_OP_SLEEP        2u

#define CLOCK_ID_REALTIME     0u
#define CLOCK_ID_MONOTONIC    1u
#define CLOCK_ID_PROCESS_CPU  2u
#define CLOCK_ID_THREAD_CPU   3u
#define CLOCK_ID_COUNT        4u

/* CLOCK_OP_SLEEP flags (the value of POSIX's TIMER_ABSTIME). */
#define CLOCK_SLEEP_ABSOLUTE  1u

#define CLOCK_NS_PER_SECOND   1000000000ull

#endif
