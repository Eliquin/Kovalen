/*
 * kzapp.h - Kondensar, the archive window (like KDE's Ark): what its
 * parts share.
 *
 *   kondensar-app                       an empty window: Open or Create
 *   kondensar-app ARCHIVE               open ARCHIVE
 *   kondensar-app --extract-here ARCHIVE
 *                                       extract next to it (into a new
 *                                       folder named after it, unless it
 *                                       holds one thing), then close
 *   kondensar-app --extract-to ARCHIVE  open it and ask where to extract
 *   kondensar-app --compress PATH...    the Create page for PATH...; close
 *                                       when the archive is made
 *   kondensar-app --compress-list FILE  the same, the paths one per line in
 *                                       FILE (which is deleted after)
 *   kondensar-app --selftest            check the parts that don't draw
 *
 * Files starts it: a double-click on a .zip, .tar, .tar.gz, .tgz or .gz,
 * and "Extract here", "Extract to..." and "Compress..." in its right-click
 * menu. The archive work is the Kondensar library's (kondensar.h), the
 * same as the `kondensar` command's.
 *
 * THE WINDOW
 *   +---------------------------------------------------------------+
 *   | [Open...] [Extract...] [Test] [Create...]                     |
 *   |  Name                          Size      Packed    Modified    |
 *   |  v  Trip                       12.4 MB   11.9 MB               |
 *   |       > photos                 12.0 MB   11.6 MB               |
 *   |         notes.txt               4.1 KB    1.2 KB   2026-12-01  |
 *   |  photos.zip - zip, 42 files, 12.4 MB                           |
 *   +---------------------------------------------------------------+
 * The contents as a tree (folders open and close), sizes and packed
 * sizes added up for each folder. Extract takes the selection (or
 * everything): a dry run first (kz_extract with dry_run) shows what would
 * be written, skipped or refused, and only "Extract" writes. A job runs on
 * a worker thread (job.c); its progress callback posts to the window
 * through a pipe, the window shows a bar and Cancel, and "this file
 * exists" (ask_existing) becomes a question with Skip, Overwrite, Rename
 * and "for all". Errors show kz_result's message.
 *
 * THE FILES
 *   core.c      the command line, the tree built from the entries, the
 *               dry run's summary, names (no drawing, no window)
 *   job.c       the worker thread: open, dry run, extract, test, create
 *   selftest.c  `--selftest`: core.c and job.c, for real in /tmp
 *   ui.c        drawing and hit testing: the list, the sheets
 *   main.c      start-up, the event loop, the actions
 * The kernel's tests run the self-test (src/proc/kondensar_app_test.c).
 */
#ifndef KZAPP_H
#define KZAPP_H

#include "kovalen.h"
#include "kondensar.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "look/look.h"

#define EXIT_USAGE 2

/* ============================================================== core.c */

/* -------------------------------------------------------- the command line -- */

enum start_mode {
    START_EMPTY,            /* no archive                                 */
    START_OPEN,             /* ARCHIVE                                    */
    START_EXTRACT_HERE,     /* --extract-here ARCHIVE                     */
    START_EXTRACT_TO,       /* --extract-to ARCHIVE                       */
    START_COMPRESS,         /* --compress PATH... / --compress-list FILE  */
    START_SELFTEST,
};

#define MAX_SOURCES 256

struct start_args {
    enum start_mode mode;
    char   archive[FILE_PATH_MAX];          /* absolute                    */
    char (*sources)[FILE_PATH_MAX];         /* START_COMPRESS (malloc)     */
    size_t source_count;
    char   list_file[FILE_PATH_MAX];        /* --compress-list: its FILE   */
    char   golden_out[FILE_PATH_MAX];       /* --selftest --golden-out DIR  */
};

/* Read the command line (argv[0] is the program). Relative paths are
 * taken from `cwd`. 0, or EXIT_USAGE with the reason in `why`. A
 * --compress-list FILE is only named here: args_read_list reads it. */
int  args_parse(int argc, const char *const *argv, const char *cwd, struct start_args *out,
                char *why, size_t why_size);
/* The paths in a --compress-list file, one per line (blank lines and a
 * '\r' ignored; relative ones from `cwd`). 0, or a negative error. */
int  args_read_list(struct start_args *a, const char *path, const char *cwd);
void args_free(struct start_args *a);

/* -------------------------------------------------------------- paths -- */

/* `in` made absolute (from `cwd` when relative) and canonical: no ".",
 * "..", "//" or trailing '/'. false if empty or too long. */
bool path_absolute(const char *cwd, const char *in, char *out, size_t size);
/* The last part ("/a/b.zip" -> "b.zip"), and the folder ("/a"; "/" -> "/"). */
const char *path_last(const char *path);
void path_folder(const char *path, char *out, size_t size);
/* "photos.zip" -> "photos", "a.tar.gz" / "a.tgz" -> "a", "notes.txt.gz"
 * -> "notes.txt", "x" -> "x" (any case). */
void archive_stem(const char *name, char *out, size_t size);
/* `path` with the extension of `format` instead of its own archive
 * extension ("/a/Trip.zip", tar.gz -> "/a/Trip.tar.gz"); a name without
 * one gets it added. */
void path_with_format(const char *path, enum kz_format format, char *out, size_t size);
/* The archive Create suggests for `sources`: beside the first one, named
 * after it (one source) or "Archive" (several), in `format`. */
void suggest_archive(const char *const *sources, size_t count, enum kz_format format,
                     char *out, size_t size);
/* "folder", or "folder (2)", "folder (3)"... whichever `exists` says is
 * free. false if none up to 999. */
bool free_path(const char *path, bool (*exists)(const char *path, void *context),
               void *context, char *out, size_t size);
/* Does anything exist at `path` (file_stat)? For free_path. */
bool path_exists(const char *path, void *unused);
/* The archive's folder for "Extract here": that folder itself when the
 * archive holds a single thing at its top (one folder or one file, so
 * nothing gets scattered), else a new folder named after the archive
 * (free_path). *make: the folder has to be made. */
void extract_here_target(const char *archive, size_t top_level_count,
                         bool (*exists)(const char *path, void *context), void *context,
                         char *out, size_t size, bool *make);

/* "0 B", "512 B", "1.4 KB", "12.0 MB" (1024s; one decimal). */
void format_size(uint64_t bytes, char *out, size_t size);
/* "2026-12-03 14:05", or "" when unknown. */
void format_date(int64_t seconds, char *out, size_t size);

/* ----------------------------------------------------------- the tree -- */

/*
 * The archive's entries as a tree. Names are split at '/'; a leading
 * "./" and empty parts vanish; folders the archive doesn't list itself
 * ("a/b.txt" without "a/") are made up. Node 0 is the (hidden) root.
 * Children are sorted: folders first, then by name (ignoring case). A
 * folder's size and packed size are those of everything in it. Names
 * are not copied: they point into the entries, which must outlive the
 * tree (kz_close after tree_free).
 */
struct tree_node {
    const char *name;               /* this part of the entry's name      */
    uint32_t name_length;
    int32_t  parent, first_child, next_sibling;     /* -1: none            */
    int32_t  entry;                 /* the archive's index, -1: made up    */
    bool     folder, expanded, selected;
    uint8_t  depth;                 /* 0 at the top (capped at 255)        */
    uint32_t flags;                 /* KZ_ENTRY_* of the entry; a folder:
                                     * those of anything in it            */
    enum kz_entry_type type;
    uint64_t files;                 /* a folder: the files inside          */
    uint64_t size, packed;
    int64_t  modified;
};

struct tree {
    struct tree_node *nodes;
    size_t count, capacity;
    /* The rows shown: nodes in order, folders' children only when they
     * are expanded (tree_flatten). */
    int32_t *rows;
    size_t row_count;
    uint64_t files, folders, size, packed;      /* the whole archive       */
};

/* Build from `count` entries (the archive's, in order: entries[i] is
 * index i). 0 or -ENOMEM (the tree is then empty). Top-level folders
 * start expanded when there are few of them. */
int  tree_build(struct tree *t, const struct kz_entry *const *entries, size_t count);
void tree_free(struct tree *t);
/* Recompute the rows after expanding or collapsing. 0 or -ENOMEM. */
int  tree_flatten(struct tree *t);
/* How many things are at the top. */
size_t tree_top_count(const struct tree *t);
/* The entries the selection stands for, a folder bringing everything in
 * it (made-up folders too), in archive order, into a new array (free it).
 * 0 with *count 0 when nothing is selected (all); -ENOMEM. */
int  tree_selected_entries(const struct tree *t, size_t entry_count, size_t **out,
                           size_t *count);
/* Selected nodes. */
size_t tree_selected_count(const struct tree *t);

/* -------------------------------------------------- the dry run's summary -- */

/*
 * What a dry run said, for the "Extract?" sheet: the report callback's
 * lines (refused, skipped, renamed), the files that are already there
 * (you will be asked), and how much would be written.
 */
enum summary_kind { SUM_REFUSED, SUM_SKIPPED, SUM_RENAMED, SUM_EXISTS, SUM_OTHER };
#define SUMMARY_LINES_MAX 400
#define SUMMARY_LINE_MAX  240
struct summary_line {
    uint8_t kind;                   /* enum summary_kind                   */
    char    text[SUMMARY_LINE_MAX];
};
struct summary {
    uint64_t files, folders, bytes;         /* would be written            */
    uint64_t refused, skipped, renamed, existing;
    struct summary_line *lines;
    size_t   line_count, line_capacity;
    size_t   lines_left_out;                /* past SUMMARY_LINES_MAX      */
    /* Names reported as refused or skipped: not counted as written. */
    char   **left_out;
    size_t   left_out_count, left_out_capacity;
};
void summary_init(struct summary *s);
void summary_free(struct summary *s);
/* A report callback's line (kz_callbacks.report). */
void summary_report(struct summary *s, enum kz_severity severity, const char *name,
                    int status, const char *message);
/* After the dry run: count what would be written (the selected entries -
 * `indices`, or all when NULL - less those reported), and look up
 * which files are already in `target` (`exists`, may be NULL). */
void summary_count(struct summary *s, const struct kz_entry *const *entries, size_t entry_count,
                   const size_t *indices, size_t count, const char *target,
                   bool (*exists)(const char *path, void *context), void *context);
/* The text of the sheet's first paragraph: "12 files (3.4 MB) and 2
 * folders will be written to /home/ana/Trip." then a sentence for each
 * kind of trouble. */
void summary_text(const struct summary *s, const char *target, char *out, size_t size);
/* Is there anything to write? */
bool summary_has_work(const struct summary *s);

/* A status as a title for a message box: "Damaged archive", "Unsafe
 * name", ... */
const char *status_title(int status);

/* ============================================================== job.c */

enum job_kind { JOB_OPEN, JOB_DRY_RUN, JOB_EXTRACT, JOB_TEST, JOB_CREATE };

/*
 * One piece of work on the worker thread. The window fills in the
 * inputs, job_start()s it, and from then on reads it only through
 * job_snapshot() (under the lock) until job_done() says it has ended;
 * then job_finish() joins the thread and the outputs may be read.
 */
struct job {
    /* Inputs. */
    enum job_kind kind;
    char          path[FILE_PATH_MAX];      /* the archive                 */
    kz_archive   *archive;                  /* DRY_RUN, EXTRACT, TEST      */
    char          target[FILE_PATH_MAX];    /* DRY_RUN, EXTRACT            */
    size_t       *indices;                  /* NULL: all (job_free frees)  */
    size_t        count;
    bool          skip_problems;            /* EXTRACT                     */
    enum kz_existing existing;              /* EXTRACT (ASK by default)    */
    char        (*sources)[FILE_PATH_MAX];  /* CREATE (job_free frees)     */
    size_t        source_count;
    enum kz_format format;                  /* CREATE                      */
    int           level;
    bool          replace;
    int           wake;                     /* a pipe's write end, or -1   */

    /* Shared while it runs (lock). */
    mutex_t       lock;
    cond_t        changed;
    struct kz_progress progress;
    char          current[FILE_PATH_MAX];
    bool          cancel;                   /* the window asked to stop    */
    bool          asking;                   /* ask_existing is waiting     */
    char          ask_path[FILE_PATH_MAX];
    int           answer;                   /* enum kz_answer, -1: none    */
    bool          done;
    bool          woken;                    /* a byte is in the pipe       */

    /* Outputs (after job_finish). */
    int           status;
    struct kz_result result;
    kz_archive   *opened;                   /* OPEN: the window's now      */
    struct summary summary;                 /* the report callback's lines */

    thread_t      thread;
    bool          threaded;
};

/* A new job of `kind` (zeroed, existing ASK, level 6, wake -1). NULL:
 * no memory. */
struct job *job_new(enum job_kind kind);
/* Start it on a thread (on this thread, to the end, if no thread can be
 * made). 0 or a negative error. */
int  job_start(struct job *j);
bool job_done(struct job *j);
/* Wait up to timeout_ms for it to end or to ask something. */
void job_wait(struct job *j, uint64_t timeout_ms);
/* What it is doing (copies, under the lock). */
struct job_view {
    struct kz_progress progress;
    char current[FILE_PATH_MAX];
    bool asking;
    char ask_path[FILE_PATH_MAX];
    bool done, cancel;
};
void job_snapshot(struct job *j, struct job_view *out);
void job_cancel(struct job *j);
void job_answer(struct job *j, enum kz_answer answer);
/* Join the thread (after job_done). */
void job_finish(struct job *j);
/* Free it (finished or never started); `opened` is not closed. */
void job_free(struct job *j);
/* Percent done (0-100) of a progress report: by bytes when known. */
unsigned progress_percent(const struct kz_progress *p);
/* "Extracting", "Testing", ... */
const char *phase_text(enum kz_phase phase);

/* ========================================================= selftest.c */

int kzapp_selftest(const char *golden_out);
/* The golden scenes (TK7: the pictures the move to kui must keep), drawn
 * headless by main.c's own code into `s`: 0 the window with no archive,
 * 1 the archive at `archive` open with its first folder expanded and its
 * second row chosen, 2 the same under a message sheet. 0, or -1 (the
 * archive didn't open). */
int kzapp_scene(int which, struct gfx_surface *s, const char *archive);

/* ================================================== ui.c and main.c */

#define TOOLBAR_H   52
#define HEADER_H    28
#define ROW_H       26
#define STATUS_H    28
#define INDENT      18          /* per level of the tree                  */

/* A one-line text field's contents (drawn with look_field). */
struct field {
    char   text[FILE_PATH_MAX];
    size_t length, cursor, anchor;
};
void field_set(struct field *f, const char *text);
/* Typing, Backspace, Delete, arrows, Home, End, Ctrl+A: true if the key
 * was the field's. */
bool field_key(struct field *f, const struct input_event *e);

/* The modal boxes ("sheets"), drawn over the dimmed window. */
enum sheet_kind {
    SHEET_NONE,
    SHEET_MESSAGE,          /* text and one or two buttons                */
    SHEET_PROMPT,           /* text, a path field, OK / Cancel            */
    SHEET_DRY_RUN,          /* "Extract?": the summary and its lines      */
    SHEET_PROGRESS,         /* a job: the bar and Cancel                  */
    SHEET_EXISTS,           /* "already there": Overwrite, Rename, Skip   */
    SHEET_CREATE,           /* what goes in, the archive, format, level   */
};
/* What a sheet is for (main.c decides what its buttons do). */
enum sheet_purpose {
    FOR_NOTHING, FOR_OPEN, FOR_EXTRACT_TO, FOR_QUIT_AFTER, FOR_BACK_TO_CREATE,
    FOR_REPLACE, FOR_ABOUT,
};
#define SHEET_BUTTONS 4
struct sheet {
    enum sheet_kind kind;
    enum sheet_purpose purpose;
    char  title[96];
    char  text[1400];
    char  buttons[SHEET_BUTTONS][24];
    int   button_count;
    bool  button_off[SHEET_BUTTONS];
    int   default_button, cancel_button;    /* Enter, Esc (-1: none)       */
    bool  danger;                           /* the default button is red   */
    struct field field;                     /* PROMPT                      */
    long  scroll;                           /* DRY_RUN's lines, CREATE's list */
    bool  for_all;                          /* EXISTS                      */
};

struct create_form {
    char (*sources)[FILE_PATH_MAX];         /* MAX_SOURCES                 */
    size_t count;
    long   selected;                        /* -1: none                    */
    struct field path, add;
    int    focus;                           /* 0: the archive, 1: add      */
    enum kz_format format;
    int    level;
};

enum hit_kind {
    HIT_NONE, HIT_TOOL, HIT_ROW, HIT_EXPANDER, HIT_LIST, HIT_SCROLL_THUMB, HIT_SCROLL_TRACK,
    HIT_BUTTON,             /* a sheet's button (index)                    */
    HIT_FIELD,              /* the prompt's field / create: the archive    */
    HIT_ADD_FIELD, HIT_ADD_BUTTON, HIT_SOURCE, HIT_SOURCE_REMOVE, HIT_FORMAT, HIT_LEVEL,
    HIT_CHECK, HIT_SHEET_LIST, HIT_SHEET,   /* elsewhere on the sheet      */
};
struct hit {
    enum hit_kind kind;
    long index;
};
enum tool { TOOL_OPEN, TOOL_EXTRACT, TOOL_TEST, TOOL_CREATE, TOOL_COUNT };

struct app {
    struct wm_window *window;
    bool   quit, visible, focused;
    enum start_mode mode;
    char   home[FILE_PATH_MAX];
    /* The archive shown. */
    kz_archive *archive;
    char   path[FILE_PATH_MAX];
    const struct kz_entry **entries;
    size_t entry_count;
    struct tree tree;
    long   top, focus, anchor;              /* rows                        */
    /* The pointer. */
    struct hit hover, pressed;
    int32_t pointer_x, pointer_y;
    bool   dragging_thumb, dragging_level;
    int32_t drag_offset;
    uint64_t last_click;
    long   last_click_row;
    /* The job running (NULL: none) and what the window last saw of it. */
    struct job *job;
    struct job_view view;
    int    wake[2];                         /* the job's pipe              */
    char   target[FILE_PATH_MAX];           /* where to extract            */
    bool   made_target;                     /* we made that folder         */
    struct summary summary;                 /* the last dry run's          */
    size_t *pending_indices;                /* the dry run's selection     */
    size_t pending_count;
    /* The sheet over the window, and the Create page's contents. */
    struct sheet sheet;
    struct create_form create;
    char   status[240];
    bool   status_error;
};
extern struct app app;

/* What is where (ui.c); main.c tests the pointer with the same layout. */
struct layout {
    struct gfx_rect toolbar, tools[TOOL_COUNT], header, list, scrollbar, status;
    int32_t name_x, size_x, packed_x, date_x;       /* right edges for numbers */
    bool    show_date;
};
void layout_compute(struct layout *l, int32_t width, int32_t height);
long visible_rows(const struct layout *l);
struct look_scrollbar list_scrollbar(const struct layout *l);
const char *tool_label(enum tool t);
bool tool_enabled(enum tool t);
struct hit ui_hit(int32_t x, int32_t y);
/* The rectangle of a sheet's slider (CREATE's level), for dragging. */
struct gfx_rect ui_level_rect(void);
/* Draw everything and present it. */
void ui_draw(void);
/* What ui_draw shows, into any surface (the golden scenes). */
void ui_paint(struct gfx_surface *s);
/* Lines the sheet's list shows (DRY_RUN) / sources (CREATE). */
long ui_sheet_list_rows(void);

#endif
