/*
 * timer.h - the clock (time since boot, from a counter that can't miss
 * anything) and the tick (an interrupt every millisecond, which wakes
 * sleeping threads and ends time slices). See timer.c.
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
