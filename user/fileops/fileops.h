/*
 * fileops.h - the file explorer's core, shared: paths, folder listings,
 * copying / moving / deleting whole trees, the Trash, and the rules of
 * drag and drop. Nothing here draws.
 *
 * It was the non-drawing half of Files (user/programs/files); it lives in
 * the user library now so that the desktop - which shows ~/Desktop as
 * icons on the wallpaper and takes files dropped on it - works on files
 * exactly the way Files does, with the same code: the same "New folder
 * (2)" names, the same never-overwrite copies, the same Trash. A program
 * that doesn't call it doesn't carry it (the library is an archive).
 *
 *   path.c       paths as text: join, parent, normalise, valid names.
 *                No system calls: pure string work, easy to test.
 *   listing.c    reading a folder into memory, sorting it, describing
 *                an entry (its type, its size as "1.4 MB", its date);
 *                also "listings" of paths from anywhere (Recent, Starred).
 *   fileops.c    the operations that change files: copy and delete
 *                whole trees, move, count, and the checks that refuse a
 *                paste that can't work. Every failure is written into a
 *                report, so the user is told exactly what was and wasn't
 *                done - nothing fails silently.
 *   trash.c      the Trash (~/.Trash), and the person's home and Desktop
 *                folders.
 *   drop.c       drag and drop: copy or move, and what may not be
 *                dropped where; what opens a file.
 *
 * `files --selftest` (user/programs/files/selftest.c) exercises all of it
 * in /tmp; the KTEST src/proc/files_test.c runs that.
 *
 * Thread safety: every function may run on any thread, but two threads
 * must not work on the same op_report or listing at once. (The desktop
 * copies on a thread of its own while its main loop keeps drawing.)
 */
#ifndef FILEOPS_FILEOPS_H
#define FILEOPS_FILEOPS_H

#include "kovalen.h"
#include "fileops/default_apps_rules.h"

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
/* Is a volume or a bind mount at `path` (its REAL path: path_real) or
 * anywhere inside it (audit 13: one mounted deeper, at /home/root/stick,
 * was emptied by a recursive delete of /home/root before the VFS refused
 * the folder itself), or the folder a bind mount shows (/vault/alice for
 * /home/alice; review r3, finding 5)? 1 with its place in `found`
 * (FILE_PATH_MAX), 0 if none, or a negative error when the mounts can't
 * be read (callers refuse then). The tree walkers never cross a mount
 * either (tree_remove), so one mounted after this check is left alone. */
int  path_holds_mount(const char *path, char *found);
/* The path `path` really names (review r3, finding 4): canonical, every
 * symbolic link on the way replaced by its target - the last part NOT
 * followed (a link is deleted itself). Parts that don't exist are kept as
 * they are. Check a path against the mounts in this form: /home/root/l/mnt
 * with l -> / is /mnt. 0, -ELOOP (more than PATH_LINKS_MAX links),
 * -ENAMETOOLONG, or the error of a part that can't be read. */
#define PATH_LINKS_MAX 40
int  path_real(const char *path, char *out);

/* The extension of a name, without the dot ("photo.BMP" -> "BMP"), or ""
 * for none. A leading dot (".profile") is not an extension. */
const char *name_extension(const char *name);

/* Is `name` an archive Kondensar opens: .zip, .tar, .tar.gz, .tgz or .gz
 * (any case)? By the name only: double-clicking it opens Kondensar. */
bool name_is_archive(const char *name);

/* The Kondensar items the right-click menu offers for the selected
 * `names` (folders[i]: names[i] is a folder): "Extract here" and
 * "Extract to..." for one archive file, "Compress..." for any files and
 * folders; nothing in the Trash. The menu starts the Kondensar window
 * (`kondensar-app --extract-here PATH`, `--extract-to PATH`,
 * `--compress PATH...`) to do it. One app package (NAME.kapp) also gets
 * "Install": Settings' install window (`settings --install-app PATH`)
 * shows what the package holds and asks root's password. */
#define KONDENSAR_APP     "kondensar-app"
#define ARCHIVE_EXTRACT   1u
#define ARCHIVE_COMPRESS  2u
#define ARCHIVE_INSTALL   4u
bool name_is_app_package(const char *name);
unsigned archive_actions(const char *const *names, const bool *folders, size_t count,
                         bool in_trash);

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

/* Does `name` contain `query` anywhere, ignoring ASCII case? (the search
 * field) An empty query is in every name. */
bool name_contains(const char *name, const char *query);

/* ============================================================= listing.c */

/* What kind of thing an entry is: chooses its icon, its "Type" text and
 * what opening it does. */
enum item_kind {
    KIND_FOLDER,
    KIND_IMAGE,         /* a picture: opened with Photos (imgview)     */
    KIND_PROGRAM,       /* in /bin: run it                              */
    KIND_TEXT,          /* .txt and other text: Notepad                 */
    KIND_FILE,          /* anything else: Notepad too                   */
    KIND_AUDIO,         /* .mp3, .flac, .wav: Music                     */
    KIND_VIDEO,         /* .mkv, .mp4, .avi, .webm, a .ts that is an MPEG
                           stream (not TypeScript): the Video Player     */
    KIND_SHORTCUT,      /* a .kshortcut file: opens its target (shortcut.c);
                           the target's kind is in its attributes'
                           ITEM_SHORTCUT bits (item_shortcut_kind)       */
    KIND_COUNT
};

struct item {
    uint32_t name;          /* offset of the name in listing.names        */
    uint16_t name_length;   /* bytes, without the '\0'                    */
    uint8_t  kind;          /* enum item_kind                             */
    bool     selected;
    uint32_t attributes;    /* FILE_ATTR_* (bits 0-2), and for a shortcut
                               its target's kind in bits 24-31 (the
                               listing's own, never the kernel's)        */
    uint32_t origin;        /* in a filtered view: its index in the full  */
                            /* listing (listing_filter)                   */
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
    bool         virtual_view;      /* paths from anywhere (Recent...): */
                                    /* see listing_load_paths          */
    bool         borrowed_names;    /* a filtered view: `names` belongs */
                                    /* to the full listing             */
};
_Static_assert(sizeof(struct item) == 32, "items stay small: sorting moves them");

enum sort_key { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };

static inline const char *item_name(const struct listing *l, const struct item *it)
{
    return l->names + it->name;
}

/* Read folder `path` (canonical) into a fresh listing (`out` must be
 * zeroed or freed). 0, or a negative error with `out` left empty:
 * -ENOENT, -ENOTDIR, -ENOMEM (thousands of entries and no memory)... */
int  listing_load(struct listing *out, const char *path);
/* The same, for a reader on another thread (loader.c): stops with
 * -ECANCELED as soon as *cancel is non-zero, and keeps *progress at the
 * number of entries read so far. Either may be NULL. */
int  listing_load_ex(struct listing *out, const char *path, const volatile uint32_t *cancel,
                     volatile uint32_t *progress);
/* Frees what the listing owns (a view's borrowed names are left alone). */
void listing_free(struct listing *l);

/*
 * Watching a folder by its modification time (Files and the desktop look
 * every 2 s; there are no change notifications, K164): a folder read at
 * `read_at` whose time was `modified` - may it have changed by `now`
 * although file_stat still says `modified`? Times are whole seconds, and
 * FAT's are even ones: a change within the same two seconds as the
 * reading leaves the folder's time as it was (PLAN.md K315). Then it
 * should be read again once those seconds are over. 0 (unknown: a FAT
 * root has no time) says nothing either way: false.
 */
bool folder_time_unsure(int64_t modified, int64_t read_at, int64_t now);

/* A filtered VIEW of `full`: the items `keep` says yes to (all, when
 * `keep` is NULL), in full's order, each with `origin` set to its index
 * in `full`. The names are not copied: the view borrows full's, so it
 * must be freed (listing_free) before or with `full`. One allocation,
 * O(n): filtering 5000 entries as the user types costs well under a
 * millisecond, where reading the folder again could take seconds on a
 * slow disk. `out` must be empty (zeroed or freed). 0 or -ENOMEM. */
typedef bool (*listing_keep_fn)(const struct listing *l, const struct item *it,
                                const void *context);
int  listing_filter(struct listing *out, const struct listing *full, listing_keep_fn keep,
                    const void *context);

/* Sort: folders always first, then by `key` (names break ties), reversed
 * if `descending`. In place, O(n log n), no memory needed (heapsort). */
void listing_sort(struct listing *l, enum sort_key key, bool descending);

/* A listing of files from anywhere (Recent, Starred): `paths` are full
 * paths; those that don't exist any more are left out. `tag` becomes the
 * listing's path ("recent:"). Each item is shown by its name, and
 * item_path() gives its full path. 0 or -ENOMEM. */
int  listing_load_paths(struct listing *out, const char *tag, const char *const *paths,
                        size_t count);
/* The full path of an item, in any listing. 0 or -ENAMETOOLONG. */
int  item_path(const struct listing *l, const struct item *it, char *out);
/* Keep only the items `keep` says yes to (in order); the counts follow. */
void listing_keep(struct listing *l, listing_keep_fn keep, const void *context);

/* The "Type" column: "File folder", "BMP image", "Application",
 * "Text document", "ZIP file", "File". */
void item_type_text(const struct listing *l, const struct item *it, char *out, size_t size);

/* The kind of `name` in `folder` (FILE_TYPE_* `type`), and the "Type"
 * text for a name of that kind - what item_type_text uses. */
enum item_kind kind_for(const char *folder, const char *name, uint32_t type);
/* Is it an MPEG transport stream (188-byte packets, or a Blu-ray .m2ts's
 * 192)? By its first bytes, not its name: ".ts" is a TypeScript source
 * too (K346). kind_for asks this for ".ts" only; Search the same. */
bool mpeg_ts_bytes(const uint8_t *data, size_t size);
bool mpeg_ts_file(const char *path);
void type_text_for(enum item_kind kind, const char *name, char *out, size_t size);

/* "0 bytes", "1 KB", "12 KB", "1.4 MB", "3.2 GB" (Explorer style: KB are
 * rounded UP, so a 1-byte file shows 1 KB, never "0 KB"). */
void format_size(uint64_t bytes, char *out, size_t size);
/* Free space: "63.2 MB" with one decimal under 100 of a unit. */
void format_bytes_short(uint64_t bytes, char *out, size_t size);
/* "2026-12-03 14:05", or "" when unknown. */
void format_date(int64_t seconds, char *out, size_t size);

/* How many of `items` (newest first) fit into a settings line of
 * `budget` bytes, kept in `out` (in order): an item too long on its own is
 * left out, not the ones after it. Returns the count kept. */
size_t list_fit(const char *const *items, size_t count, size_t budget, const char **out);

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
/* Called with every failure line (also those beyond REPORT_LINES), when
 * set: main.c logs them. NULL by default (the self-test). */
extern void (*report_hook)(const char *line);
/* Add "<verb> <path>: <error>." as a failure line. */
void report_failure(struct op_report *r, const char *verb, const char *path, int error);
/* Add a line of text (if there is room for one more). */
void report_note(struct op_report *r, const char *text);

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
 * truncated copy is left looking like a good one. Permissions are kept
 * (audit 16): each file is made private (0600) in the step that creates
 * it and gets the source's permission bits once its data is in; each
 * folder is private (0700) while it fills and gets the source folder's
 * mode after its contents - a copy is never readable by more accounts
 * than the original, at any moment. (FAT and exFAT keep no modes.)
 * Links in the source are never followed. Returns 0 if everything was
 * copied, else the first error. */
int  copy_tree(const char *from, const char *to, struct op_report *r, struct op_context *ctx);

/* Delete a file, or a folder with everything in it (deepest first).
 * Carries on past failures, records them. 0 or the first error. The
 * path is made real first (path_real), and refused when it holds a
 * mount or a bind mount's folder (path_holds_mount); the walk is
 * tree_remove's. */
int  delete_tree(const char *path, struct op_report *r, struct op_context *ctx);

/*
 * The walk every tree delete uses (delete_tree, /bin/rm; review r3,
 * findings 4-6): the folder `path` (its real path, already checked by the
 * caller) and everything in it, deepest first. Every name is looked up
 * BENEATH a handle on `path` opened FILE_NO_LINKS (SYS_FILE_BENEATH): a
 * link in the tree is deleted itself, never followed (a folder swapped
 * for a link meanwhile fails, -ELOOP), and a mount point - another volume
 * or a bind mount, even one mounted after the caller's check - is never
 * entered (-EXDEV, said through `failure`). Carries on past failures; a
 * folder with something left in it stays. `progress` (may be NULL) is
 * called before each item with its path, false cancels; `failure` (may
 * be NULL) gets every failure. `max_depth` 0: MAX_DEPTH. 0 or the first
 * error; `files` and `folders` count what went (a link is a file).
 */
struct tree_remove {
    bool   (*progress)(void *arg, const char *path);
    void   (*failure)(void *arg, const char *verb, const char *path, int err);
    void    *arg;
    int      max_depth;
    uint64_t files, folders;
    bool     cancelled;
};
int  tree_remove(const char *path, struct tree_remove *t);
/* The same walk for the folder `name` (a path of one or more parts)
 * looked up BENEATH the folder handle `parent`, never by a full path:
 * for a caller walking someone else's tree with more rights than its
 * owner (uninstall --delete-data, as root, in every home: audit 18 H2).
 * Open `parent` FILE_READ | FILE_DIRECTORY | FILE_NO_LINKS and a link on
 * any part of `name` is refused (-ELOOP), so the owner can't point a
 * folder on the way elsewhere. `shown` is the path said in messages. */
int  tree_remove_beneath(int parent, const char *name, const char *shown, struct tree_remove *t);

/* Move `from` to the new name `to`: a rename when both are on the same
 * volume (instant, nothing copied); otherwise a copy, and the original
 * is deleted ONLY if every single file was copied (and synced: on the
 * disk, not in a cache). A copy that didn't complete is removed again
 * (only what this move made), so the original is the one thing left.
 * 0 or an error. */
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

/* =============================================================== trash.c */

/* The Trash of whoever runs Files: /home/NAME/.Trash. -ENOENT if there
 * is no home. Every function below takes the folder (the self-test uses
 * one of its own). */
int  trash_folder(char *out);
/* Its "files" folder: what the Trash view shows. */
int  trash_files_folder(const char *trash, char *out);
/* Make the folders if they don't exist yet. */
int  trash_prepare(const char *trash);
/* The Trash has one writer in a running system: transferk (TR4 review;
 * two writers could pick the same free name, and trash_put's rename
 * replaces). Programs put things in, restore and erase by transferk jobs
 * (TJ_TRASH, TJ_RESTORE); trash_put, trash_restore, trash_erase and
 * trash_tidy below are transferk's engine's and the tests' own (a test
 * Trash in a test folder).
 *
 * Move `path` (a file or a whole folder) to the Trash, noting where it
 * came from. Its name in the Trash goes to `trashed_name` (NULL: not
 * needed). 0, or an error with the reason in the report (the original is
 * kept unless everything got there). */
int  trash_put(const char *trash, const char *path, char *trashed_name, size_t name_size,
               struct op_report *r, struct op_context *ctx);
/* The same, for a file that is at `path` only for the moment: it is
 * named in the Trash, and noted as coming from, `as` (transferk's
 * Replace: the old file waits under the job's hidden name, but belongs
 * at its real one, where Restore puts it back). */
int  trash_put_as(const char *trash, const char *path, const char *as, char *trashed_name,
                  size_t name_size, struct op_report *r, struct op_context *ctx);
/* Why trash_put refuses `path` before trying (NULL: it doesn't): it is
 * the Trash or holds it, or it is in the Trash already. The sentence goes
 * to `buffer`. */
const char *trash_put_problem(const char *trash, const char *path, char *buffer, size_t size);
/* Where `name` (in the Trash's files folder) came from. */
int  trash_origin(const char *trash, const char *name, char *out);
/* The notes alone (transferk's Trash jobs, docs/TRANSFERS.md section 14):
 * write `name`'s note for `origin`, whole and durable, over a stale one
 * (-EINVAL for a path with a newline: the format can't hold it); remove
 * `name`'s note (0 if none); remove every note whose file is gone. */
int  trash_note(const char *trash, const char *name, const char *origin);
int  trash_unnote(const char *trash, const char *name);
int  trash_tidy(const char *trash);
/* Put `name` back where it came from (making its folder again if it is
 * gone; under a new name if that one is taken). Where it went goes to
 * `restored` (FILE_PATH_MAX; may be NULL). */
int  trash_restore(const char *trash, const char *name, char *restored,
                   struct op_report *r, struct op_context *ctx);
/* Delete `name` from the Trash for good. */
int  trash_erase(const char *trash, const char *name, struct op_report *r,
                 struct op_context *ctx);
/* Delete everything in the Trash for good. */
int  trash_empty(const char *trash, struct op_report *r, struct op_context *ctx);
/* How many things are in it. */
size_t trash_count(const char *trash);
/* Is anything in it? (Reads one entry, not the whole folder.) */
bool trash_has_items(const char *trash);
/* The auto-delete (Settings > Storage > Trash; transferk sweeps). When a
 * note (its `size` bytes of text) says the item was put in the Trash:
 * its DeletionDate, exactly YYYY-MM-DDTHH:MM:SS as trash_note writes it,
 * as Unix time. false for a missing or malformed date, and for one
 * before 2020 (written while the clock was unknown: its age is unknown,
 * so it is never auto-deleted). */
bool trash_note_date(const char *text, size_t size, int64_t *when);
/* Every item whose note says it has been in the Trash `age` seconds or
 * longer at `now`: `found` gets its name in the files folder (return
 * false to stop: that one is taken). Items without a readable note, with
 * a date ahead of `now`, or whose note is bigger than trash_note writes,
 * are left. At most `notes_max` entries of info/ are read per call
 * (transferk: TRASH_SWEEP_NOTES_MAX), starting after the first *from
 * (names only, skipped); *from is set to where the next call starts (0
 * after the folder's end), so every note is reached in turn. The count
 * found, or a negative errno (-EINVAL for age 0, an unknown clock or no
 * `from`). */
#define TRASH_SWEEP_NOTES_MAX 4096
int  trash_expired(const char *trash, int64_t now, uint32_t age, uint32_t *from,
                   uint32_t notes_max, bool (*found)(void *arg, const char *name), void *arg);
/* The Trash's limits (K895: "when the disk is low" and the size limit;
 * transferk sweeps). The `max` items whose notes are oldest, oldest
 * first (ties by name), into out[]: their names in the files folder and
 * the notes' dates. Only items with a dated note (trash_note_date) not
 * ahead of `now` and whose file is there - an item whose age is unknown
 * is never chosen. At most `notes_max` entries of info/ are read; with
 * more, *partial says so and the oldest of those read are given. The
 * count, or a negative errno. */
struct trash_aged {
    char    name[FILE_NAME_MAX];
    int64_t when;
};
int  trash_oldest(const char *trash, int64_t now, struct trash_aged *out, uint32_t max,
                  uint32_t notes_max, bool *partial);
/* The bytes of `path` - a file, a link (its own size, never followed) or a
 * folder with everything in it - added to *bytes, reading at most *budget
 * entries (lowered by those read). *partial is set when something was
 * left out: the budget ran out, folders deeper than 24, or a folder that
 * can't be read - *bytes is then at least what was counted. 0, or the
 * path's own error. */
int  trash_tree_bytes(const char *path, uint32_t *budget, uint64_t *bytes, bool *partial);

/* ================================================== homes (trash.c) */

/* The home folder of whoever runs this: /home/NAME, if it exists.
 * 0, -ENOENT (no home) or -ENAMETOOLONG. */
int  home_folder(char *out);
/* The Desktop folder in it, /home/NAME/Desktop: what the desktop shows
 * as icons on the wallpaper (and where a drop on the wallpaper goes).
 * With `create`, it is made when missing (a file of that name is left
 * alone: -ENOTDIR). 0, -ENOENT (no home), or the error. */
#define DESKTOP_FOLDER_NAME "Desktop"
int  desktop_folder(char *out, bool create);

/* ================================================================ drop.c */

/*
 * DRAG AND DROP: what dropping files into a folder does (protocol.h,
 * "DRAG AND DROP", carries only the paths; the program that takes the
 * drop decides and does the work with its own rights).
 *
 * The action, as Windows Explorer chooses it: Ctrl copies, Shift moves
 * (Ctrl wins when both are held); with neither, items on the same volume
 * as the destination are moved and items from another volume are copied.
 * The source says what it allows (DROP_COPY | DROP_MOVE: no move out of
 * a folder it can't change); a choice it doesn't allow falls back to the
 * other one, unless a key asked for it.
 */
#define DROP_COPY   1u              /* the same values as WM_DRAG_COPY / MOVE */
#define DROP_MOVE   2u
uint32_t drop_choose(bool same_volume, bool ctrl, bool shift, uint32_t allowed);

/* Are `a` and `b` (any paths) on one volume, so a move is a rename? */
bool same_volume_paths(const char *a, const char *b);
/* Do two answers of fs_info describe the same volume? */
bool volume_same(const struct fs_info *a, const struct fs_info *b);

/* Why the drop of `paths` into folder `dest` can't be done (NULL: it
 * can), as a sentence: a folder into itself or one of its own folders,
 * a destination that can't be changed, moving everything into the folder
 * it is already in (nothing would happen), a source that is gone, or a
 * volume. `action` is DROP_COPY or DROP_MOVE. */
const char *drop_problem(const char *const *paths, size_t count, const char *dest,
                         uint32_t action, char *buffer, size_t size);

/* Both together: the action for a drop now (0: none, with the reason in
 * `why` when given). The first path's volume decides "same volume". */
uint32_t drop_decide(const char *const *paths, size_t count, const char *dest, bool ctrl,
                     bool shift, uint32_t allowed, char *why, size_t why_size);

/*
 * A drop on the Trash (Files' sidebar place): always "move to the Trash"
 * (a transferk Trash job, as Delete), whatever Ctrl and Shift say. Refused, with
 * the sentences Delete gives: a volume (the folders right under /), the
 * Trash itself or anything in it, an item on a read-only volume (or in a
 * folder that can't be changed), a source that is gone, and a source
 * that doesn't allow moving. One refused item refuses the whole drop.
 * `trash` is the Trash folder (trash_folder; "" when there is none).
 * trash_drop_decide: DROP_MOVE, or 0 with the reason in `why`.
 */
const char *trash_drop_problem(const char *const *paths, size_t count, const char *trash,
                               uint32_t allowed, char *buffer, size_t size);
uint32_t trash_drop_decide(const char *const *paths, size_t count, const char *trash,
                           uint32_t allowed, char *why, size_t why_size);

/* What opens a file (not a folder): open_command_for's program alone,
 * written to `out` (FILE_PATH_MAX) - the file itself when it is a
 * program, else the person's default app for its type (Settings >
 * Default apps; default_apps.c below), or the built-in one. For callers
 * that need only the program (an icon, a test); what is run needs
 * open_command_for (an option may go before the file). */
void open_program_for(const char *path, enum item_kind kind, char *out);

/* ======================================================= default_apps.c */

/*
 * THE DEFAULT APPS (Settings > Apps > Default apps; docs/SETTINGS.md
 * "Default apps"). Which program opens each type of file is the person's
 * choice, kept in the "defaultapps" settings domain; the rules of the
 * types and the stored text are default_apps_rules.h. open_command_for is
 * what Files, the desktop's icons and the Run box use to open a file, so
 * the choice is the one every place opens with.
 *
 * A choice is checked again each time it is used: a program chosen by its
 * place that is gone, is no longer a program, or may no longer run
 * (the kernel's trusted places), or an app that was uninstalled, is not
 * started - the type's built-in program is, and `fell_back` says so, for
 * the caller to tell the person.
 */
struct open_command {
    char              program[FILE_PATH_MAX];   /* what to start            */
    const char       *flag;                     /* an option before the file
                                                   ("--install-app"), or NULL */
    bool              runs_itself;              /* program is the file      */
    enum default_type type;                     /* DT_COUNT when it runs itself */
    bool              fell_back;                /* the person's choice couldn't
                                                   be used: the built-in one */
};
/* Does the file at `path` of `kind` run as a program when opened? In
 * /bin (KIND_PROGRAM), or a plain file whose name gives no type and that
 * starts like an ELF file; a name with a type ("holiday.jpg") opens by
 * that type whatever the bytes (K1458). Reads the file's first bytes. */
bool opens_as_program(const char *path, enum item_kind kind);
/* How to open the file at `path` of `kind` (not a folder): the file
 * itself when it is a program (opens_as_program), else the person's
 * default app for its type, else the built-in one. */
void open_command_for(const char *path, enum item_kind kind, struct open_command *out);
/* The type of a file for "open it with" (DT_COUNT for a folder, a
 * shortcut or a program). */
enum default_type default_type_of(const char *path, enum item_kind kind);
/* The person's choice for type `t` as stored now (the built-in when
 * nothing, or nothing valid, is stored). */
void default_app_read(enum default_type t, struct default_choice *out);
/* May `c` be used now? 0, or a negative error with the reason in words
 * in `why` (may be NULL): a system program must be one of the built-in
 * apps (app_catalog.h); an app must be installed and have a window; a
 * place must be a whole path to a regular file that starts like an ELF
 * program, that the person may run and that the kernel's trusted places
 * allow (SECURITY_CHECK_EXEC). The built-in choice is always 0. */
int  default_app_check(const struct default_choice *c, char *why, size_t why_size);
/* What to start for choice `c` of type `t` (program and flag), whether
 * `c` can be used or not (no check here). */
void default_app_command(enum default_type t, const struct default_choice *c,
                         struct open_command *out);
/* The setting is the person's (Settings' page is person-only): write
 * choice `c` for `t` (the built-in: the setting is removed). Checked with
 * default_app_check first. 0, or the check's or the save's error. */
int  default_app_write(enum default_type t, const struct default_choice *c, char *why,
                       size_t why_size);
/* What the person calls choice `c` for type `t`: the built-in app's or
 * an installed app's title ("Photos"), or a program's file name. */
void default_choice_title(enum default_type t, const struct default_choice *c, char *out,
                          size_t size);
/* Every type back to its built-in program. 0, or the save's error. */
int  default_apps_reset(void);
/* For the self-tests: keep the domain in `folder` instead of /config
 * (NULL: /config again). */
void default_apps_test_folder(const char *folder);
/* The picture Files shows for an item of this kind, by its name in /res
 * ("folder" for /res/folder.bmp; "image", "app", "file"). */
const char *kind_icon_name(enum item_kind kind);

/* ============================================================ shortcut.c */

/* Shortcuts (shortcut.c: the files; shortcut_text.h: the text - its
 * format, name_is_shortcut, shortcut_parse, shortcut_format). */
#include "fileops/shortcut_text.h"
_Static_assert(SHORTCUT_TARGET_MAX == FILE_PATH_MAX, "a target is any path");
#define ITEM_SHORTCUT_SHIFT 24      /* struct item: the target's kind + 1 */

/* Read shortcut file `path` (shortcut_parse): also -EFBIG (over SHORTCUT_MAX_BYTES) and the
 * file's own errors. */
int  shortcut_read(const char *path, struct shortcut *out);
/* Make a shortcut to `target` in folder `dir`, named as the target (a
 * free name: "Projects (2)"), written whole or not at all
 * (file_save_atomic). Its path in `made` (may be NULL). 0, or -EINVAL,
 * -ENAMETOOLONG, -EEXIST, or the write's error (-EACCES, -EROFS...). */
int  shortcut_create(const char *dir, const char *target, char *made, size_t made_size);
/* Where shortcut `path` leads: its target in `target` (FILE_PATH_MAX;
 * set whenever the shortcut could be read) and the target's kind in
 * `kind` (may be NULL; a shortcut to a shortcut counts as a file - never
 * followed). 0; -ENOENT: the target is gone; -EIO: the shortcut itself
 * can't be read; -EINVAL: it isn't a valid shortcut. */
int  shortcut_resolve(const char *path, char *target, enum item_kind *kind);
/* For a listing: the ITEM_SHORTCUT bits of shortcut `path` (0: broken). */
uint32_t shortcut_target_bits(const char *path);
/* A listed shortcut's target kind; KIND_COUNT when it is broken. */
enum item_kind item_shortcut_kind(const struct item *it);
/* The kind whose picture an item shows: a shortcut's target's (a
 * broken one's: a file's); anything else its own. */
enum item_kind item_icon_kind(const struct item *it);

/* shortcut_badge.c: the shortcut mark over an icon's bottom left - a
 * white rounded tile with an accent arrow, `size` pixels square (18 on a
 * 48-pixel icon, 8 on a 16-pixel one: SHORTCUT_BADGE_PX). The two parts
 * apart, for a toolkit that tints each; or both at once. */
struct gfx_surface;
#define SHORTCUT_BADGE_PX(icon) ((icon) * 3 / 8 > 6 ? (icon) * 3 / 8 : 6)
void shortcut_badge_tile(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                         uint32_t color);
void shortcut_badge_arrow(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                          uint32_t color);
void shortcut_badge_draw(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                         uint32_t accent);

#endif
