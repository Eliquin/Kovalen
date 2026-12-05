/*
 * desktop_prefs.h - the desktop's settings that the Settings app changes:
 * their names, the values they may have, and the little sums they need.
 *
 * The desktop keeps its settings in the "desktop" domain (settings.h,
 * res/defaults/desktop.conf) and reads them again every two seconds.
 * Settings writes them. Both programs must agree EXACTLY on what a key
 * means - which values are allowed, what an out-of-range value turns
 * into, when a screen locks - so that agreement lives here, in one
 * place, as small inline functions: the desktop calls them to act, the
 * Settings app to show the choices, and `settings --selftest` checks
 * them (user/programs/settings/selftest.c).
 *
 * THE KEYS (all optional: a missing or invalid value means the default)
 *
 *   [notifications] do_not_disturb   bool   toasts are not shown; each
 *                                           notification still goes into
 *                                           the bell's list (and its dot)
 *   [notifications] toast_seconds    4..30  how long a toast stays up
 *   [lock]          idle_minutes     0..120 lock the screen after this
 *                                           long without a key or a
 *                                           mouse movement; 0 = never
 *   [mouse]         speed            25..400 per cent (relative mice)
 *   [mouse]         left_handed      bool   swap the buttons
 *   [mouse]         natural_scroll   bool   the wheel the other way
 *
 * The [mouse] keys are the kernel's pointer configuration (abi/input.h,
 * SYS_INPUT_CONFIG), which is not kept on any disk: the desktop sets it
 * from these keys when it starts (so each person gets their own after
 * logging in) and whenever they change.
 */
#ifndef KOVALEN_DESKTOP_PREFS_H
#define KOVALEN_DESKTOP_PREFS_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/input.h"

/* ------------------------------------------------------ notifications -- */

#define PREFS_TOAST_SECONDS_DEFAULT 6u
#define PREFS_TOAST_SECONDS_MIN     4u
#define PREFS_TOAST_SECONDS_MAX     30u

/* The choices Settings offers (any value in the range works). */
static const uint32_t prefs_toast_choices[] = { 4, 6, 10 };
#define PREFS_TOAST_CHOICE_COUNT 3

/* A configured number of seconds, made valid: out of range -> default. */
static inline uint32_t prefs_toast_seconds(int64_t configured)
{
    if (configured < (int64_t)PREFS_TOAST_SECONDS_MIN ||
        configured > (int64_t)PREFS_TOAST_SECONDS_MAX)
        return PREFS_TOAST_SECONDS_DEFAULT;
    return (uint32_t)configured;
}

/*
 * Should a new notification pop up as a toast? Not while Do Not Disturb
 * is on - but it is still added to the bell's list either way, and
 * counted as unseen, so nothing is lost: you look when you want to.
 */
static inline bool prefs_toast_shown(bool do_not_disturb)
{
    return !do_not_disturb;
}

/* ---------------------------------------------------------------- lock -- */

#define PREFS_IDLE_MINUTES_MAX 120u

static const uint32_t prefs_idle_choices[] = { 0, 1, 5, 10, 15, 30 };
#define PREFS_IDLE_CHOICE_COUNT 6

/* A configured number of minutes, made valid: negative or too big -> 0
 * (never: a nonsense value must not lock you out every few seconds). */
static inline uint32_t prefs_idle_minutes(int64_t configured)
{
    if (configured < 0 || configured > (int64_t)PREFS_IDLE_MINUTES_MAX)
        return 0;
    return (uint32_t)configured;
}

/*
 * How many milliseconds from `now` until the screen should lock, if the
 * last key or mouse movement was at `last_input` (both uptime in ms):
 * 0 = now (or overdue), UINT64_MAX = never (minutes 0). A last_input in
 * the "future" (it is read a moment before now is) counts as now.
 */
static inline uint64_t prefs_idle_lock_in(uint64_t now, uint64_t last_input, uint32_t minutes)
{
    if (minutes == 0)
        return UINT64_MAX;
    uint64_t limit = (uint64_t)minutes * 60000u;
    uint64_t idle = now > last_input ? now - last_input : 0;
    return idle >= limit ? 0 : limit - idle;
}

/* ---------------------------------------------------------------- mouse -- */

/* A configured pointer speed, made valid: out of range -> 100 %. */
static inline uint32_t prefs_mouse_speed(int64_t configured)
{
    if (configured < (int64_t)INPUT_SPEED_MIN || configured > (int64_t)INPUT_SPEED_MAX)
        return INPUT_SPEED_DEFAULT;
    return (uint32_t)configured;
}

/* The kernel's configuration for these settings. */
static inline struct input_config prefs_input_config(uint32_t speed, bool left_handed,
                                                     bool natural_scroll)
{
    struct input_config c = { .pointer_speed = speed, .flags = 0 };
    if (left_handed)
        c.flags |= INPUT_CONFIG_LEFT_HANDED;
    if (natural_scroll)
        c.flags |= INPUT_CONFIG_NATURAL_SCROLL;
    return c;
}

#endif
