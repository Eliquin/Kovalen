/*
 * calapp.h - the Calendar app: what its files share.
 *
 * THE FILES
 *   main.c      start-up, the window's view and update on the toolkit
 *               (kui; TOOLKIT.md TK4): the tool bar, the keys, the
 *               actions (new, open, move, delete an event)
 *   views.c     drawing the body: the month, week and day views and the
 *               search results. The body is one custom element that
 *               follows the pointer itself (KUI_TRACK); while drawing it
 *               records where every clickable thing went (the "targets"),
 *               so a click is tested against exactly what is on screen
 *   editor.c    the event editor dialog and the "Delete?" question, as
 *               toolkit dialogs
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
#include "kui/kui.h"
#include "look/look.h"
#include "gfx/font.h"
#include "system_prefs.h"

/* ------------------------------------------------------------ model.c -- */

enum view { VIEW_MONTH, VIEW_WEEK, VIEW_DAY, VIEW_COUNT };

/* Weeks follow the person's first day (K481): cal_week_start,
 * cal_grid_start_from and cal_grid_rows_from (calendar.h). */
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

/* ---------------------------------------------------------- messages -- */

enum {
    MSG_KEYS = 1,                       /* keys no element used (keys_msg) */
    MSG_POLL,                           /* every two seconds: file, clock  */
    MSG_CLOSE,                          /* the window's X                  */
    MSG_TODAY, MSG_PREV, MSG_NEXT, MSG_NEW, MSG_SEARCH, MSG_FIND,
    MSG_BODY,                           /* the body's pointer (KUI_TRACK)  */
    MSG_BANNER_CLOSE,
    MSG_VIEW,                           /* + enum view: a view's tab       */
    /* the editor */
    MSG_ED_FIELD = 40,                  /* + enum editor_field: its text   */
    MSG_ED_ALLDAY = 60, MSG_ED_REPEAT, MSG_ED_REMIND, MSG_ED_COLOR, MSG_ED_DELETE,
    MSG_ED_CANCEL, MSG_ED_SAVE, MSG_ED_CLOSE,
    MSG_CF_CANCEL, MSG_CF_DELETE, MSG_CF_CLOSE,
};

/* ------------------------------------------------------------ targets -- */

/* What can be clicked in the body, as the views drew it. */
enum target_kind {
    T_NONE,
    T_WEEK_NUMBERS,     /* the month view's "Wk" / "#"                    */
    T_DAY,              /* a day cell (month) or a day's header (week)    */
    T_EVENT,            /* an event (chip, block, result row)             */
    T_MORE,             /* "+3 more" in a month cell: that day's view     */
    T_SLOT,             /* the time grid of a day column                  */
    T_ALLDAY,           /* the all-day strip of a day column              */
};

struct target {
    enum target_kind kind;
    int              index;
    int64_t          day;               /* the day it is about             */
    uint32_t         id;                /* the event                       */
    struct gfx_rect  rect;              /* in the window                   */
};

#define TARGETS_MAX 600

/* ------------------------------------------------------------ editor -- */

enum editor_field { ED_TITLE, ED_DATE, ED_START, ED_END, ED_PLACE, ED_NOTES, ED_FIELDS };

#define FIELD_MAX CAL_NOTES_MAX

struct editor {
    bool             open;
    bool             existing;          /* editing (Delete shown) or new   */
    uint32_t         generation;        /* each opening is a new dialog    */
    struct cal_event event;             /* what is being edited            */
    char             fields[ED_FIELDS][FIELD_MAX];  /* the text boxes' text */
    bool             all_day;
    const char      *problem;           /* shown in red, or NULL           */
    char             problem_text[160];
    bool             confirm;           /* "Delete?" is showing            */
    int              focus_to;          /* a field to give the keys (the one
                                           a problem is in), or -1         */
};

/* ------------------------------------------------------------ the app -- */

struct calapp {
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
    int32_t             width, height;  /* the window, as last described
                                           (points)                        */
    /* The person's look and week (K481), from the toolkit at each view:
     * the body's painter draws in the theme's colours at the scale. */
    const struct kui_theme *theme;
    bool                high_contrast;  /* the person's (kui_high_contrast) */
    uint32_t            scale;          /* per cent                        */
    int32_t             px_width, px_height;    /* the window, in pixels   */
    unsigned            week_start;     /* ISO weekday                     */
    unsigned            date_format;    /* KUI_DATE_...                    */

    char                search[FIELD_MAX];

    struct target       targets[TARGETS_MAX];
    int                 target_count;
    struct target       hover;          /* under the pointer               */

    /* Dragging an event in the week or day view. */
    bool                dragging;       /* the button is down on an event  */
    bool                drag_moved;     /* ...and it has moved             */
    struct target       pressed;        /* what the button went down on    */
    uint32_t            drag_id;
    int64_t             drag_day;       /* the occurrence picked up        */
    int                 drag_grab;      /* minutes from its start to the pointer */
    int64_t             drop_day;       /* where it would land             */
    int                 drop_start;
    int32_t             drag_x, drag_y; /* where the press was             */

    struct editor       editor;
    char                message[160];   /* an error to show, or ""         */
    uint64_t            version;        /* the body's drawing: + 1 a change */
};

extern struct calapp app;

/* views.c. Sizes are in points; PX makes them pixels at the scale, INK
 * and FONT give the theme's colour and font tokens. */
#define PX(n)       kui_scaled((n), app.scale)
#define INK(token)  kui_theme_color(app.theme, KUI_C_##token)
#define FONT(token) kui_theme_font(app.theme, KUI_F_##token, app.scale)
#define TOOLBAR_H   56
#define HOUR_H      44
#define GUTTER_W    56
#define BANNER_H    30
/* Draw the body (everything under the tool bar, above the banner) into
 * s at r, recording its targets. */
void paint_body(struct gfx_surface *s, struct gfx_rect r);
int32_t banner_height(void);
void banner_text(char *out, size_t size);
/* The geometry of the week/day view (also used for input). */
struct grid {
    int32_t x, w;                       /* the day columns                 */
    int     days;
    int64_t first;                      /* the first column's day          */
    int32_t header_y, allday_y, allday_h, top, bottom;  /* the time grid   */
};
void grid_layout(struct grid *g);
/* The minute of the day at window y in the time grid (unsnapped, may be
 * outside 0..1440). */
int  grid_minute_at(const struct grid *g, int32_t y);
/* The day column at window x, or -1. */
int  grid_column_at(const struct grid *g, int32_t x);
/* Keep the scroll position within the day. */
void clamp_scroll(void);
uint32_t event_color(int color);
/* What is under (x, y) in the body, as last drawn. */
struct target body_hit(int32_t x, int32_t y);

/* editor.c */
void editor_open_new(struct cal_date date, int start);
void editor_open_event(const struct cal_event *e);
void editor_view(kui_ui *ui);
/* An editor message (MSG_ED_..., MSG_CF_...): true if it was one. */
bool editor_message(const struct kui_msg *m);
/* The id of an editor's text box (to give it the keys). */
kui_id editor_field_id(int field);

/* main.c */
void reload(void);
/* Show an error in a message line (the store failed). */
void report_error(const char *what, int err);
void calendar_view(kui_ui *ui, const void *state, void *user);
int  calendar_templates(kui_ui *ui);
kui_id calendar_search_id(void);
void calendar_update(kui_app *app_, void *state, const struct kui_msg *m, void *user);

#endif
