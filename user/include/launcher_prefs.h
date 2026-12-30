/*
 * launcher_prefs.h - the Applications launcher's settings and its size
 * (K1030-K1033, the owner's request of 30 December 2026: "set what icons
 * I like to be shown in the top right of the start menu on or off ...
 * adjust the icon spacing ... the start menu window should adjust
 * automatically if the icons will occupy less space .. it should be snug
 * to them").
 *
 * The launcher is the Pantheon panel's Applications drop-down
 * (desktop/launcher.c). The person sets it in Settings > Personalisation
 * > Panel, section "Applications launcher" (settings/page_panel.c). Both
 * programs read the keys through these functions, so they can't disagree
 * on a name, a limit or what a broken value means; the size is worked
 * out here too, as plain arithmetic, so the host test checks it for any
 * screen and any number of apps.
 *
 * THE KEYS ([launcher] in the "desktop" settings domain, desktop.conf)
 *
 *   hidden_shortcuts = ""     the toolbar's buttons not shown, by name:
 *                             home, search, settings, lock, power
 *   columns          = 5      the most columns of app icons (1-12)
 *   column_spacing   = 110    px from one icon to the next across (80-200)
 *   row_spacing      = 104    px from one row of icons to the next (92-200)
 *   margin           = 25     px beside the grid, left and right (0-60)
 *   max_height       = 0      (K1043) the most px the launcher may be
 *                             tall; 0 = no limit (fit to the icons, up to
 *                             the screen). Else 260-4000, and never less
 *                             than one row in a stack (its title, the
 *                             row spacing): the icons scroll inside.
 *   (show_pinned and view stay where they were: Appearance and the
 *   launcher's own toggle.)
 *
 * The defaults are the launcher's look before these settings: 5 columns
 * 110 px apart with 25 px either side make its old 600-pixel apps side,
 * and every button shown, no height limit. Nothing changes for a person
 * who touches nothing.
 *
 * READING IS FORGIVING, never failing: the file may be edited by hand.
 * An unknown name is skipped (a newer Kovalen's buttons still load), a
 * number out of range is pulled to the nearest limit.
 *
 * THE SAFE MINIMUM (the Power decision, K1031): Power and Lock can be
 * hidden only while the panel shows its own power menu (which has Lock,
 * Log off, Restart and Shut down). With the panel's power menu hidden
 * the launcher keeps both whatever the setting says, so a mouse always
 * has a way to lock and to shut down - in whichever order the two
 * settings were changed. Super+L locks in any case.
 */
#ifndef KOVALEN_LAUNCHER_PREFS_H
#define KOVALEN_LAUNCHER_PREFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum launcher_tool {
    LAUNCHER_TOOL_HOME, LAUNCHER_TOOL_SEARCH, LAUNCHER_TOOL_SETTINGS, LAUNCHER_TOOL_LOCK,
    LAUNCHER_TOOL_POWER,
    LAUNCHER_TOOL_COUNT                 /* add new buttons just before this */
};

struct launcher_tool_info {
    const char *name;                   /* in the file: "home"                */
    const char *title;                  /* for people: "Home folder"          */
    const char *about;                  /* one line: what it does             */
    bool        safe;                   /* kept while the panel's power menu
                                           is hidden (Lock, Power)           */
};

#define LAUNCHER_COLUMNS_MIN        1
#define LAUNCHER_COLUMNS_MAX        12
#define LAUNCHER_COLUMNS_DEFAULT    5
#define LAUNCHER_COLUMN_MIN         80  /* room for a 48-px icon and a name  */
#define LAUNCHER_COLUMN_MAX         200
#define LAUNCHER_COLUMN_DEFAULT     110
#define LAUNCHER_ROW_MIN            92  /* the icon, its name, 4 px below    */
#define LAUNCHER_ROW_MAX            200
#define LAUNCHER_ROW_DEFAULT        104
#define LAUNCHER_MARGIN_MIN         0
#define LAUNCHER_MARGIN_MAX         60
#define LAUNCHER_MARGIN_DEFAULT     25
/* (K1043) the toolbar, the search row, a stack's title, the smallest
 * row spacing and the space under it: one whole row in any view */
#define LAUNCHER_MAX_HEIGHT_MIN     260
#define LAUNCHER_MAX_HEIGHT_MAX     4000
#define LAUNCHER_MAX_HEIGHT_START   480 /* what "Limit the height" starts at */

/* The launcher's fixed parts (launcher.c draws them at these sizes). */
#define LAUNCHER_HEADER_H     64        /* the toolbar                       */
#define LAUNCHER_SEARCH_ROW   62        /* 14 above the search box, 32 of it,
                                           16 below                          */
#define LAUNCHER_TITLE_H      34        /* "<  Stack name" in an open stack  */
#define LAUNCHER_BOTTOM       8         /* under the last row                */
#define LAUNCHER_PINNED_W     232       /* the Pinned column                 */
#define LAUNCHER_EDGE         18        /* the toolbar's and search's margin */
#define LAUNCHER_TOOL_W       36        /* a toolbar button                  */
#define LAUNCHER_TOOL_STEP    40        /* from one button to the next       */
#define LAUNCHER_TOOL_RIGHT   14        /* right of the last button          */
#define LAUNCHER_NAME_MIN     64        /* the person's name, at least       */
#define LAUNCHER_SEARCH_MIN   140       /* the search box, at least          */

struct launcher_prefs {
    bool    hidden[LAUNCHER_TOOL_COUNT];    /* the person's choice           */
    int32_t columns, column, row, margin;   /* each in its range             */
    int32_t max_height;                     /* 0: no limit (K1043)           */
};

/* The button's facts; NULL for an id out of range. */
const struct launcher_tool_info *launcher_tool_info(int tool);
/* The button named `name` (len bytes, not terminated), or -1. */
int launcher_tool_find(const char *name, size_t len);

void launcher_prefs_default(struct launcher_prefs *p);
/* From the keys' values (hidden NULL = none hidden). */
void launcher_prefs_read(struct launcher_prefs *p, const char *hidden, int64_t columns,
                         int64_t column, int64_t row, int64_t margin, int64_t max_height);
/* The hidden list ("search lock"): 0, or -E2BIG if `size` is too small
 * (out then empty). */
int launcher_prefs_format_hidden(const struct launcher_prefs *p, char *out, size_t size);
/* A number for one of the keys, pulled into its range (max_height: 0 or
 * less is no limit, 0). */
int32_t launcher_clamp_columns(int64_t v);
int32_t launcher_clamp_column(int64_t v);
int32_t launcher_clamp_row(int64_t v);
int32_t launcher_clamp_margin(int64_t v);
int32_t launcher_clamp_max_height(int64_t v);
/* The least a height limit gives with these spacings: the toolbar, the
 * search row, a stack's title, one row, the space under it. */
int32_t launcher_max_height_floor(const struct launcher_prefs *p);
/* The grid's numbers and the height limit are the defaults (Reset has
 * nothing to do). */
bool launcher_prefs_spacing_default(const struct launcher_prefs *p);

/* Is the button drawn: not hidden, or a safe one (Lock, Power) while the
 * panel's power menu is not shown. */
bool launcher_tool_shown(const struct launcher_prefs *p, int tool, bool panel_power_shown);
/* Is the person's "hidden" overruled now (the switch shows on, greyed). */
bool launcher_tool_kept(const struct launcher_prefs *p, int tool, bool panel_power_shown);
int launcher_tools_shown(const struct launcher_prefs *p, bool panel_power_shown);

/* ------------------------------------------------------------ the size --
 * What the launcher holds, and the room the screen gives it. */
struct launcher_fit_in {
    int     top_tiles;                  /* the top's tiles: stacks, and the
                                           apps in none                      */
    int     stack_tiles;                /* the most apps in one stack (0: no
                                           stack)                            */
    bool    pinned;                     /* the Pinned column is wanted       */
    int     tools;                      /* toolbar buttons drawn             */
    int32_t room_w, room_h;             /* the most it may be across, down   */
};

struct launcher_box {
    int32_t w, h;                       /* the whole drop-down               */
    int32_t left_w;                     /* the apps' side                    */
    int32_t grid_h;                     /* the rows' area wanted (before the
                                           room cut it)                      */
    int     columns;                    /* the grid's columns                */
    bool    pinned;                     /* the Pinned column is shown        */
};

/* The width the toolbar needs with `tools` buttons. */
int32_t launcher_toolbar_min(int tools);
/* The size that fits the icons snugly: as many columns as the setting
 * allows and the widest view (the top or a stack) fills, the rows of the
 * tallest view, never past the person's most height (K1043; at least
 * launcher_max_height_floor) nor the room (then the grid scrolls). The Pinned
 * column goes first when the screen is too narrow, then columns. Always
 * 1 <= columns <= the setting, w <= room_w, h <= room_h (when the room
 * is positive). */
void launcher_fit(const struct launcher_prefs *p, const struct launcher_fit_in *in,
                  struct launcher_box *out);

#endif
