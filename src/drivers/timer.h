/* timer.h - the PIT timer: counts time since boot. See timer.c. */
#ifndef DRIVERS_TIMER_H
#define DRIVERS_TIMER_H

#include <stdint.h>

#define TIMER_HZ 100    /* ticks per second */

void     timer_init(void);
uint64_t timer_ticks(void);
/* Wait at least `milliseconds` ms (in steps of 10 ms). Interrupts must be
 * enabled. The CPU sleeps while waiting instead of burning power. */
void     timer_sleep_ms(uint64_t milliseconds);

#endif
