/*
 * rtc.c - the real-time clock: the PC's battery-powered calendar chip.
 *
 * WHAT IT IS
 * The timer (timer.c) only counts time since boot. To know the actual date,
 * PCs have had a tiny clock chip since the IBM PC/AT (1984), kept running
 * by a coin battery while the computer is off. It lives in the "CMOS", a
 * small memory that also used to hold BIOS settings. VMware emulates it and
 * by default sets it to your Windows clock.
 *
 * HOW TO READ IT
 * The CMOS has two I/O ports: write a register number to port 0x70, then
 * read the value from port 0x71. The registers we use:
 *   0x00 seconds   0x02 minutes   0x04 hours
 *   0x07 day       0x08 month     0x09 year (two digits!)
 *   0x32 century   (not in the original PC, but VMware and QEMU have it)
 *   0x0A status A: bit 7 = "update in progress"
 *   0x0B status B: bit 2 = binary (else BCD), bit 1 = 24-hour (else 12)
 *
 * THREE TRAPS
 * 1. Once per second the chip updates all its registers. Reading during
 *    that update can give a mix of old and new values, e.g. 12:59:59 +
 *    13:00:00 = 12:00:00 - an hour wrong! So we wait until no update is in
 *    progress, read everything, and repeat until two readings in a row are
 *    identical.
 * 2. The values are often "BCD" (binary-coded decimal): 0x59 means 59, not
 *    89. Each hex digit is one decimal digit. Status B says which format.
 * 3. In 12-hour mode, bit 7 of the hour means PM, and "12" means 0 for AM.
 *
 * We read the chip ONCE at boot and from then on add the timer's count
 * (time_now). That's cheaper and never goes backwards.
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "sync/spinlock.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71

#define REG_SECONDS  0x00
#define REG_MINUTES  0x02
#define REG_HOURS    0x04
#define REG_DAY      0x07
#define REG_MONTH    0x08
#define REG_YEAR     0x09
#define REG_CENTURY  0x32
#define REG_STATUS_A 0x0A
#define REG_STATUS_B 0x0B

#define STATUS_A_UPDATING  0x80
#define STATUS_B_24_HOUR   0x02
#define STATUS_B_BINARY    0x04
#define HOUR_PM            0x80

/*
 * The update cycle takes under 2 ms and happens once per second. We give
 * up after this many reads (far more than a second's worth): a chip that
 * is "updating" forever is broken, and we must not hang the boot on it.
 */
#define MAX_POLLS 1000000
#define MAX_ATTEMPTS 10

/* Port 0x70 selects a register for the NEXT access of port 0x71: two
 * accesses that must not be split, so they need a lock. Bit 7 of the
 * index would disable the NMI; we leave it 0 (NMI stays enabled). */
static struct spinlock cmos_lock = SPINLOCK_INIT("cmos");

static uint8_t cmos_read(uint8_t reg)
{
    uint64_t flags = spin_lock_irqsave(&cmos_lock);
    outb(CMOS_INDEX, reg & 0x7F);
    uint8_t value = inb(CMOS_DATA);
    spin_unlock_irqrestore(&cmos_lock, flags);
    return value;
}

struct raw_clock {
    uint8_t second, minute, hour, day, month, year, century;
};

/* Wait until the chip isn't updating, then copy all registers. */
static bool read_raw(struct raw_clock *raw)
{
    for (int i = 0; cmos_read(REG_STATUS_A) & STATUS_A_UPDATING; i++)
        if (i == MAX_POLLS)
            return false;
    raw->second  = cmos_read(REG_SECONDS);
    raw->minute  = cmos_read(REG_MINUTES);
    raw->hour    = cmos_read(REG_HOURS);
    raw->day     = cmos_read(REG_DAY);
    raw->month   = cmos_read(REG_MONTH);
    raw->year    = cmos_read(REG_YEAR);
    raw->century = cmos_read(REG_CENTURY);
    return true;
}

/* 0x59 -> 59. Returns 0xFF for a byte that isn't valid BCD. */
static uint8_t bcd_to_binary(uint8_t value)
{
    uint8_t high = value >> 4, low = value & 0x0F;
    if (high > 9 || low > 9)
        return 0xFF;
    return (uint8_t)(high * 10 + low);
}

int rtc_read(struct date_time *out)
{
    struct raw_clock first, second;

    /* Trap 1: read until two consecutive readings agree. */
    bool stable = false;
    if (!read_raw(&first))
        return -EIO;
    for (int attempt = 0; attempt < MAX_ATTEMPTS && !stable; attempt++) {
        if (!read_raw(&second))
            return -EIO;
        stable = memcmp(&first, &second, sizeof first) == 0;
        first = second;
    }
    if (!stable)
        return -EIO;

    uint8_t status_b = cmos_read(REG_STATUS_B);
    bool pm = first.hour & HOUR_PM;
    first.hour &= (uint8_t)~HOUR_PM;

    /* Trap 2: BCD. */
    if (!(status_b & STATUS_B_BINARY)) {
        first.second = bcd_to_binary(first.second);
        first.minute = bcd_to_binary(first.minute);
        first.hour   = bcd_to_binary(first.hour);
        first.day    = bcd_to_binary(first.day);
        first.month  = bcd_to_binary(first.month);
        first.year   = bcd_to_binary(first.year);
        first.century = bcd_to_binary(first.century);
    }

    /* Trap 3: 12-hour clock. 12 AM is 0:xx, 12 PM is 12:xx. */
    if (!(status_b & STATUS_B_24_HOUR)) {
        if (first.hour == 12)
            first.hour = 0;
        if (pm)
            first.hour = (uint8_t)(first.hour + 12);
    }

    /* The century register isn't guaranteed to exist. If it holds
     * nonsense, assume the 2000s (the two-digit year is 00-99). */
    int century = (first.century >= 19 && first.century <= 30) ? first.century : 20;

    struct date_time dt = {
        .year = century * 100 + first.year,
        .month = first.month, .day = first.day,
        .hour = first.hour, .minute = first.minute, .second = first.second,
    };
    if (first.year > 99 || !time_is_valid(&dt))
        return -EIO;

    /* Fill in the weekday (the chip has one, but it's often wrong). */
    time_from_unix(time_to_unix(&dt), &dt);
    *out = dt;
    return 0;
}

/* The wall-clock time at the moment the timer showed `boot_ticks`. */
static bool clock_known;
static int64_t clock_unix_at_read;
static uint64_t clock_ticks_at_read;

void rtc_init(void)
{
    struct date_time dt;
    if (rtc_read(&dt) != 0) {
        klog_warn("Real-time clock unreadable; the date is unknown");
        return;
    }
    clock_unix_at_read = time_to_unix(&dt);
    clock_ticks_at_read = timer_ticks();
    __atomic_store_n(&clock_known, true, __ATOMIC_RELEASE);

    char text[TIME_STRING_SIZE];
    time_format(&dt, text);
    klog_ok("Real-time clock: %s", text);
}

bool time_now(int64_t *unix_seconds)
{
    if (!__atomic_load_n(&clock_known, __ATOMIC_ACQUIRE))
        return false;
    uint64_t elapsed = timer_ticks() - clock_ticks_at_read;
    *unix_seconds = clock_unix_at_read + (int64_t)(timer_ticks_to_ms(elapsed) / 1000);
    return true;
}
