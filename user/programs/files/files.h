/*
 * files.h - Files, the LearnOS file explorer: what its parts share.
 *
 *   files              open the root folder ("/")
 *   files PATH         open PATH (a folder; for a file, its folder)
 *   files --properties PATH
 *                      the Properties window of PATH (properties.c)
 *   files --selftest   check the non-drawing core in /tmp, print what
 *                      failed, exit 0 when everything passed
 *
 * WHAT IT IS
 * A window showing one folder at a time, like Windows 7's Explorer: an
 * address bar with Back / Forward / Up, a pane on the left with the
 * places (the root and every volume mounted on it, with their free
 * space), the list of the folder's contents in a details view, and a
 * status bar. Double-click or Enter opens: a folder is entered, a
 * picture goes to the Image Viewer, a program is run, anything else goes
 * to Notepad. Files and folders can be created, renamed, deleted, copied
 * and moved (Ctrl+C / Ctrl+X / Ctrl+V). A right-click (or the Menu key,
 * or Shift+F10) shows what can be done with the item, the folder or the
 * volume; Properties (Alt+Enter) shows its size, dates and permissions,
 * and lets its owner change them.
 *
 * THE FILES, from the bottom up
 *   path.c       paths as text: join, parent, normalise, valid names.
 *                No system calls: pure string work, easy to test.
 *   listing.c    reading a folder into memory, sorting it, describing
 *                an entry (its type, its size as "1.4 MB", its date).
 *   fileops.c    the operations that change files: copy and delete
 *                whole trees, move, count, and the checks that refuse a
 *                paste that can't work. Every failure is written into a
 *                report, so the user is told exactly what was and wasn't
 *                done - nothing fails silently.
 *   selftest.c   `files --selftest`: exercises the three above in /tmp.
 *   widgets.c    small drawing pieces: icons, buttons, the text field.
 *   dialog.c     the modal boxes drawn inside our own window: messages,
 *                "are you sure?", "type a name".
 *   menu.c       the right-click menu, also drawn inside the window.
 *   properties.c the Properties window (`files --properties PATH`): a
 *                separate process with its own window.
 *   view.c       the layout of the window and how every part is drawn.
 *   main.c       start-up, the event loop, the keyboard and the mouse,
 *                and the commands (open, rename, paste...).
 *
 * The first four never draw, and the last four never touch a file
 * except through the first four. That split is what makes the core
 * testable by the kernel's test suite (src/proc/files_test.c).
 *
 * ONE THREAD, NO SURPRISES
 * LearnOS programs have one thread, so a long copy runs inside the event
 * loop. While it runs, it calls a progress function now and then, which
 * repaints the status bar and looks at the input: Esc cancels (at the
 * next file or the next 64 KiB), closing the window cancels too.
 */
#ifndef FILES_H
#define FILES_H

#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "settings.h"
#include "clipboard.h"

/* ================================================================ path.c */

/*
 * All path functions work on buffers of FILE_PATH_MAX bytes (abi/file.h)
 * and never write past them: a result that would not fit is an error
 * (-ENAMETOOLONG), never a cut-off path - a cut-off path names a
 * DIFFERENT file, and deleting that one would be a disaster.
 */

/* Make `input` absolute and canonical. A relative input is taken from
 * folder `base` (itself absolute). "." and empty parts vanish, ".."
 * removes the part before it (at the root it stays at the root), and
 * there is never a '/' at the end except for the root itself.
 * 0, -EINVAL (empty input, or a relative one without a base) or
 * -ENAMETOOLONG. `out` may be the same buffer as `input`. */
int  path_resolve(const char *base, const char *input, char *out);

/* out = dir + "/" + name. `name` must be one name (no '/'). 0 or
 * -ENAMETOOLONG / -EINVAL. */
int  path_join(const char *dir, const char *name, char *out);

/* The folder holding `path` ("/a/b" -> "/a", "/a" -> "/", "/" -> "/"). */
void path_parent(const char *path, char *out);

/* The last part of a canonical path ("/a/b.txt" -> "b.txt"; "/" -> "/"). */
const char *path_name(const char *path);

/* Is `path` the folder `ancestor` itself or somewhere inside it?
 * Both canonical. "/ab" is NOT inside "/a": whole parts are compared. */
bool path_is_within(const char *path, const char *ancestor);

/* "/" itself, and the folders right under it - where the volumes are
 * mounted (/bin, /tmp, /disk...). Neither may be renamed, moved or
 * deleted by the explorer: the VFS would refuse to remove a mount point,
 * but only AFTER a recursive delete had emptied it. */
bool path_is_root(const char *path);
bool path_is_top_level(const char *path);

/* The extension of a name, without the dot ("photo.BMP" -> "BMP"), or ""
 * for none. A leading dot (".profile") is not an extension. */
const char *name_extension(const char *name);

/* Is `name` acceptable as a new file or folder name? NULL if so, else a
 * sentence saying why not (for a message box). Refused: empty, "." and
 * "..", '/', control characters, the characters FAT (and Windows) can't
 * store: \ : * ? " < > |, a space or dot at the end, and names too long
 * for one directory entry. */
const char *name_problem(const char *name);

/* Case-insensitive "natural" comparison: digits compare as numbers, so
 * "file2" comes before "file10", like in Windows Explorer. Ties (names
 * that differ only in case or in leading zeros) are broken by plain
 * strcmp, so two different names never compare equal. */
int  name_compare(const char *a, const char *b);

/* Does `name` start with `prefix`, ignoring ASCII case? (type-to-find) */
bool name_starts_with(const char *name, const char *prefix, size_t prefix_length);

/* ============================================================= listing.c */

/* What kind of thing an entry is: chooses its icon, its "Type" text and
 * what opening it does. */
enum item_kind {
    KIND_FOLDER,
    KIND_IMAGE,         /* .bmp: opened with the Image Viewer           */
    KIND_PROGRAM,       /* in /bin: run it                              */
    KIND_TEXT,          /* .txt and other text: Notepad                 */
    KIND_FILE,          /* anything else: Notepad too                   */
    KIND_COUNT
};

struct item {
    uint32_t name;          /* offset of the name in listing.names        */
    uint16_t name_length;   /* bytes, without the '\0'                    */
    uint8_t  kind;          /* enum item_kind                             */
    bool     selected;
    uint32_t attributes;    /* FILE_ATTR_*                                */
    uint64_t size;          /* bytes (0 for folders)                      */
    int64_t  modified;      /* seconds since 1970, 0 = unknown            */
};

/*
 * A folder's contents. Names are kept in ONE growing block of text
 * (`names`) and items refer to them by offset: thousands of entries cost
 * two allocations, not thousands, and the items stay small (32 bytes),
 * which keeps sorting fast (it moves items, never the text).
 */
struct listing {
    char         path[FILE_PATH_MAX];
    struct item *items;
    size_t       count, capacity;
    char        *names;
    size_t       names_used, names_capacity;
    size_t       folders, files;    /* how many of each               */
    uint64_t     bytes;             /* the files' sizes added up      */
};

enum sort_key { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };

static inline const char *item_name(const struct listing *l, const struct item *it)
{
    return l->names + it->name;
}

/* Read folder `path` (canonical) into a fresh listing (`out` must be
 * zeroed or freed). 0, or a negative error with `out` left empty:
 * -ENOENT, -ENOTDIR, -ENOMEM (thousands of entries and no memory)... */
int  listing_load(struct listing *out, const char *path);
void listing_free(struct listing *l);

/* Sort: folders always first, then by `key` (names break ties), reversed
 * if `descending`. In place, O(n log n), no memory needed (heapsort). */
void listing_sort(struct listing *l, enum sort_key key, bool descending);

/* The "Type" column: "File folder", "BMP image", "Application",
 * "Text document", "ZIP file", "File". */
void item_type_text(const struct listing *l, const struct item *it, char *out, size_t size);

/* The kind of `name` in `folder` (FILE_TYPE_* `type`), and the "Type"
 * text for a name of that kind - what item_type_text uses. */
enum item_kind kind_for(const char *folder, const char *name, uint32_t type);
void type_text_for(enum item_kind kind, const char *name, char *out, size_t size);

/* "0 bytes", "1 KB", "12 KB", "1.4 MB", "3.2 GB" (Explorer style: KB are
 * rounded UP, so a 1-byte file shows 1 KB, never "0 KB"). */
void format_size(uint64_t bytes, char *out, size_t size);
/* Free space: "63.2 MB" with one decimal under 100 of a unit. */
void format_bytes_short(uint64_t bytes, char *out, size_t size);
/* "2026-12-03 14:05", or "" when unknown. */
void format_date(int64_t seconds, char *out, size_t size);

/* ============================================================= fileops.c */

/*
 * The result of an operation on many files. Counts what was done, and
 * keeps the first few failures as sentences ("Couldn't copy /tmp/a.txt:
 * no space left."), so the summary shown to the user can say precisely
 * what happened, even when 3 of 40 files failed.
 */
#define REPORT_LINES     4
#define REPORT_LINE_MAX  (FILE_PATH_MAX + 80)
struct op_report {
    unsigned items;                 /* top-level things fully done    */
    unsigned files, folders;        /* done successfully (all levels) */
    uint64_t bytes;                 /* of file data copied            */
    unsigned failures;              /* how many things went wrong     */
    unsigned renamed;               /* pasted under a new name ("(2)") */
    bool     cancelled;             /* the user pressed Esc           */
    char     lines[REPORT_LINES][REPORT_LINE_MAX];
};

/*
 * Called during long operations, at most every PROGRESS_INTERVAL_MS
 * (and at least once per file): `current` is the file being worked on.
 * Return false to cancel. May be NULL.
 */
#define PROGRESS_INTERVAL_MS 120
typedef bool (*op_progress)(void *context, const struct op_report *r, const char *verb,
                            const char *current);
struct op_context {
    op_progress progress;
    void       *context;
    uint64_t    last_call;          /* uptime of the last call        */
};

void report_init(struct op_report *r);
/* Add "<verb> <path>: <error>." as a failure line. */
void report_failure(struct op_report *r, const char *verb, const char *path, int error);

/* What's in a tree: files, folders (`path` itself included: a file
 * counts 1 file, an empty folder 1 folder) and bytes. Stops at the first
 * folder it can't read and returns its error, with the counts so far. */
struct tree_count {
    unsigned files, folders;
    uint64_t bytes;
};
int  tree_count(const char *path, struct tree_count *out, struct op_context *ctx);

/* Copy file or folder `from` to the NEW name `to` (which must not exist:
 * nothing is ever overwritten). Folders are copied with everything in
 * them. Carries on after a failure (one unreadable file doesn't stop the
 * rest) and records it; a file that failed half-way is removed, so no
 * truncated copy is left looking like a good one. Returns 0 if
 * everything was copied, else the first error. */
int  copy_tree(const char *from, const char *to, struct op_report *r, struct op_context *ctx);

/* Delete a file, or a folder with everything in it (deepest first).
 * Carries on past failures, records them. 0 or the first error. */
int  delete_tree(const char *path, struct op_report *r, struct op_context *ctx);

/* Move `from` to the new name `to`: a rename when both are on the same
 * volume (instant, nothing copied); otherwise a copy, and the original
 * is deleted ONLY if every single file was copied. 0 or an error. */
int  move_tree(const char *from, const char *to, struct op_report *r, struct op_context *ctx);

/* Can new things be put into folder `dir`? NULL if so, else why not:
 * "/" holds only the volumes; read-only volumes (/bin, /res) refuse. */
const char *folder_write_problem(const char *dir);

/* Can `source` be pasted (copied, or moved if `cut`) into folder `dir`?
 * NULL if so, else a sentence for the user. Refuses: a missing source, a
 * folder into itself or into one of its own folders, a read-only
 * destination, moving out of a read-only volume, moving a volume. */
const char *paste_problem(const char *source, const char *dir, bool cut, char *buffer,
                          size_t size);

/* A name in `dir` for a pasted `name` that doesn't exist yet: the name
 * itself if it's free, else "name (2).txt", "name (3).txt"...; when
 * copying into the folder the original is in (`same_folder`), "name -
 * Copy.txt", "name - Copy (2).txt"... A folder's name has no extension
 * ("my.photos (2)"). Writes the full path to `out`. 0, -ENAMETOOLONG,
 * or -EEXIST if no free name was found. */
int  free_destination(const char *dir, const char *name, bool is_folder, bool same_folder,
                      char *out);

/* ========================================================== properties.c */

/* `files --properties PATH`: the Properties window (its own window and
 * event loop; returns the exit code). */
int  properties_main(const char *path);

/* ============================================================ selftest.c */

int  files_selftest(void);

/* ============================================================== widgets.c */

#define ICON_SIZE 16
enum icon_id { ICON_FOLDER, ICON_FILE, ICON_IMAGE, ICON_APP, ICON_DISK, ICON_COUNT };

struct ui_fonts {
    const struct gfx_font *normal;      /* 13 px */
    const struct gfx_font *bold;
    const struct gfx_font *small;       /* 11 px */
};
extern struct ui_fonts fonts;

void ui_init(void);
/* An icon (16 x 16, transparent), loaded from /res once; a drawn stand-in
 * if the file is missing. Never NULL. */
const struct gfx_surface *icon(enum icon_id id);
enum icon_id icon_for_kind(enum item_kind kind);
/* Shrink a picture into a smaller surface, averaging (good for icons). */
void icon_shrink(struct gfx_surface *dst, const struct gfx_surface *src);
/* The picture behind an icon ("/res/folder.bmp"). */
const char *icon_file(enum icon_id id);

/* Windows 7 look. */
#define COLOR_TEXT        gfx_rgb(0x1E, 0x1E, 0x1E)
#define COLOR_GREY_TEXT   gfx_rgb(0x6D, 0x6D, 0x6D)
#define COLOR_DISABLED    gfx_rgb(0xA0, 0xA0, 0xA0)
#define COLOR_ERROR       gfx_rgb(0xC4, 0x2B, 0x1C)
#define COLOR_LINK        gfx_rgb(0x1E, 0x39, 0x5B)

void fill_round_gradient(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t top, uint32_t bottom);
/* A list selection / hover highlight; `strong` for selected. */
void draw_highlight(struct gfx_surface *s, struct gfx_rect r, bool strong, bool focused);
/* A push button (dialogs). */
void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default, bool enabled);
/* A flat toolbar button: only a frame when hovered or pressed. */
void draw_flat_button(struct gfx_surface *s, struct gfx_rect r, bool hover, bool pressed);
/* An arrow in a box: dx/dy is the direction (-1, 0, 1). */
void draw_arrow(struct gfx_surface *s, struct gfx_rect r, int dx, int dy, uint32_t color);
/* The round blue Back / Forward buttons of Explorer. */
void draw_round_nav_button(struct gfx_surface *s, struct gfx_rect r, int direction,
                           bool enabled, bool hover, bool pressed);

/* A one-line text field with a cursor and a selection (UTF-8). */
#define FIELD_MAX FILE_PATH_MAX
struct text_field {
    char   text[FIELD_MAX];
    size_t length;
    size_t cursor;              /* byte offset                      */
    size_t anchor;              /* the other end of the selection   */
    int32_t scroll;             /* pixels hidden on the left        */
};
void field_set(struct text_field *f, const char *text);
void field_select(struct text_field *f, size_t from, size_t to);
/* Handle a key; true if the text or cursor changed. Enter, Esc and Tab
 * are NOT handled (the owner decides what they mean). */
bool field_key(struct text_field *f, const struct input_event *e);
/* Put the cursor where (x) was clicked; `extend` keeps the anchor. */
void field_click(struct text_field *f, struct gfx_rect r, int32_t x, bool extend);
void field_draw(struct gfx_surface *s, struct gfx_rect r, struct text_field *f, bool focused);

/* =============================================================== dialog.c */

/*
 * One modal box at a time, drawn over the dimmed window. When the user
 * picks a button (Enter = the first, Esc = the last), `done` is called
 * with the button's number and, for a box with a text field, what was
 * typed. It returns true to close the box, or false to keep it open -
 * after dialog_set_error() said what is wrong with the text. `done` may
 * open another box (a message saying how it went): that one stays.
 */
#define DIALOG_TEXT_MAX 900
typedef bool (*dialog_done)(int button, const char *text);
void dialog_message(const char *title, const char *text);
void dialog_ask(const char *title, const char *text, const char *yes, const char *no,
                dialog_done done);
void dialog_input(const char *title, const char *prompt, const char *initial,
                  size_t select_to, dialog_done done);
bool dialog_open(void);
/* Input while a dialog is open (it takes all of it). */
void dialog_key(const struct input_event *e);
void dialog_pointer(const struct input_event *e);
void dialog_draw(struct gfx_surface *s);
/* The input field's error line (e.g. "names can't contain /"), shown
 * under the field; the box stays open. */
void dialog_set_error(const char *text);

/* ================================================================= menu.c */

/*
 * The right-click menu, drawn inside the window over everything. Items
 * are copied (labels must be string constants). `chosen` gets the item's
 * `action` after the menu has closed. While it is open it takes all
 * input: give it every key and pointer event.
 */
struct menu_item {
    const char *label;          /* NULL: a separator line            */
    const char *shortcut;       /* "Ctrl+C", shown on the right; NULL */
    int         action;
    bool        enabled;
    bool        bold;           /* the default action (double-click) */
};
typedef void (*menu_chosen)(int action);
void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen);
bool menu_is_open(void);
void menu_close(void);
void menu_key(const struct input_event *e);
void menu_pointer(const struct input_event *e);
void menu_draw(struct gfx_surface *s);

/* ================================================================= view.c */

#define NAV_H        40     /* Back / Forward / Up / address bar       */
#define COMMAND_H    30     /* Open, New folder, Cut, Copy... bar      */
#define STATUS_H     24
#define PLACES_W     184
#define PLACE_ROW_H  38
#define HEADER_H     24
#define ROW_H        22
#define SCROLLBAR_W  16

enum command {
    CMD_OPEN, CMD_NEW_FOLDER, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_RENAME, CMD_DELETE,
    CMD_REFRESH, CMD_PROPERTIES, CMD_COUNT
};

/* Things on screen the pointer can be over (hover / press). */
enum hit_kind {
    HIT_NONE, HIT_BACK, HIT_FORWARD, HIT_UP, HIT_ADDRESS, HIT_CLOSE, HIT_COMMAND,
    HIT_PLACE, HIT_HEADER, HIT_ROW, HIT_LIST_EMPTY, HIT_SCROLL_THUMB, HIT_SCROLL_TRACK,
};
struct hit {
    enum hit_kind kind;
    int           index;    /* command, place, column, row */
};

#define MAX_PLACES 16
struct place {
    char     path[FILE_PATH_MAX];
    char     label[48];
    char     detail[64];    /* "fat32, 61.2 MB free", "read-only" */
};

enum column { COL_NAME, COL_DATE, COL_TYPE, COL_SIZE, COL_COUNT };

/* Everything the window shows. One instance, `ui`, lives in main.c. */
struct explorer {
    struct wm_window *window;
    bool              visible;          /* not minimized                */
    struct listing    list;
    enum sort_key     sort;
    bool              descending;
    /* The list view. */
    long              focus;            /* the item with the focus box, -1 */
    long              anchor;           /* start of a Shift selection      */
    long              top;              /* first row shown                 */
    size_t            selected;         /* how many are selected           */
    uint64_t          selected_bytes;
    /* The address bar. */
    bool              address_focused;
    struct text_field address;
    /* The places pane. */
    struct place      places[MAX_PLACES];
    int               place_count;
    /* Pointer state. */
    struct hit        hover, pressed;
    bool              dragging_thumb;
    int32_t           drag_offset;      /* pointer to thumb top            */
    /* The status bar's message (replaces the counts for a while). */
    char              status[160];
    bool              status_is_error;
    uint64_t          status_until;
    /* Free space of the volume shown (refreshed with the listing). */
    char              free_text[64];
    bool              read_only;        /* the folder can't be changed     */
};
extern struct explorer ui;

struct layout {
    struct gfx_rect nav, back, forward, up, address, close;
    struct gfx_rect commands, command[CMD_COUNT];
    struct gfx_rect places, list, header, rows, scrollbar, status;
    int32_t col_x[COL_COUNT], col_w[COL_COUNT];
};
void layout_compute(struct layout *l, int32_t width, int32_t height);
struct gfx_rect scroll_thumb(const struct layout *l);
long visible_rows(const struct layout *l);
struct hit hit_test(int32_t x, int32_t y);
const char *command_label(enum command c);
bool command_enabled(enum command c);

/* Damage tracking: what to repaint before the next present. Regions are
 * cheap to repaint (a few dozen rows at most); single rows even cheaper,
 * which is what moving the selection with the arrows needs. */
#define DIRTY_NAV     (1u << 0)
#define DIRTY_PLACES  (1u << 1)
#define DIRTY_LIST    (1u << 2)
#define DIRTY_STATUS  (1u << 3)
#define DIRTY_ALL     0xFu
void invalidate(unsigned regions);
void invalidate_row(long index);
/* Repaint what is dirty and present it. */
void view_flush(void);

/* Scroll the list so row `top` is the first shown (clamped), or just
 * enough for row `index` to be fully visible. */
void list_scroll_to(long top);
void list_ensure_visible(long index);

/* =============================================================== main.c */

/* Is there an earlier (-1) / later (+1) folder to go back / forward to? */
bool history_can(int direction);
bool command_run(enum command c);
void set_status(const char *text, bool error);
void navigate(const char *path, bool remember);

#endif
