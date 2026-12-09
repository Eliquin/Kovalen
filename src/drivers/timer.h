/*
 * timer.h - the clock (time since boot, from a counter that can't miss
 * anything) and the tick (an interrupt every millisecond on a busy CPU,
 * which ends time slices; an idle CPU stops it). See timer.c.
 */
#ifndef DRIVERS_TIMER_H
#define DRIVERS_TIMER_H

#include <stdint.h>
#include <stdbool.h>

/* The clock's unit for deadlines: a "tick" is one millisecond of the
 * clock. (The name is older than the clock: ticks were once counted
 * interrupts. Now the interrupt only tells the scheduler to look at the
 * clock.) */
#define TIMER_HZ 1000

/* Choose the clock and start the tick. Interrupts off, after pic_init(). */
void     timer_init(void);

/* What ticks, for the boot log: "PIT" or "local APIC, ... MHz, ...". */
const char *timer_description(void);

/* True if the boot CPU's local APIC timer is the tick source; its
 * interrupt then calls timer_lapic_tick() (smp.c). */
bool     timer_uses_lapic(void);
void     timer_lapic_tick(void);

/* Milliseconds of the clock since timer_init(): never goes backwards, on
 * any CPU, and keeps counting while interrupts are off or lost. */
uint64_t timer_ticks(void);

/* Conversions between ticks and milliseconds (both are milliseconds now;
 * kept so callers say which one they mean). */
uint64_t timer_ticks_to_ms(uint64_t ticks);
uint64_t timer_ms_to_ticks(uint64_t milliseconds);    /* clamps huge values */

/* Milliseconds since boot, and nanoseconds for finer measurements. */
uint64_t timer_uptime_ms(void);
uint64_t timer_uptime_ns(void);

/*
 * The tick at which at least `milliseconds` will have passed from now,
 * for wait_queue_wait(). One extra tick is added because "now" can be
 * anywhere inside the current millisecond.
 */
uint64_t timer_deadline_ms(uint64_t milliseconds);

/* ------------------------------------------- nanosecond deadlines -- */

#define TIMER_TICK_NS 1000000ull        /* one tick of the periodic tick */

/* The moment (timer_uptime_ns) `nanoseconds` from now, for the _ns waits
 * (wait.h). Saturates below UINT64_MAX, which means "never". */
uint64_t timer_deadline_ns(uint64_t nanoseconds);

/* A deadline in ticks (timer_deadline_ms) as a nanosecond deadline: the
 * start of that millisecond. UINT64_MAX ("never") stays UINT64_MAX. */
uint64_t timer_tick_deadline_to_ns(uint64_t tick_deadline);

/* How fine the clock is: the length of one count of its counter, rounded
 * up to whole nanoseconds (1 for the TSC, 10 for a 100 MHz HPET, 280 for
 * the PM timer, a millisecond for counted ticks). */
uint64_t timer_resolution_ns(void);

/* ------------------------------------------------- precise events -- */

/*
 * Each CPU's local APIC timer, in one-shot mode where it works, is armed
 * for whichever comes first: this CPU's next periodic tick (if it ticks;
 * stretched while it idles: TICKLESS IDLE) or the earliest deadline of
 * the threads asleep on it (sched.c). See "PRECISE EVENTS" in timer.c.
 */

/* This CPU, interrupts off: start its local APIC timer. `ticks`: it also
 * gives this CPU its 1 ms tick (false only for the boot CPU while the PIT
 * ticks). Calling it again just changes `ticks`. */
void timer_lapic_cpu_start(bool ticks);

/* The local APIC timer's interrupt (smp.c), after the EOI: wakes the
 * threads whose deadline has come, re-arms, and returns whether a
 * periodic tick is due on this CPU now. */
bool timer_lapic_event(void);

/* Interrupts off, on this CPU. rearm: arm again now (after this CPU's TSC
 * was changed). check: the reschedule IPI's look at a timer the watchdog
 * found silent (re-arms a lost event). watchdog: every CPU's tick, looks
 * at the other CPUs' timers now and then. See timer.c. */
void timer_lapic_rearm(void);
void timer_lapic_check(void);
void timer_events_watchdog(void);

/* sched.c, interrupts off: a thread on this CPU sleeps until `deadline_ns`;
 * make sure the timer fires by then. */
void timer_event_request(uint64_t deadline_ns);

/* This CPU, interrupts off: when its timer fires next (clock ns), for the
 * idle governor (arch/x86_64/cpu_idle.h); UINT64_MAX if it is not armed;
 * `now` + one tick when it ticks periodically. With the tick stopped
 * (tickless idle) it is the next real event. */
uint64_t timer_next_event_ns(uint64_t now);

/* Does CPU `index` wake sleepers at their deadline (one-shot events), or
 * only at its next tick? */
bool timer_events_precise(uint32_t index);
/* "TSC deadline", "one-shot", "periodic" or "none" (for logs and tests). */
const char *timer_event_mode_name(uint32_t index);
/* smp.c, once CPU `index` is online: log how its timer works if it is
 * different from the boot CPU's (a CPU can't log while it starts). */
void timer_cpu_events_log(uint32_t index);

/* --------------------------------------------- tickless idle (K203) -- */

/* See "TICKLESS IDLE" in timer.c. */

/* The idle loop (sched.c), interrupts off, just before the sleep: stop
 * this CPU's tick (stretch it to timer_nohz_max_ns after its last one)
 * and arm the timer for its next real event. Does nothing where tickless
 * idle is not used, or if the tick is already stopped. */
void timer_nohz_enter(void);
/* sched.c, interrupts off: this CPU switches away from its idle thread
 * at `now_ns`: the tick is due again one period later. */
void timer_nohz_exit(uint64_t now_ns);
/* Tickless idle in use (not boot option nohz=off, and a clock to read)? */
bool timer_nohz_enabled(void);
/* ...and some online CPU may stop its tick (one-shot events; the boot
 * CPU not while the PIT ticks it)? */
bool timer_nohz_somewhere(void);
/* The longest an idle CPU goes without a tick (1 s, less with a narrow
 * clock counter). */
uint64_t timer_nohz_max_ns(void);
/* Is CPU `index` idle with its tick stopped right now? (a hint) */
bool timer_tick_stopped(uint32_t index);
/* After publishing something every CPU picks up "at its next tick" (a
 * new power profile, a sensor request): send the reschedule IPI to the
 * CPUs whose tick is stopped, which check it in that IPI's handler. */
void timer_kick_tickless(void);

struct timer_cpu_stats {
    uint64_t ticks;                 /* ticks that ran on it                 */
    uint64_t nohz_entries;          /* times its tick was stopped           */
    uint64_t nohz_ns;               /* time with its tick stopped           */
    bool     stopped;               /* stopped right now                    */
    bool     tickless;              /* may stop it (tickless idle works here) */
};
void timer_cpu_stats(uint32_t index, struct timer_cpu_stats *out);

/* --------------------------------------------------------- the clock -- */

/* The counters the clock can be built on, best first (timer.c). */
enum timer_clock {
    TIMER_CLOCK_TSC,        /* the CPU's invariant time-stamp counter    */
    TIMER_CLOCK_HPET,       /* the chipset's High Precision Event Timer  */
    TIMER_CLOCK_PM,         /* the ACPI power-management timer           */
    TIMER_CLOCK_TICKS,      /* counted tick interrupts: the last resort  */
    TIMER_CLOCK_COUNT
};

enum timer_clock timer_clock_kind(void);
const char *timer_clock_name(enum timer_clock clock);
bool timer_clock_available(enum timer_clock clock);

/* Build the clock on another counter from now on, without a jump: the
 * time carries on from where it was. False if that counter isn't there. */
bool timer_clock_switch(enum timer_clock clock);

/* Read one counter directly, in nanoseconds from an arbitrary start (for
 * comparing the counters with each other in the tests). */
uint64_t timer_clock_read_ns(enum timer_clock clock);

/* The TSC's rate in Hz as found at boot (0 if unknown), and how. */
uint64_t timer_tsc_hz(void);
const char *timer_tsc_rate_source(void);
/* The same in at most 63 characters (for HWINFO's text fields). */
const char *timer_tsc_rate_summary(void);

/* smp.c, after the start-up hand-shake of CPU `index` (tsc.h): logs it
 * (with what was moved through TSC_ADJUST, `adjusted`, and the enum
 * tsc_adjust_choice), and if the clock is the TSC and that CPU's counter
 * could not be measured, moves the clock to a counter all CPUs share. */
void timer_cpu_clock_checked(uint32_t index, int sync_state, int64_t offset, uint64_t error,
                             int64_t adjusted, int adjust_choice);

/* ---- arithmetic, exposed for the tests ---- */

/* Nanoseconds per count, as a fixed-point number with 32 fraction bits,
 * for a counter that does `counts` counts in `nanoseconds` ns. 0 if it
 * doesn't fit. */
uint64_t timer_scale_factor(uint64_t nanoseconds, uint64_t counts);
/* counts * factor >> 32, without overflow in the middle. */
uint64_t timer_scale(uint64_t counts, uint64_t factor);
/* a * b / c without overflow in the middle (0 if the answer can't fit). */
uint64_t timer_muldiv(uint64_t a, uint64_t b, uint64_t c);

/*
 * The TSC's rate from a calibration run: samples+1 moments, each with the
 * TSC (tsc[i]), the reference clock in ns (ns[i]) and how many TSC counts
 * the reading of the reference took (bracket[i]: the reading happened
 * somewhere in there). Returns the rate in Hz, or 0 if the windows
 * disagree too much to trust; *spread_ppm is how much they disagree and
 * *method what was used.
 */
uint64_t timer_calibration_result(const uint64_t *tsc, const uint64_t *ns, const uint64_t *bracket,
                                  unsigned samples, uint32_t *spread_ppm, const char **method);

#endif
