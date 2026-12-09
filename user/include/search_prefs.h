/*
 * search_prefs.h - the Search app's settings that another program reads
 * too, and the little rules both must agree on.
 *
 * Search keeps its settings in the "search" domain (settings.h,
 * res/defaults/search.conf): /config/search.conf, which is the person's
 * own /home/NAME/Settings/search.conf. The DESKTOP reads one of them -
 * whether Ctrl+Space opens Search - and decides what the shortcut does
 * by the rules below; Search writes it (its Settings window) and checks
 * the rules in `search --selftest`. As desktop_prefs.h does for the
 * desktop's own settings, the agreement lives here, as small inline
 * functions, so the two can never drift apart.
 *
 * THE KEYS (all optional: a missing or invalid value means the default)
 *
 *   [index]   refresh_hours  0, 1, 6, 12, 24   index again in the
 *                                              background this often;
 *                                              0 = never (default 6)
 *   [index]   folders        list of paths     where to look ("/")
 *   [index]   skip           list of paths     left out (none)
 *   [index]   hidden         bool              hidden files and folders
 *                                              (".name", or marked hidden
 *                                              on a FAT disk) (false)
 *   [index]   removable      bool              USB drives (true)
 *   [window]  tray           bool              minimizing puts Search in
 *                                              the tray (true)
 *   [window]  width, height  int               the window's size
 *   [columns] name, path, size, date  int      the columns' widths
 *   [columns] sort           string            name, path, size or date
 *   [columns] descending     bool
 *   [shortcut] ctrl_space    bool              Ctrl+Space shows Search
 *                                              (true)
 *
 * Starting in the tray at login is not a key here: it is an entry of the
 * person's startup apps (startup.h, "search --tray"), so the Task
 * Manager's Startup page shows and changes the same thing.
 */
#ifndef KOVALEN_SEARCH_PREFS_H
#define KOVALEN_SEARCH_PREFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/input.h"

#define SEARCH_PREFS_DOMAIN        "search"

/* ------------------------------------------------- the refresh schedule -- */

#define SEARCH_REFRESH_DEFAULT_HOURS 6u
/* The choices the Settings window offers, in its order (0 = never). */
static const uint32_t search_refresh_choices[] = { 1, 6, 12, 24, 0 };
#define SEARCH_REFRESH_CHOICE_COUNT 5

/* A configured number of hours, made valid: anything but a choice is the
 * default. */
static inline uint32_t search_prefs_refresh_hours(int64_t configured)
{
    for (size_t i = 0; i < SEARCH_REFRESH_CHOICE_COUNT; i++)
        if (configured == (int64_t)search_refresh_choices[i])
            return search_refresh_choices[i];
    return SEARCH_REFRESH_DEFAULT_HOURS;
}

/*
 * When the index built at `built_at` (Unix seconds; 0 = there is none)
 * should be built again: a Unix time, or INT64_MAX for never (hours 0,
 * with an index). Without an index: now (0).
 */
static inline int64_t search_prefs_next_refresh(int64_t built_at, uint32_t hours)
{
    if (built_at <= 0)
        return 0;
    if (hours == 0)
        return INT64_MAX;
    return built_at + (int64_t)hours * 3600;
}

/*
 * Is a refresh due at `now`? Yes when the next refresh time has come -
 * and also when the index claims to be from more than a day in the
 * future: the clock was wrong when it was made (or is now), and waiting
 * for that moment could mean never.
 */
static inline bool search_prefs_refresh_due(int64_t built_at, int64_t now, uint32_t hours)
{
    if (built_at <= 0)
        return true;
    if (built_at > now + 86400)
        return true;
    return now >= search_prefs_next_refresh(built_at, hours);
}

/* ---------------------------------------------------------- Ctrl+Space -- */

/* Is this key event the shortcut? Ctrl (either) + Space going down, with
 * no Alt, Shift or Windows key (Ctrl+Shift+Space and AltGr+Space stay
 * the programs'); a held key's repeats don't count. */
static inline bool search_prefs_is_hotkey(uint16_t key, uint32_t modifiers, uint32_t action)
{
    return key == KEY_SPACE && action == KEY_ACTION_PRESS && (modifiers & MOD_CTRL) != 0 &&
           (modifiers & (MOD_ALT | MOD_SHIFT | MOD_SUPER)) == 0;
}

/* What the desktop does with the shortcut. */
enum search_summon {
    SEARCH_SUMMON_NOTHING,          /* off, locked, or already starting   */
    SEARCH_SUMMON_SHOW,             /* tell the running Search to show up */
    SEARCH_SUMMON_LAUNCH,           /* start it                           */
};
/* A Search started less than this ago and not connected yet is let be:
 * pressing twice must not start two. */
#define SEARCH_SUMMON_STARTING_MS 4000u

/*
 *   enabled           [shortcut] ctrl_space
 *   locked            the screen is locked (the desktop gets no keys
 *                     then anyway - the secure screen has them - but
 *                     while the lock is being asked for it might)
 *   running           a Search of this person is connected to the
 *                     desktop (with a window, or only its tray icon)
 *   since_launch_ms   since the desktop last started one for the
 *                     shortcut (UINT64_MAX: never)
 */
static inline enum search_summon search_prefs_summon(bool enabled, bool locked, bool running,
                                                     uint64_t since_launch_ms)
{
    if (!enabled || locked)
        return SEARCH_SUMMON_NOTHING;
    if (running)
        return SEARCH_SUMMON_SHOW;
    if (since_launch_ms < SEARCH_SUMMON_STARTING_MS)
        return SEARCH_SUMMON_NOTHING;
    return SEARCH_SUMMON_LAUNCH;
}

#endif
