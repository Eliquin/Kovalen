/*
 * music.h - Music's window on Kovalen UI (kui): what its files share.
 *
 * core.h is everything that has no window (decoders, engine, library,
 * queue). This adds the application on top of it, in the toolkit's
 * declarative pattern (docs/TOOLKIT.md section 5): one state, `app`, a
 * view that describes the window from it, and an update that changes it
 * for each message.
 *
 *   main.c      the update: every message, key and timer, the program's
 *               life (settings, the command line, the tray, the title)
 *   commands.c  what the person can ask for (play, next, queue edits,
 *               sorting, the library's folders...) and the glue between
 *               the queue and the engine; the same calls for the pointer,
 *               the keys, the menus, the tray and agents (kui_act)
 *   ui.c        the view: sidebar, header, the song table or the tiles,
 *               the now-playing bar, the right-click menu and the dialogs
 *   art.c       what is drawn by Music itself (custom painters): the
 *               icons, the covers or initials, the playing mark, the
 *               visualiser, the transport buttons
 *   dialogs.c   Properties and Library folders: their state and actions
 *   listcmds.c  playlists in the window: the Playlists page, New, Rename,
 *               Delete (asked, person only), Add to playlist, the queue
 *               kept between runs (the lists' file is playlist.c, core)
 *   scenes.c    the window headless: the reference pictures and the
 *               window self-test (a person's clicks and keys, as messages)
 *
 * ONE THREAD, AND THE SOUND FIRST. Kovalen programs keep their state on
 * one thread, so the engine is fed by a kui timer: every PUMP_MS while
 * playing, player_pump decodes a few milliseconds ahead and gives the
 * driver what it can take. The driver holds 0.7 s and the engine's ring
 * seconds more, so even a slow frame can't make the sound stutter; the
 * library is scanned the same way, a few milliseconds per timer tick.
 * Nothing else runs on a timer unless it shows something that changes:
 * the visualiser only while it plays, the message strip once.
 */
#ifndef MUSIC_H
#define MUSIC_H

#include "core.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "gfx/system.h"          /* gfx_surface_alloc */
#include "settings.h"
#include "kui/kui.h"

/* ------------------------------------------------------------- layout -- */
/* Points (pixels at 100%): the sizes of the window as it was before kui. */

#define SIDE_W          212         /* the sidebar                           */
#define BAR_H           92          /* the now-playing bar at the bottom     */
#define HEADER_H        72          /* a view's title area                   */
#define TABLE_HEAD_H    30
#define ROW_H           30
#define TILE_W          150
#define TILE_H          196
#define TILE_GAP        18
#define LIST_BAR_ROOM   24          /* right of the table and tiles: the scroll bar */
#define NAV_ITEM_H      34
#define WINDOW_W_MIN    640
#define WINDOW_H_MIN    440
#define WINDOW_W_DEFAULT 1040
#define WINDOW_H_DEFAULT 680

/* The library's scan, in slices of the tick (milliseconds): short while
 * music plays (the sound comes first), longer when nothing does. */
#define SCAN_SLICE_PLAYING_MS 8
#define SCAN_SLICE_MS         30

enum view { VIEW_SONGS, VIEW_ALBUMS, VIEW_ARTISTS, VIEW_FOLDERS, VIEW_QUEUE, VIEW_PLAYLISTS,
            VIEW_COUNT };

/* The song table's columns. */
enum column { COL_NUMBER, COL_TITLE, COL_ARTIST, COL_ALBUM, COL_YEAR, COL_TIME,
              COL_FORMAT, COL_COUNT };

/* The table's columns at a list width (points): x and width of each, 0
 * for a column left out (narrow windows drop Format, Year, then Album). */
struct columns {
    int32_t x[COL_COUNT + 1];
    int32_t w[COL_COUNT];
};
void columns_for(int32_t list_w, struct columns *c);
/* The same at the person's text size (per cent): the fixed columns and
 * the widths that drop columns grow with the text (K583). */
void columns_for_sized(int32_t list_w, uint32_t text_size, struct columns *c);

/* ------------------------------------------------------------ messages -- */

enum msg {
    MSG_NONE,
    MSG_KEYS,                   /* keys and typing no element used          */
    MSG_CLOSE,                  /* the window's X                           */
    MSG_SHOWN,                  /* in front of the person (1) or not (0)     */
    MSG_TICK,                   /* timer: feed the engine, scan, visualiser */
    MSG_HOUSE,                  /* timer: the volume set elsewhere, Files,
                                   a shutdown asked                         */
    MSG_FOCUS,                  /* timer: the list takes the keys          */
    MSG_COVERS,                 /* timer: the view loads more covers        */
    MSG_MESSAGE_GONE,           /* timer: the message strip's time is up     */
    MSG_MESSAGE_CLOSE,          /* its close button                         */
    MSG_SEEK_DONE,              /* timer: the seek bar was let go           */
    MSG_WIDTH,                  /* the main area's width (KUI_TELL_SIZE)     */
    MSG_HEIGHT,                 /* the window's height (KUI_TELL_SIZE)       */
    MSG_SEARCH,                 /* the search box                           */
    MSG_VIEW,                   /* a view in the sidebar (+ enum view)       */
    MSG_FOLDERS_BUTTON = MSG_VIEW + VIEW_COUNT,
    MSG_PLAY_ALL, MSG_SHUFFLE_ALL, MSG_BACK, MSG_CLEAR_QUEUE, MSG_UNDO,
    MSG_NEW_PLAYLIST, MSG_SAVE_QUEUE,  /* the header's buttons                 */
    MSG_DLG_NAME,               /* the name box of New/Rename/Save as        */
    MSG_DLG_OK,                 /* its Save or Create; Add to's Add          */
    MSG_DLG_LIST,               /* Add to playlist's list (value: index)     */
    MSG_DLG_DELETE,             /* Delete playlist's Delete (person only)    */
    MSG_SORT,                   /* a column's header (+ enum column)         */
    MSG_PICK = MSG_SORT + COL_COUNT,    /* the list: chosen, opened, menu    */
    MSG_NOW,                    /* the cover and title in the bar            */
    MSG_SHUFFLE, MSG_PREV, MSG_PLAY, MSG_NEXT, MSG_REPEAT,
    MSG_SEEK, MSG_MUTE, MSG_VOLUME, MSG_VISUALISER,
    MSG_MENU,                   /* the menu went away                       */
    MSG_ACTION,                 /* a menu item (value: enum action)          */
    MSG_DIALOG,                 /* a dialog went away (Esc)                  */
    MSG_DLG_DONE,               /* its Close or Done                        */
    MSG_DLG_ADD, MSG_DLG_FIELD, MSG_DLG_RESCAN, MSG_DLG_BROWSE, MSG_DLG_CHOSEN,
    MSG_DLG_REMOVE,             /* + a folder's index                       */
    MSG_DLG_SUGGEST = MSG_DLG_REMOVE + LIBRARY_MAX_FOLDERS,   /* + index     */
    MSG_TRAY = MSG_DLG_SUGGEST + 16,
    MSG_DROP,                   /* files dragged over the window (K542)     */
    MSG_MEDIA,                  /* the media island or a media key (K1310)  */
    MSG_COUNT
};
/* A tracked element's messages carry no value of the program's, so a queue
 * row's (dragged to reorder) and a tile's (one click opens it) say which
 * in the message number: the base + the row or tile. */
#define MSG_ROW_BASE    0x01000000u
#define MSG_INDEX_LIMIT 0x00FFFFFFu


/* Menu actions. */
enum action {
    ACT_PLAY, ACT_PLAY_NEXT, ACT_ADD_TO_QUEUE, ACT_OPEN_LOCATION, ACT_PROPERTIES,
    ACT_REMOVE_FROM_QUEUE, ACT_MOVE_UP, ACT_MOVE_DOWN, ACT_CLEAR_QUEUE,
    ACT_PLAY_GROUP, ACT_SHUFFLE_GROUP, ACT_QUEUE_GROUP, ACT_PLAY_GROUP_NEXT,
    ACT_ADD_TO_PLAYLIST, ACT_ADD_GROUP_TO_PLAYLIST, ACT_REMOVE_FROM_PLAYLIST,
    ACT_RENAME_PLAYLIST, ACT_DELETE_PLAYLIST,
    ACT_COUNT
};

/* -------------------------------------------------------------- state -- */

#define SEARCH_MAX  96
#define MESSAGE_MAX 240
/* K542: the most files one drop opens (the owner, 25 December 2026) */
#define MUSIC_DROP_MAX 1000
#define VIS_BARS    20
#define MENU_ITEMS_MAX 12

/* Covers, decoded and shrunk once, kept for the tiles and the bar. */
#define COVER_SIZE  128
#define COVER_SLOTS 96              /* a screenful of tiles and more     */
#define COVER_LOADS_PER_VIEW 2      /* files read per frame, at most     */
#define COVER_FILE_MAX (8u * 1024 * 1024)

struct cover_slot {
    uint32_t song_id;               /* 0: free                               */
    bool     failed;                /* not a picture we can show             */
    uint64_t used;                  /* for evicting the oldest               */
    struct gfx_surface image;       /* COVER_SIZE square                     */
};

struct menu_item {
    const char *label;              /* NULL: a separator                    */
    const char *shortcut;
    enum action action;
    bool enabled;
};

enum dialog_kind { DIALOG_NONE, DIALOG_PROPERTIES, DIALOG_FOLDERS, DIALOG_NAME, DIALOG_ADD_TO,
                   DIALOG_DELETE };
/* What the name dialog is for. */
enum name_for { NAME_NEW, NAME_RENAME, NAME_SAVE_QUEUE };
#define PROP_LINES   16
#define SUGGEST_MAX  10

struct app {
    kui_app *kui;
    struct settings *prefs;
    bool      scene;                    /* headless (scenes.c): no desktop  */
    bool      in_front;                 /* the person sees it (MSG_SHOWN)   */

    struct library    lib;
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
    uint32_t  list_generation;          /* a new list: back to its top      */
    enum sort_column sort;
    bool      descending;
    enum sort_column saved_sort;        /* while a group is open            */
    bool      saved_descending;
    char      search[SEARCH_MAX];
    size_t    search_length;
    uint64_t  header_ms;                /* the rows' total length, made once */
    size_t    library_songs;            /* the sidebar's totals, counted     */
    uint64_t  library_ms;               /* again when lib.version changes    */
    uint32_t  counted_version;
    bool      counted;

    long      selected;                 /* row (or tile), -1 = none         */
    int32_t   main_w;                   /* the main area, points (MSG_WIDTH) */
    int32_t   side_w;                   /* the sidebar: SIDE_W, more at a    */
                                        /* bigger text size (K583); 0 at first */
    int32_t   window_w, window_h;       /* the window, points (for settings) */
    /* Dragging a queue row to reorder it. */
    long      drag_row;                 /* -1: none                         */
    bool      dragging;
    long      drop_row;
    int32_t   drag_y;                   /* where it was pressed (pixels)    */
    /* The seek bar while it is moved: the place shown, sought when let go. */
    bool      seek_dragging;
    uint32_t  seek_permille;
    int       seek_timer;

    /* Sound. */
    bool      no_device;
    uint32_t  volume;                   /* Music's own (program) volume, 0..100 */
    bool      muted;                    /* Music's own mute, not the master's */
    bool      volume_pending;           /* set before Music had a stream: the
                                           kernel gets it once Music plays */
    uint64_t  audio_checked_ms;
    long      decode_index;             /* queue position the engine decodes */
    uint32_t  resume_ms;                /* stopped: Play starts here        */
    bool      ended;                    /* played to the end                */
    uint64_t  shown_position;           /* the second shown in the bar      */

    /* Timers running (their ids; 0: none). */
    int       tick_timer;
    uint32_t  tick_ms;                  /* the tick's period                */
    int       house_timer, message_timer, focus_timer, cover_timer;
    kui_id    focus_id;                 /* what MSG_FOCUS focuses (0: list)  */

    /* Covers. */
    struct cover_slot covers[COVER_SLOTS];
    uint64_t  cover_clock;
    uint64_t  view_stamp;               /* the views described so far        */
    int       cover_loads;              /* covers read in this view          */
    bool      covers_pending;           /* some waited for the next view     */

    /* The visualiser. */
    bool      visualiser;
    uint8_t   vis_level[VIS_BARS];      /* 0..255                           */

    /* Messages (an info bar above the list). */
    char      message[MESSAGE_MAX];
    bool      message_error;
    bool      drop_hint;                /* K542: the strip shows a drag's hint */

    /* Notifications on a new song. */
    bool      notify;
    uint64_t  notified_ms;

    /* The title and the tray icon, as last asked for. */
    char      title_shown[KUI_TITLE_MAX];
    char      tray_shown[KUI_TRAY_TIP_MAX];
    int       tray_menu_playing;        /* the menu says Pause (1), Play (0), -1 */
    /* the media session (K1310 step 3; commands.c update_media): what was
     * last told the desktop, so a SET goes only when something changed */
    bool      media_on;                 /* a session is up                  */
    uint8_t   media_state;
    uint32_t  media_track;              /* the song id told                 */
    uint32_t  media_position;           /* the position told, ...           */
    uint64_t  media_told_at;            /* ... at this uptime               */
    uint64_t  media_length;
    uint32_t  media_art_track;          /* the cover sent for (0: none yet) */
    bool      media_art_none;           /* that song has no cover: none sent */
    uint32_t  media_controls_done;      /* controls obeyed (the self-test)   */
    bool      media_retry;              /* told again at the housekeeping:
                                           a CLEAR the desktop was too busy
                                           for, a SET refused for its rate  */
    int       media_scene_err;          /* the scene's desktop answers this  */

    /* What Clear queue took away, for Undo (commands.c). */
    struct play_queue undo_queue;
    bool      undo_kept;
    bool      undo_playing;
    uint32_t  undo_position_ms;
    uint32_t  undo_version;             /* the queue's after the clear       */

    /* Programs we started (Files): reaped so they don't linger. */
    int64_t   children[8];
    size_t    child_count;

    /* The right-click menu. */
    bool      menu_open;
    bool      menu_tile;                /* for a tile (group), not a song   */
    long      menu_target;
    int32_t   menu_x, menu_y;
    uint32_t  menu_generation;          /* a new menu: kui forgets the old  */
    int       menu_count;
    struct menu_item menu[MENU_ITEMS_MAX];

    /* The dialog open (dialogs.c). */
    enum dialog_kind dialog;
    uint32_t  dialog_generation;        /* a new dialog: kui forgets the old */
    char      prop_title[TAG_TEXT_MAX];
    char      prop_label[PROP_LINES][24];
    char      prop_value[PROP_LINES][MUSIC_PATH_MAX];
    int       prop_lines;
    uint32_t  prop_song_id;
    char      field[MUSIC_PATH_MAX];    /* Library folders: the path typed  */
    char      suggest[SUGGEST_MAX][MUSIC_PATH_MAX];
    int       suggest_count;
    char      problem[160];

    /* Playlists (listcmds.c): the lists, the file they are kept in. */
    struct playlists playlists;
    bool      playlists_dirty;          /* changed since saved               */
    bool      playlists_unreadable;     /* the file couldn't be read: only a
                                           person's edit may replace it     */
    uint32_t  groups_lists_version;     /* playlists.version the tiles show  */
    uint32_t  rows_lists_version;       /* ...and the rows                   */
    enum name_for name_for;             /* the name dialog                   */
    long      name_target;              /* the playlist renamed or deleted   */
    char      name_field[PLAYLIST_NAME_MAX];
    uint32_t *pending_ids;              /* songs for Add to playlist (owned) */
    size_t    pending_count;
    long      add_choice;               /* the list chosen in Add to, -1     */

    /* Settings remembered. */
    char      last_folder[MUSIC_PATH_MAX];
    char      home[MUSIC_PATH_MAX];
    int32_t   width, height;            /* the window's, points             */
};

extern struct app app;

/* commands.c */
uint64_t now_ms(void);
bool  app_standalone(void);
void  app_message(bool error, const char *format, ...) __attribute__((format(printf, 2, 3)));
void  app_message_clear(void);
void  app_set_view(enum view v);
void  app_refresh_rows(bool force);
void  app_count_library(void);
void  utf8_trim(char *text);
void  tray_menu_chosen(long index);
bool  can_undo_clear(void);
bool  ordered_view(void);         /* rows are places: the queue, a playlist */
struct playlist *open_playlist(void);
/* K542: put songs at the end of the open playlist (Playlists page), saved,
 * with a message saying how many went in or which limit stopped them. */
void  playlist_fill_open(const uint32_t *ids, size_t count);
void  cmd_remove_row(long row);
void  cmd_row_move(long from, long to);
/* listcmds.c */
#define PLAYLISTS_PATH "/config/music-playlists.txt"
void  playlists_start(void);
void  playlists_store(void);
void  playlists_keep_queue(void);
bool  playlists_restore_queue(const char *resume_path);
size_t playlist_groups(struct group **out);
uint32_t *playlist_ids(size_t index, size_t *count);
void  cmd_new_playlist(void);
void  cmd_save_queue_as(void);
void  cmd_add_to_playlist(uint32_t *ids, size_t count);   /* takes ids */
void  cmd_rename_playlist(long index);
void  cmd_delete_playlist(long index);
bool  lists_dialog_update(const struct kui_msg *m);
void  lists_dialog_view(kui_ui *ui);
void  lists_dialog_closed(void);
void  cmd_undo_clear(void);
bool  showing_tiles(void);
long  item_count(void);
const struct song *row_song(long row);
long  row_song_index(long row);
const struct song *song_by_id(uint32_t id);
const struct song *current_song(void);
uint64_t current_length_ms(void);
uint64_t current_position_ms(void);
bool  row_is_current(long row);
bool  play_queue_index(long j, uint64_t start_ms, bool skip);
extern const struct player_next music_next_track;
void  cmd_play_row(long row);
void  cmd_play_pause(void);
void  cmd_next(void);
void  cmd_prev(void);
void  cmd_seek_ms(uint64_t ms);
void  cmd_seek_by(int64_t delta_ms);
void  cmd_set_volume(int volume);   /* Music's own volume, never the master */
/* While Music plays with a volume set before it had a stream: hand it to
 * the kernel (each tick, until it took it). */
void  music_volume_pump(void);
void  cmd_toggle_mute(void);
void  cmd_toggle_shuffle(void);
void  cmd_cycle_repeat(void);
void  cmd_sort(enum column c);
void  cmd_open_group(long tile);
void  cmd_back(void);
void  cmd_play_all(bool shuffle);
void  cmd_clear_queue(void);
void  cmd_queue_move(long from, long to);
void  cmd_queue_remove_row(long row);
void  cmd_search(const char *text, size_t length);
void  cmd_show_current(void);
void  do_action(enum action a, long row);
void  check_audio(void);
void  engine_pump(void);
void  scan_step(uint32_t budget_ms);
void  reap_children(void);
void  library_folders_changed(void);
int   add_library_folder(const char *path);
void  playback_message_for(const struct song *s, int err, char *out, size_t size);
bool  song_can_play(const struct song *s, char *why, size_t size);
void  update_title(void);
void  update_tray(void);
/* The media session (K1310 step 3): told to the desktop at each change
 * (update_tray calls it), and a control from the media island or a media
 * key obeyed. */
void  update_media(void);
void  media_control(const struct kui_msg *m);
void  menu_open_for_row(long row, int32_t x, int32_t y);
void  menu_open_for_tile(long tile, int32_t x, int32_t y);
void  menu_close(void);

/* ui.c */
void  music_view(kui_ui *ui, const void *state, void *user);
kui_id ui_list_id(void);
kui_id ui_search_id(void);
kui_id ui_view_id(int view);
kui_id ui_bar_id(const char *key);    /* "play", "seek", "volume", "mute"... */
int   ui_setup(kui_ui *ui);         /* the app's templates                */

/* art.c */
enum icon { ICON_PLAY, ICON_PAUSE, ICON_PREV, ICON_NEXT, ICON_SPEAKER, ICON_NOTE, ICON_FOLDER,
            ICON_PERSON, ICON_DISC, ICON_LIST, ICON_PLAYLIST, ICON_COUNT };
void  icon_draw(struct gfx_surface *s, enum icon which, int32_t x, int32_t y, int32_t size,
                uint32_t color);
int   icon_surface(enum icon which, int32_t size, struct gfx_surface *out);
void  icons_free(void);
void  draw_shuffle(struct gfx_surface *s, struct gfx_rect r, uint32_t color, uint32_t scale);
/* Pictures for kui's image elements (white shapes kui colours), made at
 * the window's scale and kept; their version for .image_version. */
const struct gfx_surface *nav_icon(enum view v);
const struct gfx_surface *folder_icon(void);
const struct gfx_surface *button_icon(bool shuffle);
const struct gfx_surface *big_note_icon(void);
uint64_t icons_version(void);
void  covers_free(void);
const struct gfx_surface *cover_for(const struct song *s);
const struct gfx_surface *cover_loaded(const struct song *s);
bool  visualiser_update(void);      /* true: the levels changed */

/* What a picture painter shows, copied in the view (art.c's painters run
 * when kui paints, later). */
enum { ART_COVER, ART_ARTIST, ART_FOLDER };
struct art_ref {
    uint32_t song_id;               /* 0: none                               */
    const struct gfx_surface *cover;    /* NULL: the initials                 */
    uint32_t cover_id;
    uint8_t  kind;                  /* ART_...                               */
    int32_t  radius;                /* points                                */
    char     name[TAG_TEXT_MAX * 2];    /* the initials and their colour     */
    char     text[TAG_TEXT_MAX * 2];
    char     sub[TAG_TEXT_MAX * 2 + 8];
};
struct mark_ref {
    uint8_t  height[3];
    uint32_t color;
};
enum bar_painter { BP_SHUFFLE, BP_PREV, BP_PLAY, BP_NEXT, BP_REPEAT, BP_MUTE, BP_VIS, BP_LOGO,
                   BAR_PAINTERS };
const struct kui_painter *bar_painter(enum bar_painter which);
void  art_painter(struct kui_painter *p, struct art_ref *ref);
void  now_painter(struct kui_painter *p, struct art_ref *ref);
void  mark_painter(struct kui_painter *p, struct mark_ref *m, bool playing, uint32_t color);

/* dialogs.c */
void  dialog_properties(long row);
void  dialog_folders(void);
void  dialog_close(void);
void  dialog_refresh(void);
bool  dialog_update(const struct kui_msg *m);
void  dialog_view(kui_ui *ui, struct art_ref *ref, struct kui_painter *painter);

/* scenes.c */
enum music_scene {
    MUSIC_SCENE_SONGS, MUSIC_SCENE_ALBUMS, MUSIC_SCENE_QUEUE_MENU,
    MUSIC_SCENE_PROPERTIES, MUSIC_SCENE_FOLDERS,
    MUSIC_SCENE_SONGS_TEXT_150,         /* the songs at 150% text (K583) */
    MUSIC_SCENE_COUNT
};
#define MUSIC_SCENE_W 1040
#define MUSIC_SCENE_H 680
/* 0 and *out (its pixels the caller's to free), or a negative error. */
int   music_scene(int which, struct gfx_surface *out);
/* The headless app the scenes and the window self-test use: made up from
 * the scene's library and queue (scene_open), stepped as kui_run would
 * (scene_step: time, messages, a frame; painted when s is given), given
 * input (scene_event: a kui_event of `kind` at the clock), and closed. */
int   scene_open(kui_app **out);
/* ... with `extra` made-up songs too (two to an album, thirty artists):
 * the views scroll (the scrolling self-test). */
int   scene_open_big(kui_app **out, unsigned extra);
/* K682: `lists` made-up playlists in the open scene (the first holds the
 * whole library, the others three songs each). 0 or the first error. */
int   scene_playlists(unsigned lists);
void  scene_step(kui_app *a, uint64_t *clock, struct gfx_surface *s);
uint32_t scene_event(kui_app *a, uint32_t kind, uint32_t key, uint32_t mods, int32_t x,
                     int32_t y, uint64_t *clock);
bool  scene_center(kui_app *a, kui_id id, int32_t *x, int32_t *y);
long  scene_row_titled(const char *title);
void  scene_changed(kui_app *a);
void  scene_close(kui_app *a);

/* main.c */
struct kui_app_def music_app_def(void);
void  arm_timers(void);
void  focus_list_soon(void);
void  focus_soon(kui_id id);      /* 0: the list */
void  music_update(kui_app *a, void *state, const struct kui_msg *m, void *user);
void  app_reset(void);
void  app_free(void);

#endif
