/*
 * files.h - Files, the Kovalen file explorer: what its parts share.
 *
 *   files              open the root folder ("/")
 *   files PATH         open PATH (a folder; for a file, its folder)
 *   files --properties PATH
 *                      the Properties window of PATH (properties.c)
 *   files --selftest   check the non-drawing core in /tmp, print what
 *                      failed, exit 0 when everything passed
 *
 * WHAT IT IS
 * A window showing one folder at a time, in the desktop's dark, flat
 * Pantheon style (after elementary OS's Files and Pear OS):
 *
 *   +----------------+---------------------------------------------------+
 *   | (<) (>) (^)    | [Home > projects > notes]  [Search]  [=][::] [...]|
 *   |  Home          |  Name                 Modified        Type   Size |
 *   |  Recent        |  [] drafts            2026-12-03 ...  Folder      |
 *   |  Starred       |  [] notes.txt         2026-12-04 ...  Text   2 KB |
 *   |  Trash         |                                                   |
 *   |  ------------  |                                                   |
 *   |  DRIVES        |                                                   |
 *   |  System (mem.) |                                                   |
 *   |  ====-------   |                                                   |
 *   |  Local disk    |                                                   |
 *   |  ========---   | 12 items, 3 selected (1.4 MB)       12.3 GB free  |
 *   +----------------+---------------------------------------------------+
 *
 * The sidebar lists places, not a tree: your home, Recent (files opened
 * lately here and in Notepad), Starred (what you starred), the Trash,
 * your starred folders, and then the drives under friendly names ("Local
 * disk", "DATA (USB drive)") with a slim bar of how full each is. A USB
 * drive has an eject button (its menu says Eject; root may also Unmount
 * other disks); an ejected drive stays listed, greyed, and a click mounts
 * it again. "Drives" itself opens the Computer page: a card per volume.
 *
 * The folder shows as a list (sortable columns) or as icons. The path is
 * a row of buttons, one per folder ("breadcrumbs"); clicking beside them
 * (or Ctrl+L) lets you type a path. The search field filters the folder.
 * Double-click or Enter opens: a folder is entered, a picture goes to
 * Photos, a program is run, an archive (.zip, .tar, .tar.gz, .tgz, .gz)
 * goes to Kondensar, anything else goes to Notepad. The right-click menu
 * of an archive has "Extract here" and "Extract to...", that of any
 * files and folders "Compress..." (the Kondensar window does the work).
 * Files and folders can be created, renamed, starred, copied and moved
 * (Ctrl+C / Ctrl+X / Ctrl+V), moved to the Trash (Delete) and restored
 * from it, or deleted for good (Shift+Delete). A right-click (or the
 * Menu key, or Shift+F10) shows what can be done with the item, the
 * folder, the place or the drive; Properties (Alt+Enter) shows its size,
 * dates and permissions, and lets its owner change them. Items are
 * dragged out to other windows and the desktop, and dropped in onto the
 * list, a folder or a place (main.c, "DRAG AND DROP").
 *
 * THE FILES, from the bottom up
 *   ../../fileops/  the core, shared with the desktop (fileops.h, in
 *                libkovalen): path.c (paths as text), listing.c
 *                (reading and sorting a folder), fileops.c (copy, move,
 *                delete whole trees, with a report of every failure),
 *                trash.c (the Trash, the home and Desktop folders) and
 *                drop.c (what a drag and drop does: copy or move).
 *   loader.c     reading a folder on a thread of its own (slow disks).
 *   jobs.c       copying, moving and deleting on a thread of their own.
 *   log.c        Files' own log of problems, and the note a crash leaves.
 *   volumes.c    the drives: finding them, their friendly names, which
 *                may be ejected or unmounted.
 *   selftest.c   `files --selftest`: exercises the core and volumes.c in
 *                /tmp.
 *   widgets.c    the look: palette, fonts, icons and line-art glyphs,
 *                buttons, usage bars, the text field's drawing.
 *   dialog.c     the modal boxes drawn inside our own window: messages,
 *                "are you sure?", "type a name".
 *   menu.c       the right-click menu (with one level of submenus),
 *                also drawn inside the window.
 *   properties.c the Properties window (`files --properties PATH`): a
 *                separate process with its own window.
 *   view.c       the layout of the window and how every part is drawn.
 *   main.c       start-up, the event loop, the keyboard and the mouse,
 *                the places, and the commands (open, rename, paste...).
 *
 * The first ten never draw, and the last six never touch a file except
 * through the first ten. That split is what makes the core testable by
 * the kernel's test suite (src/proc/files_test.c).
 *
 * THE WINDOW NEVER FREEZES
 * Reading a folder runs on a thread of its own (loader.c) when it takes
 * more than a moment: the window keeps painting, says how many entries
 * were read so far, and Esc (or closing it) stops the read. Copying,
 * moving and deleting run on a worker thread too (jobs.c, one job at a
 * time): the status bar shows how far it got, everything else in the
 * window goes on as usual, Esc cancels (at the next file or the next
 * 64 KiB), and closing the window cancels and waits for the worker to
 * stop. When the job ends, the folder shown is read again. Filtering (the search field) and sorting work on
 * the folder as read - in memory, never reading the disk again.
 *
 * WHEN SOMETHING GOES WRONG
 * The user gets a sentence (a message box, or the status bar), and the
 * problem is also written into Files' log (log.c: /config/files.log), so
 * it can be looked at - and fixed - later. A crash of Files is reported
 * by the kernel like any program's; Files adds a line about what it was
 * doing, and opens the same folder again next time.
 */
#ifndef FILES_H
#define FILES_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "settings.h"
#include "clipboard.h"
#include "look/edit.h"

#include "fileops/fileops.h"


/* ============================================================== loader.c */

/*
 * A folder read on a thread of its own, so a slow disk (a USB stick, a
 * folder of thousands of entries) never freezes the window: the event
 * loop goes on painting and listening (Esc cancels) while the reader
 * works. The job is shared by the two threads and freed by whichever
 * lets go of it last, so abandoning a read that is still going is safe.
 */
struct folder_job;
/* Start reading `path`. 0 and *out, or -ENOMEM / -EAGAIN (no thread:
 * the caller reads it itself, as before). */
int  folder_job_start(struct folder_job **out, const char *path);
/* Wait up to `timeout_ms` for it to finish: true when it has. */
bool folder_job_wait(struct folder_job *job, uint64_t timeout_ms);
/* Entries read so far. */
uint32_t folder_job_progress(const struct folder_job *job);
/* Finished: take the result (the listing, or the error) and free the
 * job. */
int  folder_job_finish(struct folder_job *job, struct listing *out);
/* Not wanted any more: tell the reader to stop, and let go. */
void folder_job_abandon(struct folder_job *job);
/* Jobs still alive (both threads' share), for the self-test. */
unsigned folder_jobs_alive(void);

/* ================================================================ jobs.c */

/*
 * Copying, moving and deleting on a worker thread, one job at a time, so
 * the window stays live during a long copy (see jobs.c for what the two
 * threads share). The window fills in the inputs, starts it, shows its
 * progress, may cancel it, and - once it has finished - reads the
 * results and frees it.
 */
enum file_job_kind {
    FILE_JOB_TRANSFER,      /* paste or drop: copy (or move) into dest  */
    FILE_JOB_DELETE,        /* delete for good (in the Trash: with its note) */
    FILE_JOB_TRASH,         /* move to the Trash                        */
    FILE_JOB_RESTORE,       /* put back from the Trash                  */
    FILE_JOB_EMPTY_TRASH,   /* everything in the Trash, for good        */
};

#define JOB_REFUSALS 3

/* How far it got, for the status bar. */
struct file_job_progress {
    char     verb[16];                  /* "Copying", "Deleting", "Counting" */
    char     current[FILE_NAME_MAX];    /* the name worked on (no folder)    */
    unsigned files;                     /* done so far                       */
    uint64_t bytes;                     /* copied so far                     */
    uint64_t total;                     /* what a copy writes (0: unknown)   */
};

struct file_job {
    /* Inputs: set by the window before file_job_start, then only read. */
    enum file_job_kind kind;
    char   (*paths)[FILE_PATH_MAX];     /* what to work on (the job's own)   */
    size_t   count;
    char     dest[FILE_PATH_MAX];       /* a transfer: into this folder      */
    bool     move;                      /* a transfer: move, not copy        */
    bool     check_room;                /* a copy: count first, refuse if it */
                                        /* can't fit                         */
    char     trash[FILE_PATH_MAX];      /* the Trash (not for a transfer)    */
    char     trash_files[FILE_PATH_MAX];/* its files folder (delete)         */

    /* Results: the worker's until file_job_finished, then the window's. */
    struct op_report report;
    bool    *done;                      /* per path: done completely         */
    char   (*made)[FILE_NAME_MAX];      /* a transfer: names now in dest     */
    size_t   made_count;
    size_t   refused;                   /* a transfer: paste_problem said no */
    char     refusals[JOB_REFUSALS][REPORT_LINE_MAX];
    bool     no_room;                   /* a copy refused: need > room       */
    uint64_t need, room;
    bool     cancelled_counting;        /* cancelled before anything was done */
    char     restored_to[FILE_PATH_MAX];/* a restore: where the last one went */

    /* Shared while it runs. */
    mutex_t  lock;                      /* guards `progress`                 */
    struct file_job_progress progress;
    volatile uint32_t cancel;           /* set by the window                 */
    volatile uint32_t finished;         /* set by the worker, last           */
    thread_t thread;
    bool     started;                   /* the window's: a thread to join    */
};

/* A new job of `kind` over `paths` (malloc'ed: the job owns them from now
 * on, also when this fails). NULL: out of memory. */
struct file_job *file_job_new(enum file_job_kind kind, char (*paths)[FILE_PATH_MAX],
                              size_t count);
/* Start its worker. 0, or the error of thread_create (nothing was done). */
int  file_job_start(struct file_job *job);
/* Has the worker finished? Then the results may be read. */
bool file_job_finished(const struct file_job *job);
/* Ask it to stop (at the next file or 64 KiB), and whether that was asked. */
void file_job_cancel(struct file_job *job);
bool file_job_cancelling(const struct file_job *job);
/* A copy of how far it got. */
void file_job_progress(struct file_job *job, struct file_job_progress *out);
/* Wait for the worker to end, and join it. */
void file_job_wait(struct file_job *job);
/* Wait for it (if it still runs) and free it. NULL is fine. */
void file_job_free(struct file_job *job);
/* The self-test: workers wait before they begin while held. */
void file_jobs_hold(bool hold);

/* ================================================================= log.c */

struct op_report;
/* Where problems are written down (see log.c). */
#define FILES_LOG           SETTINGS_FOLDER "/files.log"
#define FILES_LOG_FALLBACK  "/tmp/files.log"
#define FILES_RECOVER       SETTINGS_FOLDER "/files.recover"
/* One line about a problem: time, process, text. Also to the console. */
void files_log(const char *format, ...) PRINTF_FORMAT(1, 2);
/* An operation's problems (its counts and failure lines), if it had any. */
void files_log_report(const char *what, const struct op_report *r);
/* Log into `path` instead (NULL: the default places); `quiet`: not to
 * the console too. For the self-test. */
void files_log_use(const char *path, bool quiet);
const char *files_log_where(void);
/* How many problems were logged since start. */
unsigned files_log_count(void);
/* What Files is doing now / the folder shown: named in a crash's line. */
void files_activity(const char *format, ...) PRINTF_FORMAT(1, 2);
void files_showing(const char *folder);
/* Handlers for the fault signals: a crash writes its line and a note to
 * start again in the folder shown, then the kernel's crash report runs. */
void files_crash_guard(void);
/* Did the last Files crash? Then true, and the folder it showed (the
 * note is removed). */
bool files_crash_note(char *folder, size_t size);


/* ============================================================= volumes.c */

enum volume_kind {
    VOLUME_MEMORY,          /* in RAM: / and /tmp (ramfs)                 */
    VOLUME_DISK,            /* a SATA / IDE disk                          */
    VOLUME_NVME,            /* an NVMe SSD                                */
    VOLUME_USB,             /* a USB drive                                */
    VOLUME_SYSTEM,          /* the boot files: /bin, /res (read-only)     */
};

struct volume {
    char             path[FILE_PATH_MAX];   /* where to open it; "" when  */
                                            /* offline                    */
    char             name[64];              /* "DATA (USB drive)"         */
    enum volume_kind kind;
    struct fs_info   fs;                    /* all 0 when offline         */
    /* A drive with a file system that is NOT mounted (ejected, or never
     * mounted): known only from volume_list(), shown greyed, and mounted
     * again with volume_mount(device). */
    bool             offline;
    bool             ejected;               /* VOLUME_EJECTED             */
    char             device[16];            /* "usb0p1" (offline only)    */
    char             fs_kind[16];           /* "FAT32"  (offline only)    */
    uint64_t         bytes;                 /* the device's size (offline)*/
};
#define MAX_VOLUMES 12

/* The drive a partition device is on: "usb1p2" -> "usb1", "nvme0p3" ->
 * "nvme0"; a device with no partition suffix ("usb1") is its own drive. */
void volume_drive_of(const char *device, char *out, size_t size);

/* What kind of drive a volume is on (from its file system and disk). */
enum volume_kind volume_kind_of(const struct fs_info *fs);
/* "Local disk", "USB drive", "NVMe drive", "Memory", "System volume". */
const char *volume_kind_text(enum volume_kind kind);
/* The friendly name of the volume mounted at `path`: "System (memory)",
 * "Local disk", "DATA (USB drive)", "Programs"... */
void volume_name(const struct fs_info *fs, const char *path, char *out, size_t size);
/* Used share in tenths of a percent (0-1000). */
uint32_t usage_permille(uint64_t total, uint64_t free);
/* "12.3 GB free of 32.0 GB", "1.2 MB, read-only". */
void volume_usage_text(const struct fs_info *fs, char *out, size_t size);
/* Every volume, once each, in display order, named. Returns the count. */
int  volumes_scan(struct volume *list, int max);
/* The pieces of volumes_scan, for the self-test: add the volume at
 * `path` (a folder showing an already listed volume is not added again,
 * but /home and /config give way to the real mount point); then sort
 * and name them. */
int  volumes_add(struct volume *list, int count, int max, const char *path,
                 const struct fs_info *fs);
void volumes_finish(struct volume *list, int count);
/* Which of `list` holds `path` (-1: none). */
int  volume_holding(const struct volume *list, int count, const char *path);

/* The drives volume_list() knows that are not mounted: appended to
 * `list` (after volumes_finish), each once. A device already in the list
 * (a mounted volume's fs.device) is left out, so nothing shows twice.
 * Named from the disk's model, else its device ("SanDisk Cruzer (USB
 * drive)", "usb0p1 (USB drive)"); a name already taken gets the device
 * added. Returns the new count. Pure: the self-test feeds it made-up
 * devices. */
int  volumes_add_offline(struct volume *list, int count, int max,
                         const struct volume_device *devices, int device_count);
void offline_volume_name(const struct volume_device *d, char *out, size_t size);
/* An offline drive that is in `before` (the previous scan) keeps the
 * name it had there if that one was better: from the volume's label
 * while it was mounted ("DATA (USB drive)"), or kept from earlier. */
void volumes_keep_names(struct volume *list, int count, const struct volume *before,
                        int before_count);

/* What may be done to take a volume away: eject it (a USB drive - its
 * owner may, as well as root), unmount it (another disk: root only), or
 * nothing (memory, the boot files, a bind folder such as /home, an
 * offline drive). Mirrors the kernel's rules (abi/volume.h), so the menu
 * never offers what would only fail with -EPERM. */
enum drive_action { DRIVE_KEEP, DRIVE_EJECT, DRIVE_UNMOUNT };
enum drive_action drive_action_for(const struct volume *v, bool root);
/* The message for a failed eject / unmount (`unmount`: say "unmount")
 * or mount of the drive called `name`. */
void eject_problem_text(int err, const char *name, bool unmount, char *out, size_t size);
void mount_problem_text(int err, const char *name, char *out, size_t size);

/* ========================================================== properties.c */

/* `files --properties PATH`: the Properties window (its own window and
 * event loop; returns the exit code). */
int  properties_main(const char *path);

/* ============================================================ selftest.c */

int  files_selftest(void);
/* `files --selftest-links FOLDER`: copying a tree with symbolic links onto
 * a FAT volume's folder skips them (kernel test src/fs/link_test.c). */
int  files_selftest_links(const char *fat);
/* `files --selftest-crash LOG`: crashes on purpose (the self-test checks
 * the crash guard's line). */
int  files_selftest_crash(const char *log);

/* ============================================================== widgets.c */

#define ICON_SIZE      16       /* the list view's icons                    */
#define ICON_BIG       48       /* the icon view's                          */
enum icon_id { ICON_FOLDER, ICON_FILE, ICON_IMAGE, ICON_APP, ICON_DISK, ICON_COUNT };

struct ui_fonts {
    const struct gfx_font *normal;      /* 13 px */
    const struct gfx_font *bold;        /* 13 px semibold */
    const struct gfx_font *small;       /* 11 px */
    const struct gfx_font *medium;      /* 16 px semibold: headings */
};
extern struct ui_fonts fonts;

void ui_init(void);
/* An icon (16 x 16, transparent), loaded from /res once; a drawn stand-in
 * if the file is missing. Never NULL. */
const struct gfx_surface *icon(enum icon_id id);
/* The same at 48 x 48, for the icon view. Never NULL. */
const struct gfx_surface *icon_big(enum icon_id id);
enum icon_id icon_for_kind(enum item_kind kind);
/* Shrink a picture into a smaller surface, averaging (good for icons). */
void icon_shrink(struct gfx_surface *dst, const struct gfx_surface *src);
/* The picture behind an icon ("/res/folder.bmp"). */
const char *icon_file(enum icon_id id);

/* The palette: the desktop's Pantheon look, dark and flat (the Settings
 * app, user/programs/settings/settingsapp.h, uses the same). */
#define COLOR_SIDEBAR       gfx_rgb(0x24, 0x24, 0x26)
#define COLOR_CONTENT       gfx_rgb(0x2C, 0x2C, 0x2C)
#define COLOR_TOOLBAR       gfx_rgb(0x2C, 0x2C, 0x2C)
#define COLOR_CARD          gfx_rgb(0x33, 0x33, 0x33)
#define COLOR_CARD_BORDER   gfx_rgba(0x50, 0x50, 0x50, 0x90)
#define COLOR_SEPARATOR     gfx_rgba(0x80, 0x80, 0x80, 0x40)
#define COLOR_LINE          gfx_rgb(0x1C, 0x1C, 0x1E)  /* between the panes */
#define COLOR_TEXT          gfx_rgb(0xFF, 0xFF, 0xFF)
#define COLOR_GREY_TEXT     gfx_rgb(0xC5, 0xC5, 0xC5)
#define COLOR_FAINT_TEXT    gfx_rgb(0x9A, 0x9A, 0x9A)
#define COLOR_DISABLED      gfx_rgb(0x70, 0x70, 0x70)
#define COLOR_HOVER         gfx_rgba(0xFF, 0xFF, 0xFF, 0x14)
#define COLOR_PRESSED       gfx_rgba(0xFF, 0xFF, 0xFF, 0x26)
#define COLOR_PILL          gfx_rgba(0xFF, 0xFF, 0xFF, 0x22)    /* sidebar selection */
#define COLOR_ACCENT        gfx_rgb(0x2D, 0x7D, 0xD2)
#define COLOR_ACCENT_HOVER  gfx_rgb(0x3B, 0x8B, 0xE0)
#define COLOR_SELECTION     gfx_rgba(0x2D, 0x7D, 0xD2, 0xB0)
#define COLOR_SELECTION_DIM gfx_rgba(0xFF, 0xFF, 0xFF, 0x26)  /* list not focused */
#define COLOR_FIELD         gfx_rgba(0x00, 0x00, 0x00, 0x40)
#define COLOR_FIELD_BORDER  gfx_rgba(0x80, 0x80, 0x80, 0x60)
#define COLOR_WARNING       gfx_rgb(0xF0, 0x9A, 0x3C)
#define COLOR_ERROR         gfx_rgb(0xF0, 0x5A, 0x50)
#define COLOR_GOOD          gfx_rgb(0x4C, 0xC3, 0x6E)
#define COLOR_STAR          gfx_rgb(0xF5, 0xC2, 0x42)

/* Line-art symbols, drawn from shapes (sharp at any size): the
 * sidebar's places and drives, the toolbar's buttons. Centred on
 * (cx, cy), `size` pixels across. */
enum glyph {
    GLYPH_HOME, GLYPH_RECENT, GLYPH_STAR, GLYPH_STAR_FILLED, GLYPH_TRASH, GLYPH_TRASH_FULL,
    GLYPH_FOLDER, GLYPH_COMPUTER, GLYPH_MEMORY, GLYPH_DISK, GLYPH_USB, GLYPH_SYSTEM,
    GLYPH_SEARCH, GLYPH_LIST, GLYPH_GRID, GLYPH_MENU, GLYPH_BACK, GLYPH_FORWARD, GLYPH_UP,
    GLYPH_CLOSE, GLYPH_CHEVRON, GLYPH_CHECK, GLYPH_LOCK, GLYPH_SORT_UP, GLYPH_SORT_DOWN,
    GLYPH_EJECT,
};
void draw_glyph(struct gfx_surface *s, enum glyph g, float cx, float cy, float size,
                uint32_t color);
/* The glyph for a volume of this kind. */
enum glyph volume_glyph(enum volume_kind kind);

/* A flat round (toolbar) or rounded button: only a faint pill when
 * hovered or pressed. */
void draw_flat_button(struct gfx_surface *s, struct gfx_rect r, int32_t radius, bool hover,
                      bool pressed);
/* A push button (dialogs): accent-filled when it is the default, red
 * when `danger`. */
void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default, bool enabled);
void draw_danger_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                        bool hover, bool pressed);
/* A slim rounded usage bar: accent, orange when nearly full, red when
 * full; a faint track for what is free. */
void draw_usage_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t permille);
/* The bar of a volume: as above, or grey when it is read-only. */
void draw_volume_bar(struct gfx_surface *s, struct gfx_rect r, const struct fs_info *fs);
/* A dark flyout (menus, tooltips): rounded, a hair border, a shadow. */
void draw_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius);
/* A small check box (Properties). */
void draw_check_box(struct gfx_surface *s, struct gfx_rect box, bool checked, bool enabled,
                    bool hot);

/* A one-line text field: the shared editing (look/edit.h: the caret by
 * UTF-8 characters, Shift and Ctrl+A to select, Ctrl+C / X / V; Enter,
 * Esc and Tab are left to the owner) on a buffer of FIELD_MAX bytes. It
 * is drawn here - a box in a dialog, just the text in the path bar and
 * the search field - scrolled as little as keeps the caret in sight:
 * `*scroll` (pixels hidden on the left) is the field's own, kept by the
 * owner, 0 for a new text. */
#define FIELD_MAX FILE_PATH_MAX
/* Put the caret where (x) was clicked in the text area `inner`, scrolled
 * by `scroll`; `extend` keeps the anchor. */
void field_click(struct look_edit *f, int32_t scroll, struct gfx_rect inner, int32_t x,
                 bool extend);
/* A boxed field (dialogs): field_inner(r) is where its text goes. */
void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct look_edit *f,
                int32_t *scroll, bool focused);
struct gfx_rect field_inner(struct gfx_rect r);
/* Just the text, caret and selection, in the area `inner` (no box). */
void field_draw_text(struct gfx_surface *s, struct gfx_rect inner, const struct look_edit *f,
                     int32_t *scroll, bool focused);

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
/* The same, with the first button red: for what can't be undone. */
void dialog_ask_danger(const char *title, const char *text, const char *yes, const char *no,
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
 * are copied (labels must be string constants, or live as long as the
 * menu). `chosen` gets the item's `action` after the menu has closed.
 * While it is open it takes all input: give it every key and pointer
 * event. An item may open a submenu (one level): `submenu` points to
 * `submenu_count` items, which must stay valid while the menu is open.
 */
struct menu_item {
    const char *label;          /* NULL: a separator line            */
    const char *shortcut;       /* "Ctrl+C", shown on the right; NULL */
    int         action;
    bool        enabled;
    bool        bold;           /* the default action (double-click) */
    bool        checked;        /* a check mark in front             */
    bool        danger;         /* red: can't be undone              */
    const struct menu_item *submenu;
    int         submenu_count;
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

#define TOOLBAR_H    48     /* Back / Forward / Up, the path, search     */
#define STATUS_H     28
#define SIDEBAR_W    212
#define PLACE_H      34     /* a place in the sidebar                    */
#define DRIVE_H      44     /* a drive: its name and a usage bar         */
#define HEADER_H     28     /* the list's column headings                */
#define ROW_H        28
#define CELL_W       112    /* the icon view                             */
#define CELL_H       100
#define SCROLLBAR_W  12
#define CARD_W       260    /* the Computer page                         */
#define CARD_H       96

/* What is shown: a folder, or one of the pages that are not a folder. */
enum view_mode { MODE_FOLDER, MODE_RECENT, MODE_STARRED, MODE_COMPUTER };
/* The "paths" of those pages, as kept in the history. */
#define TAG_RECENT   "recent:"
#define TAG_STARRED  "starred:"
#define TAG_COMPUTER "computer:"

enum command {
    CMD_OPEN, CMD_OPEN_NOTEPAD, CMD_OPEN_IMGVIEW, CMD_OPEN_PAINT, CMD_OPEN_MUSIC, CMD_OPEN_VIDEO,
    CMD_OPEN_WINDOW,
    CMD_OPEN_LOCATION,
    CMD_NEW_FOLDER, CMD_NEW_FILE, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_RENAME, CMD_TRASH,
    CMD_DELETE, CMD_RESTORE, CMD_EMPTY_TRASH, CMD_STAR, CMD_COPY_PATH, CMD_SELECT_ALL,
    CMD_REFRESH, CMD_PROPERTIES, CMD_TERMINAL, CMD_VIEW_LIST, CMD_VIEW_ICONS,
    CMD_SORT_NAME, CMD_SORT_DATE, CMD_SORT_TYPE, CMD_SORT_SIZE, CMD_SORT_DESCENDING,
    CMD_INVERT_SELECTION,
    CMD_EXTRACT_HERE, CMD_EXTRACT_TO, CMD_COMPRESS,     /* Kondensar */
    CMD_INSTALL_APP,                                    /* a NAME.kapp  */
    CMD_COUNT
};

/* Things on screen the pointer can be over (hover / press). */
enum hit_kind {
    HIT_NONE, HIT_BACK, HIT_FORWARD, HIT_UP, HIT_CRUMB, HIT_PATHBAR, HIT_SEARCH,
    HIT_SEARCH_CLEAR, HIT_VIEW_LIST, HIT_VIEW_ICONS, HIT_MENU_BUTTON, HIT_CLOSE,
    HIT_PLACE, HIT_HEADER, HIT_ROW, HIT_LIST_EMPTY, HIT_SCROLL_THUMB, HIT_SCROLL_TRACK,
    HIT_CARD,
    HIT_EJECT,              /* a drive's eject button (index: the place)  */
};
struct hit {
    enum hit_kind kind;
    int           index;    /* crumb, place, column, item, card */
};

/* The sidebar: places, then the drives. */
enum place_kind {
    PLACE_HOME, PLACE_RECENT, PLACE_STARRED, PLACE_TRASH, PLACE_BOOKMARK,
    PLACE_DESKTOP,          /* ~/Desktop: what the desktop shows as icons */
    PLACE_DRIVES,           /* the "Drives" heading: the Computer page    */
    PLACE_DRIVE,
};
#define MAX_PLACES 24
#define MAX_BOOKMARKS 6
struct place {
    uint8_t  kind;          /* enum place_kind                            */
    int8_t   volume;        /* PLACE_DRIVE: index in ui.volumes           */
    char     path[FILE_PATH_MAX];   /* or a TAG_*                         */
    char     label[64];
};

enum column { COL_NAME, COL_DATE, COL_TYPE, COL_SIZE, COL_COUNT };

/* Everything the window shows. One instance, `ui`, lives in main.c. */
struct explorer {
    struct wm_window *window;
    bool              visible;          /* not minimized                */
    bool              focused;          /* the window has the keyboard  */
    enum view_mode    mode;
    struct listing    list;
    enum sort_key     sort;
    bool              descending;
    bool              icons;            /* the icon view, not the list  */
    bool              in_trash;         /* the folder is in the Trash   */
    /* The list / icons. */
    long              focus;            /* the item with the focus box, -1 */
    long              anchor;           /* start of a Shift selection      */
    long              top;              /* first LINE shown (a row, or a row
                                         * of icons)                       */
    size_t            selected;         /* how many are selected           */
    uint64_t          selected_bytes;
    /* The path bar: buttons, or (editing) a text field. */
    bool              address_focused;
    struct look_edit  address;          /* on address_text               */
    char              address_text[FIELD_MAX];
    int32_t           address_scroll;
    /* The search field: filters what the folder shows. */
    bool              search_focused;
    struct look_edit  search;           /* on search_text                */
    char              search_text[FIELD_MAX];
    int32_t           search_scroll;
    /* The sidebar. */
    struct place      places[MAX_PLACES];
    int               place_count;
    struct volume     volumes[MAX_VOLUMES];
    int               volume_count;
    char              home[FILE_PATH_MAX];      /* "" if there is none   */
    char              trash[FILE_PATH_MAX];     /* ~/.Trash, or ""       */
    char              trash_files[FILE_PATH_MAX];
    bool              trash_full;
    /* The Computer page: the card with the keyboard focus. */
    int               card_focus;
    /* Pointer state. */
    struct hit        hover, pressed;
    int32_t           pointer_x, pointer_y;
    bool              dragging_thumb;
    int32_t           drag_offset;      /* pointer to thumb top            */
    /* Drag and drop (main.c, "DRAG AND DROP"): what a drop now would go
     * into - a folder row (HIT_ROW), a place (HIT_PLACE) or the folder
     * shown (HIT_LIST_EMPTY) - drawn highlighted; HIT_NONE: nothing. */
    struct hit        drop;
    /* The status bar's message (replaces the counts for a while). */
    char              status[160];
    bool              status_is_error;
    uint64_t          status_until;
    /* The volume shown (refreshed with the listing). */
    int               volume;           /* index in volumes, -1: none      */
    bool              read_only;        /* the folder can't be changed     */
    bool              is_root;          /* running as root: may unmount    */
                                        /* fixed disks too                 */
    /* Drawn headless from a made-up state (scene.c): nothing is asked of
     * the desktop or the disk, the picture goes to scene_surface. */
    bool              scene;
    struct gfx_surface *scene_surface;
};
extern struct explorer ui;

/* The path bar's buttons ("breadcrumbs"): the first stands for where the
 * path starts (Home, Computer, Trash...), then one per folder. */
#define MAX_CRUMBS 24
struct crumb {
    struct gfx_rect rect;               /* empty: left out (no room)      */
    char            label[64];
    char            target[FILE_PATH_MAX];   /* where clicking it goes      */
    int8_t          glyph;                   /* -1: none                    */
};
extern struct crumb crumbs[MAX_CRUMBS];
extern int crumb_count;

struct layout {
    struct gfx_rect toolbar, back, forward, up, pathbar, search, view_list, view_icons,
                    menu_button, close;
    struct gfx_rect sidebar, content, header, rows, scrollbar, status;
    int32_t col_x[COL_COUNT], col_w[COL_COUNT];
    int     columns;            /* items per line: 1 for the list           */
    int32_t line_h;             /* ROW_H or CELL_H                          */
    int32_t place_y[MAX_PLACES], place_h[MAX_PLACES];
};
void layout_compute(struct layout *l, int32_t width, int32_t height);
struct gfx_rect scroll_thumb(const struct layout *l);
/* Whole lines that fit; how many lines the items need. */
long visible_rows(const struct layout *l);
long total_lines(const struct layout *l);
/* Where item `index` is drawn (may be outside the visible area). */
struct gfx_rect item_rect(const struct layout *l, long index);
/* The Computer page's card `i`. */
struct gfx_rect card_rect(const struct layout *l, int i);
struct hit hit_test(int32_t x, int32_t y);
const char *command_label(enum command c);
bool command_enabled(enum command c);
/* Which place is selected in the sidebar (-1: none). */
int  current_place(void);

/* Damage tracking: what to repaint before the next present. Regions are
 * cheap to repaint (a few dozen rows at most); single items even
 * cheaper, which is what moving the selection with the arrows needs. */
#define DIRTY_NAV     (1u << 0)
#define DIRTY_PLACES  (1u << 1)
#define DIRTY_LIST    (1u << 2)
#define DIRTY_STATUS  (1u << 3)
#define DIRTY_ALL     0xFu
void invalidate(unsigned regions);
void invalidate_row(long index);
/* Repaint what is dirty and present it. */
void view_flush(void);
/* The surface the window is drawn on (the scene's, headless), or NULL. */
struct gfx_surface *view_surface(void);
/* The whole window, menu and dialog included, drawn on `s` (scene.c). */
void files_picture(struct gfx_surface *s);
/* The listing shown was replaced or filtered: what the view keeps about
 * its items (the Trash's "Original location" texts) is out of date. */
void view_listing_changed(void);

/* Scroll so line `top` is the first shown (clamped), or just enough for
 * item `index` to be fully visible. */
void list_scroll_to(long top);
void list_ensure_visible(long index);

/* =============================================================== main.c */

/* Is there an earlier (-1) / later (+1) folder to go back / forward to? */
bool history_can(int direction);
bool command_run(enum command c);
void set_status(const char *text, bool error);
void navigate(const char *path, bool remember);
/* Is the item at `path` starred? */
bool is_starred(const char *path);
/* Full screen, without the desktop (never in a scene). */
bool files_standalone(void);

/* scene.c's ways in (main.c): show `fresh` as if it had just been read
 * (taken over), star a path without saving it, open the menu of what is
 * selected at (x, y), and let go of everything again. */
void files_scene_install(struct listing *fresh);
void files_scene_star(const char *path);
void files_scene_menu(int32_t x, int32_t y);
void files_scene_clear(void);

/* ============================================================== scene.c */

/* The reference pictures (golden.h): the window in a made-up home. */
enum files_scene {
    FILES_SCENE_LIST, FILES_SCENE_ICONS, FILES_SCENE_MENU, FILES_SCENE_COMPUTER,
    FILES_SCENE_PROPERTIES, FILES_SCENE_COUNT
};
/* Draw scene `which` into a fresh `out` (free it with gfx_surface_free).
 * 0 or -ENOMEM. */
int  files_scene(int which, struct gfx_surface *out);
/* The Properties window of a made-up notes.txt (properties.c). */
int  properties_scene(struct gfx_surface *out);

#endif
