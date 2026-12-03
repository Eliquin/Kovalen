/* rtc.h - the battery-backed real-time clock (CMOS). See rtc.c. */
#ifndef DRIVERS_RTC_H
#define DRIVERS_RTC_H

#include "lib/time.h"

/*
 * Read the current date and time from the clock chip.
 * Returns 0, or -EIO if the chip never gives a stable, valid reading.
 * Takes up to ~1 second in the worst case (it waits for the chip's update
 * cycle to finish), so don't call it often: time_now() is the cheap way.
 */
int  rtc_read(struct date_time *out);

/* Read the clock once at boot, to make time_now() work. */
void rtc_init(void);

#endif
