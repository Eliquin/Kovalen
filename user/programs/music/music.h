/*
 * music.h - Music's window: what main.c, view.c and dialogs.c share.
 *
 * core.h is everything that has no window (decoders, engine, library,
 * queue). This adds the application on top of it:
 *
 *   main.c     the event loop, the commands (play, next, queue edits...),
 *              keyboard shortcuts, the command line, settings, and the
 *              glue between the queue and the engine
 *   view.c     the layout, drawing (sidebar, song table, album tiles,
 *              the now-playing bar, the visualiser, covers) and the
 *              pointer: what is under it, clicks, drags, the wheel
 *   dialogs.c  the right-click menu, Properties and the Library folders
 *              dialog
 *
 * ONE THREAD, NEVER BLOCKED. Kovalen programs have no threads, so the
 * loop interleaves everything in small slices: feed the sound driver and
 * decode a little ahead (player_pump, a few milliseconds), scan a little
 * of the library (library_scan_step, a time budget), draw what changed,
 * then wait for input with a timeout short enough to come back before
 * the driver's 0.7 s buffer runs dry. Decoding keeps seconds of sound in
 * the engine's ring, so even a slow redraw can't make the sound stutter.
 */
#ifndef MUSIC_H
#define MUSIC_H

#include "core.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/bmp.h"
#include "gfx/image.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "settings.h"
#include "look/look.h"

/* ------------------------------------------------------------- layout -- */

#define SIDE_W          212         /* the sidebar                           */
#define BAR_H           92          /* the now-playing bar at the bottom     */
#define HEADER_H        72          /* a view's title area                   */
#define MESSAGE_H       34
#define TABLE_HEAD_H    30
#define ROW_H           30
#define TILE_W          150
#define TILE_H          196
#define TILE_GAP        18
#define MUSIC_SCROLLBAR_EDGE_GAP 8
#define MUSIC_SCROLLBAR_LIST_GAP 4
#define NAV_ITEM_H      34
#define WINDOW_W_MIN    640
#define WINDOW_H_MIN    440

enum view { VIEW_SONGS, VIEW_ALBUMS, VIEW_ARTISTS, VIEW_FOLDERS, VIEW_QUEUE, VIEW_COUNT };

/* The song table's columns. */
enum column { COL_NUMBER, COL_TITLE, COL_ARTIST, COL_ALBUM, COL_YEAR, COL_TIME,
              COL_FORMAT, COL_COUNT };

/* Buttons and other things the pointer can be over. */
enum hit {
    HIT_NONE,
    HIT_SEARCH, HIT_NAV,                /* + index: a view                  */
    HIT_FOLDERS_BUTTON,
    HIT_PLAY_ALL, HIT_SHUFFLE_ALL, HIT_BACK, HIT_CLEAR_QUEUE,
    HIT_COLUMN,                         /* a heading (index: the column)    */
    HIT_ROW,                            /* index: the row                   */
    HIT_TILE,                           /* index: the group                 */
    HIT_SCROLLBAR,
    HIT_COVER, HIT_TITLE,
    HIT_SHUFFLE, HIT_PREV, HIT_PLAY, HIT_NEXT, HIT_REPEAT,
    HIT_SEEK, HIT_MUTE, HIT_VOLUME, HIT_VISUALISER,
};

struct layout {
    struct gfx_rect all, side, main, bar;
    struct gfx_rect search, folders_button, status;
    struct gfx_rect nav[VIEW_COUNT];
    struct gfx_rect header, play_all, shuffle_all, back, clear_queue;
    struct gfx_rect message;
    struct gfx_rect body;               /* the table or the tiles           */
    struct gfx_rect table_head;         /* empty for tiles                  */
    struct gfx_rect list;               /* the scrolling part               */
    int32_t col_x[COL_COUNT + 1];       /* column edges (col_w 0: hidden)   */
    int32_t col_w[COL_COUNT];
    int32_t tiles_per_row;
    struct gfx_rect scrollbar;
    /* The now-playing bar. */
    struct gfx_rect cover, title, artist;
    struct gfx_rect shuffle, prev, play, next, repeat;
    struct gfx_rect seek, time_now, time_total;
    struct gfx_rect visualiser, mute, volume;
};

/* -------------------------------------------------------------- state -- */

#define DIRTY_SIDE  (1u << 0)
#define DIRTY_MAIN  (1u << 1)
#define DIRTY_BAR   (1u << 2)
#define DIRTY_VIS   (1u << 3)       /* only the visualiser (the bar has it) */
#define DIRTY_ALL   (DIRTY_SIDE | DIRTY_MAIN | DIRTY_BAR)

#define SEARCH_MAX  96
#define MESSAGE_MAX 240
#define VIS_BARS    20

/* Covers, decoded and shrunk once, kept for the tiles and the bar. */
#define COVER_SIZE  128
#define COVER_SLOTS 40
#define COVER_FILE_MAX (8u * 1024 * 1024)

struct cover_slot {
    uint32_t song_id;               /* 0: free                               */
    bool     failed;                /* not a picture we can show             */
    uint64_t used;                  /* for evicting the oldest               */
    struct gfx_surface image;       /* COVER_SIZE square                     */
};

/* Menu actions. */
enum action {
    ACT_PLAY, ACT_PLAY_NEXT, ACT_ADD_TO_QUEUE, ACT_OPEN_LOCATION, ACT_PROPERTIES,
    ACT_REMOVE_FROM_QUEUE, ACT_MOVE_UP, ACT_MOVE_DOWN, ACT_CLEAR_QUEUE,
    ACT_PLAY_GROUP, ACT_SHUFFLE_GROUP, ACT_QUEUE_GROUP, ACT_PLAY_GROUP_NEXT,
    ACT_COUNT
};

#define MENU_ITEMS_MAX 12
struct menu_item {
    const char *label;              /* NULL: a separator                    */
    const char *shortcut;
    enum action action;
    bool enabled;
};

struct app {
    struct wm_window *window;
    bool visible, focused, quit;
    struct settings *prefs;

    struct library    lib;
    uint64_t          scan_ui_ms;    /* scanning: next status redraw (10 Hz) */

    struct play_queue queue;
    struct player     player;
    bool              have_player;      /* player_init worked               */

    /* What is shown. */
    enum view view;
    long      group_open;               /* drill-down: index in groups, -1  */
    char      group_name[TAG_TEXT_MAX * 2];   /* ...found again by name     */
    struct group *groups;
    size_t    group_count;
    uint32_t  groups_version;           /* lib.version they were made from  */
    enum view groups_view;
    size_t   *tiles;                    /* group indexes passing the search */
    size_t    tile_count;

    uint32_t *rows;                     /* song indexes, or queue positions */
    size_t    row_count, row_capacity;
    uint32_t  rows_version;             /* lib.version ... when made        */
    uint32_t  rows_queue_version;
    bool      rows_stale;               /* the view, search or sort changed */
    uint64_t  rows_made_ms;
    enum sort_column sort;
    bool      descending;
    char      search[SEARCH_MAX];
    size_t    search_length;
    bool      search_focused;

    long      selected;                 /* row (or tile), -1 = none         */
    long      hover;                    /* row or tile under the pointer    */
    int64_t   scroll;                   /* pixels                           */
    struct look_scrollbar sb;
    enum hit  hot;                      /* the button under the pointer     */
    int       hot_index;
    enum hit  pressed;                  /* a button held down               */
    int32_t   scroll_grab;              /* dragging the thumb: where on it  */
    uint64_t  last_click_ms;
    long      last_click_row;
    /* Dragging a queue row to reorder it. */
    long      drag_row;                 /* -1: none                         */
    int32_t   drag_start_y;
    bool      dragging;
    long      drop_row;
    /* The seek bar and the volume, while dragged. */
    bool      seek_dragging;
    uint32_t  seek_permille;
    bool      volume_dragging;

    /* Sound. */
    bool      no_device;
    uint32_t  volume;                   /* 0..100                           */
    bool      muted;
    uint64_t  audio_checked_ms;
    long      decode_index;             /* queue position the engine decodes */
    uint32_t  resume_ms;                /* stopped: Play starts here        */
    bool      ended;                    /* played to the end                */
    uint64_t  shown_position;           /* last drawn, in seconds           */

    /* Covers. */
    struct cover_slot covers[COVER_SLOTS];
    uint64_t  cover_clock;
    unsigned  cover_loads;              /* this frame (a budget)            */
    bool      covers_pending;

    /* The visualiser. */
    bool      visualiser;
    uint8_t   vis_level[VIS_BARS];      /* 0..255                           */
    uint64_t  vis_next_ms;

    /* Messages (a strip above the list). */
    char      message[MESSAGE_MAX];
    bool      message_error;
    uint64_t  message_until;

    /* Notifications on a new song. */
    bool      notify;
    uint64_t  notified_ms;

    /* Programs we started (Files): reaped so they don't linger. */
    int64_t   children[8];
    size_t    child_count;

    /* Settings remembered. */
    char      last_folder[MUSIC_PATH_MAX];
    char      home[MUSIC_PATH_MAX];

    unsigned  dirty;
    uint64_t  draw_us;

    /* A reference scene (scenes.c): drawn headless into scene_surface,
     * from a made-up library, with no desktop asked anything. */
    bool      scene;
    struct gfx_surface *scene_surface;
};

extern struct app app;

/* main.c */
void app_invalidate(unsigned what);
void app_message(bool error, const char *format, ...) __attribute__((format(printf, 2, 3)));
void app_set_view(enum view v);
void app_refresh_rows(bool force);
const struct song *row_song(long row);
long  row_song_index(long row);
const struct song *current_song(void);
void  cmd_play_row(long row);
void  cmd_play_pause(void);
void  cmd_next(void);
void  cmd_prev(void);
void  cmd_seek_ms(uint64_t ms);
void  cmd_seek_by(int64_t delta_ms);
void  cmd_set_volume(int volume);
void  cmd_toggle_mute(void);
void  cmd_toggle_shuffle(void);
void  cmd_cycle_repeat(void);
void  cmd_sort(enum column c);
void  cmd_open_group(long tile);
void  cmd_back(void);
void  cmd_play_all(bool shuffle);
void  cmd_clear_queue(void);
void  cmd_queue_move(long from, long to);
void  do_action(enum action a, long row);
void  library_folders_changed(void);
int   add_library_folder(const char *path);
void  playback_message_for(const struct song *s, int err, char *out, size_t size);
bool  song_can_play(const struct song *s, char *why, size_t size);
uint64_t now_ms(void);
/* The surface drawn into: the window's, or a scene's (NULL: none). */
struct gfx_surface *app_surface(void);
/* No desktop (a scene says there is one, so its pictures don't depend on
 * where the self-test runs). */
bool  app_standalone(void);

/* scenes.c: the window drawn headless in a fixed state, for the
 * reference pictures (selftest.c hashes them; TK7). */
enum music_scene {
    MUSIC_SCENE_SONGS, MUSIC_SCENE_ALBUMS, MUSIC_SCENE_QUEUE_MENU,
    MUSIC_SCENE_PROPERTIES, MUSIC_SCENE_FOLDERS, MUSIC_SCENE_COUNT
};
#define MUSIC_SCENE_W 1040
#define MUSIC_SCENE_H 680
/* 0 and *out (its pixels the caller's to free), or a negative error. */
int   music_scene(int which, struct gfx_surface *out);

/* view.c */
void layout_compute(const struct gfx_surface *s, struct layout *l);
void view_draw(struct gfx_surface *s, const struct layout *l, unsigned dirty);
void view_pointer(const struct input_event *e);
void view_scroll_to_row(long row);
void view_update_visualiser(void);
long view_page_rows(void);
void covers_free(void);
const struct gfx_surface *cover_for(const struct song *s);
void draw_cover_or_initials(struct gfx_surface *s, struct gfx_rect r, const struct song *song,
                            const char *name, int32_t radius);

/* dialogs.c */
bool menu_is_open(void);
void menu_open_for_row(long row, int32_t x, int32_t y);
void menu_open_for_tile(long tile, int32_t x, int32_t y);
void menu_close(void);
void menu_draw(struct gfx_surface *s);
bool menu_pointer(const struct input_event *e);
bool menu_key(const struct input_event *e);
bool dialog_is_open(void);
void dialog_properties(long row);
void dialog_folders(void);
void dialog_close(void);
void dialog_draw(struct gfx_surface *s, const struct layout *l);
void dialog_pointer(const struct input_event *e);
void dialog_key(const struct input_event *e);
void dialog_refresh(void);

#endif
