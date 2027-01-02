/*
 * app.h - what the window's parts share (main.c the update, ui.c the
 * view, prefs.c, columns.c, tray.c, options.c the settings window).
 * The index and the searches are search.h's.
 */
#ifndef SEARCH_APP_H
#define SEARCH_APP_H

#include "search.h"
#include "worker.h"
#include "settings.h"
#include "search_prefs.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "wm/cursor.h"
#include "look/look.h"
#include "kui/kui.h"

/* --------------------------------------------------- settings (prefs.c) -- */

#define PREFS_SKIP_MAX 12           /* the person's own; the rest are built in */

struct search_prefs {
    uint32_t refresh_hours;         /* 0 never                                */
    char     folders[SEARCH_PLACES_MAX][SEARCH_PLACE_MAX];
    size_t   folder_count;
    char     skip[PREFS_SKIP_MAX][SEARCH_PLACE_MAX];
    size_t   skip_count;
    bool     hidden, removable;
    bool     tray;                  /* minimize to the tray                   */
    bool     ctrl_space;
    int32_t  widths[COL_COUNT];     /* Name 0: automatic; Path: what is left  */
    enum column sort;
    bool     descending;
    int32_t  width, height;         /* the window                             */
};

void prefs_defaults(struct search_prefs *p);
void prefs_load(struct settings *s, struct search_prefs *p);
/* Into s and the file (only what differs from the defaults is kept). */
int  prefs_save(struct settings *s, const struct search_prefs *p);
/* Where to walk: the folders, the built-in places left out, the
 * person's, and the USB drives when they are not wanted. */
void prefs_index_options(const struct search_prefs *p, struct index_options *o);
/* "search --tray" among the person's startup apps (startup.h). */
bool prefs_start_in_tray(void);
int  prefs_set_start_in_tray(bool on);
/* The same in a startup.conf of one's choosing (the self-test's). */
bool prefs_start_in_tray_in(struct settings *s);
int  prefs_set_start_in_tray_in(struct settings *s, bool on);
/* Add a folder to a list (no duplicates, a full path). */
bool prefs_list_add(char list[][SEARCH_PLACE_MAX], size_t *count, size_t max, const char *path);
void prefs_list_remove(char list[][SEARCH_PLACE_MAX], size_t *count, size_t index);

/* ---------------------------------------------------- columns (columns.c) -- */

#define COLUMN_GRIP 4               /* pixels each side of an edge that grab it */

int32_t column_min(int column);
/* Path takes what the others leave of `room` (never below its minimum:
 * the others give way, Name first). Name 0 means two fifths of the room. */
void columns_fit(int32_t *w, int32_t room);
int32_t columns_x(const int32_t *w, int column);
/* The edge under x (between column k and k + 1: k), or -1. */
int  columns_edge_at(const int32_t *w, int32_t x);
/* Dragging edge `edge` by dx from where it was grabbed (`start` = the
 * widths then): the edge follows the pointer, Path takes up the rest. */
void columns_drag(int32_t *w, const int32_t *start, int edge, int32_t dx, int32_t room);
/* Double-click on edge `edge`: the column left of it - or, for Path's
 * right edge, Path - gets `content` pixels (what its widest text needs),
 * within its limits. */
void columns_fit_to(int32_t *w, int edge, int32_t content, int32_t room);

/* ---------------------------------------------------- the tray (tray.c) -- */

enum tray_item_id {
    TRAY_SHOW, TRAY_INDEX_NOW, TRAY_STATUS, TRAY_SEPARATOR, TRAY_SETTINGS, TRAY_QUIT,
    TRAY_ITEM_COUNT,
};
struct tray_line {
    char     label[KUI_TRAY_LABEL_MAX];
    uint32_t flags;                 /* KUI_TRAY_ITEM_...                      */
};
/* The menu as it is now: indexing or not, and the status line. */
void tray_menu_items(struct tray_line *items, bool indexing, const char *status);
/* Put Search's icon in the tray (or change it) / take it away: 0 or an
 * error (kui keeps it; kui_run shows it). */
int  tray_show(kui_app *app, const char *tooltip, bool indexing, const char *status);
void tray_hide(kui_app *app);
/* Is there a tray to go to? (Both layouts have one: the Pantheon panel's
 * chevron, the Classic taskbar's next to its clock; not without the
 * desktop.) */
bool tray_available(void);

/* ------------------------------------------------- the window (main.c) -- */

#define QUERY_MAX    256
#define ROW_H        22             /* a result's row, points                 */
#define ICON_SIZE    16

/* The program's messages (kui_msg.msg). */
enum search_msg {
    MSG_QUERY = 1,                  /* the search box: KUI_EDIT_...           */
    MSG_PICK,                       /* the list: chosen, activated, its menu  */
    MSG_KEYS,                       /* keys no element used (.window: which)  */
    MSG_WIDTH,                      /* the list's laid-out width              */
    MSG_MENU,                       /* the right-click menu closed            */
    MSG_COMMAND,                    /* ... one of its items (.value)          */
    MSG_GEAR,                       /* the status bar's settings button       */
    MSG_TICK,                       /* the worker's progress, the index's age */
    MSG_TRAY,                       /* the tray icon and its menu             */
    MSG_SUMMON,                     /* Ctrl+Space                             */
    MSG_MINIMIZE,
    MSG_CLOSE,
    /* the settings window (options.c) */
    MSG_OPT_CLOSE, MSG_OPT_INDEX_NOW, MSG_OPT_FIELD, MSG_OPT_ADD, MSG_OPT_FOCUS,
    MSG_SORT_0 = 100,               /* + column: its header                   */
    MSG_EDGE_0 = 110,               /* + column: the splitter after it        */
    MSG_OPT_PAGE_0 = 200,           /* + page                                 */
    MSG_OPT_REFRESH_0 = 210,        /* + choice                               */
    MSG_OPT_SWITCH_0 = 220,         /* + switch                               */
    MSG_OPT_REMOVE_0 = 240,         /* + folder in the list (PREFS_SKIP_MAX)  */
};

enum menu_item { MENU_OPEN, MENU_OPEN_FOLDER, MENU_COPY_PATH, MENU_COPY_NAME,
                 MENU_PROPERTIES, MENU_COUNT };

/* What the window shows and remembers (main.c's; ui.c draws it). */
struct search_app {
    kui_app *kui;
    bool     scene;                 /* a reference scene: nothing is started  */
    struct settings *settings;
    struct search_prefs prefs;

    struct index index;             /* the finished index, if `have`       */
    bool     have;
    uint32_t index_hash;            /* the options it was walked with      */
    const struct index *cur;        /* what is searched and shown now      */
    bool     viewing;               /* cur is the worker's (lock held)     */
    char     problem[160];          /* the last load or walk trouble       */
    int      save_error;
    bool     want_walk;             /* index (again) when the worker is free */
    bool     restart_walk;          /* ...stopping the walk that runs      */

    char     text[QUERY_MAX];       /* the search box                      */
    struct search_state st;
    uint64_t last_search;
    long     selected;              /* index into results, -1 none         */
    int32_t  list_w;                /* the list's width, points            */
    bool     focused_once;          /* the search box was given the keys   */

    bool     menu_open;
    int32_t  menu_x, menu_y;
    uint32_t menu_generation;

    int      tick_timer;
    uint32_t tick_ms;
    bool     in_tray;               /* the window hidden, the icon shown   */
    char     tray_status[KUI_TRAY_LABEL_MAX];
    bool     tray_busy;

    uint32_t options_window;        /* kui's number; 0 closed              */
    bool     prefs_dirty;           /* column widths, the size: saved on a tick */

    uint32_t launches;              /* programs started (a self-test counts) */
    char     launched[SEARCH_PATH_MAX + 32];
    char     launch_error[160];     /* why the last Open failed (audit 17
                                       L11): the status bar says it      */

    struct gfx_surface icon_folder, icon_file, icon_gear;
    uint32_t icon_pixels[3][ICON_SIZE * ICON_SIZE];
};
extern struct search_app app;

/* main.c */
size_t result_count(void);
bool   results_valid(void);
void   index_status(char *out, size_t size);
bool   search_indexing(void);
/* The status bar's two lines. */
void   status_left(char *out, size_t size);
void   status_right(char *out, size_t size);
/* ui.c: the two windows' views, and ids the update needs. */
void   search_view(kui_ui *ui, const void *state, void *user);
kui_id ui_field_id(void);
kui_id ui_list_id(void);
extern const char *const menu_labels[MENU_COUNT];

/* ---------------------------------------- the settings window (options.c) -- */

/* Open it (or bring it to the front), close it. */
void options_open(void);
void options_close(void);
/* Its view (kui_window_def.view) and its messages; true if m was its. */
void options_view(kui_ui *ui, const void *state, void *user);
bool options_update(const struct kui_msg *m);

/* The pictures and the window self-test (main.c). */
enum { SEARCH_SCENE_RESULTS, SEARCH_SCENE_MENU, SEARCH_SCENE_EMPTY, SEARCH_SCENE_OPTIONS,
       SEARCH_SCENE_FOLDERS, SEARCH_SCENE_COUNT };
int  search_scene(int which, struct gfx_surface *out);
int  search_window_selftest(void);

#endif
