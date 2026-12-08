/*
 * shell/time_cmds.h - the shell's clock and lock commands:
 *
 *   date                         the date and time, and the time zone
 *   date set YYYY-MM-DD HH:MM[:SS]   set the clock (root)
 *   timezone                     the time zone the clock is in
 *   timezone set OFFSET [NAME]   choose one (root): '+01:00 Berlin', 'UTC-5'
 *   lock                         lock the screen (the person logged in)
 *
 * Root's commands call the kernel's clock directly; programs go through
 * SYS_CLOCK, which refuses others itself (sched/clock.c).
 */
#ifndef SHELL_TIME_CMDS_H
#define SHELL_TIME_CMDS_H

#include <stdbool.h>
#include <stdint.h>

void cmd_date(const char *args);
void cmd_timezone(const char *args);
void cmd_lock(const char *args);

/* "2026-12-08 14:30" or "2026-12-08 14:30:15" -> Unix seconds (in the
 * clock's own local time, as the clock chip keeps it). false: not a valid
 * date and time, or outside 2000-2099 (what the clock chip holds). */
bool shell_parse_date_time(const char *text, int64_t *out);

/* "+01:00", "-05:30", "+1", "UTC", "UTC+2", "utc-03:30" -> minutes east
 * of UTC. false: not an offset, not whole quarter hours, or outside
 * -12:00..+14:00. `*rest` points past it (to the optional name). */
bool shell_parse_zone(const char *text, int32_t *minutes, const char **rest);

#endif
