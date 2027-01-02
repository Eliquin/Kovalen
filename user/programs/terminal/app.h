/*
 * app.h - the Terminal WINDOW's state, shared by main.c (the update: keys,
 * the pointer, shells, commands, timers) and ui.c (the view: what kui
 * shows, and the painters of the text, the tabs and the scroll bar).
 *
 * The window is a Kovalen UI (kui) app (TK7; docs/TOOLKIT.md). Its text
 * area is a custom element that takes the keyboard raw (KUI_RAW_KEYS: the
 * kernel's key events go to the shell untouched, so a program gets every
 * key), follows the pointer (KUI_TRACK) and hears its size
 * (KUI_TELL_SIZE: the grid fits it). The tabs and the scroll bar are
 * custom elements too, drawn as before; the find bar, the menu and
 * Preferences are kui's own controls.
 *
 * The models underneath - grid, finder, tab list, schemes, preferences -
 * are in terminal.h and know nothing of the window.
 *
 * THE PERSON'S ALONE (audit 17 F4). A Terminal is the person's own shell,
 * with all of the person's rights: whatever reaches it runs as them. So
 * the whole window - the text, the tabs, the menu, Preferences, the paste
 * question - is KUI_PERSON_ONLY, and the update refuses every agent's
 * message besides (terminal_update). An agent can read what the window
 * shows (the meaning tree) but never type, paste, clear, close or change
 * a setting; the kernel already refuses agents SYS_TERMINAL_OPEN. An
 * agent that needs a shell gets its own confined kind one day, never the
 * person's (PLAN.md K1663).
 */
#ifndef TERMINAL_APP_H
#define TERMINAL_APP_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "kui/kui.h"
#include "settings.h"
#include "terminal.h"

/* Things to do, from the menu, the keys or the find bar. */
enum command {
    CMD_COPY = 1, CMD_PASTE, CMD_SELECT_ALL, CMD_FIND, CMD_CLEAR,
    CMD_NEW_TAB, CMD_CLOSE_TAB, CMD_OPEN_FILES,
    CMD_FONT_BIGGER, CMD_FONT_SMALLER, CMD_FONT_RESET, CMD_PREFERENCES,
};

/* The messages of the view (ui.c) and the timers to the update (main.c). */
enum {
    MSG_TEXT = 1,                   /* the text area: raw keys, the pointer,
                                       its size, its menu                   */
    MSG_TAB,                        /* a tab (.value its index)             */
    MSG_NEW_TAB,                    /* the "+"                              */
    MSG_STRIP,                      /* the strip's empty part (a double-
                                       click opens a tab)                   */
    MSG_SCROLL,                     /* the scroll bar                       */
    MSG_FIND_TEXT,                  /* the find field: edited, Enter        */
    MSG_FIND_CASE,
    MSG_FIND_UP,
    MSG_FIND_DOWN,
    MSG_FIND_CLOSE,
    MSG_MENU,                       /* the menu closed (Esc, outside)       */
    MSG_COMMAND,                    /* a menu item: .value enum command     */
    MSG_PREFS,                      /* Preferences closed                   */
    MSG_PREF_BLINK,                 /* the switches: .value what it becomes */
    MSG_PREF_FLASH,
    MSG_PREF_SOUND,
    MSG_PREF_COPY_SELECT,
    MSG_SHELL,                      /* a shell is readable (kui_watch)      */
    MSG_KEYS,                       /* keys no element used (the find bar's) */
    MSG_SHOWN,                      /* the window is in front, or not       */
    MSG_BLINK,                      /* timers                               */
    MSG_FLASH_END,
    MSG_NOTICE_END,
    MSG_AUTOSCROLL,
    MSG_RESEARCH,
    MSG_REAP,
    MSG_CLOSE,                      /* the window's X                       */
    MSG_PASTE_MORE,                 /* a paste waits for room (timer)       */
    MSG_PASTE_YES,                  /* the paste question: Paste (person's) */
    MSG_PASTE_NO,                   /* ... Cancel, Esc                      */
    MSG_PREF_PASTE_ASK,             /* Preferences: ask before pasting      */
};
/* Preferences' choices: the message is the base + the choice's index (a
 * segment's or a custom element's press carries no value of its own). */
enum {
    MSG_SCHEME_0 = 100,             /* + the scheme's index                 */
    MSG_FONT_0 = 110,               /* + 0 small, 1 large                   */
    MSG_CURSOR_0 = 120,             /* + enum cursor_shape                  */
    MSG_SCROLLBACK_0 = 130,         /* + prefs_scrollback_choices' index    */
    MSG_CLICK_0 = 140,              /* + enum right_click                   */
    MSG_CHOICES_END = 150,
};
enum { FOCUS_TEXT, FOCUS_FIND };      /* app.want_focus                     */

#define MAX_CHILDREN 8              /* Files windows started, not yet ended */
#define TAB_POINTS_MAX 220          /* a tab's width, points                */
#define TAB_POINTS_MIN 56
#define NEW_TAB_POINTS 30           /* the "+"                              */
#define CLOSE_POINTS   20           /* a tab's x                            */
#define BANDS_MAX      16

struct app {
    kui_app *kui;                   /* NULL until the app runs              */
    struct view       view;
    struct scheme     contrast;     /* the scheme under high contrast (K582) */
    struct tab_list   tabs;
    struct prefs      prefs;
    struct settings  *settings;
    bool     focused;               /* the window is the active one         */
    bool     scene;                 /* drawing a reference picture          */
    bool     quit;                  /* the last tab went                    */
    int      want_focus;            /* FOCUS_... once it is laid out; -1    */

    /* The text area, in pixels (KUI_WHAT_SIZE), and the window's scale. */
    int32_t  area_w, area_h;
    uint32_t scale;
    /* The rows that changed since the text was last drawn (view_update),
     * relative to the text area; ui.c keeps them until its painter ran. */
    struct gfx_rect bands[BANDS_MAX];
    uint32_t band_count;
    uint64_t text_version;          /* the text painter's                    */
    uint64_t painted;               /* text painter runs                     */
    bool     bands_all;             /* ... all of it changed                 */
    uint64_t bands_for;             /* `painted` when bands[] was started    */

    /* The pointer. */
    struct kui_scrollbar scrollbar; /* in the scroll bar element (kui 1.4) */
    int32_t  pointer_x, pointer_y;  /* in the text area, last seen           */
    bool     text_held;             /* the left button is down on the text  */
    int      tab_hot;               /* the tab under the pointer, -1        */
    bool     tab_close_hot;         /* ... and on its x                      */
    int      tab_pressed;           /* the tab whose x is held, -1           */
    uint64_t last_click_ms;
    struct grid_pos last_click_at;
    int      click_count;           /* 1, 2 (word), 3 (line)                */
    int      autoscroll;            /* dragging a selection past an edge    */
    int      autoscroll_timer;

    /* What is open. */
    bool     menu_open;
    int32_t  menu_x, menu_y;        /* pixels, in the window                */
    uint64_t menu_generation;       /* a new key each time: opens fresh     */
    bool     prefs_open;
    uint64_t prefs_generation;

    /* Feedback. */
    bool     flashing;              /* the bell's flash                     */
    int      flash_timer;
    char     notice[160];           /* a short message over the text        */
    int      notice_timer;
    int      blink_timer;
    int      research_timer;
    uint64_t last_search_ms;
    bool     has_audio;
    uint64_t last_beep;

    /* The paste question (audit 17 F3): asked for paste_tab, the cleaned
     * text waiting for the person's answer. NULL: none open. */
    struct tab *paste_tab;
    char    *paste_text;
    size_t   paste_length;
    uint32_t paste_lines;
    uint64_t paste_generation;      /* a new key each time: opens fresh     */
    int      paste_timer;           /* MSG_PASTE_MORE while a paste waits   */

    int64_t  children[MAX_CHILDREN];
    int      child_count;
    int      reap_timer;
};

extern struct app app;

/* main.c */
/* Draw scene `which` (SCENE_*) headless into a new surface *s (the caller
 * frees s->pixels): the reference pictures (selftest.c). 0, or -ENOMEM. */
enum { SCENE_TABS, SCENE_FIND, SCENE_MENU, SCENE_PREFS, SCENE_COUNT };
/* The tabs scene with the person's high contrast on (K582): checked by
 * its pixels (selftest.c), not in the hashed reference pictures. */
#define SCENE_CONTRAST 100
int terminal_scene(int which, struct gfx_surface *s);
/* The window driven headless, as a person would (selftest.c): the number
 * of checks that failed. */
int terminal_window_selftest(void);
/* The first line shown in tab t (its scrolling clamped). */
uint64_t app_view_top(struct tab *t);

/* ui.c */
void terminal_view(kui_ui *ui, const void *state, void *user);
/* The ids of the text area and the find field (focus, tests). */
kui_id ui_text_id(void);
kui_id ui_find_field_id(void);
kui_id ui_scroll_id(void);                  /* the scroll bar's element */
kui_id ui_tab_id(int index);
kui_id ui_paste_yes_id(void);               /* the paste question's Paste */
/* Lay out the scroll bar for the active tab (app.scrollbar), h pixels. */
void ui_update_scrollbar(int32_t h);
/* Is (x, y) of a tab w x h pixels on its x? */
bool ui_tab_close_at(int32_t x, int32_t y, int32_t w, int32_t h);

#endif
