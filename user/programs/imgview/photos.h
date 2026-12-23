/*
 * photos.h - Photos (the program is still called imgview): what its files
 * share.
 *
 * Photos shows the pictures of a folder one at a time, the way the
 * Windows 10 Photos app does: a dark window that is all picture, a tool
 * bar that appears when the mouse moves, arrows at the edges, zoom and
 * pan, rotate, an information pane, a filmstrip and a grid of the whole
 * folder, a slideshow, animated GIFs.
 *
 * HOW IT IS BUILT
 *   folder.c   the folder's pictures, sorted like Files sorts them, and
 *              the navigation rules (next, previous, first, last)
 *   view.c     zoom and pan arithmetic: fit, zoom around a point, the
 *              user's rotation and mirroring (no drawing: tested alone)
 *   render.c   draws a decoded picture through the view: a mipmap level
 *              chosen for the zoom, then bilinear filtering (nearest
 *              above 300 %), in any of the 8 orientations
 *   worker.c   `imgview --worker`: a helper PROCESS that reads and
 *              decodes pictures, so the window never waits for a decoder
 *              and a broken file can at worst crash the helper
 *   loader.c   the window's side of the helpers: requests, the shared
 *              memory the pictures come back in, the cache of decoded
 *              pictures and thumbnails, preloading the neighbours
 *   anim.c     animated GIF playback
 *   ui.c       drawing the window: tool bar, arrows, info pane,
 *              filmstrip, grid, menus, dialogs
 *   actions.c  copy, open with Paint, set as background, delete, save
 *              the rotation ...
 *   main.c     arguments, settings, the event loop, keys and the mouse
 *   selftest.c `imgview --selftest` and `imgview --bench`
 */
#ifndef PHOTOS_H
#define PHOTOS_H

#include "kovalen.h"
#include "settings.h"
#include "clipboard.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "gfx/gif.h"
#include "gfx/bmp.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "look/look.h"

#define APP_NAME "Photos"

/* ============================================================ folder.c == */

#define FOLDER_MAX_FILES 20000

struct folder {
    char   path[FILE_PATH_MAX];     /* "/disk/photos" (no trailing '/')    */
    char **names;                   /* sorted, each malloc'd                */
    int    count, capacity;
};

/* Is this a picture Photos opens (.bmp .png .jpg .jpeg .gif, any case)? */
bool photo_extension(const char *name);

/* Natural order, the one Files uses: "img2" before "img10", case ignored. */
int  photo_name_compare(const char *a, const char *b);

/* Read the pictures of folder `path` (sorted). 0 or -errno. */
int  folder_read(struct folder *f, const char *path);
void folder_free(struct folder *f);
/* Index of `name`, or -1. */
int  folder_find(const struct folder *f, const char *name);
/* The full path of picture i. */
void folder_path(const struct folder *f, int i, char *out, size_t size);
/* Take picture i out of the list (it was deleted). */
void folder_remove(struct folder *f, int i);
/* Add `name` in its sorted place (for a picture opened alone); returns
 * its index or -1 when out of memory. */
int  folder_insert(struct folder *f, const char *name);

/* Split "/a/b/c.png" into "/a/b" and "c.png". false if it has no name. */
bool path_split(const char *path, char *folder, size_t folder_size, const char **name);
/* The text after the last '/'. */
const char *path_name(const char *path);

/* Where `by` steps from `current` lead in a list of `count`: wrapping
 * around the ends or stopping there. -1 when there is nowhere to go. */
int  nav_step(int current, int count, int by, bool wrap);

/* ============================================================== view.c == */

/*
 * The user's turn of the picture, on top of what the file's camera data
 * already did: `quarter` turns clockwise (0-3), after mirroring left to
 * right when `mirror` is set.
 */
struct turn {
    uint8_t quarter;
    bool    mirror;
};

/* Source point = a*x + b*y + c, d*x + e*y + f for screen point (x, y). */
struct affine {
    double a, b, c, d, e, f;
};

struct view {
    int32_t image_w, image_h;       /* the decoded picture (level 0)        */
    struct turn turn;
    int32_t area_w, area_h;         /* where it is shown                    */
    double  scale;                  /* screen pixels per picture pixel      */
    double  cx, cy;                 /* the shown picture's point at the
                                       area's middle (turned coordinates)   */
    bool    fitted;                 /* follow the window's size             */
};

#define VIEW_SCALE_MAX 32.0         /* 3200 %                               */

void   view_init(struct view *v, int32_t image_w, int32_t image_h, int32_t area_w,
                 int32_t area_h);
/* The picture's size as shown (width and height swapped when turned a
 * quarter). */
void   view_shown_size(const struct view *v, double *w, double *h);
/* The scale that fits the whole picture (never above 100 %). */
double view_fit_scale(const struct view *v);
double view_min_scale(const struct view *v);
void   view_fit(struct view *v);
/* Zoom to `scale`, keeping the picture point under area point (px, py)
 * where it is. */
void   view_zoom_at(struct view *v, double scale, double px, double py);
void   view_pan(struct view *v, double dx, double dy);
void   view_resize(struct view *v, int32_t area_w, int32_t area_h);
void   view_turn(struct view *v, int quarters, bool mirror);
/* Is all of the picture visible (nothing to pan)? */
bool   view_all_visible(const struct view *v);
/* Area point -> picture pixel (level 0, untouched orientation). */
void   view_affine(const struct view *v, struct affine *out);
void   view_to_picture(const struct view *v, double x, double y, double *px, double *py);
/* Where the picture lands in the area (may stick out of it). */
void   view_picture_box(const struct view *v, double *x, double *y, double *w, double *h);
/* The zoom slider: scale <-> 0..1000, logarithmic. */
uint32_t view_scale_to_permille(const struct view *v, double scale);
double   view_permille_to_scale(const struct view *v, uint32_t permille);
/* The next zoom step in or out (+1 / -1). */
double   view_step_scale(const struct view *v, int direction);
/* Compose turns: first a, then b. */
struct turn turn_then(struct turn a, struct turn b);
bool turn_is_none(struct turn t);
/* The EXIF orientation number (1-8) of a turn. */
int  turn_orientation(struct turn t);

/* ============================================================ render.c == */

#define PICTURE_LEVELS 14

/* One size of a picture: rows can live in different memory blocks. */
struct level {
    int32_t width, height;
    const uint32_t *const *rows;
};

/* A decoded picture as the window holds it. */
struct picture {
    struct gfx_image_info info;
    struct gfx_exif exif;
    uint64_t file_size;
    int64_t  modified;
    int      level_count;
    struct level level[PICTURE_LEVELS];
    bool     has_alpha;
    /* the memory (loader.c owns it) */
    void   **blocks;
    int      block_count;
    size_t   bytes;
    const uint32_t **row_table;
};

enum render_quality { RENDER_FAST, RENDER_SMOOTH };

/* Draw the picture through the view into `area` of s (only within s's
 * clip). Transparent parts over a checkerboard. */
void render_picture(struct gfx_surface *s, struct gfx_rect area, const struct picture *p,
                    const struct view *v, enum render_quality quality);
/* Draw a plain surface (a thumbnail) through a view - for previews. */
void render_surface(struct gfx_surface *s, struct gfx_rect area, const struct gfx_surface *src,
                    const struct view *v, enum render_quality quality);
/* Which mipmap level a scale uses. */
int  render_level_for(const struct picture *p, double scale);
/* Build a level table over one surface (no copy). */
void picture_from_surface(struct picture *p, const struct gfx_surface *s,
                          const uint32_t **rows);

/* =========================================================== worker.c == */

/* The messages between the window and its helpers. Every message is at
 * most PORT_MESSAGE_MAX bytes and starts with `kind`. */
enum message_kind {
    MSG_HELLO = 0x50480001,         /* helper -> window: here is my port    */
    MSG_REQUEST,                    /* window -> helper: decode this        */
    MSG_SIZE,                       /* helper -> window: it is this big     */
    MSG_BLOCK,                      /* window -> helper: memory for it      */
    MSG_PROGRESS,                   /* helper -> window: how far            */
    MSG_DONE,                       /* helper -> window: finished (status)  */
    MSG_CANCEL,                     /* window -> helper: no longer wanted   */
};

enum request_kind {
    REQUEST_FULL,                   /* the whole picture + its mipmaps      */
    REQUEST_SCALED,                 /* at most max_w x max_h (thumbnails)   */
};

#define REQUEST_PATH_MAX 220

struct msg_request {
    uint32_t kind, id;
    uint32_t request;               /* enum request_kind                    */
    int32_t  max_w, max_h;
    uint32_t reserved;
    char     path[REQUEST_PATH_MAX]; /* longer: in an attached page        */
};

struct msg_size {
    uint32_t kind, id;
    int32_t  status;                /* 0, a GFX_IMAGE_* error, or -errno-1000 */
    uint32_t format;
    int32_t  width, height;         /* the picture (upright)                */
    int32_t  out_w, out_h;          /* what will come back                  */
    uint32_t blocks;                /* how many blocks to send              */
    uint32_t reserved;
};

struct msg_block {
    uint32_t kind, id;
    uint32_t index, count;
};

struct msg_progress {
    uint32_t kind, id;
    uint32_t permille;
};

struct msg_done {
    uint32_t kind, id;
    int32_t  status;
};

/* File errors travel as (-errno - 1000) so they can't be mistaken for a
 * GFX_IMAGE_* code. */
#define STATUS_FILE_ERROR(e)  ((e) - 1000)
#define STATUS_IS_FILE(s)     ((s) <= -1000)
#define STATUS_ERRNO(s)       ((s) + 1000)

/*
 * THE MEMORY A PICTURE COMES BACK IN
 * The window makes the shared memory (it decides how much it can spare,
 * and knows every size: nothing the helper says can make it read out of
 * bounds). Block 0 starts with a result_header page, then levels 1, 2,
 * ... (each half the size of the one before) and, when it fits, level 0.
 * A level 0 over LAYOUT_BAND_BYTES is cut into bands of rows, one block
 * each (blocks 1..n): one shared memory object is at most 64 MB.
 */
#define LAYOUT_BAND_BYTES (48u << 20)
#define LAYOUT_MAX_BLOCKS 8
#define RESULT_MAGIC      0x50484F54u

struct layout_level {
    int32_t  width, height;
    uint32_t block;                 /* where row 0 is                       */
    uint64_t offset;                /* ... bytes into that block            */
    int32_t  band_rows;             /* rows per block (0: all in one)       */
};

struct layout {
    int      level_count;
    struct layout_level level[PICTURE_LEVELS];
    int      block_count;
    uint64_t block_bytes[LAYOUT_MAX_BLOCKS];
    uint64_t total;
};

/* What the helper writes at the start of block 0 (the window copies it
 * and checks every field). */
struct result_header {
    uint32_t magic;
    uint32_t id;
    struct gfx_image_info info;
    struct gfx_exif exif;
    uint64_t file_size;
    int64_t  modified;
    uint32_t has_alpha;
};

#define RESULT_HEADER_BYTES 4096

/* The layout of a picture of w x h; `mipmaps` false: level 0 only. false
 * if it can't be made (too big). The same function runs on both sides. */
bool layout_make(int32_t w, int32_t h, bool mipmaps, struct layout *out);
/* A pointer to row y of level l, given the mapped blocks. */
uint32_t *layout_row(const struct layout *lay, void *const *blocks, int l, int32_t y);

int worker_main(const char *port_name);

/* =========================================================== loader.c == */

enum entry_state {
    ENTRY_EMPTY,                    /* nothing asked                        */
    ENTRY_WAITING,                  /* queued                               */
    ENTRY_LOADING,                  /* a helper works on it                 */
    ENTRY_READY,
    ENTRY_FAILED,
};

/* Ready pictures, by folder index. */
struct cache_entry {
    int      index;                 /* -1: free slot                        */
    char     path[FILE_PATH_MAX];
    enum entry_state state;
    int32_t  status;                /* why it failed                        */
    uint32_t format;
    int32_t  width, height;         /* known from MSG_SIZE                  */
    uint32_t permille;              /* progress                             */
    struct picture picture;         /* READY                                */
    struct layout layout;
    uint64_t used;                  /* for eviction                         */
};

#define CACHE_SLOTS 7

void loader_init(const char *self_name);
void loader_shutdown(void);
/* The handles the event loop must also wait on (count returned). */
size_t loader_wait_handles(int *out, size_t max);
/* Something arrived or a helper died: deal with it. True if anything
 * the window shows changed. */
bool loader_poll(void);
/* Periodic upkeep (timeouts, slow helpers). Returns ms until the next
 * call is needed, or TIMEOUT_FOREVER. */
uint64_t loader_tick(void);

/* The folder changed (or a new one): forget everything about it. */
void loader_set_folder(const struct folder *f);
/* Picture i was removed from the folder: renumber. */
void loader_removed(int index);
/* The one shown, and the window size for its preview. Starts the work. */
void loader_set_current(int index, int32_t area_w, int32_t area_h);
/* The decoded picture i, or NULL (*state says why). */
const struct cache_entry *loader_entry(int index);
/* Throw away a decoded picture (it changed on disk). */
void loader_forget(int index);
/* A thumbnail (at most THUMB_SIZE square) or a preview, or NULL. Asking
 * for one queues it; `priority` lower = sooner. */
#define THUMB_SIZE 160
const struct gfx_surface *loader_thumb(int index, int priority);
const struct gfx_surface *loader_preview(int index);
bool loader_thumb_failed(int index);
/* Thumbnails no longer on screen may be dropped first. */
void loader_thumbs_visible(int first, int last);
/* Memory now in use, and the budget. */
void loader_memory(uint64_t *pictures, uint64_t *thumbs, uint64_t *budget);
/* For the self-test: how many helpers were (re)started. */
int  loader_spawn_count(void);
/* A one-off synchronous decode in this process (self-test, small use). */

/* Scenes (the reference pictures, the window's self-test): no helpers;
 * the scene puts in decoded pictures, thumbnails and failures itself.
 * loader_scene_begin replaces loader_init; loader_shutdown ends it. */
void loader_scene_begin(void);
int  loader_scene_picture(int index, const struct gfx_surface *src,
                          const struct gfx_image_info *info, const struct gfx_exif *exif,
                          uint64_t file_size, int64_t modified);
int  loader_scene_thumb(int index, const struct gfx_surface *src, bool failed);
int  loader_scene_fail(int index, int32_t status, uint32_t format);

/* The pure cache rules (selftest.c tests them alone). Which indexes to
 * keep decoded around `current`, nearest first, within `budget` bytes
 * when each costs bytes_of(i). Returns how many were written to out. */
int  cache_plan(int current, int count, bool wrap, uint64_t budget,
                uint64_t (*bytes_of)(void *ctx, int index), void *ctx, int *out, int max);

/* ============================================================= anim.c == */

struct anim {
    bool     active;
    struct gfx_gif gif;
    uint8_t *data;                  /* the file (memory_unmap)              */
    size_t   size;
    uint64_t next_ms;               /* uptime of the next frame             */
    bool     paused;
    int      index;                 /* folder index it belongs to           */
};

/* Start playing picture `index` from `path` if it is an animated GIF that
 * is small enough to play here. false otherwise (shown still). */
bool anim_start(struct anim *a, int index, const char *path);
void anim_stop(struct anim *a);
/* Time for the next frame? Advances and returns true if so. */
bool anim_tick(struct anim *a, uint64_t now);
/* ms until the next frame (TIMEOUT_FOREVER when not playing). */
uint64_t anim_wait(const struct anim *a, uint64_t now);

#define ANIM_MAX_FILE   (16u << 20)
#define ANIM_MAX_PIXELS (4u << 20)

/* ============================================================ actions.c == */

/* Each returns true on success; on failure `message` says why in a
 * sentence (also on success, sometimes, what was done). */
bool action_copy_image(const struct picture *p, struct turn t, char *message, size_t size);
bool action_set_background(const struct picture *p, struct turn t, char *message, size_t size);
bool action_delete(const char *path, char *message, size_t size);
bool action_save_turn(const char *path, const struct picture *p, struct turn t, char *saved_as,
                      size_t saved_size, char *message, size_t size);
/* For the self-test: make step N of action_save_turn fail (1 = the sync of
 * the new file, 2 = the replace that puts it in place; 0 = none). */
extern int photos_save_fail_step;
bool action_spawn(const char *program, const char *option, const char *argument, char *message,
                  size_t size);
void action_reap_children(void);
/* Make a surface of the picture turned by t (level `l`). */
int  picture_turned_copy(const struct picture *p, int l, struct turn t, struct gfx_surface *out);
/* A friendly sentence for a load failure. */
void describe_failure(const char *name, int32_t status, uint32_t format, char *out, size_t size);
/* "3.2 MB" */
void format_bytes(uint64_t bytes, char *out, size_t size);

/* ========================================================= selftest.c == */

int photos_selftest(bool big);
int photos_save_only(const char *path, const char *number);
int photos_bench(void);

/* scene.c: the made-up Pictures folder of the reference pictures. */
int  photos_scene_count(void);
int  photos_scene_fill(struct folder *f, int current);
/* main.c: the window drawn headless in scene `which` (PHOTOS_SCENE_...)
 * into *out (allocated here; free it). 0 or -errno. */
enum { PHOTOS_SCENE_PHOTO, PHOTOS_SCENE_INFO, PHOTOS_SCENE_GRID, PHOTOS_SCENE_MENU,
       PHOTOS_SCENE_DELETE, PHOTOS_SCENE_COUNT };
int  photos_scene(int which, struct gfx_surface *out);

/* ============================================================== app == */

/* Settings (res/defaults/imgview.conf). */
struct photos_settings {
    bool wheel_zooms;               /* else the wheel goes to next/previous */
    bool wrap;                      /* next after the last is the first     */
    bool smooth;                    /* filtering (else always nearest)      */
    bool filmstrip;                 /* shown under the picture              */
    bool info_pane;
    int  slideshow_seconds;
    bool slideshow_shuffle;
    bool save_turn;                 /* ask to save a rotation (BMP only)    */
    int  toolbar_hide_ms;
};

extern struct photos_settings prefs;

void settings_load_prefs(void);
void settings_save_prefs(void);

/* Is there a Trash to move deleted pictures to (a home folder)? */
bool action_trash_available(void);

/* ---------------------------------------------------------- commands -- */

enum command {
    CMD_NONE,
    CMD_PREV, CMD_NEXT, CMD_FIRST, CMD_LAST,
    CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_FIT, CMD_ACTUAL, CMD_TOGGLE_FIT,
    CMD_ROTATE_RIGHT, CMD_ROTATE_LEFT, CMD_FLIP, CMD_SAVE_TURN,
    CMD_COPY, CMD_PAINT, CMD_LOCATION, CMD_BACKGROUND, CMD_DELETE, CMD_PROPERTIES,
    CMD_INFO, CMD_FILMSTRIP, CMD_GRID, CMD_SLIDESHOW, CMD_IMMERSIVE,
    CMD_WHEEL_MODE, CMD_PLAY_PAUSE, CMD_MENU, CMD_QUIT,
};

/* Things on screen the pointer can hit (ui.c records them as it draws;
 * main.c asks which one is under the pointer). */
enum hit_kind {
    HIT_NONE,
    HIT_PICTURE,                    /* the picture area                     */
    HIT_BAR,                        /* a bar's empty part (keeps it shown)  */
    HIT_COMMAND,                    /* a button: `command`                  */
    HIT_SLIDER,                     /* the zoom slider                      */
    HIT_STRIP,                      /* filmstrip thumbnail `index`          */
    HIT_TILE,                       /* grid tile `index`                    */
    HIT_MENU_ITEM,                  /* menu row `index`                     */
    HIT_DIALOG_OK, HIT_DIALOG_CANCEL,
    HIT_SCROLLBAR,
};

struct hit {
    struct gfx_rect rect;
    enum hit_kind kind;
    enum command command;
    int index;
};

#define MAX_HITS 400

enum mode { MODE_PHOTO, MODE_GRID };
enum dialog_kind { DIALOG_NONE, DIALOG_MESSAGE, DIALOG_DELETE };

struct menu_item {
    const char *label;
    const char *shortcut;
    enum command command;
    bool enabled, checked, separator;
};

#define MENU_MAX 20

struct app {
    struct wm_window *window;
    struct folder folder;
    int      current;               /* folder index, -1 none                */
    char     path[FILE_PATH_MAX];   /* of the current picture               */
    bool     single;                /* opened one file only (not listed)    */

    struct view view;
    bool     view_ready;            /* the view has the picture's real size */
    int32_t  view_for_w, view_for_h;
    struct turn turn;

    enum mode mode;
    bool     immersive, slideshow;
    uint64_t slideshow_next;
    uint64_t chrome_until;          /* the bars show until then             */
    bool     info_open, filmstrip_open;

    int32_t  mouse_x, mouse_y;
    bool     dragging, drag_moved;
    int32_t  drag_x, drag_y;
    bool     slider_drag, scroll_drag;
    int32_t  scroll_grab;
    uint64_t last_click_ms;
    int32_t  last_click_x, last_click_y;
    struct hit hover;

    bool     rough;                 /* the last frame used RENDER_FAST      */
    uint64_t refine_at;
    bool     zoom_anim;
    double   zoom_from, zoom_to, zoom_px, zoom_py;
    uint64_t zoom_start;

    bool     menu_open;
    int32_t  menu_x, menu_y;
    struct menu_item menu[MENU_MAX];
    int      menu_count;

    enum dialog_kind dialog;
    char     dialog_title[64];
    char     dialog_text[400];

    char     toast[300];
    uint64_t toast_until;
    bool     toast_error;

    struct anim anim;
    int32_t  grid_scroll;           /* pixels                               */
    int      grid_columns;

    /* The picture as last drawn (only redrawn when it changes). */
    struct gfx_surface layer;
    bool     layer_valid;

    struct hit hits[MAX_HITS];
    int      hit_count;
    bool     quit;
    struct gfx_surface *target;     /* a scene draws here (no window)       */
};

extern struct app app;

/* ui.c */
void ui_draw(void);
struct gfx_rect ui_picture_area(void);
const struct hit *ui_hit_at(int32_t x, int32_t y);
void ui_menu_build(void);
struct gfx_rect ui_menu_rect(void);
int  ui_grid_tile_size(void);
struct gfx_rect ui_grid_area(void);
int32_t ui_grid_content_height(void);
bool ui_chrome_visible(void);
void ui_free(void);

/* main.c */
void app_command(enum command c);
void app_toast(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
const struct picture *app_picture(void);
bool app_has_neighbour(int by);

#endif
