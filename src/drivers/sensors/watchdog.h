/*
 * watchdog.h - the kernel watchdog: notices what goes wrong with the
 * hardware or the kernel while the machine runs, and tells - it never
 * acts. See watchdog.c for each check, abi/hwinfo.h (HWINFO_WATCHDOG) for
 * what programs see.
 *
 *   watchdog_start()    once, as soon as interrupts are on (before the
 *                       drivers start): the checking thread
 *   watchdog_tick()     every CPU's timer tick (sched.c): one compare,
 *                       and once a second this CPU's own sample
 *   watchdog_read()     the System Monitor's answer
 *   watchdog_crash_report()  the last events, inside a crash report
 */
#ifndef DRIVERS_SENSORS_WATCHDOG_H
#define DRIVERS_SENSORS_WATCHDOG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

/* THE thresholds, in one table (watchdog.c: `limits`). */
struct watchdog_limits {
    uint32_t period_ms;         /* between two rounds of checks            */
    uint32_t lockup_s;          /* a CPU without a switch while one is due */
    uint32_t hard_s;            /* a CPU without a tick (interrupts off); 0 off */
    uint32_t hung_s;            /* a thread in an uninterruptible wait     */
    uint32_t storm_per_s;       /* interrupts a second from one source     */
    uint32_t nvme_period_s;     /* between two looks at NVMe health        */
    uint32_t log_per_min;       /* events logged per kind and minute       */
};

void watchdog_start(void);

/* From sched_local_tick(), interrupts off, `now_ns` the clock. */
void watchdog_tick(uint64_t now_ns);

/* From the NMI handler: true if this NMI was the hard-lockup check
 * asking where this CPU is (it noted `rip`), or the HPET NMI watchdog's
 * (hpet_nmi.h, K371); false for any other NMI. No locks. */
bool watchdog_nmi(uint64_t rip);

void watchdog_read(struct hwinfo_watchdog *out);

/* For the HPET NMI watchdog (K371), without locks: CPU `index`'s tick
 * count; the rounds the watchdog thread has run; does that thread exist. */
uint64_t watchdog_cpu_beats(uint32_t index);
uint64_t watchdog_rounds(void);
bool watchdog_running(void);

/* No locks, no allocation: for panic() and the exception handler. */
void watchdog_crash_report(void);

/* ---- for the kernel tests ---------------------------------------------- */

struct watchdog_limits watchdog_get_limits(void);
void watchdog_set_limits(const struct watchdog_limits *limits);

/* One round of every check now (waits for a round in progress). */
void watchdog_check_now(void);

/* How many events of `kind` in the ring have `needle` in their text
 * (NULL: any); the newest of them into *out (if any and out != NULL). */
uint32_t watchdog_find_events(uint32_t kind, const char *needle, struct hwinfo_wd_event *out);

/* The count of `kind` since boot, without a lock (safe with preemption
 * off). */
uint64_t watchdog_count(uint32_t kind);

/* The event ring itself, pure (the caller locks): `size` slots, the
 * oldest overwritten. watchdog.c keeps one of HWINFO_WD_EVENTS_MAX. */
struct wd_ring {
    struct hwinfo_wd_event *slots;
    uint32_t size;
    uint64_t next_seq;          /* the seq the next event gets (from 1)    */
};
void wd_ring_init(struct wd_ring *r, struct hwinfo_wd_event *slots, uint32_t size);
/* Store a copy of *e with the next seq; returns that seq. */
uint64_t wd_ring_push(struct wd_ring *r, const struct hwinfo_wd_event *e);
/* Copy up to `max` events, oldest first; returns how many. */
uint32_t wd_ring_copy(const struct wd_ring *r, struct hwinfo_wd_event *out, uint32_t max);

#endif
