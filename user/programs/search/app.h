/*
 * app.h - what the window's parts share (main.c, prefs.c, columns.c,
 * tray.c, options.c). The index and the searches are search.h's.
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
/* The menu as it is now: indexing or not, and the status line. */
void tray_menu_items(struct wm_tray_menu_item *items, bool indexing, const char *status);
/* Put Search's icon in the tray (or update it) / take it away. */
int  tray_show(const char *tooltip, bool indexing, const char *status);
void tray_hide(void);
bool tray_shown(void);
/* Is there a tray to go to? (Both layouts have one: the Pantheon panel's
 * chevron, the Classic taskbar's next to its clock.) */
bool tray_available(void);

/* ---------------------------------------- the settings window (options.c) -- */

struct options_hooks {
    void (*changed)(bool index_changed);    /* a setting was changed and saved */
    void (*index_now)(void);
    void (*status)(char *out, size_t size); /* "Indexed 2 hours ago - ..." */
    bool (*indexing)(void);
};
/* Open it (or bring it to the front). */
void options_open(struct search_prefs *p, struct settings *s, const struct options_hooks *hooks);
void options_close(void);
bool options_is_open(void);
/* Its events; true if the event was the settings window's. */
bool options_event(const struct wm_event *e);
/* Redraw if open (the status line changes while indexing). */
void options_refresh(void);
/* The settings window drawn headless (page 0 General, 1 Folders) into a
 * new surface whose pixels the caller frees. */
int  options_scene(int page, struct search_prefs *p, const struct options_hooks *hooks,
                   struct gfx_surface *out);

/* main.c: the window drawn headless for the reference pictures, into a
 * new surface whose pixels the caller frees. 0, or -ENOMEM. */
enum { SEARCH_SCENE_RESULTS, SEARCH_SCENE_MENU, SEARCH_SCENE_EMPTY, SEARCH_SCENE_OPTIONS,
       SEARCH_SCENE_FOLDERS, SEARCH_SCENE_COUNT };
int  search_scene(int which, struct gfx_surface *out);

#endif
