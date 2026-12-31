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
 *   [notifications] toast_seconds    4..30  how long a pop-up (an island,
 *                                           docs/NOTIFICATIONS.md) stays up
 *   [notifications] toast_until_closed bool  pop-ups stay until the person
 *                                           closes them (X); the seconds
 *                                           are kept for when it is off
 *   [notifications] popups           bool   pop-ups at all (default on);
 *                                           off = the bell's list only. The
 *                                           privacy island (microphone,
 *                                           camera) shows whatever this says
 *   [notifications] popup_position   string "taskbar" (default: follow the
 *                                           panel or taskbar), "top-center",
 *                                           "top-left", "top-right",
 *                                           "bottom-center", "bottom-left",
 *                                           "bottom-right"
 *   [notifications] popup_distance   0..48  px from the panel/taskbar (or
 *                                           the screen's edge) to the first
 *                                           island (default 10)
 *   [lock]          idle_minutes     0..120 lock the screen after this
 *                                           long without a key or a
 *                                           mouse movement; 0 = never
 *   [mouse]         speed            25..400 per cent (relative mice)
 *   [mouse]         left_handed      bool   swap the buttons
 *   [mouse]         natural_scroll   bool   the wheel the other way
 *   [keyboard]      layout           string "us", "de"... ("" = leave the
 *                                           one in use)
 *   [keyboard]      repeat_delay     250..1000 ms before a held key repeats
 *   [keyboard]      repeat_rate      2..30  repeats per second
 *   [clock]         format_24h       bool   14:05 (true) or 2:05 PM
 *   [clock]         show_seconds     bool   the panel's clock shows them
 *   [clock]         show_date        bool   the Pantheon panel shows the
 *                                           day and date before the time
 *   [launcher]      show_pinned      bool   the Applications launcher
 *                                           lists the pinned apps at its
 *                                           right (default on)
 *   [launcher]      view             "grid" (default) or "list": how
 *                                           the launcher shows the apps
 *                                           (the launcher's own toggle
 *                                           writes it)
 *
 * The [mouse] and [keyboard] keys are the kernel's input configuration
 * (abi/input.h, SYS_INPUT_CONFIG), which is not kept on any disk: the
 * desktop sets it from these keys when it starts (so each person gets
 * their own after logging in) and whenever they change.
 */
#ifndef KOVALEN_DESKTOP_PREFS_H
#define KOVALEN_DESKTOP_PREFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/input.h"

/* ------------------------------------------------------ notifications -- */

#define PREFS_TOAST_SECONDS_DEFAULT 6u
#define PREFS_TOAST_SECONDS_MIN     4u
#define PREFS_TOAST_SECONDS_MAX     30u

/* The choices Settings offers (any value in the range works); "Until I
 * close it" is the toast_until_closed switch beside them. */
static const uint32_t prefs_toast_choices[] = { 4, 6, 10, 30 };
#define PREFS_TOAST_CHOICE_COUNT 4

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

/*
 * K1310: notifications pop up as ISLANDS (desktop/notify.c). Does a new
 * one pop up? Only with pop-ups on and Do Not Disturb off; either way it
 * goes into the bell's list. (The privacy island is not a notification
 * and never asks this.)
 */
static inline bool prefs_popup_shown(bool popups, bool do_not_disturb)
{
    return popups && prefs_toast_shown(do_not_disturb);
}

/* Where the islands come from. FOLLOW: the panel's or the taskbar's edge
 * (top centre under a top panel, bottom centre above a bottom one or the
 * Classic taskbar, from the side of a left or right panel). */
enum prefs_popup_position {
    PREFS_POPUP_FOLLOW, PREFS_POPUP_TOP_CENTER, PREFS_POPUP_TOP_LEFT, PREFS_POPUP_TOP_RIGHT,
    PREFS_POPUP_BOTTOM_CENTER, PREFS_POPUP_BOTTOM_LEFT, PREFS_POPUP_BOTTOM_RIGHT,
    PREFS_POPUP_POSITIONS
};
static const char *const prefs_popup_position_names[PREFS_POPUP_POSITIONS] = {
    "taskbar", "top-center", "top-left", "top-right", "bottom-center", "bottom-left",
    "bottom-right",
};

/* A configured position, made valid: NULL or unknown -> FOLLOW. */
static inline enum prefs_popup_position prefs_popup_position(const char *configured)
{
    if (configured == NULL)
        return PREFS_POPUP_FOLLOW;
    for (int i = 0; i < PREFS_POPUP_POSITIONS; i++) {
        const char *a = prefs_popup_position_names[i], *b = configured;
        while (*a != '\0' && *a == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return (enum prefs_popup_position)i;
    }
    return PREFS_POPUP_FOLLOW;
}

#define PREFS_POPUP_DISTANCE_DEFAULT 10u
#define PREFS_POPUP_DISTANCE_MAX     48u

/* A configured distance in px, made valid: out of range -> the default
 * (never pulled to an edge: 49 is a typing slip, not "as far as can be"). */
static inline uint32_t prefs_popup_distance(int64_t configured)
{
    if (configured < 0 || configured > (int64_t)PREFS_POPUP_DISTANCE_MAX)
        return PREFS_POPUP_DISTANCE_DEFAULT;
    return (uint32_t)configured;
}

/* How long a new island stays, in ms; 0 = until the person closes it. */
static inline uint64_t prefs_popup_ms(int64_t toast_seconds, bool until_closed)
{
    return until_closed ? 0 : (uint64_t)prefs_toast_seconds(toast_seconds) * 1000u;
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

/* ------------------------------------------------------------- keyboard -- */

/* The choices Settings offers (any value in the ranges works). */
static const uint32_t prefs_repeat_delay_choices[] = { 250, 500, 750, 1000 };
#define PREFS_REPEAT_DELAY_CHOICE_COUNT 4
static const uint32_t prefs_repeat_rate_choices[] = { 10, 20, 30 };
#define PREFS_REPEAT_RATE_CHOICE_COUNT 3

/* A configured delay / rate, made valid: out of range -> the default. */
static inline uint32_t prefs_repeat_delay(int64_t configured)
{
    if (configured < (int64_t)INPUT_REPEAT_DELAY_MIN ||
        configured > (int64_t)INPUT_REPEAT_DELAY_MAX)
        return INPUT_REPEAT_DELAY_DEFAULT;
    return (uint32_t)configured;
}

static inline uint32_t prefs_repeat_rate(int64_t configured)
{
    if (configured < (int64_t)INPUT_REPEAT_RATE_MIN ||
        configured > (int64_t)INPUT_REPEAT_RATE_MAX)
        return INPUT_REPEAT_RATE_DEFAULT;
    return (uint32_t)configured;
}

/* Could `name` be a layout name to hand to the kernel? (a-z only, 1 to
 * INPUT_LAYOUT_NAME_MAX - 1 letters: the kernel decides if it knows it) */
static inline bool prefs_layout_name_ok(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++)
        if (name[n] < 'a' || name[n] > 'z' || n + 1 >= INPUT_LAYOUT_NAME_MAX)
            return false;
    return n > 0;
}

/* ---------------------------------------------------------------- clock -- */

/*
 * The time as the clocks show it: "14:05", "14:05:09", "2:05 PM",
 * "12:00 AM" (midnight), "12:30 PM" (half past noon).
 */
static inline void prefs_clock_text(char *out, size_t size, unsigned hour, unsigned minute,
                                    unsigned second, bool format_24h, bool seconds)
{
    if (size == 0)
        return;
    char text[16];
    size_t n = 0;
    unsigned h = format_24h ? hour : (hour % 12 == 0 ? 12 : hour % 12);
    if (format_24h || h >= 10)
        text[n++] = (char)('0' + h / 10);
    text[n++] = (char)('0' + h % 10);
    text[n++] = ':';
    text[n++] = (char)('0' + minute / 10 % 10);
    text[n++] = (char)('0' + minute % 10);
    if (seconds) {
        text[n++] = ':';
        text[n++] = (char)('0' + second / 10 % 10);
        text[n++] = (char)('0' + second % 10);
    }
    if (!format_24h) {
        text[n++] = ' ';
        text[n++] = hour < 12 ? 'A' : 'P';
        text[n++] = 'M';
    }
    text[n] = '\0';
    size_t i = 0;
    for (; i + 1 < size && text[i] != '\0'; i++)
        out[i] = text[i];
    out[i] = '\0';
}

#endif
