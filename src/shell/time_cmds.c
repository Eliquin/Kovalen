/*
 * time_cmds.c - see time_cmds.h.
 */
#include "shell/time_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "sched/clock.h"
#include "session/secure.h"
#include "drivers/rtc.h"
#include "proc/cred.h"
#include "abi/clock.h"
#include "lib/time.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"

/* ------------------------------------------------------------ parsing -- */

static const char *skip_spaces(const char *p)
{
    while (*p == ' ')
        p++;
    return p;
}

/* Exactly `digits` digits (or 1..digits with `loose`) into *out. */
static const char *number(const char *p, int digits, bool loose, int *out)
{
    int value = 0, n = 0;
    while (n < digits && *p >= '0' && *p <= '9') {
        value = value * 10 + (*p++ - '0');
        n++;
    }
    if (n == 0 || (!loose && n != digits))
        return NULL;
    *out = value;
    return p;
}

bool shell_parse_date_time(const char *text, int64_t *out)
{
    int year, month, day, hour, minute, second = 0;
    const char *p = skip_spaces(text);
    if ((p = number(p, 4, false, &year)) == NULL || *p++ != '-' ||
        (p = number(p, 2, true, &month)) == NULL || *p++ != '-' ||
        (p = number(p, 2, true, &day)) == NULL)
        return false;
    if (*p != ' ' && *p != 'T')
        return false;
    p = skip_spaces(p + 1);
    if ((p = number(p, 2, true, &hour)) == NULL || *p++ != ':' ||
        (p = number(p, 2, false, &minute)) == NULL)
        return false;
    if (*p == ':' && (p = number(p + 1, 2, false, &second)) == NULL)
        return false;
    if (*skip_spaces(p) != '\0')
        return false;
    if (year < 2000 || year > 2099)
        return false;
    struct date_time dt = { year, (uint8_t)month, (uint8_t)day, (uint8_t)hour,
                            (uint8_t)minute, (uint8_t)second, 0 };
    if (month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59 ||
        !time_is_valid(&dt))
        return false;
    *out = time_to_unix(&dt);
    return true;
}

bool shell_parse_zone(const char *text, int32_t *minutes, const char **rest)
{
    const char *p = skip_spaces(text);
    bool utc = (p[0] == 'U' || p[0] == 'u') && (p[1] == 'T' || p[1] == 't') &&
               (p[2] == 'C' || p[2] == 'c');
    if (utc)
        p += 3;
    int sign = 0;
    if (*p == '+')
        sign = 1;
    else if (*p == '-')
        sign = -1;
    if (sign == 0) {
        if (!utc || (*p != '\0' && *p != ' '))
            return false;
        *minutes = 0;                   /* "UTC" alone */
        *rest = skip_spaces(p);
        return true;
    }
    int hours, mins = 0;
    if ((p = number(p + 1, 2, true, &hours)) == NULL)
        return false;
    if (*p == ':' && (p = number(p + 1, 2, false, &mins)) == NULL)
        return false;
    if (*p != '\0' && *p != ' ')
        return false;
    int32_t total = sign * (hours * 60 + mins);
    if (mins > 59 || mins % 15 != 0 || total < CLOCK_ZONE_MIN_MINUTES ||
        total > CLOCK_ZONE_MAX_MINUTES)
        return false;
    *minutes = total;
    *rest = skip_spaces(p);
    return true;
}

static void format_offset(int32_t minutes, char *out, size_t size)
{
    int32_t a = minutes < 0 ? -minutes : minutes;
    ksnprintf(out, size, "UTC%c%02d:%02d", minutes < 0 ? '-' : '+', a / 60, a % 60);
}

/* --------------------------------------------------------------- date -- */

static void show_zone_line(void)
{
    struct clock_zone z;
    clock_get_zone(&z);
    char offset[16];
    format_offset(z.offset_minutes, offset, sizeof offset);
    if (z.flags & CLOCK_ZONE_CHOSEN)
        kprintf("Time zone: %s (%s)\n", offset, z.name);
    else
        kprintf("Time zone: not chosen - the clock shows what the clock chip says "
                "('timezone set' chooses one)\n");
}

void cmd_date(const char *args)
{
    args = skip_spaces(args);
    if (*args == '\0') {
        int64_t now;
        if (!time_now(&now)) {
            kprintf("The date is unknown (the real-time clock could not be read).\n");
            return;
        }
        struct date_time dt;
        time_from_unix(now, &dt);
        char text[TIME_STRING_SIZE];
        time_format(&dt, text);
        kprintf("%s\n", text);
        show_zone_line();
        return;
    }
    if (strncmp(args, "set", 3) != 0 || (args[3] != ' ' && args[3] != '\0')) {
        kprintf("Usage: date             the date and time\n"
                "       date set YYYY-MM-DD HH:MM[:SS]   set the clock (root)\n");
        return;
    }
    if (!shell_is_root()) {
        kprintf("date: only root may set the clock. Try 'sudo date set ...'.\n");
        return;
    }
    int64_t when;
    if (!shell_parse_date_time(args + 3, &when)) {
        kprintf("date: give the date and time as YYYY-MM-DD HH:MM or YYYY-MM-DD HH:MM:SS "
                "(2000-2099), e.g. 'date set 2026-12-08 14:30'\n");
        return;
    }
    int err = rtc_set(when);
    if (err < 0) {
        kprintf("date: the clock chip refused: %s\n", error_name(err));
        return;
    }
    klog_info("Clock: set by root at the console");
    struct date_time dt;
    time_from_unix(when, &dt);
    char text[TIME_STRING_SIZE];
    time_format(&dt, text);
    kprintf("The clock is set: %s\n", text);
}

/* ----------------------------------------------------------- timezone -- */

void cmd_timezone(const char *args)
{
    args = skip_spaces(args);
    if (*args == '\0') {
        show_zone_line();
        return;
    }
    if (strncmp(args, "set", 3) != 0 || (args[3] != ' ' && args[3] != '\0')) {
        kprintf("Usage: timezone                      the time zone the clock is in\n"
                "       timezone set OFFSET [NAME]    choose one (root): "
                "'timezone set +01:00 Berlin', 'timezone set UTC-5'\n");
        return;
    }
    if (!shell_is_root()) {
        kprintf("timezone: only root may choose the time zone. Try 'sudo timezone set ...'.\n");
        return;
    }
    struct clock_zone z;
    memset(&z, 0, sizeof z);
    const char *name;
    if (!shell_parse_zone(args + 3, &z.offset_minutes, &name)) {
        kprintf("timezone: give an offset from UTC in whole quarter hours, -12:00 to +14:00: "
                "'+01:00', '-05:30', 'UTC+2', 'UTC'\n");
        return;
    }
    if (*name != '\0')
        strlcpy(z.name, name, sizeof z.name);
    else
        format_offset(z.offset_minutes, z.name, sizeof z.name);
    int err = clock_set_zone(&z);
    if (err == -EINVAL) {
        kprintf("timezone: the name must be plain text (at most %d characters)\n",
                CLOCK_ZONE_NAME_MAX - 1);
        return;
    }
    if (err < 0) {
        kprintf("timezone: %s\n", error_name(err));
        return;
    }
    show_zone_line();
    kprintf("Summer time is not followed by itself: choose the zone again when it starts "
            "or ends.\n");
}

/* --------------------------------------------------------------- lock -- */

void cmd_lock(const char *args)
{
    (void)args;
    struct cred me = cred_current();
    int err = session_lock_for(&me);
    if (err == 0)
        kprintf("The screen is locked; your password unlocks it.\n");
    else if (err == -ENOENT)
        kprintf("lock: nobody is logged in\n");
    else if (err == -EPERM)
        kprintf("lock: only the person logged in (or root) may lock their session\n");
    else if (err == -ENODEV)
        kprintf("lock: there is no secure screen here (no graphical screen); 'logout' "
                "leaves the console safely\n");
    else if (err == -EBUSY)
        kprintf("lock: the rescue console has the screen\n");
    else
        kprintf("lock: %s\n", error_name(err));
}
