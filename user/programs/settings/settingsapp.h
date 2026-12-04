/*
 * settingsapp.h - the Settings app: what its parts share.
 *
 * Settings is LearnOS's "System Preferences": one window with a sidebar
 * of categories on the left (a search field at the top) and the chosen
 * category's page on the right. It looks like the desktop's Pantheon
 * layout - flat, dark, rounded - and every control on it really does
 * something: it either writes a setting another program reads (the
 * desktop re-reads "desktop" every 2 seconds), or asks the kernel, or
 * runs a shell command for you (see shell.c). What LearnOS can't change
 * from a program is shown read-only, with the way to do it.
 *
 * (The file is not called settings.h: that name is the settings
 * LIBRARY's header, user/include/settings.h, which the app uses too.)
 *
 * THE PARTS
 *   main.c         the window: sidebar, search, the page panel, scrolling,
 *                  keyboard focus, the event loop, remembering the page
 *                  and window size (settings domain "settings")
 *   widgets.c      the controls: cards, switches, segmented controls,
 *                  radio cards, buttons, text fields, sliders, the
 *                  sidebar's icons - and the CONTROL LIST (below). The
 *                  palette and the common controls' drawing are the
 *                  shared look of the desktop's apps (look/look.h)
 *   model.c        pure computation, no system calls and no drawing:
 *                  search matching, calendar maths, sizes and durations,
 *                  reading the shell's answers, wallpaper geometry - so
 *                  `settings --selftest` (selftest.c) can check it
 *   shell.c        a shell of our own, out of sight, for what only the
 *                  shell can do: passwords, accounts, the keyboard layout
 *   page_*.c       one file per category
 *
 * THE CONTROL LIST (immediate mode)
 * Pages don't keep widget objects. Each time a page is drawn, every
 * control it draws is also ADDED to a list: its rectangle, an id and a
 * value (which choice of a group). The pointer and the keyboard are then
 * matched against that list: hovering finds the control under the
 * pointer, a click "activates" (id, value) - the page's activate()
 * decides what that means - and Tab walks the list in drawing order.
 * So a page is just a draw function and an activate function, and what
 * you see is always exactly what you can click.
 */
#ifndef SETTINGSAPP_H
#define SETTINGSAPP_H

#include "learnos.h"
#include "settings.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "lib/time.h"
#include "look/look.h"

#define APP_TITLE        "Settings"
#define OS_NAME          "LearnOS"
#define OS_VERSION       "0.1 alpha"

/* ------------------------------------------------------------- model.c -- */

/* Does `text` contain `query`, ignoring ASCII case? Empty matches. */
bool text_contains(const char *text, const char *query);

/*
 * Does a category match the search? It does if its name contains the
 * query, or one of its keywords ('|'-separated, e.g. "Desktop layout|
 * Pantheon|Classic") does. For a keyword match, `hint` gets that keyword
 * (shown under the category in the sidebar); for a name match it is "".
 */
bool page_matches(const char *name, const char *keywords, const char *query, char *hint,
                  size_t hint_size);

/* 1 = Monday ... 7 = Sunday of the first day of a month (ISO weekdays:
 * the calendar starts its weeks on Monday). */
int  calendar_first_weekday(int32_t year, int month);
/* How many week rows the month needs in a Monday-first grid (4-6). */
int  calendar_rows(int32_t year, int month);
/* The month before / after (year changes at the ends). */
void month_step(int32_t *year, int *month, int delta);

/* "1.5 GB", "512 MB", "12 KB" (powers of 1024, one decimal under 10). */
void format_size(uint64_t bytes, char *out, size_t size);
/* "3 days, 4 hours", "2 hours, 5 minutes", "45 seconds". */
void format_duration(uint64_t ms, char *out, size_t size);
/* Used share of a volume in tenths of a percent (0-1000). */
uint32_t usage_permille(uint64_t total, uint64_t free);

/* Could this be an account name? (the kernel's rule: 1-31 of a-z 0-9 _ -,
 * starting with a letter or _, not a reserved name). The kernel decides
 * in the end; this is for telling the user at once. */
bool account_name_ok(const char *name);

/*
 * Wallpaper geometry, the desktop's own rules (desktop/main.c,
 * paint_wallpaper): which part of an image (*src) goes where on a screen
 * (*dst) for "fill" (cover, cropped), "fit" (all of it, bands beside it)
 * and "stretch". Anything else counts as "fill".
 */
void wallpaper_geometry(int32_t image_w, int32_t image_h, int32_t screen_w, int32_t screen_h,
                        const char *fit, struct gfx_rect *src, struct gfx_rect *dst);

/* ---- reading a shell's output (shell.c) ---- */

/* Remove terminal escape sequences (colours, cursor moves) and carriage
 * returns from text[0..length), in place; returns the new length. A
 * sequence cut off at the end is kept, to be completed by the next read
 * (*pending gets how many bytes at the end are an unfinished one). */
size_t transcript_clean(char *text, size_t length, size_t *pending);

/* What the shell is waiting for, judged by how its output ENDS. */
enum prompt {
    PROMPT_NONE,            /* still working (or printing)                */
    PROMPT_SHELL,           /* "name@learnos> " - ready for a command     */
    PROMPT_CURRENT,         /* "Current password: " (passwd)              */
    PROMPT_ADMIN,           /* "root's password: " (sudo)                 */
    PROMPT_NEW,             /* "New password: "                           */
    PROMPT_AGAIN,           /* "The same again: "                         */
    PROMPT_OTHER,           /* some other "...password: ": not expected   */
};
enum prompt prompt_at_end(const char *text, size_t length);

/* The shell's answer to the command: the last non-empty line before the
 * final prompt (prompts and echoed input taken out). */
void transcript_answer(const char *text, size_t length, char *out, size_t size);

/* selftest.c: 0 if every check passed. */
int selftest_run(void);

/* ------------------------------------------------------------- shell.c -- */

/*
 * Run ONE shell command in a hidden terminal (SYS_TERMINAL_OPEN, the
 * same kind of shell the Terminal window has, running as you) and answer
 * its password questions: "Current password: " with `current`, "root's
 * password: " with `admin`, "New password: " and "The same again: " with
 * `fresh` (each may be NULL if not expected; an unexpected question
 * cancels). When the prompt comes back, `done` is called with the
 * shell's last line ("The password of alice was changed."). Passwords
 * are copied and wiped as soon as they are typed in or the job ends.
 * Returns 0, -EBUSY (one at a time) or the error opening the terminal.
 */
typedef void (*shell_done_fn)(bool finished, const char *answer);
int  shell_run(const char *command, const char *current, const char *admin, const char *fresh,
               shell_done_fn done);
bool shell_busy(void);
/* The terminal's handle, to wait on it with the window's events (-1). */
int  shell_handle(void);
/* Read what the shell printed and react. Call when its handle is ready
 * and now and then (it also enforces the time limit). */
void shell_poll(void);
/* When shell_poll must be called at the latest (UINT64_MAX: idle). */
uint64_t shell_deadline(void);

/* ----------------------------------------------------------- widgets.c -- */

/* The palette: the desktop's dark Pantheon look, shared with the other
 * apps (look/look.h). */
#define COLOR_SIDEBAR       LOOK_SIDEBAR
#define COLOR_CONTENT       LOOK_WINDOW
#define COLOR_CARD          LOOK_CARD
#define COLOR_CARD_BORDER   LOOK_CARD_BORDER
#define COLOR_SEPARATOR     LOOK_SEPARATOR
#define COLOR_TEXT          LOOK_TEXT
#define COLOR_TEXT_2        LOOK_TEXT_2
#define COLOR_TEXT_3        LOOK_TEXT_3
#define COLOR_DISABLED      LOOK_DISABLED
#define COLOR_HOVER         LOOK_HOVER
#define COLOR_PRESSED       LOOK_PRESSED
#define COLOR_ACCENT        LOOK_ACCENT
#define COLOR_ACCENT_HOVER  LOOK_ACCENT_HOVER
#define COLOR_FIELD         LOOK_FIELD
#define COLOR_FIELD_BORDER  LOOK_FIELD_BORDER
#define COLOR_GOOD          LOOK_GOOD
#define COLOR_WARNING       LOOK_WARNING
#define COLOR_DANGER        LOOK_DANGER

struct fonts {
    const struct gfx_font *small;   /* 11 */
    const struct gfx_font *normal;  /* 13 */
    const struct gfx_font *bold;    /* 13 semibold */
    const struct gfx_font *medium;  /* 16 semibold */
    const struct gfx_font *title;   /* 20 semibold */
    const struct gfx_font *large;   /* 28 semibold */
    const struct gfx_font *light;   /* 28 regular: the clock */
};
extern struct fonts fonts;
void fonts_init(void);

/* What a control is, for the keyboard: Enter/Space presses a BUTTON,
 * CHOICE or SWITCH; Left/Right move between the CHOICEs of one id; a
 * FIELD takes typing. A SLIDER is dragged: while the button is held its
 * page's slide() hears the value under the pointer (the page's key()
 * handles Left/Right for it). */
enum control_kind { CONTROL_BUTTON, CONTROL_CHOICE, CONTROL_SWITCH, CONTROL_FIELD,
                    CONTROL_SLIDER };

struct control {
    struct gfx_rect rect;           /* window coordinates, visible part    */
    struct gfx_rect full;           /* all of it (maybe scrolled away)     */
    int             id;             /* the page's own numbering            */
    int             value;          /* which choice (0 for most)           */
    uint8_t         kind;           /* enum control_kind                   */
    bool            enabled;
};
#define MAX_CONTROLS 96

/* The list, and where the pointer and the keyboard are on it (main.c
 * fills `clip`, clears `count` before each draw and reads the rest). */
struct control_state {
    struct control  list[MAX_CONTROLS];
    int             count;
    struct gfx_rect clip;           /* controls are only clickable here    */
    int             hover_id, hover_value;      /* -1: none                */
    int             press_id, press_value;      /* the button held down    */
    int             focus_id, focus_value;      /* -1: none                */
    bool            focus_visible;  /* drawn only after Tab (as macOS)     */
};
extern struct control_state controls;

/* Add a control to this frame's list (clipped to the visible body). */
void control_add(struct gfx_rect r, int id, int value, enum control_kind kind, bool enabled);
/* Is (id, value) under the pointer / being pressed / keyboard-focused? */
bool control_hovered(int id, int value);
bool control_pressed(int id, int value);
bool control_focused(int id, int value);
/* Focus a control (e.g. the first field of a sheet that just opened). */
void control_focus(int id, int value);

/* A grouped card (a rounded box) and a separator line inside one. */
void draw_card(struct gfx_surface *s, struct gfx_rect r);
void draw_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w);
/* A section heading above a card ("Desktop layout"). Returns the y below. */
int32_t draw_heading(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text);
/* Grey explanatory text, wrapped; returns the y below it. */
int32_t draw_note(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text);

/* One row of a card: a label on the left (and a grey detail under it if
 * not NULL), `value` right-aligned (may be NULL). Rows are ROW_H tall. */
#define ROW_H 44
void draw_row(struct gfx_surface *s, struct gfx_rect r, const char *label, const char *detail,
              const char *value);

/* The controls. Each draws itself AND joins the control list. */
void ui_switch(struct gfx_surface *s, int32_t right, int32_t cy, int id, bool on, bool enabled);
/* A segmented control of `count` labels; `selected` is lit. Returns its
 * rectangle (x is where it starts: right-aligned at `right`). */
struct gfx_rect ui_segmented(struct gfx_surface *s, int32_t right, int32_t cy, int id,
                             const char *const *labels, int count, int selected, bool enabled);
int32_t segmented_width(const char *const *labels, int count);
enum button_style { BUTTON_NORMAL, BUTTON_PRIMARY, BUTTON_DANGER };
void ui_button(struct gfx_surface *s, struct gfx_rect r, int id, int value, const char *label,
               enum button_style style, bool enabled);
/* Width a button needs for its label. */
int32_t button_width(const char *label);

/* A text field. */
#define FIELD_MAX 64
struct text_field {
    char   text[FIELD_MAX];
    size_t length;
    bool   secret;                  /* shown as dots (passwords)            */
};
void ui_field(struct gfx_surface *s, struct gfx_rect r, int id, const struct text_field *f,
              const char *placeholder, bool enabled);
/* Typing into a field: printable characters, Backspace. True if used. */
bool field_key(struct text_field *f, const struct input_event *e);
void field_clear(struct text_field *f);     /* also wipes the old text  */

/* A slider across r (give it ~28 px of height: all of r takes clicks),
 * at `permille` (0-1000). Dragging it calls the page's slide(). */
void ui_slider(struct gfx_surface *s, struct gfx_rect r, int id, uint32_t permille,
               bool enabled);

/* A horizontal usage bar (0-1000), green / orange / red as it fills. */
void draw_usage_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t permille);

/* A focus ring around r (keyboard focus). */
void draw_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius);

/* The sidebar's category icons: a coloured rounded square with a white
 * symbol, size x size at (x, y). */
enum icon_kind {
    ICON_APPEARANCE, ICON_WALLPAPER, ICON_DISPLAY, ICON_KEYBOARD, ICON_USERS,
    ICON_DATETIME, ICON_STORAGE, ICON_ABOUT,
};
void draw_category_icon(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                        enum icon_kind kind);
/* A small check mark in a circle (selected radio cards, success). */
void draw_check_badge(struct gfx_surface *s, float cx, float cy, float r);
/* A round avatar with a person, for accounts (accent: the current one). */
void draw_avatar(struct gfx_surface *s, float cx, float cy, float r, const char *name,
                 bool highlighted);
/* The magnifier of search fields. */
void draw_magnifier(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* ------------------------------------------------------------ the app -- */

/*
 * A category. `draw` paints the page's body into the panel's scrolling
 * area: `area` is the full column it may use (its y already includes the
 * scroll offset), and it returns the height it used. `sheet_open` and
 * `draw_sheet` are for a modal box over the page (Users' "Change
 * password"); while one is open only its controls exist.
 */
struct page {
    const char    *name;
    const char    *keywords;        /* for the search, '|'-separated       */
    enum icon_kind icon;
    bool           group_end;       /* a gap after it in the sidebar       */
    void    (*enter)(void);         /* shown: refresh what it shows        */
    int32_t (*draw)(struct gfx_surface *s, struct gfx_rect area);
    void    (*activate)(int id, int value);
    bool    (*key)(const struct input_event *e);        /* may be NULL     */
    bool    (*tick)(void);          /* once a second: true = redraw (NULL) */
    bool    (*sheet_open)(void);                        /* may be NULL     */
    void    (*draw_sheet)(struct gfx_surface *s, struct gfx_rect panel);
    void    (*close_sheet)(void);                       /* Esc             */
    /* A slider of the page is being dragged to `permille` (0-1000);
     * `done`: the button was let go. May be NULL (no sliders). */
    void    (*slide)(int id, uint32_t permille, bool done);
};

extern const struct page page_appearance, page_wallpaper, page_display, page_keyboard,
                         page_users, page_datetime, page_storage, page_about;

/* The app's shared state (main.c). */
struct app_state {
    struct wm_window *window;
    struct settings  *desktop;      /* domain "desktop": what we change     */
    struct settings  *own;          /* domain "settings": page, window size */
    int32_t screen_w, screen_h, work_h;
};
extern struct app_state app;

/* Something on the page changed: draw it again. */
void app_redraw(void);
/* Show a short line of feedback at the bottom of the page panel. */
void app_toast(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* Save the "desktop" settings now (the desktop sees it within 2 s);
 * reports a failure as a toast. */
void app_save_desktop(void);

/* Helpers shared by the pages: a centred sheet (modal box) of w x h in
 * the panel, drawn over a dimmed page. Returns the box. */
struct gfx_rect draw_sheet_box(struct gfx_surface *s, struct gfx_rect panel, int32_t w,
                               int32_t h, const char *title);

#endif
