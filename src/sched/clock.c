/*
 * clock.c - SYS_CLOCK: clocks in nanoseconds, CPU-time clocks and precise
 * sleeps. abi/clock.h describes the operations as programs see them.
 *
 * WHERE EACH CLOCK COMES FROM
 *   MONOTONIC     timer_uptime_ns() (drivers/timer.c): a counter read in
 *                 nanoseconds, the same on every CPU, never backwards.
 *   THREAD_CPU    thread_cpu_time_ns() (sched.c, "CPU TIME"): charged
 *                 from the monotonic clock at every thread switch.
 *   PROCESS_CPU   process_cpu_time_ns() (proc/process.c): the threads'
 *                 sum, the ended ones included.
 *   REALTIME      the real-time clock chip knows whole seconds only
 *                 (time_now(), drivers/rtc.c, which also re-reads it every
 *                 10 s). We keep an OFFSET to the monotonic clock and
 *                 return monotonic + offset, but never outside the second
 *                 time_now() says it is: a reading below that second
 *                 raises the offset to its start, one above it lowers the
 *                 offset to its end. The first reading starts at the
 *                 beginning of its second; after the first change of
 *                 second the offset follows time_now()'s boundaries, so
 *                 REALTIME and SYS_TIME always agree on the second.
 *
 * SLEEPING
 * A sleep is a wait on no queue with a nanosecond deadline
 * (wait_queue_wait_interruptible_ns): the CPU's one-shot timer wakes the
 * thread at the deadline (drivers/timer.c, PRECISE EVENTS). An absolute
 * REALTIME moment is turned into a monotonic deadline once, at the start.
 */
#include <stdint.h>
#include <stdbool.h>
#include "sched/clock.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "abi/clock.h"
#include "lib/time.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "drivers/rtc.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "proc/cred.h"
#include "sync/mutex.h"
#include "security/security.h"

static struct spinlock realtime_lock = SPINLOCK_INIT("realtime");
static bool realtime_anchored;          /* under realtime_lock */
static int64_t realtime_offset_ns;      /* realtime = monotonic + offset */

int64_t clock_realtime_second_ns(int64_t seconds)
{
    /* Past CLOCK_REALTIME_MAX_SECONDS (2262) the nanoseconds of the
     * second's end would not fit: it stays there (K156). The chip can't
     * get there (rtc_set takes 2000-2099), but nothing here relies on it. */
    if (seconds > CLOCK_REALTIME_MAX_SECONDS)
        seconds = CLOCK_REALTIME_MAX_SECONDS;
    return seconds * (int64_t)CLOCK_NS_PER_SECOND;
}

/*
 * KEEPING CLOCK_REALTIME INSIDE THE SECOND THE CHIP SAYS (do not
 * "simplify" this; the outside review of G2 asked for it to be pinned
 * down): the wall clock is the monotonic clock plus an offset, so it is
 * smooth to the nanosecond; but the date chip (time_now) is the truth to
 * the second. If monotonic + offset has fallen behind the chip's second
 * (the clock ran slow, or the chip's second just began), the offset grows
 * so the time is that second's first nanosecond; if it has run past the
 * second (the clock runs fast), the offset shrinks so the time is that
 * second's last nanosecond - it then stands still there until the chip's
 * next second. Either way the wall clock never goes back (unless set),
 * never leaves the chip's second, and moves smoothly within it.
 * `low` is the chip second's first nanosecond; *offset is updated.
 * Pure: clock_realtime_ns uses it under realtime_lock, the tests with
 * made-up times (clock_realtime_clamp_for_tests).
 */
static int64_t realtime_clamp(int64_t monotonic, int64_t low, int64_t *offset)
{
    int64_t high = low + (int64_t)CLOCK_NS_PER_SECOND - 1;
    int64_t t = monotonic + *offset;
    if (t < low) {
        *offset += low - t;
        t = low;
    } else if (t > high) {
        *offset -= t - high;
        t = high;
    }
    return t;
}

int64_t clock_realtime_clamp_for_tests(int64_t monotonic, int64_t low, int64_t *offset)
{
    return realtime_clamp(monotonic, low, offset);
}

bool clock_realtime_ns(uint64_t *now)
{
    int64_t seconds;
    if (!time_now(&seconds) || seconds < 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&realtime_lock);
    int64_t monotonic = (int64_t)timer_uptime_ns();
    int64_t low = clock_realtime_second_ns(seconds);
    if (!realtime_anchored) {
        realtime_offset_ns = low - monotonic;
        realtime_anchored = true;
    }
    int64_t t = realtime_clamp(monotonic, low, &realtime_offset_ns);
    spin_unlock_irqrestore(&realtime_lock, flags);
    *now = (uint64_t)t;
    return true;
}

int clock_read(uint64_t id, uint64_t *now)
{
    switch (id) {
    case CLOCK_ID_REALTIME:
        return clock_realtime_ns(now) ? 0 : -EIO;
    case CLOCK_ID_MONOTONIC:
        *now = timer_uptime_ns();
        return 0;
    case CLOCK_ID_PROCESS_CPU: {
        struct process *p = process_current();
        if (p == NULL)
            return -EINVAL;
        *now = process_cpu_time_ns(p);
        return 0;
    }
    case CLOCK_ID_THREAD_CPU:
        *now = thread_cpu_time_ns(thread_current());
        return 0;
    default:
        return -EINVAL;
    }
}

int clock_sleep(uint64_t id, uint64_t flags, uint64_t ns, uint64_t *remaining)
{
    if (id != CLOCK_ID_REALTIME && id != CLOCK_ID_MONOTONIC)
        return -EINVAL;
    if (flags & ~(uint64_t)CLOCK_SLEEP_ABSOLUTE)
        return -EINVAL;
    sched_assert_may_block();

    bool absolute = (flags & CLOCK_SLEEP_ABSOLUTE) != 0;
    uint64_t deadline;
    if (!absolute) {
        deadline = timer_deadline_ns(ns);
    } else if (id == CLOCK_ID_MONOTONIC) {
        deadline = ns >= UINT64_MAX - 1 ? UINT64_MAX - 1 : ns;
    } else {
        uint64_t real_now;
        if (!clock_realtime_ns(&real_now))
            return -EIO;
        deadline = ns <= real_now ? timer_uptime_ns() : timer_deadline_ns(ns - real_now);
    }

    uint64_t irq_flags = irq_save();
    int result;
    do {
        result = wait_queue_wait_interruptible_ns(NULL, NULL, deadline);
    } while (result == 0);          /* nobody wakes it early: a safety net */
    irq_restore(irq_flags);
    if (result != -EINTR)
        return 0;
    if (!absolute && remaining != NULL) {
        uint64_t now = timer_uptime_ns();
        *remaining = deadline > now ? deadline - now : 0;
    }
    return -EINTR;
}

/* Is the program's 8-byte word at `address` writable? Checked before a
 * sleep, so a bad `remaining` is refused at once rather than after it.
 * Reads the word and writes the same value back. */
static int check_writable_u64(uint64_t address)
{
    uint64_t value;
    if (!user_range_ok(address, sizeof value))
        return -EFAULT;
    if (copy_from_user(&value, (const void *)address, sizeof value) < 0)
        return -EFAULT;
    return copy_to_user((void *)address, &value, sizeof value);
}

/* ------------------------------------------------------ the time zone -- */

/*
 * The zone is kept here and in root's clock.conf (two lines the kernel
 * writes and reads itself):
 *     offset_minutes = 60
 *     name = Berlin, Paris, Rome
 * Read the first time someone asks once /home/root is there; written
 * (clock.conf.new, synced, then put in its place in one step:
 * vfs_save_atomic) when root chooses a zone.
 */
#define ZONE_FOLDER "/home/root/Settings"
#define ZONE_PATH   ZONE_FOLDER "/clock.conf"

static struct mutex zone_lock = MUTEX_INIT(zone_lock, "clock-zone");
static struct clock_zone zone;          /* under zone_lock */
static bool zone_loaded;

static bool zone_valid(const struct clock_zone *z)
{
    if (z->offset_minutes < CLOCK_ZONE_MIN_MINUTES || z->offset_minutes > CLOCK_ZONE_MAX_MINUTES ||
        z->offset_minutes % 15 != 0 || (z->flags & ~CLOCK_ZONE_CHOSEN) || z->reserved != 0)
        return false;
    size_t n = strnlen(z->name, sizeof z->name);
    if (n == sizeof z->name)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)z->name[i] < 0x20 || z->name[i] == 0x7F)
            return false;
    return true;
}

/* Under zone_lock. */
static void zone_load(void)
{
    if (zone_loaded)
        return;
    struct cred saved = cred_begin_system_work();
    struct file_info info;
    bool folder = vfs_stat(ZONE_FOLDER, &info) == 0;
    void *data = NULL;
    size_t size = 0;
    int err = folder ? vfs_read_whole(ZONE_PATH, 512, &data, &size) : -ENOENT;
    cred_end_system_work(saved);
    if (!folder)
        return;                         /* /home not there yet: ask again later */
    zone_loaded = true;
    if (err < 0)
        return;                         /* never chosen */
    struct clock_zone z = { 0 };
    bool have_offset = false;
    char *text = data;
    size_t at = 0;
    while (at < size) {
        size_t end = at;
        while (end < size && text[end] != '\n')
            end++;
        char line[96];
        size_t n = end - at < sizeof line - 1 ? end - at : sizeof line - 1;
        memcpy(line, text + at, n);
        line[n] = '\0';
        at = end + 1;
        if (strncmp(line, "offset_minutes = ", 17) == 0) {
            const char *p = line + 17;
            bool minus = *p == '-';
            if (minus)
                p++;
            int32_t v = 0;
            int digits = 0;
            while (*p >= '0' && *p <= '9' && digits < 4) {
                v = v * 10 + (*p++ - '0');
                digits++;
            }
            if (digits > 0 && *p == '\0') {
                z.offset_minutes = minus ? -v : v;
                have_offset = true;
            }
        } else if (strncmp(line, "name = ", 7) == 0) {
            strlcpy(z.name, line + 7, sizeof z.name);
        }
    }
    kfree(data);
    z.flags = CLOCK_ZONE_CHOSEN;
    if (have_offset && zone_valid(&z))
        zone = z;
    else
        klog_warn("Clock: %s could not be understood; no time zone", ZONE_PATH);
}

int clock_zone_write(const char *path, const struct clock_zone *z)
{
    char text[128];
    size_t n = ksnprintf(text, sizeof text, "# The time zone (Settings, Date & Time)\n"
                         "offset_minutes = %d\nname = %s\n", z->offset_minutes, z->name);
    if (n >= sizeof text)
        return -EINVAL;
    /* path.new, synced, then put in the old file's place in one step:
     * a power cut leaves the old zone or the new one, never none. */
    return vfs_save_atomic(path, text, n, 0);
}

/* Under zone_lock. */
static bool zone_save_fails;            /* tests only (K860) */

void clock_zone_save_fails_for_tests(bool fail)
{
    __atomic_store_n(&zone_save_fails, fail, __ATOMIC_RELAXED);
}

static int zone_save(const struct clock_zone *z)
{
    if (__atomic_load_n(&zone_save_fails, __ATOMIC_RELAXED))
        return -EIO;
    struct cred saved = cred_begin_system_work();
    struct file_info info;
    int err = 0;
    if (vfs_stat(ZONE_FOLDER, &info) != 0)
        err = vfs_stat("/home/root", &info) == 0 ? vfs_mkdir(ZONE_FOLDER) : -ENOENT;
    if (err == 0)
        err = clock_zone_write(ZONE_PATH, z);
    cred_end_system_work(saved);
    return err;
}

void clock_get_zone(struct clock_zone *out)
{
    mutex_lock(&zone_lock);
    zone_load();
    *out = zone;
    mutex_unlock(&zone_lock);
}

/*
 * A change of the clock or the zone in the security log (audit 13: it was
 * only in the kernel log, which rotates and isn't what Settings > Security
 * shows). Who: the calling thread's account, and its program (none for
 * the console, a kernel thread: pid 0, subject "console").
 */
static void log_clock_change(const char *what)
{
    struct cred me = cred_current();
    struct process *p = process_current();
    security_event(SECURITY_EVENT_ADMIN, me.uid, p != NULL ? process_pid(p) : 0,
                   p != NULL ? p->name : "console", "%s", what);
}

int clock_set_time(int64_t when)
{
    /* The time it said before (review r3, finding 14): the event is
     * stamped with the NEW clock, like every later one, so a clock set
     * back makes the record look older; the old time in its words keeps
     * both ends of the jump. */
    int64_t before = 0;
    bool known = time_now(&before);
    int err = rtc_set(when);
    struct process *p = process_current();
    if (err == 0) {
        klog_info("Clock: set by root (%s %ld)", p != NULL ? "process" : "the console",
                  p != NULL ? (long)process_pid(p) : 0L);
        struct date_time dt;
        time_from_unix(when, &dt);
        char text[TIME_STRING_SIZE], was[TIME_STRING_SIZE] = "unknown";
        char detail[2 * TIME_STRING_SIZE + 40];
        time_format(&dt, text);
        if (known) {
            time_from_unix(before, &dt);
            time_format(&dt, was);
        }
        ksnprintf(detail, sizeof detail, "the clock set to %s (it said %s)", text, was);
        log_clock_change(detail);
    }
    return err;
}

int clock_set_zone(const struct clock_zone *in)
{
    struct clock_zone z = *in;
    /* Unknown flag bits are refused (abi/clock.h), checked before CHOSEN
     * is set below - which once hid them from zone_valid (audit 6). */
    if (z.flags & ~CLOCK_ZONE_CHOSEN)
        return -EINVAL;
    z.flags = CLOCK_ZONE_CHOSEN;
    if (!zone_valid(&z))
        return -EINVAL;
    /* Nothing after the name's '\0' is kept (K889): whatever the caller
     * left there would go on to every program that reads the zone. */
    size_t name_length = strnlen(z.name, sizeof z.name);
    memset(z.name + name_length, 0, sizeof z.name - name_length);
    mutex_lock(&zone_lock);
    zone_load();
    int32_t delta_minutes = z.offset_minutes - zone.offset_minutes;
    /* The zone file first, then the RTC (K860): the RTC keeps local time,
     * so a zone moved on the RTC but not saved left the clock off by the
     * change after a restart - and the error was not reported. A failed
     * save now changes nothing; a failed RTC write puts the old zone back
     * in the file. (A power cut between the two still leaves the clock
     * off by the change: noted in K860.) */
    struct clock_zone old = zone;
    int64_t now = 0;
    /* Without the time the RTC can't be moved: refuse before anything is
     * saved (the review of K860: it once saved the zone and left the RTC). */
    int err = delta_minutes != 0 && !time_now(&now) ? -EIO : zone_save(&z);
    if (err == 0 && delta_minutes != 0) {
        err = rtc_set(now + (int64_t)delta_minutes * 60);
        if (err != 0 && zone_save(&old) != 0)
            klog_warn("Clock: the RTC refused the new zone and the old one could not be "
                      "saved back; the zone file and the clock disagree");
    }
    if (err == 0) {
        zone = z;
        zone_loaded = true;
        int32_t m = z.offset_minutes < 0 ? -z.offset_minutes : z.offset_minutes;
        char detail[CLOCK_ZONE_NAME_MAX + 48];
        ksnprintf(detail, sizeof detail, "the time zone set to UTC%c%02d:%02d (%s)",
                  z.offset_minutes < 0 ? '-' : '+', (int)(m / 60), (int)(m % 60), z.name);
        klog_info("Clock: %s", detail);
        log_clock_change(detail);
    } else {
        klog_warn("Clock: time zone not changed (error %d)", err);
    }
    mutex_unlock(&zone_lock);
    return err;
}

void clock_forget_zone(void)
{
    mutex_lock(&zone_lock);
    memset(&zone, 0, sizeof zone);
    zone_loaded = false;
    struct cred saved = cred_begin_system_work();
    vfs_unlink(ZONE_PATH);
    cred_end_system_work(saved);
    mutex_unlock(&zone_lock);
}

int64_t sys_clock(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    switch (op) {
    case CLOCK_OP_GET:
    case CLOCK_OP_RESOLUTION: {
        if (a >= CLOCK_ID_COUNT)
            return -EINVAL;
        if (!user_range_ok(b, sizeof(uint64_t)))
            return -EFAULT;
        uint64_t value;
        if (op == CLOCK_OP_RESOLUTION) {
            value = timer_resolution_ns();
        } else {
            int err = clock_read(a, &value);
            if (err < 0)
                return err;
        }
        return copy_to_user((void *)b, &value, sizeof value);
    }
    case CLOCK_OP_SLEEP: {
        if (a != CLOCK_ID_REALTIME && a != CLOCK_ID_MONOTONIC)
            return -EINVAL;
        if (b & ~(uint64_t)CLOCK_SLEEP_ABSOLUTE)
            return -EINVAL;
        if (d != 0) {
            int err = check_writable_u64(d);
            if (err < 0)
                return err;
        }
        uint64_t left = 0;
        int result = clock_sleep(a, b, c, &left);
        if (result == -EINTR && d != 0 && !(b & CLOCK_SLEEP_ABSOLUTE) &&
            copy_to_user((void *)d, &left, sizeof left) < 0)
            return -EFAULT;
        return result;
    }
    case CLOCK_OP_SET: {
        if (a != CLOCK_ID_REALTIME || c != 0 || d != 0 ||
            b < (uint64_t)CLOCK_SET_MIN_SECONDS || b > (uint64_t)CLOCK_SET_MAX_SECONDS)
            return -EINVAL;
        struct cred me = process_cred(process_current());
        if (!cred_is_root(&me))
            return -EPERM;
        if (me.agent != 0)
            return -EACCES;             /* K860: the clock is the person's (as the diagnostics) */
        return clock_set_time((int64_t)b);
    }
    case CLOCK_OP_ZONE: {
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        struct clock_zone z;
        clock_get_zone(&z);
        if (rtc_aligned())
            z.flags |= CLOCK_ZONE_ALIGNED;
        return copy_to_user((void *)a, &z, sizeof z) < 0 ? -EFAULT : 0;
    }
    case CLOCK_OP_SET_ZONE: {
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        struct clock_zone z;
        if (copy_from_user(&z, (const void *)a, sizeof z) < 0)
            return -EFAULT;
        struct cred me = process_cred(process_current());
        if (!cred_is_root(&me))
            return -EPERM;
        if (me.agent != 0)
            return -EACCES;             /* K860: the clock is the person's (as the diagnostics) */
        return clock_set_zone(&z);
    }
    default:
        return -EINVAL;
    }
}
