/*
 * time_cmds_test.c - the shell's date, timezone and lock (time_cmds.h):
 * what they accept, and that only root sets the clock and only the
 * person logged in (or root) locks their session.
 */
#include "test/ktest.h"
#include "lib/panic.h"
#include "shell/time_cmds.h"
#include "session/session.h"
#include "session/secure.h"
#include "sched/clock.h"
#include "abi/clock.h"
#include "proc/cred.h"
#include "lib/time.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "security/security.h"
#include "mm/kheap.h"

KTEST(shell_date_set_reads_dates_and_times)
{
    int64_t t;
    KCHECK(shell_parse_date_time("2026-12-08 14:30", &t));
    struct date_time dt;
    time_from_unix(t, &dt);
    KCHECK(dt.year == 2026 && dt.month == 12 && dt.day == 8 && dt.hour == 14 &&
           dt.minute == 30 && dt.second == 0);
    KCHECK(shell_parse_date_time(" 2024-02-29 23:59:59 ", &t));
    time_from_unix(t, &dt);
    KCHECK(dt.month == 2 && dt.day == 29 && dt.second == 59);
    KCHECK(shell_parse_date_time("2026-1-5 7:05", &t));             /* short forms */
    KCHECK(!shell_parse_date_time("2025-02-29 10:00", &t));        /* not a leap year */
    KCHECK(!shell_parse_date_time("2026-13-01 10:00", &t));
    KCHECK(!shell_parse_date_time("2026-12-08 24:00", &t));
    KCHECK(!shell_parse_date_time("2026-12-08 10:60", &t));
    KCHECK(!shell_parse_date_time("1999-12-31 23:59", &t));        /* the chip: 2000-2099 */
    KCHECK(!shell_parse_date_time("2100-01-01 00:00", &t));
    KCHECK(!shell_parse_date_time("2026-12-08", &t));
    KCHECK(!shell_parse_date_time("2026-12-08 10:00 x", &t));
    KCHECK(!shell_parse_date_time("", &t));
}

KTEST(shell_timezone_reads_offsets)
{
    int32_t m;
    const char *rest;
    KCHECK(shell_parse_zone("+01:00 Berlin", &m, &rest) && m == 60);
    KCHECK_STR_EQ(rest, "Berlin");
    KCHECK(shell_parse_zone("-05:30", &m, &rest) && m == -330 && *rest == '\0');
    KCHECK(shell_parse_zone("UTC+2", &m, &rest) && m == 120);
    KCHECK(shell_parse_zone("utc-3:45 Somewhere", &m, &rest) && m == -225);
    KCHECK(shell_parse_zone("UTC", &m, &rest) && m == 0);
    KCHECK(shell_parse_zone("+14", &m, &rest) && m == 14 * 60);
    KCHECK(!shell_parse_zone("+14:15", &m, &rest));                 /* past +14:00 */
    KCHECK(!shell_parse_zone("-13", &m, &rest));
    KCHECK(!shell_parse_zone("+01:10", &m, &rest));                 /* not a quarter */
    KCHECK(!shell_parse_zone("Berlin", &m, &rest));
    KCHECK(!shell_parse_zone("+1x", &m, &rest));
    KCHECK(!shell_parse_zone("", &m, &rest));
}

KTEST(shell_date_and_timezone_set_are_roots)
{
    struct clock_zone before_zone;
    clock_get_zone(&before_zone);
    int64_t before_time = 0;
    bool known = time_now(&before_time);
    struct cred before = cred_set_current(CRED_USER);
    cmd_date("set 2031-01-01 00:00");
    cmd_timezone("set +09:00 Tokyo");
    cred_set_current(before);
    struct clock_zone after_zone;
    clock_get_zone(&after_zone);
    KCHECK_EQ(after_zone.offset_minutes, before_zone.offset_minutes);
    KCHECK_STR_EQ(after_zone.name, before_zone.name);
    int64_t after_time;
    if (known && time_now(&after_time))
        KCHECK(after_time - before_time < 60);                    /* not 2031 */
}

KTEST(shell_lock_is_for_the_person_logged_in)
{
    session_test_forget();
    struct cred user = CRED_USER, other = { 1001, 1001, 0 };
    KCHECK_EQ(session_lock_for(&user), -ENOENT);                  /* nobody */
    session_test_login("ktuser", user);
    KCHECK_EQ(session_lock_for(&other), -EPERM);                  /* not theirs */
    KCHECK(!session_locked());
    session_test_forget();
}

/* Audit 13: setting the clock or the zone is in the security log (it was
 * only in the kernel log): who, and what it was set to. Set here to what
 * it already is, so nothing else in the run moves. */
KTEST(shell_date_and_timezone_set_are_in_the_security_log)
{
    struct cred saved = cred_set_current(CRED_ROOT);
    struct clock_zone before;
    clock_get_zone(&before);
    uint64_t last = security_events_last();

    int64_t now = 0;
    bool known = time_now(&now);
    if (known) {
        struct date_time dt;
        time_from_unix(now, &dt);
        char line[48];
        ksnprintf(line, sizeof line, "set %04d-%02u-%02u %02u:%02u:%02u", (int)dt.year, dt.month,
                  dt.day, dt.hour, dt.minute, dt.second);
        cmd_date(line);
    }
    char zone[48];
    int32_t m = before.offset_minutes < 0 ? -before.offset_minutes : before.offset_minutes;
    ksnprintf(zone, sizeof zone, "set %c%02d:%02d ktlogzone", before.offset_minutes < 0 ? '-' : '+',
              (int)(m / 60), (int)(m % 60));
    cmd_timezone(zone);

    struct security_event *e = kcalloc(64, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 64, last);
    bool clock = false, zone_set = false;
    for (size_t i = 0; i < n; i++) {
        if (e[i].kind != SECURITY_EVENT_ADMIN || e[i].uid != 0)
            continue;
        /* With the time it said before (review r3, finding 14). */
        clock |= strncmp(e[i].detail, "the clock set to ", 17) == 0 &&
                 strstr(e[i].detail, " (it said ") != NULL &&
                 strstr(e[i].detail, " (it said unknown)") == NULL &&
                 strcmp(e[i].subject, "console") == 0;
        zone_set |= strstr(e[i].detail, "the time zone set to UTC") != NULL &&
                    strstr(e[i].detail, "(ktlogzone)") != NULL;
    }
    kfree(e);
    KCHECK(clock || !known);
    KCHECK(zone_set);
    /* The zone back as it was. */
    if (before.flags & CLOCK_ZONE_CHOSEN)
        KCHECK_EQ(clock_set_zone(&before), 0);
    else
        clock_forget_zone();
    cred_set_current(saved);
}
