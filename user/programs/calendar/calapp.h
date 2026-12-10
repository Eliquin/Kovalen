/*
 * calapp.h - the Calendar app: what its files share.
 *
 * THE FILES
 *   main.c      start-up, the window, the event loop, keys and clicks,
 *               the actions (new, open, move, delete an event)
 *   views.c     drawing: the tool bar, the month, week and day views,
 *               search results; it also records where every clickable
 *               thing was drawn (the "targets"), so a click is tested
 *               against exactly what is on the screen
 *   editor.c    the event editor dialog and the "Delete?" question
 *   field.c     a one-line text field (editing keys, UTF-8, clipboard)
 *   model.c     the small pieces of arithmetic the views need (the week
 *               a day is in, the next period, snapping a dragged event,
 *               search matching) - apart from drawing, so they are tested
 *   selftest.c  `calendar --selftest`
 * The dates, the events file, repeats and reminders are the calendar
 * library's (user/include/calendar.h), shared with the desktop's pop-up.
 */
#ifndef CALAPP_H
#define CALAPP_H

#include "kovalen.h"
#include "calendar.h"
#include "settings.h"
#include "clipboard.h"
#include "wm/wm.h"
#include "look/look.h"
#include "gfx/font.h"

/* ------------------------------------------------------------ model.c -- */

enum view { VIEW_MONTH, VIEW_WEEK, VIEW_DAY, VIEW_COUNT };

/* The Monday of the week d is in. */
struct cal_date calapp_week_start(struct cal_date d);
/* d moved by n months, weeks or days, as the view's arrows do. */
struct cal_date calapp_step(struct cal_date d, enum view v, int n);
/* Minutes rounded to the nearest quarter hour (drag and drop). */
int  calapp_snap(int minutes);
/* Move a timed event to `day` starting at `start` minutes, keeping its
 * length and keeping it within the day. */
void calapp_move(struct cal_event *e, struct cal_date day, int start);
/* Does the event's title, place or notes contain `query` (ignoring the
 * case of ASCII letters)? An empty query matches everything. */
bool calapp_matches(const struct cal_event *e, const char *query);

int  calendar_selftest(void);
/* `calendar --selftest save PATH N`: an event made from N added to the
 * events file PATH with cal_store_add (one save; the power-cut test). */
int  calendar_save_only(const char *path, const char *number);

/* ------------------------------------------------------------ field.c -- */

#define FIELD_MAX CAL_NOTES_MAX

struct field {
    char   text[FIELD_MAX];
    size_t length, cursor;              /* bytes                           */
    size_t max;                         /* capacity in bytes, with the '\0' */
};
void field_set(struct field *f, const char *text, size_t max);
/* Edit with a key: typing, Backspace, Delete, arrows, Home/End, Ctrl+V
 * (paste the clipboard's first line), Ctrl+C (copy all). True if the
 * text or the cursor changed. */
bool field_key(struct field *f, const struct input_event *e);
void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct field *f,
                const char *placeholder, unsigned flags);
/* Put the cursor where the pointer clicked. */
void field_click(struct field *f, struct gfx_rect r, int32_t x);

/* ------------------------------------------------------------ targets -- */

/* Everything that can be clicked, as the views drew it. */
enum target_kind {
    T_NONE,
    T_TODAY, T_PREV, T_NEXT, T_VIEW, T_SEARCH, T_NEW, T_WEEK_NUMBERS,
    T_DAY,              /* a day cell (month) or a day's header (week)    */
    T_EVENT,            /* an event (chip, block, result row)             */
    T_MORE,             /* "+3 more" in a month cell: that day's view     */
    T_SLOT,             /* the time grid of a day column                  */
    T_ALLDAY,           /* the all-day strip of a day column              */
    T_BANNER_CLOSE,     /* the "some lines couldn't be read" banner's X   */
    /* the editor */
    T_ED_FIELD, T_ED_ALLDAY, T_ED_REPEAT, T_ED_REMIND, T_ED_COLOR,
    T_ED_DELETE, T_ED_CANCEL, T_ED_SAVE,
    /* the "Delete?" question */
    T_CF_CANCEL, T_CF_DELETE,
};

struct target {
    enum target_kind kind;
    int              index;             /* view, field, colour, -1/+1 ...  */
    int64_t          day;               /* the day it is about             */
    uint32_t         id;                /* the event                       */
    struct gfx_rect  rect;
};

#define TARGETS_MAX 600

/* ------------------------------------------------------------ editor -- */

enum editor_field { ED_TITLE, ED_DATE, ED_START, ED_END, ED_PLACE, ED_NOTES, ED_FIELDS };

struct editor {
    bool             open;
    bool             existing;          /* editing (Delete shown) or new   */
    struct cal_event event;             /* what is being edited            */
    struct field     fields[ED_FIELDS];
    int              focus;             /* enum editor_field               */
    bool             all_day;
    const char      *problem;           /* shown in red, or NULL           */
    char             problem_text[96];
    bool             confirm;           /* "Delete?" is showing            */
};

/* ------------------------------------------------------------ the app -- */

struct calapp {
    struct wm_window   *window;
    struct settings    *prefs;
    struct cal_store    store;
    int                 load_error;     /* from the last load, or 0        */
    bool                banner_closed;

    enum view           view;
    struct cal_date     selected;       /* the day the views are about     */
    struct cal_date     today;
    int                 now_minute;
    bool                week_numbers;
    int32_t             scroll;         /* week/day view: pixels from 00:00 */

    struct field        search;
    bool                search_focus;

    struct target       targets[TARGETS_MAX];
    int                 target_count;
    struct target       hover;          /* under the pointer               */
    int32_t             pointer_x, pointer_y;

    /* Dragging an event in the week or day view. */
    bool                dragging;       /* the button is down on an event  */
    bool                drag_moved;     /* ...and it has moved             */
    uint32_t            drag_id;
    int64_t             drag_day;       /* the occurrence picked up        */
    int                 drag_grab;      /* minutes from its start to the pointer */
    int64_t             drop_day;       /* where it would land             */
    int                 drop_start;
    int32_t             drag_x, drag_y; /* where the press was             */

    /* A double click: two presses on the same day within this time. */
    uint64_t            last_click_ms;
    int64_t             last_click_day;

    struct editor       editor;
    char                message[160];   /* an error to show, or ""         */
    bool                visible, gone;
};

extern struct calapp app;

/* views.c */
#define TOOLBAR_H   56
#define HOUR_H      44
#define GUTTER_W    56
void paint(struct gfx_surface *s);
/* The geometry of the week/day view (also used for input). */
struct grid {
    int32_t x, w;                       /* the day columns                 */
    int     days;
    int64_t first;                      /* the first column's day          */
    int32_t header_y, allday_y, allday_h, top, bottom;  /* the time grid   */
};
void grid_layout(struct gfx_surface *s, struct grid *g);
/* The minute of the day at window y in the time grid (unsnapped, may be
 * outside 0..1440). */
int  grid_minute_at(const struct grid *g, int32_t y);
/* The day column at window x, or -1. */
int  grid_column_at(const struct grid *g, int32_t x);
/* Keep the scroll position within the day. */
void clamp_scroll(struct gfx_surface *s);
uint32_t event_color(int color);

/* editor.c */
void editor_open_new(struct cal_date date, int start);
void editor_open_event(const struct cal_event *e);
void editor_paint(struct gfx_surface *s);
/* Input while the editor is open: false = nothing to do with it. */
void editor_key(const struct input_event *e);
void editor_click(const struct target *t, int32_t x);

/* main.c */
void target_add(enum target_kind kind, int index, int64_t day, uint32_t id, struct gfx_rect r);
void reload(void);
/* Show an error in a message line (the store failed). */
void report_error(const char *what, int err);
void request_repaint(void);

#endif
