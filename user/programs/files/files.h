/*
 * files.h - Files, the Kovalen file explorer: what its parts share.
 *
 *   files              open the root folder ("/")
 *   files PATH         open PATH (a folder; for a file, its folder)
 *   files --properties PATH
 *                      the Properties window of PATH (properties.c)
 *   files --selftest   check the core in /tmp and the window headless,
 *                      print what failed, exit 0 when everything passed
 *
 * WHAT IT IS
 * A window showing one folder at a time, a kui window (TK7: the
 * toolkit's look, from the theme; docs/TOOLKIT.md):
 *
 *   +----------------+---------------------------------------------------+
 *   |  Home          | (<) (>) (^) Home > projects > notes [Search] [=][::][...]|
 *   |  Recent        |  Name                 Modified        Type   Size |
 *   |  Starred       |  [] drafts            2026-12-03 ...  Folder      |
 *   |  Trash         |  [] notes.txt         2026-12-04 ...  Text   2 KB |
 *   |  ------------  |                                                   |
 *   |  Drives        |                                                   |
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
 * list, a folder or a place (commands.c, "DRAG AND DROP").
 *
 * THE FILES, from the bottom up
 *   ../../fileops/  the core, shared with the desktop (fileops.h, in
 *                libkovalen): path.c (paths as text), listing.c
 *                (reading and sorting a folder), fileops.c (copy, move,
 *                delete whole trees, with a report of every failure),
 *                trash.c (the Trash, the home and Desktop folders) and
 *                drop.c (what a drag and drop does: copy or move).
 *   loader.c     reading a folder: the work of a kui task (slow disks).
 *   jobs.c       copying, moving and deleting: the work of a kui task.
 *   log.c        Files' own log of problems, and the note a crash leaves.
 *   volumes.c    the drives: finding them, their friendly names, which
 *                may be ejected or unmounted.
 *   widgets.c    the pictures: file icons and line-art glyphs for kui.
 *   dialog.c     the boxes (kui dialogs): messages, "are you sure?",
 *                "type a name".
 *   menu.c       the right-click menu (a kui menu, one level of submenus).
 *   view.c       the view: the whole window described for kui from `app`.
 *   update.c     the update: every message (keys, clicks, an agent's
 *                actions, timers, tasks) turned into a call below.
 *   commands.c   what can be done: the commands and their jobs, Undo,
 *                the drives, drag and drop, the right-click menus.
 *   json.c       `files --json [FOLDER]`: a folder as JSON, no window,
 *                for programs and agents.
 *   main.c       the state: history, status, selection, the remembered
 *                lists, the places, reading folders, starting programs,
 *                the settings, and main().
 *   properties.c the Properties window (`files --properties PATH`): a
 *                separate process with its own kui window.
 *   scene.c      the window headless in a made-up home: its reference
 *                pictures, and the app the window's self-test drives.
 *   selftest.c   `files --selftest`: the core in /tmp, the window by
 *                keys, clicks and agents' actions, the pictures.
 *
 * The core never draws, and the window never touches a file except
 * through it. That split is what makes the core testable by the kernel's
 * test suite (src/proc/files_test.c).
 *
 * THE WINDOW NEVER FREEZES
 * Reading a folder is a kui task (loader.c, on a worker): the window
 * keeps answering, says how many entries were read so far, and Esc (or
 * closing it) stops the read. Copying, moving and deleting are a kui task
 * too (jobs.c, one job at a time), and so are Delete's count and
 * ejecting a drive: the status bar shows how far it got, everything else
 * goes on as usual, Esc cancels (at the next file or the next 64 KiB),
 * and closing the window cancels and waits for the worker to stop. When
 * the job ends, the folder shown is read again. Filtering (the search
 * field) and sorting work on the folder as read - in memory, never
 * reading the disk again. Nothing polls: kui timers look at the drives
 * and the folder every 2 s, and at the programs we started.
 *
 * PEOPLE AND AGENTS (docs/AI.md 3.1)
 * Every control is named in kui's meaning tree, and what the window can
 * do is there as its commands (view.c), so an agent can see and use the
 * window as the person does. What only the person may do is
 * KUI_PERSON_ONLY wherever it is offered - deleting (for good, or to the
 * Trash), emptying the Trash, running a program, opening a terminal,
 * installing an app, pasting into another account's home, changing
 * permissions (properties.c) - and the questions before them; the code
 * that does it checks again (app.agent). kui refuses an agent's press,
 * saying which rule decided.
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
#include "kui/kui.h"

#include "fileops/fileops.h"


/* ============================================================== loader.c */

/*
 * A folder read off the window's thread, so a slow disk (a USB stick, a
 * folder of thousands of entries) never freezes the window: folder_read_work
 * is the work of a kui task (kui runs it on a worker and brings its end
 * back as a message). The window fills in `path` (and `climb`), starts
 * it, may cancel it (folder_read_cancel), shows `progress` meanwhile,
 * and takes the result when the message comes.
 */
struct folder_read {
    /* Inputs: set before the task starts, then only read by the worker. */
    char              path[FILE_PATH_MAX];
    bool              climb;            /* gone? then its nearest parent  */
                                        /* that can be listed (a reload)   */
    /* Shared while it runs. */
    volatile uint32_t cancel;           /* set by the window             */
    volatile uint32_t progress;         /* entries read so far           */
    /* Results: the worker's until the task's message arrives. */
    int               result;           /* 0, or why it couldn't be read  */
    int               first_error;      /* climbing: why `path` couldn't  */
    char              shown[FILE_PATH_MAX];  /* the folder actually read  */
    struct listing    listing;          /* the window takes it over      */
    uint64_t          took_ms;
    /* `shown`'s modification time, taken BEFORE its entries were read,
     * and when (Unix seconds): the watch compares with these, so a change
     * made while a long read ran is seen (audit 18 F4). */
    bool              time_valid;
    int64_t           modified, read_at;
};
/* The work (kui_task_fn): `data` is a struct folder_read. Returns its
 * result (0 or a negative error; -ECANCELED when stopped). `task` may be
 * NULL (the self-test runs it directly). */
int64_t folder_read_work(void *data, const kui_task *task);
/* Ask the worker to stop at its next entry. */
void folder_read_cancel(struct folder_read *read);

/* ================================================================ jobs.c */

/*
 * Copying, moving and deleting as a kui task, one job at a time, so the
 * window stays live during a long copy (see jobs.c for what the two
 * threads share). The window fills in the inputs, starts the task, shows
 * its progress, may cancel it, and - once the task's message came -
 * reads the results and frees it.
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
    bool     current_named;             /* ... named by transferk (K930), not */
                                        /* the job's title                   */
    unsigned files;                     /* done so far                       */
    uint64_t bytes;                     /* copied so far                     */
    uint64_t total;                     /* what a copy writes (0: unknown)   */
};

struct file_job {
    /* Inputs: set by the window before the task starts, then only read. */
    enum file_job_kind kind;
    char   (*paths)[FILE_PATH_MAX];     /* what to work on (the job's own)   */
    size_t   count;
    char     dest[FILE_PATH_MAX];       /* a transfer: into this folder      */
    bool     move;                      /* a transfer: move, not copy        */
    bool     check_room;                /* a copy: count first, refuse if it */
                                        /* can't fit                         */
    char     trash[FILE_PATH_MAX];      /* the Trash (not for a transfer)    */
    char     trash_files[FILE_PATH_MAX];/* its files folder (delete)         */
    char   (*names)[FILE_NAME_MAX];     /* a transfer (an undo): each path's */
                                        /* name to have in dest; NULL: its   */
                                        /* own (the job frees it)            */
    char   (*dests)[FILE_PATH_MAX];     /* a transfer (an undo): each path's */
                                        /* own folder instead of dest; NULL: */
                                        /* dest for all (the job frees it)   */
    bool     verify_copies;             /* a copy: read back ([files]
                                         * verify_copies, TR6)               */
    bool     rename_clashes;            /* a transfer: a taken name gets     */
                                        /* "(2)" at once ([files] name_clash */
                                        /* = rename); false: those wait      */

    /* Results: the worker's until file_job_finished, then the window's. */
    struct op_report report;
    bool    *done;                      /* per path: done completely         */
    char   (*made)[FILE_NAME_MAX];      /* a transfer: names now in dest     */
    char   (*landed)[FILE_NAME_MAX];    /* per path, once done: its name in  */
                                        /* dest, or in the Trash (for Undo)  */
    size_t   made_count;
    size_t   refused;                   /* a transfer: paste_problem said no */
    char     refusals[JOB_REFUSALS][REPORT_LINE_MAX];
    bool     no_room;                   /* a copy refused: need > room       */
    uint64_t need, room;
    bool     cancelled_counting;        /* cancelled before anything was done */
    char     restored_to[FILE_PATH_MAX];/* a restore: where the last one went */
    char   (*restored)[FILE_PATH_MAX];  /* a restore: per path, once done,   */
                                        /* where it went (for Undo)          */
    uint32_t waiting;                   /* items that wait for the person in */
                                        /* Transfers (a taken name, an error) */
    bool     paused;                    /* a job paused (by itself: a full   */
    char     paused_why[REPORT_LINE_MAX];/* disk; or by the person)          */
    uint64_t tx_job;                    /* transferk's last job              */
    int      no_service;                /* transferk unreachable: its errno  */
    bool     total_counted;             /* check_room set progress.total     */

    /* Shared while it runs. */
    mutex_t  lock;                      /* guards `progress`                 */
    struct file_job_progress progress;
    volatile uint32_t cancel;           /* set by the window                 */
};

/* A new job of `kind` over `paths` (malloc'ed: the job owns them from now
 * on, also when this fails). NULL: out of memory. */
struct file_job *file_job_new(enum file_job_kind kind, char (*paths)[FILE_PATH_MAX],
                              size_t count);
/* The work (on a kui task's worker, or the self-test's thread): do the
 * job, filling in its results. 0, or -ECANCELED when it was cancelled. */
int64_t file_job_run(struct file_job *job);
/* Ask it to stop (at the next file or 64 KiB), and whether that was asked. */
void file_job_cancel(struct file_job *job);
bool file_job_cancelling(const struct file_job *job);
/* A copy of how far it got. */
void file_job_progress(struct file_job *job, struct file_job_progress *out);
/* Free it (its work must have returned). NULL is fine. */
void file_job_free(struct file_job *job);
/* Jobs go to the transferk published as `name` (a self-test's own), not
 * the person's (found through the desktop). */
void file_jobs_use_service(const char *name);
/* Set by a self-test: then no Transfers window is opened. */
bool file_jobs_testing(void);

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
 * note is removed); *again: it had been started there after a crash and
 * crashed there a second time (don't open it again). */
bool files_crash_note(char *folder, size_t size, bool *again);
/* The folder this Files was opened in from a crash note. */
void files_crash_reopened(const char *folder);
/* The self-test's note file (NULL: FILES_RECOVER, written only when the
 * log is the default one). */
void files_recover_use(const char *path);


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
/* A file system that is no drive (devfs, or any other without a disk
 * that is neither memory nor the boot files): volumes_add leaves it out. */
bool volume_is_pseudo(const struct fs_info *fs);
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
/* Its window headless, for the self-test: a real file's page (destroy
 * the app); what the boxes now say, the last Apply's message, and the
 * folder count; the ids of a permission box (bit n: mode 0400 >> n) and
 * of a footer button ("ok", "cancel", "apply"). */
int      properties_open_headless(const char *path, kui_app **out);
uint32_t properties_mode(void);
const char *properties_message(void);
bool     properties_counting(void);
void     properties_counts(uint32_t *files, uint32_t *folders);
kui_id   properties_perm_id(int bit);
kui_id   properties_button_id(const char *key);

/* ============================================================ selftest.c */

int  files_selftest(void);
/* `files --selftest-links FOLDER`: copying a tree with symbolic links onto
 * a FAT volume's folder skips them (kernel test src/fs/link_test.c). */
int  files_selftest_links(const char *fat);
int  files_selftest_case(const char *folder);   /* on ext4: case-only renames */
/* `files --selftest-crash LOG [NOTE [REOPENED]]`: crashes on purpose (the
 * self-test checks the crash guard's line; with NOTE, the crash note it
 * leaves there, REOPENED being the folder it was started in after a
 * crash). */
int  files_selftest_crash(const char *log, const char *note, const char *reopened);

/* ============================================================== widgets.c */

/* The pictures kui shows (TK7): file icons from /res (folder.bmp,
 * file.bmp, image.bmp, app.bmp, disk.bmp, 48 x 48), shrunk for the list,
 * and line-art symbols drawn white at the window's scale (kui tints a
 * white picture as a shape in its control's colour: they follow the
 * theme). A missing or broken picture file gets a drawn stand-in: never
 * NULL once icons_init ran. */
enum icon_id { ICON_FOLDER, ICON_FILE, ICON_IMAGE, ICON_APP, ICON_DISK, ICON_COUNT };
enum glyph {
    GLYPH_HOME, GLYPH_RECENT, GLYPH_STAR, GLYPH_STAR_FILLED, GLYPH_TRASH, GLYPH_TRASH_FULL,
    GLYPH_FOLDER, GLYPH_COMPUTER, GLYPH_MEMORY, GLYPH_DISK, GLYPH_USB, GLYPH_SYSTEM,
    GLYPH_SEARCH, GLYPH_LIST, GLYPH_GRID, GLYPH_MENU, GLYPH_BACK, GLYPH_FORWARD, GLYPH_UP,
    GLYPH_CLOSE, GLYPH_CHEVRON, GLYPH_CHECK, GLYPH_LOCK, GLYPH_SORT_UP, GLYPH_SORT_DOWN,
    GLYPH_EJECT, GLYPH_SHORTCUT_TILE, GLYPH_SHORTCUT_ARROW, GLYPH_COUNT
};
/* Make the pictures for `scale` (percent; nothing to do when it is the
 * scale they were made for). */
void icons_init(uint32_t scale);
/* A file icon: the list's (16 points), the icon view's (48 points). */
const struct gfx_surface *icon(enum icon_id id);
const struct gfx_surface *icon_big(enum icon_id id);
/* A symbol, white, 16 points. */
const struct gfx_surface *glyph_image(enum glyph g);
enum icon_id icon_for_kind(enum item_kind kind);
/* A shortcut's mark (view.c), drawn last in a kui_stack of an `icon`-
 * pixel picture: the white tile and accent arrow at its bottom left. */
void shortcut_badge(kui_ui *ui, int32_t icon);
/* The glyph for a volume of this kind. */
enum glyph volume_glyph(enum volume_kind kind);
/* Shrink a picture into a smaller surface, averaging (good for icons). */
void icon_shrink(struct gfx_surface *dst, const struct gfx_surface *src);
/* The picture behind an icon ("/res/folder.bmp"). */
const char *icon_file(enum icon_id id);
/* Draw symbol g, centred on (cx, cy), `size` pixels across. */
void draw_glyph(struct gfx_surface *s, enum glyph g, float cx, float cy, float size,
                uint32_t color);

/* ======================================================== the messages */

/* Every message of the window (view.c sends them, update.c and
 * dialog.c / menu.c take them). */
enum files_msg {
    MSG_NONE,
    MSG_KEYS,               /* keys and typing no element used            */
    MSG_CLOSE,              /* the window's close (the app's close_msg)   */
    MSG_BACK, MSG_FORWARD, MSG_UP, MSG_REFRESH_BUTTON,
    MSG_CRUMB,              /* a crumb: .value its number                 */
    MSG_EDIT_PATH,          /* type a path (a click beside the crumbs)    */
    MSG_ADDRESS,            /* the typed path's field                     */
    MSG_SEARCH,             /* the search field                           */
    MSG_VIEW_LIST, MSG_VIEW_ICONS,
    MSG_FOLDER_MENU,        /* the toolbar's "..." button                 */
    MSG_PLACE,              /* a place or drive: .value its number        */
    MSG_EJECT,              /* a drive's eject button: .value the place   */
    MSG_HEAD,               /* a column's heading: .value the column      */
    MSG_LIST,               /* the folder's list (KUI_MULTI)              */
    MSG_CARDS,              /* the Computer page's cards                  */
    MSG_STATUS_CLOSE,       /* the error bar's close                      */
    MSG_COMMAND,            /* a window command (kui_command): .value     */
    MSG_MENU,               /* the open menu: closed (KUI_WHAT_CLOSE)     */
    MSG_MENU_ITEM,          /* ... an item: .value its number             */
    MSG_SUBMENU,            /* ... a submenu's item opens it              */
    MSG_SUBMENU_CLOSE,
    MSG_SUBMENU_ITEM,       /* ... an item of the submenu                 */
    MSG_MENU_TOOL,          /* ... a button of its tool row: .value        */
    MSG_DIALOG,             /* the open box: closed (KUI_WHAT_CLOSE)      */
    MSG_DIALOG_BUTTON,      /* ... a button: .value its number            */
    MSG_DIALOG_FIELD,       /* ... its text field                         */
    MSG_DROP,               /* drags from other windows (kui_accept_drops) */
    MSG_LOADED,             /* a folder read (a task) is done             */
    MSG_LOAD_TICK,          /* while a read takes long: its progress      */
    MSG_JOB_DONE,           /* the job (a task) is done                   */
    MSG_JOB_TICK,           /* its progress, now and then                 */
    MSG_COUNTED,            /* Delete's count (a task) is done            */
    MSG_WATCH,              /* every 2 s: the drives, the folder          */
    MSG_STATUS_TICK,        /* a status message's time is up             */
    MSG_CHILDREN,           /* programs we started: collect their ends    */
    MSG_SHOWN,              /* the window came to the front (shown_msg)   */
    MSG_EJECTED,            /* ejecting drives (a task) is done           */
    MSG_STEP_ASIDE,         /* standalone: our window is closed, run it   */
    MSG_SNIFFED,            /* many selected files' bytes read (a task)   */
};

/* =============================================================== dialog.c */

/*
 * One modal box at a time, a kui dialog over the window. When the
 * person picks a button (Enter = the first, Esc = the last), `done` is
 * called with the button's number and, for a box with a text field, what
 * was typed. It returns true to close the box, or false to keep it open -
 * after dialog_set_error() said what is wrong with the text. `done` may
 * open another box (a message saying how it went): that one stays.
 * A box asking about what can't be undone (dialog_ask_danger) has a red
 * first button that only the person may press (KUI_PERSON_ONLY): an
 * agent's press is refused, and Esc or Cancel stay theirs too.
 */
#define DIALOG_TEXT_MAX 900
#define DIALOG_FIELD_MAX FILE_PATH_MAX
typedef bool (*dialog_done)(int button, const char *text);
void dialog_message(const char *title, const char *text);
void dialog_ask(const char *title, const char *text, const char *yes, const char *no,
                dialog_done done);
void dialog_ask_danger(const char *title, const char *text, const char *yes, const char *no,
                       dialog_done done);
/* A question only the person may say yes to (its first button is
 * KUI_PERSON_ONLY), not red: nothing is lost, but it is theirs to start
 * (opening many items at once). */
void dialog_ask_person(const char *title, const char *text, const char *yes, const char *no,
                       dialog_done done);
/* A box with a text field, `initial` in it with its first `select_to`
 * bytes chosen (a rename chooses the name, not the extension). */
void dialog_input(const char *title, const char *prompt, const char *initial,
                  size_t select_to, dialog_done done);
bool dialog_open(void);
/* The input field's error line (e.g. "names can't contain /"), shown
 * under the field; the box stays open. */
void dialog_set_error(const char *text);
/* Close it without an answer (a scene starting afresh). */
void dialog_close(void);
/* The box (kui_dialog), and its messages (true: it was one of them). */
void dialog_view(kui_ui *ui);
bool dialog_update(kui_app *app, const struct kui_msg *m);
/* The field's and the first button's ids (the self-test). */
kui_id dialog_field_id(void);
kui_id dialog_button_id(int button);
/* The open box's title and text (the self-test). */
const char *dialog_title(void);
const char *dialog_text(void);

/* ================================================================= menu.c */

/*
 * The right-click menu (a kui menu at a point, with one level of
 * submenus). Items are copied (labels must be string constants, or live
 * as long as the menu). `chosen` gets the item's `action` after the menu
 * has closed. An item may open a submenu: `submenu` points to
 * `submenu_count` items, which must stay valid while the menu is open.
 * A `person_only` item (deleting, emptying the Trash, running a
 * program, opening a terminal) can't be pressed by an agent.
 */
struct menu_item {
    const char *label;          /* NULL: a separator line            */
    const char *shortcut;       /* "Ctrl+C", shown on the right; NULL */
    int         action;
    bool        enabled;
    bool        bold;           /* the default action (double-click) */
    bool        checked;        /* a check mark in front             */
    bool        danger;         /* can't be undone                   */
    const struct menu_item *submenu;
    int         submenu_count;
    bool        person_only;    /* KUI_PERSON_ONLY                   */
    uint8_t     mark;           /* its icon (enum kui_mark), or 0    */
};
/* A button of the menu's tool row (Cut, Copy, Paste, Rename, Trash). */
struct menu_tool {
    uint8_t     mark;           /* enum kui_mark                     */
    const char *name;           /* its name and tooltip              */
    int         action;
    bool        enabled;
    bool        person_only;
};
#define MENU_TOOLS_MAX 6
typedef void (*menu_chosen)(int action);
/* Open it at (x, y), pixels in the window; `name` for the meaning tree. */
void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen, const char *name);
/* The same with a tool row of buttons over the items. */
void menu_show_tools(int32_t x, int32_t y, const struct menu_tool *tools, int tool_count,
                     const struct menu_item *items, int count, menu_chosen chosen,
                     const char *name);
bool menu_is_open(void);
void menu_close(void);
void menu_view(kui_ui *ui);
bool menu_update(const struct kui_msg *m);
/* Item n of the open menu (or of its submenu), for the self-test. */
kui_id menu_item_id(int n);
kui_id submenu_item_id(int n);
kui_id menu_tool_id(int n);             /* button n of the tool row */
int    menu_tool_find(int action);      /* its tool, or -1             */
/* The number of the item with this action in the open menu (-1: none). */
int  menu_find(int action);
/* ... and in the submenu of item `parent`. */
int  submenu_find(int parent, int action);

/* ================================================================= view.c */

#define SIDEBAR_W    212
#define DRIVE_H      44     /* a drive in the sidebar: name and usage bar */
#define ROW_H        28
#define CELL_W       112    /* the icon view                             */
#define CELL_H       100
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
    CMD_UNDO,                                           /* Ctrl+Z       */
    CMD_REDO,                                           /* Ctrl+Y       */
    CMD_CREATE_SHORTCUT,        /* shortcuts (fileops/shortcut.c): here, */
    CMD_SHORTCUT_DESKTOP,       /* on the desktop,                       */
    CMD_SHORTCUT_TARGET,        /* and where a shortcut's target is      */
    CMD_PASTE_INTO,             /* paste into the one selected folder (K803) */
    CMD_OPEN_DEFAULT,           /* Open with > the default app (default_apps.c) */
    CMD_CHOOSE_DEFAULT,         /* Open with > Settings' Default apps page */
    CMD_COUNT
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
    int8_t   volume;        /* PLACE_DRIVE: index in app.volumes          */
    char     path[FILE_PATH_MAX];   /* or a TAG_*                         */
    char     label[64];
};

enum column { COL_NAME, COL_DATE, COL_TYPE, COL_SIZE, COL_COUNT };

/* Where a drop would go (drag and drop), outlined while a drag is over. */
enum target_kind { TARGET_NONE, TARGET_ITEM, TARGET_PLACE, TARGET_FOLDER };
struct target {
    enum target_kind kind;
    long             index;     /* the item or the place                  */
};

/* Everything the window shows. One instance, `app`, lives in main.c. */
struct explorer {
    kui_app          *kapp;             /* the kui app (NULL: before)    */
    enum view_mode    mode;
    struct listing    list;
    enum sort_key     sort;
    bool              descending;
    bool              icons;            /* the icon view, not the list  */
    bool              in_trash;         /* the folder is in the Trash   */
    /* The list / icons: the selection is the items' own flags. */
    long              focus;            /* the current item, -1           */
    long              anchor;           /* start of a Shift selection     */
    size_t            selected;         /* how many are selected          */
    uint64_t          selected_bytes;
    /* The path bar: crumbs, or (editing) a text field. */
    bool              address_editing;
    char              address_text[FILE_PATH_MAX];
    /* The search field: filters what the folder shows. */
    char              search_text[FILE_PATH_MAX];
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
    /* Drag and drop: what a drop now would go into (commands.c). */
    struct target     drop;
    /* The status bar's message (replaces the counts for a while). */
    char              status[160];
    bool              status_is_error;
    uint64_t          status_until;
    bool              loading;          /* a folder is being read         */
    /* The volume shown (refreshed with the listing). */
    int               volume;           /* index in volumes, -1: none      */
    bool              read_only;        /* the folder can't be changed     */
    bool              is_root;          /* running as root: may unmount    */
                                        /* fixed disks too                 */
    /* Shown headless from a made-up state (scene.c and the window's
     * self-test): nothing is asked of the desktop or the disk. */
    bool              scene;
    /* Headless (the window's self-test, scenes): real folders may be
     * read and changed, but no program is started and the desktop is not
     * asked (no toasts, no drags): what would have been started is
     * written down instead (the self-test reads it): "notepad notes.txt;" */
    bool              headless;
    char              scene_log[400];
    /* K539: run as administrator by the root dialog (a "root task"): the
     * kernel lets us start only the dialog's allow-list, so running
     * programs, Open with, Open terminal here, Compress and the other
     * helpers are off (ROOT_TASK_NOT_HERE; root_task_may_start). */
    bool              root_task;
    /* Runs as root (a root task, sudo, root's own session): a drop from
     * another window is refused (the desktop already keeps a person's
     * drags from root windows; K539 final review). */
    bool              as_root;
    /* The window's size in points, from the last frame (remembered when
     * Files closes). */
    int32_t           width, height;
    /* The message being handled came from an agent (kui_msg.source):
     * what only the person may do is refused again in the work itself. */
    bool              agent;
    /* The folder shown is in another account's home: pasting there hands
     * things over, so it is the person's to do. */
    bool              foreign;
};
extern struct explorer app;

/* The path bar's crumbs: the first stands for where the path starts
 * (Home, Computer, Trash...), then one per folder. */
#define MAX_CRUMBS 24
struct crumb {
    char            label[64];
    char            target[FILE_PATH_MAX];   /* where clicking it goes      */
};
/* The crumbs of what is shown now; returns their count. */
int  view_crumbs(struct crumb *out, int max);

/* The window's kui description (the app's view), and the templates it
 * uses (the app's setup). */
void files_view(kui_ui *ui, const void *state, void *user);
int  view_templates(kui_ui *ui);
const char *command_label(enum command c);
bool command_enabled(enum command c);
/* Only the person may run it (an agent's press is refused). */
/* What Ctrl+Z would undo ("Undo rename"), or NULL (commands.c, UNDO). */
const char *undo_label(void);
const char *redo_label(void);
bool command_person_only(enum command c);
/* The self-test's (commands.c): run just before New file / New folder
 * creates `path`. NULL otherwise. */
extern void (*files_test_before_create)(const char *path);
/* Which place is selected in the sidebar (-1: none). */
int  current_place(void);
/* The listing shown was replaced or filtered: what the view keeps about
 * its items (the Trash's "Original location" texts) is out of date. */
void view_listing_changed(void);
/* Where things are: what a drop at (x, y) (pixels in the window) would
 * land on; the place under it; and the ids of the parts the self-test
 * and the menus at the keyboard's place use. */
struct target view_target_at(kui_ui *ui, int32_t x, int32_t y);
kui_id view_list_id(void);
kui_id view_item_id(long index);
kui_id view_place_id(int place);
kui_id view_eject_id(int place);
kui_id view_card_id(int card);
kui_id view_head_id(enum column c);
kui_id view_button_id(const char *key);     /* the toolbar's "back", "up"... */
kui_id view_address_id(void);
kui_id view_search_id(void);
kui_id view_command_id(enum command c);   /* the window's command (meaning tree) */
kui_id view_crumb_bar_id(void);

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
/* The app's definition (kui_app_def) for a window of w x h points. */
struct kui_app_def files_app_def(int32_t w, int32_t h);

/* ------------------------------------------------------------------------
 * Shared by the explorer's own parts: main.c (the state, the selection,
 * reading folders, the places, starting programs, the settings),
 * commands.c (what can be done: the commands and their jobs, the menus,
 * drives, drag and drop) and update.c (the messages: keys, the pointer's,
 * the timers').
 */
extern struct settings *files_prefs;
#define STATUS_SHOW_MS   6000   /* a message in the status bar, this long */
#define LOAD_SLOW_LOG_MS 1500   /* a read or sort this slow is logged     */
/* A kui timer of the app (0 headless before the app exists); stop one
 * (*id is cleared). */
int  files_timer(uint32_t msg, uint32_t ms, bool repeat);
void files_timer_stop(int *id);
/* A line in the status bar that stays while work goes on. */
void show_progress(const char *text);
void status_tick(void);
/* The app's first turn: the places and the first folder; and, should that
 * folder fail to open, the root behind its message. */
void files_start(void);
void files_start_fallback(void);
void clear_status_if(const char *text);
/* The selection (the items' own flags, counted). */
void set_selected(long i, bool on);
void clear_selection(void);
void set_focus(long i);
void select_only(long i);
void select_range(long from, long to, bool add);
long primary_item(void);
bool primary_path(char *out);
/* Full paths of the selected items, in a new block (free it); NULL with a
 * message if there's no memory or a path doesn't fit. */
char (*selected_paths(size_t *count))[FILE_PATH_MAX];
void select_names(const char *const *names, size_t count, const char *focus_name);
bool selection_all_starred(void);
/* The remembered lists. */
void load_starred(void);
void set_starred(const char *path, bool on);
void remember_recent(const char *path);
/* The sidebar's places and the drives. */
void load_places(void);
bool drive_gone(const char *path);
/* Reading: every folder read is a task; these start one (the newest one
 * wins), and the rest happens when it is done (load_done). */
void reload(const char *const *select, size_t count);
void reload_refocus(long focus);
void go_history(int direction);
void go_up(void);
void leave_drive(const char *why);
bool load_pending(void);
bool load_stop(void);
void load_done(const struct kui_msg *m);
void load_tick(void);
void rebuild_view(void);
void resort(void);
/* The search box's text changed (`text`, `length` bytes). */
void search_set(const char *text, size_t length);
/* Was the folder shown changed elsewhere since it was read? */
bool folder_changed_outside(void);
/* Coming back to the window: must what is shown be read again? A folder
 * only when it changed (or its time couldn't be taken); Recent, Starred
 * and the Computer page always (they are cheap). */
bool folder_needs_reading(void);
uint64_t files_last_load(void);
/* Programs we start. */
/* K539: may a root task (app.root_task) start `program` with `argv`? The
 * root dialog's allow-list and argument rules, as the kernel applies them. */
bool root_task_may_start(const char *program, const char *const *argv, size_t argc);
/* K539: does Files run as root (app.as_root) refuse to paste this clip?
 * `err` and `info` are clipboard_info's; `sequence` the clip read (0 if
 * not read yet). Only root's own clip passes. */
bool paste_refused_as_root(int err, const struct clipboard_info *info, uint64_t sequence);
bool launch_with(const char *program, const char *option, const char *argument,
                 const char *target);
void launch(const char *program, const char *argument, const char *target);
void show_properties(const char *path);
void open_item(long index);
/* Open shortcut `path` (main.c): its target as opening the target itself
 * would - a folder shown here, a file with its app, a program run (the
 * person's alone). A target that is gone says so and offers "Delete
 * shortcut" (to the Trash). */
void open_shortcut(const char *path);
/* Show the folder `path` is in, with it selected - for a folder too
 * (navigate would open that one): "Open target location". */
void navigate_to_item(const char *path);
/* Move one item to the Trash, as Delete does (commands.c). */
void trash_one(const char *path);
/* Open with the selection: several are each opened (K552, main.c). */
void open_selected(void);
void open_selected_pending(void);
bool selection_runs_programs(void);
/* MSG_SNIFFED: the task that reads many selected files' first bytes. */
void selection_sniffed(const struct kui_msg *m);
void children_tick(void);
void step_aside_tick(void);
void children_quit(void);
unsigned selection_archive_actions(void);
bool extract_here_possible(void);
void kondensar_extract(bool here);
void kondensar_compress(void);
/* Compress's list file in `folder` (main.c): a random name made
 * EXCLUSIVE | NOFOLLOW | PRIVATE, one path per line; -EINVAL (index in
 * *bad) for a path with a line break. Its name into out[size]. */
int  compress_list_write(const char *folder, char (*paths)[FILE_PATH_MAX], size_t count,
                         size_t *bad, char *out, size_t size);
/* The self-test's random bytes for that name (NULL: the kernel's). */
extern int (*files_test_random)(void *out, size_t size);
void install_app(void);
bool terminal_possible(const char *folder);
void open_terminal(const char *folder);
void terminal_folder(char *out);
/* commands.c */
bool job_running(void);
bool job_cancel(void);
void job_done(const struct kui_msg *m);
void job_tick(void);
void job_quit(void);
void run_pending(void);
void counted(const struct kui_msg *m);
bool count_cancel(void);
void ejected(const struct kui_msg *m);
void watch_tick(void);
void open_context_menu(int32_t x, int32_t y);
void open_place_menu(int place, int32_t x, int32_t y);
void open_card_menu(int card, int32_t x, int32_t y);
void open_volume(int i);
void eject_drive(const char *path);
void start_drag(void);
void drop_message(const struct kui_msg *m);
void set_view(bool icons);
void sort_by(enum sort_key key, bool flip_if_same);
void commands_quit(void);
/* update.c: the app's update and setup. */
void files_update(kui_app *a, void *state, const struct kui_msg *m, void *user);
int  files_setup(kui_app *a, void *user);

/* scene.c's ways in (main.c): show `fresh` as if it had just been read
 * (taken over), star a path without saving it, open the menu of what is
 * selected at (x, y), and let go of everything again. */
void files_scene_install(struct listing *fresh);
/* The self-test's: a read finished by hand, installed as the window's. */
void files_test_install_read(struct folder_read *read);
void files_scene_star(const char *path);
void files_scene_menu(int32_t x, int32_t y);
void files_scene_clear(void);

/* ============================================================== scene.c */

/* The reference pictures (golden.h): the window in a made-up home. */
enum files_scene {
    FILES_SCENE_LIST, FILES_SCENE_ICONS, FILES_SCENE_MENU, FILES_SCENE_COMPUTER,
    FILES_SCENE_PROPERTIES, FILES_SCENE_COUNT
};
#define SCENE_W 900
#define SCENE_H 580
/* Draw scene `which` into a fresh `out` (free it with gfx_surface_free).
 * 0 or -ENOMEM. */
int  files_scene(int which, struct gfx_surface *out);
/* The made-up home, shown in a headless window (`out`, kui_app_destroy
 * it with files_scene_close): the window's self-test drives it. */
int  files_scene_open(kui_app **out);
void files_scene_step(kui_app *a, uint64_t now_ms);
void files_scene_close(kui_app *a);
/* Files headless on a real folder (main.c): the window's self-test copies,
 * deletes and refuses in /tmp through it. Close it with files_scene_close. */
/* json.c: `files --json [FOLDER]` (and --help): a folder as JSON, no window;
 * also the Trash, Starred, Recent and a search of a tree (K551). */
int  files_json(int argc, char **argv);
/* For json.c: the saved Starred (`recent` false) or Recent paths, as the
 * window shows them, read from the settings in `folder` (/config, or a
 * test's). At most `max` (the lists keep at most 32 and 24); 0 when the
 * settings can't be opened. */
#define FILES_SAVED_MAX 32
size_t files_saved_paths(const char *folder, bool recent, char (*out)[FILE_PATH_MAX],
                         size_t max);
/* Copy or move `paths` into `dest`, as a drop does (commands.c). */
void files_transfer_paths(const char *const *paths, size_t count, const char *dest, bool move);
/* The message being handled came from an agent: say that `what` is the
 * person's to do (status line and log) and return true; else false. */
bool agent_refused(const char *what);
/* Would opening item `index` run it (a program, or a file holding one)? */
bool item_runs_itself(long index);
/* Is Delete's count running (commands.c; the self-test asks)? */
bool count_pending(void);
/* The self-test's: use this Trash instead of the home's (NULL: the home's). */
void files_use_trash(const char *trash);
int  files_headless_open(const char *folder, kui_app **out);
/* The Properties window of a made-up notes.txt (properties.c). */
int  properties_scene(struct gfx_surface *out);

#endif
