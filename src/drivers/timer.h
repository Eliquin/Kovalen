/* timer.h - the PIT timer: counts time since boot. See timer.c. */
#ifndef DRIVERS_TIMER_H
#define DRIVERS_TIMER_H

#include <stdint.h>

#define TIMER_HZ 1000   /* ticks per second (nominal; see timer.c) */

void     timer_init(void);

/* Ticks since timer_init(). */
uint64_t timer_ticks(void);

/* Exact conversions, using the chip's real frequency. */
uint64_t timer_ticks_to_ms(uint64_t ticks);
uint64_t timer_ms_to_ticks(uint64_t milliseconds);    /* rounds up */

/* Milliseconds since boot. */
uint64_t timer_uptime_ms(void);

/*
 * The tick at which at least `milliseconds` will have passed from now,
 * for wait_queue_wait(). One extra tick is added because "now" can be
 * anywhere inside the current tick.
 */
uint64_t timer_deadline_ms(uint64_t milliseconds);

#endif
