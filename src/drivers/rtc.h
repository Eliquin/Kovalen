/* rtc.h - the battery-backed real-time clock (CMOS). See rtc.c. */
#ifndef DRIVERS_RTC_H
#define DRIVERS_RTC_H

#include "lib/time.h"

/*
 * Read the current date and time from the clock chip.
 * Returns 0, or -EIO if the chip never gives a stable, valid reading
 * within 10 ms (it waits for the chip's update cycle, under 2 ms, to
 * finish), so don't call it often: time_now() is the cheap way.
 */
int  rtc_read(struct date_time *out);

/* Read the clock once at boot, to make time_now() work. */
void rtc_init(void);

/* One CMOS register (index 0-0x7F; bit 7, the NMI mask, is never set),
 * read or written as one step under the lock the clock code uses. For
 * the firmware's AML, whose port 0x70/0x71 accesses acpi_os.c emulates
 * (K1056). */
uint8_t rtc_cmos_read(uint8_t reg);
void rtc_cmos_write(uint8_t reg, uint8_t value);

/* K104: start the thread that lines the clock up with the chip's second
 * boundaries (needs the scheduler). rtc_aligned(): it has found one. */
void rtc_align_start(void);

/* Set the wall clock AND the clock chip to `unix_seconds` (local time, as
 * the chip keeps it). Years 2000-2099 only (the chip's two-digit year;
 * the century register is never written: on some machines that CMOS
 * byte belongs to the firmware). -EINVAL out of range, -EIO the chip
 * would not take it. The wall clock may step back here, once. */
int  rtc_set(int64_t unix_seconds);
bool rtc_aligned(void);

/* Tests: the chip says "update in progress" for ever (true) - rtc_read
 * must give up within its 10 ms; and one alignment pass now, in the
 * calling thread (*polls: how many 1 ms looks it took). */
void rtc_test_stuck(bool stuck);
bool rtc_test_align_once(uint64_t *polls);

/* K589: how the alignment is doing. `last_move_ms`: how far the last
 * re-anchor moved the second boundary from where the anchor before it
 * predicted (the timer's drift against the chip, plus up to the 5 ms a
 * usable look may be late); `late_looks`: changes of second not used
 * because the looks around them were too far apart. */
struct rtc_align_report {
    bool aligned;
    int64_t last_move_ms;
    uint64_t late_looks;
};
void rtc_align_report(struct rtc_align_report *out);

/* Tests: the next look of an alignment pass takes `ms` longer, between
 * reading the chip and noting the time (a thread preempted inside
 * rtc_read, or a busy machine's late wake-up). */
void rtc_test_delay_next_look(uint64_t ms);

#endif
