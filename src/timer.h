/* timer.h - the PIT timer: counts time since boot. See timer.c. */
#ifndef TIMER_H
#define TIMER_H

#include <stdint.h>

#define TIMER_HZ 100    /* ticks per second */

void     timer_init(void);
uint64_t timer_ticks(void);
void     timer_sleep_ms(uint64_t milliseconds);

#endif
