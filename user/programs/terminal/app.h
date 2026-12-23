/*
 * app.h - the Terminal WINDOW's state, shared by the parts that draw it
 * and handle its input: main.c (the event loop, keys, mouse, commands),
 * chrome.c (the tab strip, the find bar, the scroll bar), menu.c (the
 * right-click menu) and dialog.c (Preferences).
 *
 * The models underneath - grid, finder, tab list, schemes, preferences -
 * are in terminal.h and know nothing of the window.
 */
#ifndef TERMINAL_APP_H
#define TERMINAL_APP_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "look/look.h"
#include "wm/wm.h"
#include "settings.h"
#include "terminal.h"

/* What the pointer is over (or pressed on) outside the text. */
enum hot {
    HOT_NONE,
    HOT_TEXT,
    HOT_TAB,                        /* index: which tab                    */
    HOT_TAB_CLOSE,                  /* index: which tab's X                */
    HOT_NEW_TAB,                    /* the "+"                             */
    HOT_STRIP,                      /* the strip's empty part              */
    HOT_FIND_FIELD,
    HOT_FIND_CASE,
    HOT_FIND_UP,
    HOT_FIND_DOWN,
    HOT_FIND_CLOSE,
    HOT_SCROLLBAR,
};

/* Things to do, from the menu, the keys or the find bar. */
enum command {
    CMD_COPY = 1, CMD_PASTE, CMD_SELECT_ALL, CMD_FIND, CMD_CLEAR,
    CMD_NEW_TAB, CMD_CLOSE_TAB, CMD_OPEN_FILES,
    CMD_FONT_BIGGER, CMD_FONT_SMALLER, CMD_FONT_RESET, CMD_PREFERENCES,
};

#define MAX_CHILDREN 8              /* Files windows started, not yet ended */

struct app {
    struct wm_window *window;
    struct gfx_surface *scene;      /* drawing headless (terminal_scene):
                                       the window's pixels; NULL: a window */
    struct view       view;
    struct tab_list   tabs;
    struct prefs      prefs;
    struct settings  *settings;
    bool     focused, visible;
    bool     dirty_all;             /* redraw everything                    */
    bool     dirty_text;            /* the text may have changed            */
    bool     quit;

    /* The pointer. */
    int32_t  mouse_x, mouse_y;
    uint32_t buttons;
    enum hot hot, pressed;
    int      hot_index, pressed_index;
    struct look_scrollbar scrollbar;
    int32_t  thumb_grab;            /* pointer y - thumb y while dragging   */
    uint64_t last_click_ms;
    struct grid_pos last_click_at;
    int      click_count;           /* 1, 2 (word), 3 (line)                */
    int      autoscroll;            /* dragging a selection past an edge    */

    bool     find_focus;            /* typing goes to the find field        */

    /* Feedback. */
    uint64_t flash_until;           /* the bell's flash, until then         */
    char     notice[160];           /* a short message at the bottom        */
    uint64_t notice_until;
    uint64_t blink_at;              /* the cursor blinks next then          */
    bool     has_audio;
    uint64_t last_beep;

    int64_t  children[MAX_CHILDREN];
    int      child_count;
};

extern struct app app;

/* main.c */
/* The pixels the window is drawn into (the scene's, headless). */
struct gfx_surface *app_surface(void);
/* Draw scene `which` (SCENE_*) headless into a new surface *s (the caller
 * frees s->pixels): the reference pictures (selftest.c). 0, or -ENOMEM. */
enum { SCENE_TABS, SCENE_FIND, SCENE_MENU, SCENE_PREFS, SCENE_COUNT };
int terminal_scene(int which, struct gfx_surface *s);
void app_command(enum command command);
/* New preferences (from the dialog): applied at once, and saved. */
void app_apply_prefs(const struct prefs *p);
void app_notice(const char *text);
/* Where the text area is now. */
struct gfx_rect app_text_area(void);

/* chrome.c */
struct gfx_rect chrome_tab_rect(int index);
struct gfx_rect chrome_tab_close_rect(int index);
struct gfx_rect chrome_new_tab_rect(void);
struct gfx_rect chrome_find_bar(void);
struct gfx_rect chrome_find_field(void);
struct gfx_rect chrome_find_case(void);
struct gfx_rect chrome_find_up(void);
struct gfx_rect chrome_find_down(void);
struct gfx_rect chrome_find_close(void);
/* What is at (x, y) of the window; *index for tabs. */
enum hot chrome_hit(int32_t x, int32_t y, int *index);
/* Lay out the scroll bar for the active tab (app.scrollbar). */
void chrome_update_scrollbar(void);
void chrome_draw_tabs(struct gfx_surface *s);
void chrome_draw_find(struct gfx_surface *s);
void chrome_draw_scrollbar(struct gfx_surface *s);
void chrome_draw_notice(struct gfx_surface *s);

/* menu.c: the right-click menu, at (x, y) of the window. */
void menu_open(int32_t x, int32_t y);
bool menu_is_open(void);
void menu_close(void);
void menu_draw(struct gfx_surface *s);
void menu_pointer(const struct input_event *e, int32_t x, int32_t y);
void menu_key(const struct input_event *e);

/* dialog.c: Preferences. */
void dialog_open(void);
bool dialog_is_open(void);
void dialog_close(void);
void dialog_draw(struct gfx_surface *s);
void dialog_pointer(const struct input_event *e, int32_t x, int32_t y);
void dialog_key(const struct input_event *e);

#endif
