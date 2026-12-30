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
 * time_now() doesn't read the chip each time: it adds the timer's count
 * to the last reading. But a timer can LOSE ticks - an emulator or a busy
 * host may not deliver every interrupt - and the clock would slowly fall
 * behind (the taskbar clock would be minutes late after a day). So the
 * chip is read again every CLOCK_RESYNC_MS, and the result is kept from
 * ever going backwards.
 *
 * ALIGNMENT (K104). The chip gives whole seconds, so a reading taken at a
 * random moment inside a second puts our second boundaries up to a second
 * away from the chip's - and each re-read moved them again, which made
 * the wall clock (sched/clock.c) step by up to a second every 10 s. A
 * kernel thread ("rtc-align") watches the chip, a millisecond at a time,
 * until its second changes, and anchors our count at that moment; it
 * does this again every minute, so the timer's drift never adds up -
 * then sleeping until just before the boundary the anchor predicts, and
 * watching only a short window around it ("WAKING UP LESS" below).
 * Once aligned, a re-read only corrects whole seconds the timer lost
 * (two or more off: one off is the few milliseconds the boundary can be
 * seen late) and keeps the anchor.
 *
 * A LATE LOOK IS NOT A BOUNDARY (K589). The boundary lies somewhere
 * between the last look that saw the old second and the first that saw
 * the new one, and the anchor is put at the second look. A 1 ms sleep
 * normally ends 1-2 ms later, but a busy machine (one CPU running eight
 * threads of a test, an emulator's host) can let the thread wait
 * hundreds of milliseconds between two looks: the anchor then landed that
 * much late, the wall clock stood still for it, and the next minute's
 * good look put it back - a step forward of half a second, which Rust's
 * `rusttests time` saw as SystemTime 752 ms against Instant 200 ms over
 * a 200 ms sleep. So a change seen after a gap longer than
 * ALIGN_MAX_GAP_NS is not used: the watch goes on to the next boundary,
 * and if it never gets a tight pair the anchor stays where it was (the
 * timer drifts about a millisecond a minute against QEMU's chip, far
 * less against a laptop's). Each re-anchor's move against the old
 * anchor's prediction is kept (rtc_align_report) and a move over
 * ALIGN_REPORT_MS is logged, so the drift can be read on real hardware.
 * The gap is measured from the start of the last look that saw the old
 * second to the end of the read that saw the new one: rtc_read itself
 * can wait ~2 ms for the chip's update flag, or be preempted, so a gap
 * measured between two look starts could pass while the anchor, taken
 * after the read, was late (fresh review, 25 December 2026).
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/rtc.h"
#include "drivers/driver_list.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "abi/clock.h"                 /* CLOCK_SET_MIN/MAX_SECONDS */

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
 * The update cycle takes under 2 ms and happens once per second (the
 * "update in progress" bit goes on 244 us before it). A whole reading -
 * waiting for the update, then reading until two readings agree - gets
 * READ_DEADLINE_NS: five times the longest normal wait. A chip that is
 * "updating" for longer is broken or gone, and rtc_read says -EIO instead
 * of spinning: it runs with resync_lock held (a spinlock, from time_now()
 * on any CPU), so a stuck chip must cost milliseconds, not a second (G6).
 * MAX_POLLS is the backstop if the clock itself did not move.
 */
#define READ_DEADLINE_NS (10ull * 1000 * 1000)
#define MAX_POLLS 20000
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

static void cmos_write(uint8_t reg, uint8_t value)
{
    uint64_t flags = spin_lock_irqsave(&cmos_lock);
    outb(CMOS_INDEX, reg & 0x7F);
    outb(CMOS_DATA, value);
    spin_unlock_irqrestore(&cmos_lock, flags);
}

/* The same, for the firmware's AML (acpi_os.c emulates its accesses to
 * ports 0x70/0x71 through these, so an AML index write and its data
 * access are one step under cmos_lock, K1056). */
uint8_t rtc_cmos_read(uint8_t reg)
{
    return cmos_read(reg);
}

void rtc_cmos_write(uint8_t reg, uint8_t value)
{
    cmos_write(reg, value);
}

#define STATUS_B_SET 0x80               /* stop updates while we write */

struct raw_clock {
    uint8_t second, minute, hour, day, month, year, century;
};

/* Tests: the chip says "updating" for ever (rtc_test_stuck). */
static bool stuck_for_test;

static bool updating(void)
{
    return __atomic_load_n(&stuck_for_test, __ATOMIC_RELAXED) ||
           (cmos_read(REG_STATUS_A) & STATUS_A_UPDATING);
}

/* Wait until the chip isn't updating (at most until `deadline_ns`), then
 * copy all registers. */
static bool read_raw(struct raw_clock *raw, uint64_t deadline_ns)
{
    for (int i = 0; updating(); i++)
        if (i == MAX_POLLS || timer_uptime_ns() >= deadline_ns)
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
    uint64_t deadline = timer_uptime_ns() + READ_DEADLINE_NS;

    /* Trap 1: read until two consecutive readings agree. */
    bool stable = false;
    if (!read_raw(&first, deadline))
        return -EIO;
    for (int attempt = 0; attempt < MAX_ATTEMPTS && !stable; attempt++) {
        if (!read_raw(&second, deadline))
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

/* The wall-clock time at the moment the timer showed `clock_ticks_at_read`
 * (both protected by clock_lock, so they are always read as a pair). */
#define CLOCK_RESYNC_MS 10000

static bool clock_known;
static bool clock_aligned;              /* under clock_lock: see ALIGNMENT */
static int64_t clock_unix_at_read;
static uint64_t clock_ticks_at_read;
static int64_t clock_last_returned;     /* time_now never goes below this */
static struct spinlock clock_lock = SPINLOCK_INIT("clock");
static struct spinlock resync_lock = SPINLOCK_INIT("clock-resync");

void rtc_init(void)
{
    /* A few tries: a reading that met a slow update (or an emulator that
     * paused us) gets another chance, 10 ms each at most. */
    struct date_time dt;
    int err = -EIO;
    for (int i = 0; i < 3 && err != 0; i++)
        err = rtc_read(&dt);
    if (err != 0) {
        klog_warn("Real-time clock unreadable; the date is unknown");
        driver_fail(DRIVER_RTC, "CMOS clock", "unreadable; the date is unknown");
        return;
    }
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    clock_unix_at_read = time_to_unix(&dt);
    clock_ticks_at_read = timer_ticks();
    clock_last_returned = clock_unix_at_read;
    spin_unlock_irqrestore(&clock_lock, flags);
    __atomic_store_n(&clock_known, true, __ATOMIC_RELEASE);

    char text[TIME_STRING_SIZE];
    time_format(&dt, text);
    klog_ok("Real-time clock: %s", text);
    driver_attach(DRIVER_RTC, "CMOS clock");
}

/* Read the chip again and make it the new starting point. Only one
 * thread does it at a time; the others just use the old starting point
 * (a few more seconds of it can't hurt). */
static void resync(void)
{
    if (!spin_trylock(&resync_lock))
        return;
    struct date_time dt;
    uint64_t ticks = timer_ticks();
    if (rtc_read(&dt) == 0) {
        int64_t chip = time_to_unix(&dt);
        uint64_t flags = spin_lock_irqsave(&clock_lock);
        if (clock_aligned) {
            /* Keep the anchor; put back only seconds the timer lost (or
             * gained), whole ones. The anchor still moves forward so the
             * next re-read is CLOCK_RESYNC_MS away. */
            uint64_t elapsed_ms = timer_ticks_to_ms(ticks - clock_ticks_at_read);
            int64_t whole = (int64_t)(elapsed_ms / 1000);
            int64_t ours = clock_unix_at_read + whole;
            clock_unix_at_read = ours;
            clock_ticks_at_read += timer_ms_to_ticks((uint64_t)whole * 1000);
            if (chip - ours >= 2 || ours - chip >= 2)
                clock_unix_at_read = chip;
        } else {
            clock_unix_at_read = chip;
            clock_ticks_at_read = ticks;
        }
        spin_unlock_irqrestore(&clock_lock, flags);
    } else {
        /* Unreadable now (it was readable at boot): keep counting from the
         * old reading, and try again in CLOCK_RESYNC_MS. */
        uint64_t flags = spin_lock_irqsave(&clock_lock);
        int64_t seconds = (int64_t)(timer_ticks_to_ms(ticks - clock_ticks_at_read) / 1000);
        clock_unix_at_read += seconds;
        clock_ticks_at_read += timer_ms_to_ticks((uint64_t)seconds * 1000);
        spin_unlock_irqrestore(&clock_lock, flags);
    }
    spin_unlock(&resync_lock);
}

bool time_now(int64_t *unix_seconds)
{
    if (!__atomic_load_n(&clock_known, __ATOMIC_ACQUIRE))
        return false;
    uint64_t now = timer_ticks();
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    uint64_t since_read = timer_ticks_to_ms(now - clock_ticks_at_read);
    spin_unlock_irqrestore(&clock_lock, flags);
    if (since_read >= CLOCK_RESYNC_MS)
        resync();

    flags = spin_lock_irqsave(&clock_lock);
    now = timer_ticks();
    int64_t t = clock_unix_at_read + (int64_t)(timer_ticks_to_ms(now - clock_ticks_at_read) / 1000);
    /* If the timer ran FAST, the chip may now say a little earlier than
     * we said before: hold still until it catches up, never step back
     * (file times and "how long did that take" would go wrong). */
    if (t < clock_last_returned)
        t = clock_last_returned;
    clock_last_returned = t;
    spin_unlock_irqrestore(&clock_lock, flags);
    *unix_seconds = t;
    return true;
}

/* --------------------------------------------------------- ALIGNMENT -- */

/*
 * WAKING UP LESS (G6). Watching the chip a millisecond at a time for a
 * whole second is 1,200 wake-ups a minute for one thread - each one an
 * idle CPU leaving its sleep state. Once aligned, we know where the next
 * boundary will be (our anchor plus whole seconds; the timer drifts by
 * microseconds a minute), so the thread sleeps until ALIGN_EARLY_MS
 * before it and watches only a window of ALIGN_WINDOW_MS around it: a
 * few dozen wake-ups a minute. If the boundary is not in the window (the
 * timer lost ticks, the chip was set), the full watch runs as before.
 */
#define ALIGN_FULL_POLLS 1200           /* 1 ms each: more than a second     */
#define ALIGN_EARLY_MS   30
#define ALIGN_WINDOW_MS  80
#define ALIGN_MAX_GAP_NS (5ull * 1000 * 1000)   /* see A LATE LOOK, above  */
#define ALIGN_REPORT_MS  5
static uint64_t align_polls_last;       /* the last align_once's look count  */
static uint64_t align_late_looks;       /* changes not used: gap too long    */
static int64_t align_last_move_ms;      /* the last re-anchor's move         */
static uint64_t align_test_delay_ms;    /* tests: one look this late         */

/* Watch the chip, a millisecond at a time, at most `polls` times, until
 * its second changes between two looks at most ALIGN_MAX_GAP_NS apart;
 * anchor there. 1: anchored; 0: no usable change seen; -1: the chip
 * can't be read. */
static int watch_for_boundary(int polls)
{
    struct date_time dt;
    /* Each look is bracketed: look_ns before the chip is read, after_ns
     * once the read is done. rtc_read can wait ~2 ms for the chip's
     * update flag, or the thread can be preempted inside it, so neither
     * time alone says when the value was seen. The old second was seen
     * at some point after `last_old_ns` (a look's start: its read may
     * have been the last moment of it); the new one before `after_ns`.
     * The boundary is between them, and the anchor is after_ns. */
    uint64_t last_old_ns = timer_uptime_ns();
    if (rtc_read(&dt) != 0)
        return -1;
    int64_t first = time_to_unix(&dt);
    for (int i = 0; i < polls; i++) {
        thread_sleep_ms(1);
        align_polls_last++;
        uint64_t look_ns = timer_uptime_ns();
        if (rtc_read(&dt) != 0)
            return -1;
        /* Tests: a read that took this long (preempted inside it). */
        uint64_t delay = __atomic_exchange_n(&align_test_delay_ms, 0, __ATOMIC_RELAXED);
        if (delay != 0)
            thread_sleep_ms(delay);
        uint64_t after_ns = timer_uptime_ns();
        int64_t now = time_to_unix(&dt);
        if (now == first) {
            last_old_ns = look_ns;
            continue;
        }
        if (after_ns - last_old_ns > ALIGN_MAX_GAP_NS) {
            /* The boundary is somewhere in a long gap: not used. Watch
             * for the next one from here. */
            align_late_looks++;
            first = now;
            last_old_ns = look_ns;
            continue;
        }
        uint64_t ticks = after_ns / (1000 * 1000);  /* timer_ticks()'s unit: ms */
        uint64_t flags = spin_lock_irqsave(&clock_lock);
        bool was_aligned = clock_aligned;
        int64_t move = 0;
        if (was_aligned) {
            /* Where the old anchor put this boundary, in ticks (ms). */
            int64_t predicted = (int64_t)clock_ticks_at_read +
                                (now - clock_unix_at_read) * 1000;
            move = (int64_t)ticks - predicted;
            align_last_move_ms = move;
        }
        clock_unix_at_read = now;
        clock_ticks_at_read = ticks;
        clock_aligned = true;
        spin_unlock_irqrestore(&clock_lock, flags);
        if (was_aligned && (move > ALIGN_REPORT_MS || move < -ALIGN_REPORT_MS))
            klog_detail("Real-time clock: the timer drifted %ld ms from the chip's second", (long)move);
        return 1;
    }
    return 0;
}

/* Find the chip's second boundary and anchor there: near where the anchor
 * says it is, if it says; else by watching a whole second (at most ~1.2
 * s). False if the chip can't be read or never changed. */
static bool align_once(void)
{
    align_polls_last = 0;
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    bool aligned = clock_aligned;
    uint64_t since = timer_ticks_to_ms(timer_ticks() - clock_ticks_at_read);
    spin_unlock_irqrestore(&clock_lock, flags);
    if (aligned) {
        uint64_t phase = since % 1000;      /* ms into the chip's second */
        uint64_t until = 1000 - phase;      /* to the next boundary      */
        if (until > ALIGN_EARLY_MS)
            thread_sleep_ms(until - ALIGN_EARLY_MS);
        else
            thread_sleep_ms(until + 1000 - ALIGN_EARLY_MS);  /* too close: the next one */
        int found = watch_for_boundary(ALIGN_WINDOW_MS);
        if (found != 0)
            return found > 0;
    }
    return watch_for_boundary(ALIGN_FULL_POLLS) > 0;
}

static int align_thread(void *argument)
{
    (void)argument;
    bool told = false;
    for (;;) {
        if (align_once() && !told) {
            klog_detail("Real-time clock: second boundary found; the wall clock follows it");
            told = true;
        }
        thread_sleep_ms(60 * 1000);
    }
    return 0;
}

void rtc_align_start(void)
{
    if (!__atomic_load_n(&clock_known, __ATOMIC_ACQUIRE))
        return;
    struct thread *t = thread_create("rtc-align", align_thread, NULL);
    if (t == NULL) {
        klog_warn("Real-time clock: no memory for its thread; the wall clock may step");
        return;
    }
    thread_detach(t);
}

static uint8_t binary_to_bcd(uint8_t value)
{
    return (uint8_t)(((value / 10) << 4) | (value % 10));
}

int rtc_set(int64_t unix_seconds)
{
    /* The range in seconds first: time_from_unix's year is 32 bits, and a
     * time some 4 billion years away came out as a year this century -
     * taken, kept until the next re-read, and beyond 2262 too much for
     * the wall clock's nanoseconds (K156). */
    if (unix_seconds < CLOCK_SET_MIN_SECONDS || unix_seconds > CLOCK_SET_MAX_SECONDS)
        return -EINVAL;
    struct date_time dt;
    time_from_unix(unix_seconds, &dt);
    if (dt.year < 2000 || dt.year > 2099)
        return -EINVAL;
    /* No resync may read the chip half-written. */
    spin_lock(&resync_lock);
    uint8_t status_b = cmos_read(REG_STATUS_B);
    bool bcd = !(status_b & STATUS_B_BINARY), h24 = (status_b & STATUS_B_24_HOUR) != 0;
    uint8_t hour = dt.hour, pm = 0;
    if (!h24) {
        pm = hour >= 12 ? HOUR_PM : 0;
        hour = hour % 12;
        if (hour == 0)
            hour = 12;
    }
    uint8_t year = (uint8_t)(dt.year % 100);
    cmos_write(REG_STATUS_B, status_b | STATUS_B_SET);
    cmos_write(REG_SECONDS, bcd ? binary_to_bcd(dt.second) : dt.second);
    cmos_write(REG_MINUTES, bcd ? binary_to_bcd(dt.minute) : dt.minute);
    cmos_write(REG_HOURS, (uint8_t)((bcd ? binary_to_bcd(hour) : hour) | pm));
    cmos_write(REG_DAY, bcd ? binary_to_bcd(dt.day) : dt.day);
    cmos_write(REG_MONTH, bcd ? binary_to_bcd(dt.month) : dt.month);
    cmos_write(REG_YEAR, bcd ? binary_to_bcd(year) : year);
    cmos_write(REG_STATUS_B, status_b & (uint8_t)~STATUS_B_SET);
    uint64_t ticks = timer_ticks();
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    clock_unix_at_read = unix_seconds;
    clock_ticks_at_read = ticks;
    clock_last_returned = unix_seconds;     /* an explicit set may go back */
    /* clock_aligned stays: the chip starts its new second when SET is
     * cleared, which is the moment anchored here. */
    spin_unlock_irqrestore(&clock_lock, flags);
    __atomic_store_n(&clock_known, true, __ATOMIC_RELEASE);
    spin_unlock(&resync_lock);
    /* Read back: a chip that ignored us must not go unnoticed. */
    struct date_time back;
    if (rtc_read(&back) != 0)
        return -EIO;
    int64_t diff = time_to_unix(&back) - unix_seconds;
    return diff >= -2 && diff <= 2 ? 0 : -EIO;
}

void rtc_test_stuck(bool stuck)
{
    __atomic_store_n(&stuck_for_test, stuck, __ATOMIC_RELAXED);
}

bool rtc_test_align_once(uint64_t *polls)
{
    bool ok = align_once();
    *polls = align_polls_last;
    return ok;
}

void rtc_align_report(struct rtc_align_report *out)
{
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    out->aligned = clock_aligned;
    out->last_move_ms = align_last_move_ms;
    spin_unlock_irqrestore(&clock_lock, flags);
    out->late_looks = __atomic_load_n(&align_late_looks, __ATOMIC_RELAXED);
}

void rtc_test_delay_next_look(uint64_t ms)
{
    __atomic_store_n(&align_test_delay_ms, ms, __ATOMIC_RELAXED);
}

bool rtc_aligned(void)
{
    uint64_t flags = spin_lock_irqsave(&clock_lock);
    bool aligned = clock_aligned;
    spin_unlock_irqrestore(&clock_lock, flags);
    return aligned;
}
