/*
 * main.c - the explorer's state and what it is built on: the history,
 * the status line, the selection, the remembered lists (Recent,
 * Starred), the sidebar's places, reading folders, starting programs,
 * the settings, and main().
 *
 * See files.h for the big picture. In short: `app` (struct explorer) is
 * everything the window shows; view.c describes the window from it (kui),
 * update.c turns kui's messages into calls here and in commands.c, and kui
 * redraws what changed. Nothing here draws.
 *
 * PAGES THAT ARE NOT FOLDERS
 * Recent, Starred and Computer are kept in the history like folders,
 * under made-up paths ("recent:", "starred:", "computer:" - see
 * TAG_* in files.h), so Back and Forward simply work. Recent and Starred
 * are listings of paths from anywhere (listing_load_paths); Computer
 * has no listing at all, only the volumes' cards.
 *
 * WHAT FILES REMEMBERS (settings domain "files", res/defaults/files.conf)
 * Besides the view and the window, two lists: the files opened here
 * lately (Recent shows them, together with Notepad's own recent files)
 * and what you starred. Both are read again whenever the window comes
 * back to the front, so two Files windows agree.
 *
 * WHAT WAS READ, AND WHAT IS SHOWN
 * `full` holds the folder as read, sorted; `app.list` is the part of it
 * the search field lets through (a view that borrows full's names). So
 * typing a search or clicking a column never reads the disk again.
 *
 * READING A FOLDER NEVER FREEZES THE WINDOW
 * Every folder is read by a kui task (loader.c: on a worker thread), and
 * what was asked for - open it and remember it in the history, read it
 * again keeping the selection, go back - waits in a `struct load` until
 * the task's message comes (load_done). The newest request wins: one
 * that is overtaken is cancelled and its result thrown away. After 120 ms
 * the status bar says how far the read got, and Esc stops it.
 *
 * PROGRAMS WE START
 * Opening a picture starts Photos (imgview), a text file Notepad, a
 * program itself. They are our children, so we must collect their exit
 * codes (else they stay "zombies" in the process table): a kui timer looks
 * twice a second while any are running and asks with WAIT_NO_HANG, never
 * blocking. A child that crashed or failed gets a message - its own error
 * went to the console, which nobody sees under the desktop.
 *
 * Standalone (no desktop, our window IS the screen) a child can't get
 * the screen while we hold it. So there we step aside: hide our window
 * (kui_app_show), run the child once the window is gone, and come back
 * when it ends - like a full-screen game launcher.
 */
#include "files.h"
#include "golden.h"

struct explorer app;
struct settings *files_prefs;

#define HISTORY_MAX     32
#define MAX_CHILDREN    64      /* programs started and not yet ended:   */
                                /* also the most Open starts at once     */
#define OPEN_MANY_ASK   15      /* opening more asks first (as Windows)  */
#define RECENT_MAX      12
#define STARRED_MAX     32
#define LIST_BUDGET     900     /* bytes of paths in one settings line   */
#define LOAD_QUIET_MS   120     /* a read this quick shows no "Reading..." */
#define LOAD_TICK_MS    100
#define LOADS_MAX       8       /* reads in flight (the overtaken finishing) */
#define CHILDREN_MS     500

static uint64_t last_load;              /* when the listing was installed */
/* The folder (or page) as read, sorted; app.list is the part of it the
 * search lets through (listing_filter: it borrows full's names). */
static struct listing full;

/* Every failure of an operation goes into the log (the message box only
 * has room for the first few). A burst is limited in log.c. */
static void log_failure(const char *line)
{
    files_log("%s", line);
}

/* ------------------------------------------------------------ timers -- */

int files_timer(uint32_t msg, uint32_t ms, bool repeat)
{
    if (app.kapp == NULL)
        return 0;
    int id = kui_timer_start(app.kapp, msg, ms, repeat);
    if (id < 0) {
        files_log("no timer for message %u: %s", msg, error_name(id));
        return 0;
    }
    return id;
}

void files_timer_stop(int *id)
{
    if (*id > 0 && app.kapp != NULL)
        kui_timer_stop(app.kapp, *id);
    *id = 0;
}

/* ----------------------------------------------------------- history -- */

/* Two stacks of folders (or page tags): where Back and Forward lead.
 * When full, the oldest entry is forgotten. */
static char back_stack[HISTORY_MAX][FILE_PATH_MAX];
static char forward_stack[HISTORY_MAX][FILE_PATH_MAX];
static int back_count, forward_count;

static void stack_push(char (*stack)[FILE_PATH_MAX], int *count, const char *path)
{
    if (*count == HISTORY_MAX) {
        memmove(stack[0], stack[1], (HISTORY_MAX - 1) * FILE_PATH_MAX);
        (*count)--;
    }
    strlcpy(stack[(*count)++], path, FILE_PATH_MAX);
}

bool history_can(int direction)
{
    return direction < 0 ? back_count > 0 : forward_count > 0;
}

/* ---------------------------------------------------------- the status -- */

static int status_timer;

static void status_arm(uint64_t until)
{
    app.status_until = until;
    files_timer_stop(&status_timer);
    uint64_t now = uptime_ms();
    status_timer = files_timer(MSG_STATUS_TICK, until > now ? (uint32_t)(until - now) : 1,
                               false);
}

void set_status(const char *text, bool error)
{
    strlcpy(app.status, text, sizeof app.status);
    app.status_is_error = error;
    status_arm(uptime_ms() + STATUS_SHOW_MS);
}

void show_progress(const char *text)
{
    set_status(text, false);
}

/* Clear the status line if it still says `text` (a progress line that
 * is done). */
void clear_status_if(const char *text)
{
    if (app.status[0] != '\0' && strcmp(app.status, text) == 0)
        app.status[0] = '\0';
}

/* MSG_STATUS_TICK: a message's time is up (or, renewed meanwhile, the
 * timer is set again for the rest). */
void status_tick(void)
{
    status_timer = 0;
    if (app.status[0] == '\0')
        return;
    if (uptime_ms() >= app.status_until)
        app.status[0] = '\0';
    else
        status_arm(app.status_until);
}

/* --------------------------------------------------------- selection -- */

static void reveal(long i)
{
    if (app.kapp != NULL && i >= 0)
        kui_list_reveal(kui_app_ui(app.kapp), view_list_id(), (uint32_t)i);
}

/*
 * WOULD OPEN RUN A PROGRAM? (audit 18 F1)
 * The view marks Open as the person's when a selected item would run as
 * a program, and asks every frame. Walking a 100 000-item selection per
 * frame, and reading every extensionless file's first bytes on the UI
 * thread when it changed, froze the window. So the selection keeps two
 * counts as it changes (set_selected, build_view): items that surely run
 * (a program, a shortcut to one) and items whose bytes decide (a file
 * whose name gives no type, K1458). The answer is then read off the
 * counts; only when it hangs on bytes are they read - here for a few
 * (SNIFF_HERE_MAX), else by a kui task, the mark staying the person's
 * until the task says otherwise (never an agent's by a guess). Once per
 * selection (selection_gen), not per frame. open_file's gate checks
 * every item again as it opens; this is only the mark.
 */
#define SNIFF_HERE_MAX 8
static uint64_t selection_gen = 1;      /* changes with every selection change */
static size_t selected_runs;            /* selected items that surely run      */
static size_t selected_unsure;          /* ... whose bytes decide              */

/* 2: it runs (a program, a shortcut to one); 1: its bytes decide; 0: it
 * doesn't. Nothing in the Trash runs (F13). */
static int run_class(const struct item *it)
{
    if (app.in_trash || it->kind == KIND_FOLDER)
        return 0;
    if (it->kind == KIND_PROGRAM)
        return 2;
    if (it->kind == KIND_SHORTCUT)
        return item_shortcut_kind(it) == KIND_PROGRAM ? 2 : 0;
    if (it->kind != KIND_FILE)
        return 0;
    return default_type_of(item_name(&app.list, it), KIND_FILE) == DT_OTHER ? 1 : 0;
}

static void count_run_class(const struct item *it, bool add)
{
    int c = run_class(it);
    size_t *n = c == 2 ? &selected_runs : c == 1 ? &selected_unsure : NULL;
    if (n != NULL)
        *n = add ? *n + 1 : *n - 1;
}

void set_selected(long i, bool on)
{
    if (i < 0 || i >= (long)app.list.count) {
        files_log("internal: selecting item %ld of %lu (ignored)", i,
                  (unsigned long)app.list.count);
        return;
    }
    struct item *it = &app.list.items[i];
    if (it->selected == on)
        return;
    it->selected = on;
    selection_gen++;
    count_run_class(it, on);
    if (on) {
        app.selected++;
        app.selected_bytes += it->size;
    } else {
        app.selected--;
        app.selected_bytes -= it->size;
    }
}

void clear_selection(void)
{
    for (size_t i = 0; i < app.list.count && app.selected > 0; i++)
        set_selected((long)i, false);
}

void set_focus(long i)
{
    app.focus = i >= 0 && i < (long)app.list.count ? i : -1;
}

/* Select only `i` and give it the focus. */
void select_only(long i)
{
    clear_selection();
    if (i < 0 || i >= (long)app.list.count)
        return;
    set_selected(i, true);
    set_focus(i);
    app.anchor = i;
    reveal(i);
}

/* Shift+click / Shift+arrow: exactly from..to is selected (`add`: added
 * to what is, Ctrl+Shift). The focus goes to `to`. */
void select_range(long from, long to, bool add)
{
    long count = (long)app.list.count;
    if (count == 0)
        return;
    from = from < 0 ? 0 : from >= count ? count - 1 : from;
    to = to < 0 ? 0 : to >= count ? count - 1 : to;
    long lo = from < to ? from : to, hi = from < to ? to : from;
    if (!add)
        for (long k = 0; k < count; k++)
            set_selected(k, k >= lo && k <= hi);
    else
        for (long k = lo; k <= hi; k++)
            set_selected(k, true);
    set_focus(to);
    app.anchor = from;
}

/* The item the commands act on when only one is meant: the focused one
 * if selected, else the first selected one; -1 if none. */
long primary_item(void)
{
    if (app.focus >= 0 && app.focus < (long)app.list.count &&
        app.list.items[app.focus].selected)
        return app.focus;
    for (size_t i = 0; i < app.list.count && app.selected > 0; i++)
        if (app.list.items[i].selected)
            return (long)i;
    return -1;
}

/* The full path of the primary item; false if there is none. */
bool primary_path(char *out)
{
    long i = primary_item();
    return i >= 0 && item_path(&app.list, &app.list.items[i], out) == 0;
}

/*
 * Full paths of the selected items, in a new block (free it). A path
 * that doesn't fit FILE_PATH_MAX (a name from a disk made elsewhere, deep
 * in a long path) refuses the whole selection with a message - before,
 * it was silently left out, so a Delete or a Copy did less than it said.
 */
char (*selected_paths(size_t *count))[FILE_PATH_MAX]
{
    *count = 0;
    if (app.selected == 0)
        return NULL;
    char (*paths)[FILE_PATH_MAX] = calloc(app.selected, FILE_PATH_MAX);
    if (paths == NULL) {
        dialog_message("Not enough memory", "There isn't enough memory to remember the "
                       "selected items. Select fewer, or close other programs.");
        return NULL;
    }
    for (size_t i = 0; i < app.list.count && *count < app.selected; i++) {
        if (!app.list.items[i].selected)
            continue;
        if (item_path(&app.list, &app.list.items[i], paths[*count]) < 0) {
            char message[DIALOG_TEXT_MAX];
            files_log("%s/%s: the path is too long for the selection", app.list.path,
                      item_name(&app.list, &app.list.items[i]));
            snprintf(message, sizeof message, "The path of \"%.200s\" is too long (more than "
                     "%d bytes) to work with here. Rename it, or a folder above it, to a "
                     "shorter name first.", item_name(&app.list, &app.list.items[i]),
                     FILE_PATH_MAX - 1);
            dialog_message("Path too long", message);
            free(paths);
            *count = 0;
            return NULL;
        }
        (*count)++;
    }
    return paths;
}

/* Is all of the selection starred? (Then Ctrl+D unstars it.) */
bool selection_all_starred(void)
{
    if (app.selected == 0)
        return false;
    for (size_t i = 0; i < app.list.count; i++) {
        char path[FILE_PATH_MAX];
        if (app.list.items[i].selected &&
            (item_path(&app.list, &app.list.items[i], path) < 0 || !is_starred(path)))
            return false;
    }
    return true;
}

/* -------------------------------------------------- remembered names -- */

/*
 * After a refresh, the same items should stay selected; after a paste or
 * a rename, the new names should be. The listing is re-read from
 * scratch, so selections are carried over BY NAME, through this small
 * hash set (open addressing, FNV-1a hash): O(n) for n items, where
 * comparing every new name with every old one would be O(n^2) - slow
 * with thousands of entries.
 */
struct name_set {
    const char **slots;
    size_t       mask;                  /* slots - 1 (a power of two)    */
};

static uint32_t hash_name(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s != '\0'; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

/* Make a set of `count` names (the strings are not copied: they must
 * outlive the set). false if there's no memory. */
static bool name_set_make(struct name_set *set, const char *const *names, size_t count)
{
    size_t slots = 16;
    while (slots < count * 2 && slots < ((size_t)1 << 30))
        slots *= 2;
    set->slots = calloc(slots, sizeof *set->slots);
    if (set->slots == NULL)
        return false;
    set->mask = slots - 1;
    for (size_t i = 0; i < count; i++) {
        size_t at = hash_name(names[i]) & set->mask;
        while (set->slots[at] != NULL && strcmp(set->slots[at], names[i]) != 0)
            at = (at + 1) & set->mask;
        set->slots[at] = names[i];
    }
    return true;
}

static bool name_set_has(const struct name_set *set, const char *name)
{
    size_t at = hash_name(name) & set->mask;
    while (set->slots[at] != NULL) {
        if (strcmp(set->slots[at], name) == 0)
            return true;
        at = (at + 1) & set->mask;
    }
    return false;
}

/* Select the items of the (new) listing named in `names`; the focus goes
 * to `focus_name` if given, else to the first one selected. */
void select_names(const char *const *names, size_t count, const char *focus_name)
{
    long first = -1;
    if (count > 0) {
        struct name_set set;
        if (name_set_make(&set, names, count)) {
            for (size_t i = 0; i < app.list.count; i++)
                if (name_set_has(&set, item_name(&app.list, &app.list.items[i]))) {
                    set_selected((long)i, true);
                    if (first < 0)
                        first = (long)i;
                }
            free(set.slots);
        }
    }
    long focus = first;
    if (focus_name != NULL)
        for (size_t i = 0; i < app.list.count; i++)
            if (strcmp(item_name(&app.list, &app.list.items[i]), focus_name) == 0) {
                focus = (long)i;
                break;
            }
    if (focus >= 0) {
        set_focus(focus);
        app.anchor = focus;
        reveal(focus);
    }
}

/* ------------------------------------------- remembered lists of paths -- */

/*
 * Recent files and starred items are lists of paths in the settings,
 * newest first. A settings line holds about a thousand characters, so
 * the oldest entries give way when the paths are long.
 */
static size_t read_list(struct settings *from, const char *section, const char *key,
                        char (*out)[FILE_PATH_MAX], size_t max)
{
    const char *items[SETTINGS_LIST_MAX];
    size_t n = settings_get_list(from, section, key, items,
                                 max < SETTINGS_LIST_MAX ? max : SETTINGS_LIST_MAX);
    size_t kept = 0;
    for (size_t i = 0; i < n; i++)
        if (items[i][0] == '/' && strlen(items[i]) < FILE_PATH_MAX)
            strlcpy(out[kept++], items[i], FILE_PATH_MAX);
    return kept;
}

static void write_list(const char *section, const char *key, const char *const *items,
                       size_t count)
{
    /* What fits in one line, newest first. (A single path too long for
     * it used to stop the list there: one long name emptied Recent.) */
    const char *kept[SETTINGS_LIST_MAX];
    size_t n = list_fit(items, count < SETTINGS_LIST_MAX ? count : SETTINGS_LIST_MAX,
                        LIST_BUDGET, kept);
    int err = settings_set_list(files_prefs, section, key, kept, n);
    if (err == 0)
        err = settings_save(files_prefs);   /* a failure only loses the list */
    if (err < 0)
        files_log("can't save the %s list in the settings: %s", section, error_name(err));
}

static char starred[STARRED_MAX][FILE_PATH_MAX];
static size_t starred_count;

/* Headless (scenes, the window's self-test), stars and recent files stay
 * in memory: the person's own lists are never touched by a test. */
static bool lists_in_memory(void)
{
    return app.scene || app.headless;
}

void load_starred(void)
{
    if (!lists_in_memory())
        starred_count = read_list(files_prefs, "starred", "items", starred, STARRED_MAX);
}

bool is_starred(const char *path)
{
    for (size_t i = 0; i < starred_count; i++)
        if (strcmp(starred[i], path) == 0)
            return true;
    return false;
}

/* Star `path` (newest first), or unstar it. */
void set_starred(const char *path, bool on)
{
    char keep[FILE_PATH_MAX];
    strlcpy(keep, path, sizeof keep);       /* `path` may point into starred[] */
    if (lists_in_memory()) {            /* a made-up home: nothing is saved */
        for (size_t i = 0; i < starred_count; i++)
            if (strcmp(starred[i], keep) == 0) {
                memmove(starred[i], starred[i + 1], (starred_count - i - 1) * FILE_PATH_MAX);
                starred_count--;
                break;
            }
        if (on && starred_count < STARRED_MAX) {
            memmove(starred[1], starred[0], starred_count * FILE_PATH_MAX);
            strlcpy(starred[0], keep, FILE_PATH_MAX);
            starred_count++;
        }
        return;
    }
    settings_refresh(files_prefs);
    load_starred();
    const char *list[STARRED_MAX];
    size_t n = 0;
    if (on)
        list[n++] = keep;
    for (size_t i = 0; i < starred_count && n < STARRED_MAX; i++)
        if (strcmp(starred[i], keep) != 0)
            list[n++] = starred[i];
    write_list("starred", "items", list, n);
    load_starred();
}

/* A file was opened from here: first in Recent. */
void remember_recent(const char *path)
{
    if (lists_in_memory())
        return;
    static char recent[RECENT_MAX][FILE_PATH_MAX];     /* 48 KiB: off the stack */
    settings_refresh(files_prefs);
    size_t count = read_list(files_prefs, "recent", "files", recent, RECENT_MAX);
    const char *list[RECENT_MAX];
    size_t n = 0;
    list[n++] = path;
    for (size_t i = 0; i < count && n < RECENT_MAX; i++)
        if (strcmp(recent[i], path) != 0)
            list[n++] = recent[i];
    write_list("recent", "files", list, n);
}

/* What Recent holds: ours (from `ours`), then Notepad's own recent files
 * (opened from its File menu or saved there; its settings in `folder`),
 * each once. At most 2 * RECENT_MAX paths in `paths`. */
static size_t recent_paths(struct settings *ours, const char *folder,
                           char (*paths)[FILE_PATH_MAX])
{
    static char theirs[RECENT_MAX][FILE_PATH_MAX];  /* 48 KiB: off the stack */
    size_t n = read_list(ours, "recent", "files", paths, RECENT_MAX);
    struct settings *notepad = settings_open_in(folder, "notepad");
    if (notepad != NULL) {
        size_t m = read_list(notepad, "recent", "files", theirs, RECENT_MAX);
        for (size_t i = 0; i < m && n < 2 * RECENT_MAX; i++) {
            bool seen = false;
            for (size_t k = 0; k < n && !seen; k++)
                seen = strcmp(paths[k], theirs[i]) == 0;
            if (!seen)
                strlcpy(paths[n++], theirs[i], FILE_PATH_MAX);
        }
        settings_close(notepad);
    }
    return n;
}

_Static_assert(2 * RECENT_MAX <= FILES_SAVED_MAX && STARRED_MAX <= FILES_SAVED_MAX,
               "json.c's buffer holds either list");

size_t files_saved_paths(const char *folder, bool recent, char (*out)[FILE_PATH_MAX],
                         size_t max)
{
    static char paths[2 * RECENT_MAX][FILE_PATH_MAX];
    struct settings *ours = settings_open_in(folder, "files");
    if (ours == NULL)
        return 0;                       /* a bad folder, or no memory: none */
    size_t n = recent ? recent_paths(ours, folder, paths)
                      : read_list(ours, "starred", "items", paths, STARRED_MAX);
    settings_close(ours);
    size_t kept = n < max ? n : max;
    for (size_t i = 0; i < kept; i++)
        strlcpy(out[i], paths[i], FILE_PATH_MAX);
    return kept;
}

/* What Recent shows (recent_paths). */
static int load_recent_listing(struct listing *out)
{
    if (lists_in_memory())
        return listing_load_paths(out, TAG_RECENT, NULL, 0);
    /* Off the stack (36 paths of 4 KiB); only ever used here, on the
     * window's thread, and done with when this returns. */
    static char paths[2 * RECENT_MAX][FILE_PATH_MAX];
    settings_refresh(files_prefs);
    size_t n = recent_paths(files_prefs, SETTINGS_FOLDER, paths);
    const char *list[2 * RECENT_MAX];
    for (size_t i = 0; i < n; i++)
        list[i] = paths[i];
    return listing_load_paths(out, TAG_RECENT, list, n);
}

static int load_starred_listing(struct listing *out)
{
    if (!lists_in_memory()) {
        settings_refresh(files_prefs);
        load_starred();
    }
    const char *list[STARRED_MAX];
    for (size_t i = 0; i < starred_count; i++)
        list[i] = starred[i];
    return listing_load_paths(out, TAG_STARRED, list, starred_count);
}

/* ------------------------------------------------------------ places -- */

static struct place *add_place(enum place_kind kind, const char *path, const char *label)
{
    if (app.place_count >= MAX_PLACES)
        return NULL;
    struct place *p = &app.places[app.place_count++];
    memset(p, 0, sizeof *p);
    p->kind = (uint8_t)kind;
    p->volume = -1;
    strlcpy(p->path, path, sizeof p->path);
    strlcpy(p->label, label, sizeof p->label);
    return p;
}

/* The self-test's own Trash for a window on a real folder (the test may
 * run as an account with no home, and must not touch a person's Trash);
 * empty: the home's, as always. */
static char trash_instead[FILE_PATH_MAX];

void files_use_trash(const char *trash)
{
    strlcpy(trash_instead, trash != NULL ? trash : "", sizeof trash_instead);
}

/*
 * The sidebar: Home, Recent, Starred, Trash, your starred folders, then
 * the drives. The kernel has no "list the mounts" call, but every mount
 * point is a folder of /, and fs_info describes each (volumes.c); drives
 * that are not mounted (ejected) come from volume_list. Read again with
 * every folder change, and whenever the drives change (watch_tick) - a
 * USB drive may have come or gone. A made-up home (a scene) keeps the
 * places it was given.
 */
void load_places(void)
{
    if (app.scene) {
        app.volume = app.mode == MODE_FOLDER ? 0 : -1;  /* the home is on "/" */
        return;
    }
    /* The last scan's names: an ejected drive keeps its label's name. */
    static struct volume before[MAX_VOLUMES];
    int before_count = app.volume_count;
    memcpy(before, app.volumes, sizeof before);
    app.volume_count = volumes_scan(app.volumes, MAX_VOLUMES);
    volumes_keep_names(app.volumes, app.volume_count, before, before_count);
    app.place_count = 0;

    /* Your home: /home/NAME, which only you (and root) can see. */
    struct account_entry me;
    struct file_info info;
    app.home[0] = '\0';
    bool known = identity(&me) == 0;
    app.is_root = known && me.uid == 0;     /* may unmount fixed disks too */
    if (known &&
        snprintf(app.home, sizeof app.home, "/home/%s", me.name) < (int)sizeof app.home &&
        file_stat(app.home, &info) == 0 && info.type == FILE_TYPE_DIR)
        add_place(PLACE_HOME, app.home, "Home");
    else
        app.home[0] = '\0';
    /* The desktop's folder (its icons on the wallpaper), when there is one;
     * the desktop makes it, Files only shows it. */
    char desktop[FILE_PATH_MAX];
    if (app.home[0] != '\0' && desktop_folder(desktop, false) == 0)
        add_place(PLACE_DESKTOP, desktop, "Desktop");
    add_place(PLACE_RECENT, TAG_RECENT, "Recent");
    add_place(PLACE_STARRED, TAG_STARRED, "Starred");
    app.trash[0] = app.trash_files[0] = '\0';
    bool trash = trash_instead[0] != '\0'
                     ? strlcpy(app.trash, trash_instead, sizeof app.trash) < sizeof app.trash
                     : app.home[0] != '\0' && trash_folder(app.trash) == 0;
    if (trash && trash_files_folder(app.trash, app.trash_files) == 0) {
        add_place(PLACE_TRASH, app.trash_files, "Trash");
        app.trash_full = trash_has_items(app.trash);   /* not a count: one entry */
    } else {
        app.trash[0] = app.trash_files[0] = '\0';
    }

    /* Starred folders, as bookmarks. */
    int bookmarks = 0;
    for (size_t i = 0; i < starred_count && bookmarks < MAX_BOOKMARKS; i++)
        if (file_stat(starred[i], &info) == 0 && info.type == FILE_TYPE_DIR &&
            add_place(PLACE_BOOKMARK, starred[i], path_name(starred[i])) != NULL)
            bookmarks++;

    add_place(PLACE_DRIVES, TAG_COMPUTER, "Drives");
    for (int i = 0; i < app.volume_count; i++) {
        if (app.volumes[i].kind == VOLUME_SYSTEM)
            continue;                   /* /bin and /res: on the Computer page */
        struct place *p = add_place(PLACE_DRIVE, app.volumes[i].path, app.volumes[i].name);
        if (p != NULL)
            p->volume = (int8_t)i;
    }
    app.volume = app.mode == MODE_FOLDER ? volume_holding(app.volumes, app.volume_count,
                                                          app.list.path)
                                         : -1;
    if (app.card_focus >= app.volume_count)
        app.card_focus = 0;
}

/* Is the folder that `path` was on - its top-level folder, the mount
 * point - gone? (Ejecting a drive removes its /diskN.) */
bool drive_gone(const char *path)
{
    if (path[0] != '/' || path_is_root(path))
        return false;
    char top[FILE_PATH_MAX];
    strlcpy(top, path, sizeof top);
    char *slash = strchr(top + 1, '/');
    if (slash != NULL)
        *slash = '\0';
    struct file_info info;
    return file_stat(top, &info) < 0;
}

/* --------------------------------------------- the view of the listing -- */

static void update_title(void)
{
    if (app.kapp == NULL)
        return;
    char title[WM_TITLE_MAX];
    static struct crumb last[MAX_CRUMBS];
    int n = view_crumbs(last, MAX_CRUMBS);
    const char *name = n > 0 ? last[n - 1].label : "Files";
    if (app.mode == MODE_FOLDER && path_is_root(app.list.path))
        name = "/";
    snprintf(title, sizeof title, "%s - Files", name);
    kui_set_title(app.kapp, title);
}

static bool matches_search(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return name_contains(item_name(l, it), app.search_text);
}

static bool not_the_trash(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return strcmp(item_name(l, it), ".Trash") != 0;
}

static enum view_mode mode_of(const char *path)
{
    if (strcmp(path, TAG_RECENT) == 0)
        return MODE_RECENT;
    if (strcmp(path, TAG_STARRED) == 0)
        return MODE_STARRED;
    if (strcmp(path, TAG_COMPUTER) == 0)
        return MODE_COMPUTER;
    return MODE_FOLDER;
}

/* The view's selection goes back into `full` (before the view is made
 * again, or `full` sorted). */
static void selection_to_full(void)
{
    for (size_t i = 0; i < app.list.count; i++) {
        const struct item *it = &app.list.items[i];
        if (it->origin < full.count)
            full.items[it->origin].selected = it->selected;
    }
}

/* app.list = the items of `full` the search lets through, in full's
 * order, selected as they are in `full`. No disk access: typing in the
 * search field filters thousands of entries instantly. */
static void build_view(void)
{
    listing_free(&app.list);
    int err = listing_filter(&app.list, &full,
                             app.search_text[0] != '\0' ? matches_search : NULL, NULL);
    if (err < 0) {
        files_log("no memory to show %s (%lu entries)", full.path, (unsigned long)full.count);
        set_status("There isn't enough memory to show this folder.", true);
        strlcpy(app.list.path, full.path, sizeof app.list.path);
    }
    app.selected = 0;
    app.selected_bytes = 0;
    selected_runs = selected_unsure = 0;
    selection_gen++;
    for (size_t i = 0; i < app.list.count; i++)
        if (app.list.items[i].selected) {
            app.selected++;
            app.selected_bytes += app.list.items[i].size;
            count_run_class(&app.list.items[i], true);
        }
    view_listing_changed();
}

/* Make the view again (the search changed, or `full` was sorted),
 * keeping the selection and - if it is still shown - the focused item. */
void rebuild_view(void)
{
    char focus_name[FILE_NAME_MAX] = "";
    if (app.focus >= 0 && app.focus < (long)app.list.count)
        strlcpy(focus_name, item_name(&app.list, &app.list.items[app.focus]),
                sizeof focus_name);
    selection_to_full();
    build_view();
    app.focus = app.anchor = -1;
    if (focus_name[0] != '\0')
        for (size_t i = 0; i < app.list.count; i++)
            if (strcmp(item_name(&app.list, &app.list.items[i]), focus_name) == 0) {
                app.focus = app.anchor = (long)i;
                break;
            }
    if (app.focus >= 0)
        reveal(app.focus);
}

/* Sort what was read again (in memory: the disk isn't read again),
 * keeping the selection and the focus. */
void resort(void)
{
    if (app.mode == MODE_RECENT)
        return;                         /* newest first, always */
    uint64_t start = uptime_ms();
    selection_to_full();
    listing_sort(&full, app.sort, app.descending);
    rebuild_view();
    uint64_t took = uptime_ms() - start;
    if (took >= LOAD_SLOW_LOG_MS)
        files_log("slow: sorting %lu entries took %lu ms", (unsigned long)full.count,
                  (unsigned long)took);
}

void search_set(const char *text, size_t length)
{
    char typed[sizeof app.search_text];
    size_t n = length < sizeof typed - 1 ? length : sizeof typed - 1;
    memcpy(typed, text, n);
    typed[n] = '\0';
    if (strcmp(typed, app.search_text) == 0)
        return;
    strlcpy(app.search_text, typed, sizeof app.search_text);
    rebuild_view();                     /* in memory, from what was read */
}

/* The folder shown, watched for changes made elsewhere (a program saving
 * a file, the Terminal, another Files window): its modification time,
 * as when it was read. */
static int64_t watch_modified, watch_read_at;
static bool watch_valid;

/* `read`: the read that gave the listing, with the folder's time as it
 * was BEFORE the read (audit 18 F4; a change during a long read is then
 * seen). NULL (a page made here, a scene): the time now. */
static void watch_remember(const struct folder_read *read)
{
    if (read != NULL && strcmp(read->shown, full.path) == 0) {
        watch_valid = app.mode == MODE_FOLDER && read->time_valid;
        watch_modified = watch_valid ? read->modified : 0;
        watch_read_at = read->read_at;
        return;
    }
    struct file_info info;
    watch_valid = app.mode == MODE_FOLDER && file_stat(full.path, &info) == 0;
    watch_modified = watch_valid ? info.modified : 0;
    watch_read_at = 0;
    unix_time(&watch_read_at);
}

/*
 * The folder shown changes without a word to us: a program saves a file
 * there, the Terminal makes one, another window deletes one. The file
 * systems note the time of the last change in the folder itself, so one
 * file_stat now and then (MSG_WATCH) tells whether to read it again. A
 * change within the second it was read can't be told from the read
 * itself: then it is read once more, a second later. A folder that
 * disappeared is noticed the same way (reload goes up). (There are no
 * change notifications from the kernel yet: K164's other half.)
 */
bool folder_changed_outside(void)
{
    if (!watch_valid || app.mode != MODE_FOLDER || app.scene)
        return false;
    struct file_info info;
    int64_t now = 0;
    unix_time(&now);
    return !(file_stat(full.path, &info) == 0 && info.type == FILE_TYPE_DIR &&
             info.modified == watch_modified &&
             !folder_time_unsure(watch_modified, watch_read_at, now));
}

bool folder_needs_reading(void)
{
    if (app.scene)
        return false;
    if (app.mode != MODE_FOLDER || !watch_valid)
        return true;
    return folder_changed_outside();
}

uint64_t files_last_load(void)
{
    return last_load;
}

/* Replace the shown listing with `fresh` (taking it over): reset the
 * view state, filter, sort, update everything that depends on it.
 * `same_folder`: the folder shown, read again (it keeps its scroll).
 * `read`: the read it came from (its folder time), or NULL. */
static void install_listing(struct listing *fresh, bool same_folder,
                            const struct folder_read *read)
{
    listing_free(&app.list);            /* first: it borrows full's names */
    listing_free(&full);
    full = *fresh;
    memset(fresh, 0, sizeof *fresh);
    app.mode = mode_of(full.path);
    app.in_trash = app.mode == MODE_FOLDER && app.trash_files[0] != '\0' &&
                   path_is_within(full.path, app.trash_files);
    if (app.mode == MODE_FOLDER && app.home[0] != '\0' && strcmp(full.path, app.home) == 0)
        listing_keep(&full, not_the_trash, NULL);      /* it has its own place */
    if (app.mode != MODE_RECENT)        /* Recent stays newest first */
        listing_sort(&full, app.sort, app.descending);
    for (size_t i = 0; i < full.count; i++)
        full.items[i].selected = false;
    build_view();
    app.focus = app.anchor = -1;
    app.drop.kind = TARGET_NONE;
    app.read_only = app.mode != MODE_FOLDER ||
                    (!app.scene && folder_write_problem(app.list.path) != NULL);
    /* Another account's home (root may look into them all): what is
     * pasted there becomes theirs. */
    app.foreign = app.mode == MODE_FOLDER && path_is_within(app.list.path, "/home") &&
                  strcmp(app.list.path, "/home") != 0 &&
                  !(app.home[0] != '\0' && path_is_within(app.list.path, app.home));
    if (!app.address_editing)
        strlcpy(app.address_text, app.mode == MODE_FOLDER ? app.list.path : "",
                sizeof app.address_text);
    last_load = uptime_ms();
    if (!same_folder)
        reveal(0);                      /* a new folder starts at its top */
    if (!app.scene)                     /* a made-up folder: nothing to watch */
        watch_remember(read);
    if (!app.scene && !app.headless)    /* (the crash note is the person's) */
        files_showing(full.path);
}

/* A sentence for a folder that can't be listed (and a line in the log:
 * a folder that can't be read is worth knowing about). */
static void explain_load_error(const char *path, int err, char *out, size_t size)
{
    if (err != -ENOENT)
        files_log("can't list %s: %s", path, error_name(err));
    if (err == -ENOMEM)
        snprintf(out, size, "There isn't enough memory to list %.300s. Close other programs "
                 "and try again.", path);
    else if (err == -ENOENT)
        snprintf(out, size, "%.300s doesn't exist.", path);
    else if (err == -ENOTDIR)
        snprintf(out, size, "%.300s isn't a folder.", path);
    else if (err == -EACCES || err == -EPERM)
        snprintf(out, size, "You aren't allowed to look into %.300s.", path);
    else if (err == -EIO)
        snprintf(out, size, "%.300s can't be read: the drive reported an error. If it is a "
                 "USB drive, it may have been pulled out, or be failing.", path);
    else
        snprintf(out, size, "%.300s can't be opened: %s.", path, error_name(err));
}

/* After the listing changed: the sidebar, the title. */
static void after_load(void)
{
    load_places();
    update_title();
}

/* ----------------------------------------------------------- reading -- */

enum load_kind { LOAD_GO, LOAD_RELOAD, LOAD_HISTORY };

/* A read asked for, and what to do when it is done. */
struct load {
    struct folder_read read;            /* the task's (loader.c)          */
    enum load_kind kind;
    bool     remember;                  /* GO: the folder shown goes on    */
                                        /* the Back stack                  */
    int      direction;                 /* HISTORY: -1 back, +1 forward    */
    char     select[FILE_NAME_MAX];     /* then select this one ("")       */
    char   (*names)[FILE_NAME_MAX];     /* RELOAD: select these instead of */
    size_t   name_count;                /* what is selected now            */
    long     refocus;                   /* RELOAD: nothing selected after: */
                                        /* the focus about here (-1 none)  */
    bool     overtaken;                 /* a newer read replaced it        */
    int      task;                      /* its kui task (0: read here)     */
    uint64_t started;
};
static struct load *in_flight[LOADS_MAX];
static struct load *newest;             /* the read that counts, or NULL  */
static int load_timer;
static char load_line[sizeof app.status];  /* the progress line shown last */

bool load_pending(void)
{
    return newest != NULL;
}

static void load_free(struct load *l)
{
    for (int i = 0; i < LOADS_MAX; i++)
        if (in_flight[i] == l)
            in_flight[i] = NULL;
    listing_free(&l->read.listing);
    free(l->names);
    free(l);
}

static struct load *load_new(enum load_kind kind, const char *path)
{
    int slot = -1;
    for (int i = 0; i < LOADS_MAX && slot < 0; i++)
        if (in_flight[i] == NULL)
            slot = i;
    if (slot < 0) {
        set_status("Files is still busy reading folders: wait a moment, or press Esc.", true);
        return NULL;
    }
    struct load *l = calloc(1, sizeof *l);
    if (l == NULL) {
        set_status("Not enough memory to open the folder.", true);
        return NULL;
    }
    l->kind = kind;
    l->refocus = -1;
    strlcpy(l->read.path, path, sizeof l->read.path);
    in_flight[slot] = l;
    return l;
}

static void finish_load(struct load *l, int err);

/* MSG_LOAD_TICK: "Reading notes ...   1200 items so far.   Esc to stop" -
 * only over our own line (a message that came meanwhile stays up). */
void load_tick(void)
{
    if (newest == NULL || uptime_ms() - newest->started < LOAD_QUIET_MS)
        return;
    char text[sizeof app.status];
    const char *path = newest->read.path;
    snprintf(text, sizeof text, "Reading %s ...   %lu items so far.   Esc to stop",
             path_is_root(path) ? "/" : path_name(path),
             (unsigned long)__atomic_load_n(&newest->read.progress, __ATOMIC_RELAXED));
    if (app.status[0] == '\0' || strcmp(app.status, load_line) == 0) {
        show_progress(text);
        strlcpy(load_line, text, sizeof load_line);
    }
}

/* Start reading for `l` (taken over). A page is made here at once; a
 * folder is a task (or, if no task can start, read here). The newest
 * read wins: an older one still running is cancelled, its end ignored. */
static void start_load(struct load *l)
{
    if (newest != NULL) {
        newest->overtaken = true;
        folder_read_cancel(&newest->read);
        if (newest->task > 0)
            kui_task_cancel(app.kapp, newest->task);
        if (newest->kind == LOAD_HISTORY) {     /* it never went there */
            if (newest->direction < 0)
                stack_push(back_stack, &back_count, newest->read.path);
            else
                stack_push(forward_stack, &forward_count, newest->read.path);
        }
    }
    newest = l;
    l->started = uptime_ms();
    app.loading = true;
    enum view_mode mode = mode_of(l->read.path);
    if (mode != MODE_FOLDER) {
        int err = 0;
        if (mode == MODE_RECENT)
            err = load_recent_listing(&l->read.listing);
        else if (mode == MODE_STARRED)
            err = load_starred_listing(&l->read.listing);
        else {
            memset(&l->read.listing, 0, sizeof l->read.listing);
            strlcpy(l->read.listing.path, TAG_COMPUTER, sizeof l->read.listing.path);
            l->read.listing.virtual_view = true;
        }
        strlcpy(l->read.shown, l->read.path, sizeof l->read.shown);
        l->read.result = err;
        finish_load(l, err);
        return;
    }
    files_activity("reading the folder %s", l->read.path);
    l->read.climb = l->kind == LOAD_RELOAD;
    int id = app.kapp != NULL ? kui_task_start(app.kapp, MSG_LOADED, folder_read_work, &l->read)
                              : -ENOSYS;
    if (id > 0) {
        l->task = id;
        if (load_timer == 0)
            load_timer = files_timer(MSG_LOAD_TICK, LOAD_TICK_MS, true);
        return;
    }
    if (id != -ENOSYS)
        files_log("can't start reading %s as a task (%s): read here", l->read.path,
                  error_name(id));
    finish_load(l, (int)folder_read_work(&l->read, NULL));
}

/* MSG_LOADED: a read's task is done (.last its id, .value its result). */
void load_done(const struct kui_msg *m)
{
    for (int i = 0; i < LOADS_MAX; i++) {
        struct load *l = in_flight[i];
        if (l != NULL && l->task > 0 && l->task == (int)m->last) {
            finish_load(l, (int)m->value);
            return;
        }
    }
    files_log("internal: a read's end with no read (task %ld)", (long)m->last);
}

/* Esc while a folder is read: stop it. true if one was. */
bool load_stop(void)
{
    if (newest == NULL || newest->task <= 0)
        return false;
    folder_read_cancel(&newest->read);
    kui_task_cancel(app.kapp, newest->task);
    return true;
}

/* GO: open what was read. */
static void finish_go(struct load *l, int err)
{
    char message[DIALOG_TEXT_MAX];
    if (err == -ECANCELED) {
        set_status("Stopped: the folder wasn't opened.", false);
        return;
    }
    if (err < 0) {
        explain_load_error(l->read.path, err, message, sizeof message);
        dialog_message("Files", message);
        return;
    }
    if (l->remember && app.list.path[0] != '\0' && strcmp(app.list.path, l->read.path) != 0) {
        stack_push(back_stack, &back_count, app.list.path);
        forward_count = 0;
    }
    bool same = strcmp(app.list.path, l->read.path) == 0;
    install_listing(&l->read.listing, same, &l->read);
    after_load();
    if (l->select[0] != '\0') {
        const char *names[1] = { l->select };
        select_names(names, 1, l->select);
    }
}

/* HISTORY: one step back or forward; an entry that can't be opened any
 * more (deleted since) is skipped, and the next one tried. */
static void finish_history(struct load *l, int err)
{
    char (*from)[FILE_PATH_MAX] = l->direction < 0 ? back_stack : forward_stack;
    char (*to)[FILE_PATH_MAX] = l->direction < 0 ? forward_stack : back_stack;
    int *from_count = l->direction < 0 ? &back_count : &forward_count;
    int *to_count = l->direction < 0 ? &forward_count : &back_count;
    if (err == -ECANCELED) {
        stack_push(from, from_count, l->read.path);    /* still there to go to */
        set_status("Stopped: the folder wasn't opened.", false);
        return;
    }
    if (err < 0) {
        files_log("history: %s can't be opened any more (%s): skipped", l->read.path,
                  error_name(err));
        go_history(l->direction);
        return;
    }
    if (app.list.path[0] != '\0')
        stack_push(to, to_count, app.list.path);
    char previous[FILE_NAME_MAX];
    strlcpy(previous, path_name(app.list.path), sizeof previous);
    bool was_child = app.mode == MODE_FOLDER && mode_of(l->read.path) == MODE_FOLDER &&
                     path_is_within(app.list.path, l->read.path) &&
                     strcmp(app.list.path, l->read.path) != 0;
    install_listing(&l->read.listing, false, &l->read);
    after_load();
    /* Going back up to a parent: select the folder we came from. */
    if (was_child) {
        const char *names[1] = { previous };
        select_names(names, 1, previous);
    }
}

/* RELOAD: the folder shown, read again, keeping the selection and the
 * focus by name (or selecting l->names); gone, the nearest folder above
 * it that could be read (the worker climbed). */
static void finish_reload(struct load *l, int err)
{
    char message[DIALOG_TEXT_MAX];
    if (err == -ECANCELED) {
        set_status("Stopped: the folder shown wasn't read again.", false);
        return;
    }
    if (l->read.first_error < 0 && app.mode == MODE_FOLDER && drive_gone(l->read.path)) {
        leave_drive("The drive that folder was on was ejected or removed.");
        return;
    }
    if (err < 0) {
        explain_load_error(l->read.shown, err, message, sizeof message);
        dialog_message("Files", message);
        return;
    }
    if (l->read.first_error < 0) {
        files_log("%s can't be listed any more (%s): showing %s", l->read.path,
                  error_name(l->read.first_error), l->read.shown);
        install_listing(&l->read.listing, false, &l->read);
        after_load();
        snprintf(message, sizeof message, "%.300s can't be opened any more (it was deleted "
                 "or its drive was removed). Showing %.300s instead.", l->read.path,
                 l->read.shown);
        dialog_message("Folder not found", message);
        return;
    }
    /* The names to select: given, or what is selected now (copied: the
     * old listing goes when the new one comes). */
    size_t keep_count = l->name_count > 0 ? l->name_count : app.selected;
    char (*kept)[FILE_NAME_MAX] = l->names;
    const char **names = NULL;
    char focus_name[FILE_NAME_MAX] = "";
    if (app.focus >= 0 && app.focus < (long)app.list.count && l->name_count == 0)
        strlcpy(focus_name, item_name(&app.list, &app.list.items[app.focus]),
                sizeof focus_name);
    if (keep_count > 0) {
        if (kept == NULL)
            kept = calloc(keep_count, FILE_NAME_MAX);
        names = calloc(keep_count, sizeof *names);
        if (kept == NULL || names == NULL) {
            keep_count = 0;             /* no memory: just lose the selection */
        } else if (l->name_count == 0) {
            size_t n = 0;
            for (size_t i = 0; i < app.list.count && n < keep_count; i++)
                if (app.list.items[i].selected)
                    strlcpy(kept[n++], item_name(&app.list, &app.list.items[i]),
                            FILE_NAME_MAX);
            keep_count = n;
        }
        for (size_t i = 0; names != NULL && i < keep_count; i++)
            names[i] = kept[i];
    }
    bool same = strcmp(app.list.path, l->read.listing.path) == 0;
    install_listing(&l->read.listing, same, &l->read);
    after_load();
    select_names(names, keep_count, focus_name[0] != '\0' ? focus_name : NULL);
    if (kept != l->names)
        free(kept);
    free(names);
    /* After a change to the selection's items: keep the focus about where
     * it was, on the item that moved up into its place. */
    if (l->refocus >= 0 && app.selected == 0 && app.list.count > 0) {
        long focus = l->refocus >= (long)app.list.count ? (long)app.list.count - 1
                                                        : l->refocus;
        set_focus(focus);
        app.anchor = focus;
        reveal(focus);
    }
}

static void finish_load(struct load *l, int err)
{
    if (l->overtaken) {
        load_free(l);                   /* its read was replaced: forgotten */
        return;
    }
    newest = NULL;
    app.loading = false;
    files_timer_stop(&load_timer);
    clear_status_if(load_line);
    load_line[0] = '\0';
    uint64_t took = uptime_ms() - l->started;
    if (err == 0 && took >= LOAD_SLOW_LOG_MS)
        files_log("slow: reading %s took %lu ms (%lu entries)", l->read.shown,
                  (unsigned long)took, (unsigned long)l->read.listing.count);
    if (err == -ECANCELED)
        files_log("stopped reading %s after %lu ms", l->read.path, (unsigned long)took);
    switch (l->kind) {
    case LOAD_GO:      finish_go(l, err); break;
    case LOAD_HISTORY: finish_history(l, err); break;
    case LOAD_RELOAD:  finish_reload(l, err); break;
    }
    if (err == 0)
        files_activity("showing %s", app.list.path);
    load_free(l);
}

void navigate(const char *input, bool remember)
{
    char path[FILE_PATH_MAX];
    char message[DIALOG_TEXT_MAX];
    char select[FILE_NAME_MAX] = "";
    if (mode_of(input) != MODE_FOLDER) {
        strlcpy(path, input, sizeof path);
    } else {
        const char *base = app.list.path[0] == '/' ? app.list.path : "/";
        int err = path_resolve(base, input, path);
        if (err < 0) {
            snprintf(message, sizeof message, "\"%.300s\" isn't a valid path: %s.", input,
                     error_name(err));
            dialog_message("Files", message);
            return;
        }
        /* A file: show its folder, with the file selected. */
        struct file_info info;
        if (!app.scene && file_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR) {
            strlcpy(select, path_name(path), sizeof select);
            path_parent(path, path);
        }
    }
    /* A new place: the search starts afresh. */
    if (strcmp(path, app.list.path) != 0)
        app.search_text[0] = '\0';
    struct load *l = load_new(LOAD_GO, path);
    if (l == NULL)
        return;
    l->remember = remember;
    strlcpy(l->select, select, sizeof l->select);
    start_load(l);
}

void navigate_to_item(const char *path)
{
    if (path[0] != '/' || path_is_root(path)) {
        navigate(path, true);
        return;
    }
    char parent[FILE_PATH_MAX];
    path_parent(path, parent);
    if (strcmp(parent, app.list.path) != 0)
        app.search_text[0] = '\0';
    struct load *l = load_new(LOAD_GO, parent);
    if (l == NULL)
        return;
    l->remember = true;
    strlcpy(l->select, path_name(path), sizeof l->select);
    start_load(l);
}

/* Read the current folder again, keeping the selection, the focus and
 * the scroll position (by name: entries may have come or gone).
 * `select` (if count > 0) replaces the selection by these names instead.
 * If the folder is gone, go up to the nearest folder that still exists.
 * While another folder is being opened, that read is the fresh one. */
static void reload_with(const char *const *select, size_t count, long refocus)
{
    if (app.list.path[0] == '\0' || app.scene)
        return;
    if (newest != NULL && newest->kind != LOAD_RELOAD)
        return;                         /* going elsewhere: that read is fresh */
    struct load *l = load_new(LOAD_RELOAD, app.list.path);
    if (l == NULL)
        return;
    l->refocus = refocus;
    if (count > 0) {
        l->names = calloc(count, FILE_NAME_MAX);
        if (l->names != NULL) {
            for (size_t i = 0; i < count; i++)
                strlcpy(l->names[i], select[i], FILE_NAME_MAX);
            l->name_count = count;
        }
    }
    start_load(l);
}

void reload(const char *const *select, size_t count)
{
    reload_with(select, count, -1);
}

void reload_refocus(long focus)
{
    reload_with(NULL, 0, focus < 0 ? 0 : focus);
}

void go_history(int direction)
{
    char (*from)[FILE_PATH_MAX] = direction < 0 ? back_stack : forward_stack;
    int *from_count = direction < 0 ? &back_count : &forward_count;
    if (*from_count == 0) {
        set_status(direction < 0 ? "There's nowhere to go back to."
                                 : "There's nowhere to go forward to.", false);
        return;
    }
    char target[FILE_PATH_MAX];
    strlcpy(target, from[--*from_count], sizeof target);
    app.search_text[0] = '\0';
    struct load *l = load_new(LOAD_HISTORY, target);
    if (l == NULL) {
        stack_push(from, from_count, target);
        return;
    }
    l->direction = direction < 0 ? -1 : 1;
    start_load(l);
}

void go_up(void)
{
    if (app.mode != MODE_FOLDER || path_is_root(app.list.path) ||
        strcmp(app.list.path, app.trash_files) == 0)    /* the Trash is a place of its own */
        return;
    char parent[FILE_PATH_MAX];
    path_parent(app.list.path, parent);
    struct load *l = load_new(LOAD_GO, parent);
    if (l == NULL)
        return;
    l->remember = true;
    /* Explorer selects the folder you came out of. */
    strlcpy(l->select, path_name(app.list.path), sizeof l->select);
    app.search_text[0] = '\0';
    start_load(l);
}

/* The folder shown was on a drive that is gone (ejected here or in
 * another window, or pulled out): show Home - or / when there is no
 * home - and say why in the status bar, not in a box: the person
 * ejecting it knows. Not remembered in the history (Back can't go
 * there any more). */
void leave_drive(const char *why)
{
    files_log("the drive of %s is gone (ejected or removed): showing %s instead",
              app.list.path, app.home[0] != '\0' ? app.home : "/");
    navigate(app.home[0] != '\0' ? app.home : "/", false);
    if (why != NULL)
        set_status(why, false);
}

/* ---------------------------------------------------------- children -- */

struct child {
    int64_t pid;
    char    program[32];                /* for messages: "imgview"      */
    char    target[FILE_NAME_MAX];      /* the file it was given         */
};
static struct child children[MAX_CHILDREN];
static int child_count;
static int children_timer;

/* Tell the user how a program we started ended, if it went wrong. */
static void report_child_end(const char *program, const char *target, int code)
{
    if (code == 0)
        return;
    char how[64], message[DIALOG_TEXT_MAX];
    describe_exit_code(code, how, sizeof how);
    if (code != EXIT_KILLED)
        files_log("%s ended (%s) while opening %s", program, how, target);
    if (EXIT_IS_CRASH(code))
        snprintf(message, sizeof message, "%s stopped working while opening \"%.300s\" (%s).",
                 program, target, how);
    else if (code == EXIT_KILLED)
        return;                         /* someone ended it on purpose */
    else
        snprintf(message, sizeof message, "%s couldn't open \"%.300s\" (%s).", program,
                 target, how);
    dialog_message("Program ended", message);
}

/* Collect the exit codes of children that have finished. */
static void reap_children(void)
{
    for (int i = 0; i < child_count;) {
        int code = 0;
        int64_t r = wait_child_no_hang(children[i].pid, &code);
        if (r == -EAGAIN) {
            i++;                        /* still running */
            continue;
        }
        if (r >= 0)
            report_child_end(children[i].program, children[i].target, code);
        /* Finished (or not our child any more): forget it. */
        children[i] = children[--child_count];
    }
}

static void explain_spawn_error(const char *program, const char *target, int err,
                                char *out, size_t size)
{
    files_log("can't start %s for %s: %s", program, target, error_name(err));
    if (err == -ENOENT && strchr(program, '/') == NULL)
        snprintf(out, size, "There's no program to open \"%.300s\" with: \"%s\" is neither "
                 "a system program nor an installed app (some, such as the Video Player, "
                 "come as an app: install its .kapp).", target, program);
    else if (err == -ENOEXEC)
        snprintf(out, size, "\"%.300s\" isn't a program Kovalen can run.", target);
    else if (err == -EAGAIN)
        snprintf(out, size, "Too many programs are running. Close one and try again.");
    else if (err == -ENOMEM)
        snprintf(out, size, "There isn't enough memory to start %s.", program);
    else
        snprintf(out, size, "%s couldn't be started: %s.", program, error_name(err));
}

/*
 * STEPPING ASIDE (standalone): the program, its arguments and what it is
 * for are kept here while our window goes away (kui_app_show(false)
 * closes it at the end of this turn); MSG_STEP_ASIDE then starts it, and
 * the children's timer brings the window back when it ends.
 */
static struct {
    bool    active;                     /* the window is away for it      */
    int64_t pid;                        /* running (0: not started yet)   */
    char    program[FILE_PATH_MAX];
    char    target[FILE_NAME_MAX];
    char    args[SPAWN_MAX_ARGS][FILE_PATH_MAX];
    size_t  argc;
} aside;

static void come_back(void)
{
    aside.active = false;
    aside.pid = 0;
    kui_app_show(app.kapp, true);
}

/* MSG_STEP_ASIDE: our window is gone now - start the program. */
void step_aside_tick(void)
{
    if (!aside.active || aside.pid != 0)
        return;
    const char *argv[SPAWN_MAX_ARGS];
    for (size_t i = 0; i < aside.argc; i++)
        argv[i] = aside.args[i];
    int64_t pid = spawn(aside.program, argv, aside.argc);
    if (pid < 0) {
        char message[DIALOG_TEXT_MAX];
        come_back();
        explain_spawn_error(aside.program, aside.target, (int)pid, message, sizeof message);
        dialog_message("Can't open", message);
        return;
    }
    aside.pid = pid;
    if (children_timer == 0)
        children_timer = files_timer(MSG_CHILDREN, CHILDREN_MS, true);
}

static bool step_aside(const char *program, const char *const *argv, size_t argc,
                       const char *target)
{
    if (aside.active) {
        set_status("Another program has the screen: close it first.", true);
        return false;
    }
    if (argc > SPAWN_MAX_ARGS || strlen(program) >= sizeof aside.program) {
        dialog_message("Can't open", "That is too much to hand to one program.");
        return false;
    }
    for (size_t i = 0; i < argc; i++)
        if (strlcpy(aside.args[i], argv[i], FILE_PATH_MAX) >= FILE_PATH_MAX) {
            dialog_message("Can't open", "A path is too long to hand to the program.");
            return false;
        }
    strlcpy(aside.program, program, sizeof aside.program);
    strlcpy(aside.target, target, sizeof aside.target);
    aside.argc = argc;
    aside.active = true;
    aside.pid = 0;
    kui_app_show(app.kapp, false);      /* the window goes at the end of this turn */
    files_timer(MSG_STEP_ASIDE, 50, false);
    return true;
}

/* MSG_CHILDREN: who of ours has ended. */
void children_tick(void)
{
    reap_children();
    if (aside.active && aside.pid > 0) {
        int code = 0;
        int64_t r = wait_child_no_hang(aside.pid, &code);
        if (r != -EAGAIN) {
            char program[32];
            strlcpy(program, path_name(aside.program), sizeof program);
            come_back();
            if (r >= 0)
                report_child_end(program, aside.target, code);
        }
    }
    if (child_count == 0 && !aside.active)
        files_timer_stop(&children_timer);
}

/* Files is closing: collect who has ended (the rest goes on alone). */
void children_quit(void)
{
    reap_children();
    children_timer = 0;                 /* (the app's: gone with it) */
}

/* Write down (headless) what would have been started. */
static void scene_note(const char *program, const char *const *argv, size_t argc)
{
    size_t n = strlen(app.scene_log), size = sizeof app.scene_log;
    if (n < size)
        n += (size_t)snprintf(app.scene_log + n, size - n, "%s", path_name(program));
    for (size_t i = 1; i < argc && n < size; i++)
        n += (size_t)snprintf(app.scene_log + n, size - n, " %s",
                              argv[i][0] == '/' ? path_name(argv[i]) : argv[i]);
    if (n < size)
        snprintf(app.scene_log + n, size - n, ";");
}

bool root_task_may_start(const char *program, const char *const *argv, size_t argc)
{
    /* The kernel's rule (abi/syscall.h; proc/process.c's
     * root_task_spawn_check), asked first for a clear answer: a /bin
     * program (a bare name means one) on the allow-list, its arguments
     * allowed. The kernel judges the file it opens again. */
    const char *name = program;
    if (strncmp(program, "/bin/", 5) == 0)
        name = program + 5;
    if (strchr(name, '/') != NULL || login_root_program_rule(name) != NULL)
        return false;
    return login_root_arguments_rule(name, argc > 1 ? argv + 1 : NULL,
                                     argc > 1 ? (unsigned)(argc - 1) : 0) == NULL;
}

/* Run `program` with `argv` (argv[0]: its name) for `target` (a name,
 * for messages). True if it was started. */
static bool launch_argv(const char *program, const char *const *argv, size_t argc,
                        const char *target)
{
    char message[DIALOG_TEXT_MAX];
    if (app.root_task && !root_task_may_start(program, argv, argc)) {
        /* K539: Files run as administrator starts only what the root
         * dialog may (the kernel refuses the rest and logs it). */
        snprintf(message, sizeof message, "Opening %.200s with %s is " ROOT_TASK_NOT_HERE ".",
                 target, path_name(program));
        set_status(message, true);
        dialog_message("Can't open", message);
        return false;
    }
    if (app.headless) {
        scene_note(program, argv, argc);
        snprintf(message, sizeof message, "Opened %.200s with %s.", target, path_name(program));
        set_status(message, false);
        return true;
    }
    if (files_standalone())
        return step_aside(program, argv, argc, target);

    if (child_count == MAX_CHILDREN)
        reap_children();
    if (child_count == MAX_CHILDREN) {
        dialog_message("Can't open", "Too many programs started from Files are still "
                       "running. Close some of them first.");
        return false;
    }
    int64_t pid = spawn(program, argv, argc);
    if (pid < 0) {
        explain_spawn_error(program, target, (int)pid, message, sizeof message);
        dialog_message("Can't open", message);
        return false;
    }
    struct child *c = &children[child_count++];
    c->pid = pid;
    strlcpy(c->program, path_name(program), sizeof c->program);
    strlcpy(c->target, target, sizeof c->target);
    if (children_timer == 0)
        children_timer = files_timer(MSG_CHILDREN, CHILDREN_MS, true);
    snprintf(message, sizeof message, "Opened %.200s with %s.", target, c->program);
    set_status(message, false);
    return true;
}

/* Run `program` [option] [argument] for `target` (a name, for messages).
 * True if it was started. */
bool launch_with(const char *program, const char *option, const char *argument,
                 const char *target)
{
    const char *argv[3] = { path_name(program), NULL, NULL };
    size_t argc = 1;
    if (option != NULL)
        argv[argc++] = option;
    if (argument != NULL)
        argv[argc++] = argument;
    return launch_argv(program, argv, argc, target);
}

void launch(const char *program, const char *argument, const char *target)
{
    launch_with(program, NULL, argument, target);
}

/* The Properties window of `path` (a process of its own: Files keeps
 * working meanwhile, and several can be open). */
void show_properties(const char *path)
{
    const char *name = path_is_root(path) ? "/" : path_name(path);
    if (launch_with("files", "--properties", path, name) && !files_standalone()) {
        char message[FILE_NAME_MAX + 48];
        snprintf(message, sizeof message, "Showing the properties of %s.", name);
        set_status(message, false);
    }
}

/* Would opening item `index` run it (a program in /bin, or any file
 * that holds a program: open_program_for runs those)? The view asks
 * every frame (to mark Open as the person's), so the answer for one item
 * is kept until its path, size or time changes; open_file never relies
 * on it and looks again. */
bool item_runs_itself(long index)
{
    if (index < 0 || index >= (long)app.list.count)
        return false;
    const struct item *it = &app.list.items[index];
    if (it->kind == KIND_FOLDER || app.in_trash)    /* nothing in the Trash runs (F13) */
        return false;
    if (it->kind == KIND_PROGRAM)
        return true;
    if (it->kind == KIND_SHORTCUT) {
        /* Its target decides (the listing read its kind); a target that
         * holds a program by its bytes is caught by open_file's gate. */
        return item_shortcut_kind(it) == KIND_PROGRAM;
    }
    static char known_path[FILE_PATH_MAX];
    static uint64_t known_size;
    static int64_t known_time;
    static bool known_answer;
    char path[FILE_PATH_MAX];
    if (item_path(&app.list, it, path) < 0)
        return false;
    if (strcmp(path, known_path) != 0 || it->size != known_size ||
        it->modified != known_time) {
        strlcpy(known_path, path, sizeof known_path);
        known_size = it->size;
        known_time = it->modified;
        known_answer = opens_as_program(path, (enum item_kind)it->kind);
    }
    return known_answer;
}

/* Open a file (not a folder) with what suits it; remember it in Recent.
 * True if it was started. */
static bool open_file(const char *path, enum item_kind kind)
{
    const char *name = path_name(path);
    /* Nothing in the Trash is opened - a program neither (audit 18 F13:
     * it was run before this check), before its bytes are even read. */
    if (app.in_trash) {
        dialog_message("In the Trash", "Files in the Trash can't be opened. Restore it first "
                       "(right-click, Restore).");
        return false;
    }
    /* default_apps.c: the person's default app for the type (Settings >
     * Apps > Default apps), the same choice the desktop opens with */
    struct open_command cmd;
    open_command_for(path, kind, &cmd);
    if (cmd.runs_itself) {
        /* It runs itself (by its kind, or a file whose name gives no
         * type that holds a program, K1458): running programs is the
         * person's. This
         * is the gate - the menu's and kui's marks come from the last
         * frame, and a fresh selection or Enter's ACTIVATE gets past them. */
        char what[FILE_NAME_MAX + 32];
        snprintf(what, sizeof what, "running the program %.200s", name);
        if (agent_refused(what))
            return false;
        return launch_with(path, NULL, NULL, name);
    }
    remember_recent(path);
    if (cmd.fell_back && !files_standalone()) {
        const struct default_type_info *t = default_type_info(cmd.type);
        char message[160];
        snprintf(message, sizeof message, "Your default app for %s can't be used now: opened "
                 "with %s. Settings > Apps > Default apps says why.",
                 t != NULL ? t->title : "this file", t != NULL ? t->builtin_title : "Notepad");
        bool started = launch_with(cmd.program, cmd.flag, path, name);
        if (started)
            set_status(message, true);
        return started;
    }
    return launch_with(cmd.program, cmd.flag, path, name);
}

/* The shortcut whose target is gone, while its question is up. */
static char broken_shortcut[FILE_PATH_MAX];

static bool broken_shortcut_answer(int button, const char *text)
{
    (void)text;
    if (button == 0 && broken_shortcut[0] != '\0')
        trash_one(broken_shortcut);
    broken_shortcut[0] = '\0';
    return true;
}

void open_shortcut(const char *path)
{
    char target[FILE_PATH_MAX], text[DIALOG_TEXT_MAX];
    enum item_kind kind = KIND_FILE;
    target[0] = '\0';
    int err = shortcut_resolve(path, target, &kind);
    char shown[FILE_NAME_MAX];
    shortcut_display_name(path_name(path), shown, sizeof shown);
    if (err == -ENOENT) {
        strlcpy(broken_shortcut, path, sizeof broken_shortcut);
        snprintf(text, sizeof text, "The shortcut \"%.200s\" leads to %.400s, which isn't "
                 "there any more. It may have been moved, renamed or deleted, or its disk "
                 "isn't connected.", shown, target);
        dialog_ask("Shortcut target missing", text, "Delete shortcut", "Close",
                   broken_shortcut_answer);
        return;
    }
    if (err < 0) {
        snprintf(text, sizeof text, "\"%.200s\" isn't a shortcut Kovalen can read (%s). "
                 "It is left as it is.", shown,
                 err == -EINVAL || err == -EFBIG ? "it isn't in the shortcut format" :
                 "it can't be read");
        dialog_message("Can't open shortcut", text);
        return;
    }
    files_activity("opening the shortcut %s to %s", shown, target);
    if (kind == KIND_FOLDER)
        navigate(target, true);
    else
        open_file(target, kind);        /* the same gates as the target itself */
}

void open_item(long index)
{
    if (index < 0 || index >= (long)app.list.count)
        return;
    const struct item *it = &app.list.items[index];
    char path[FILE_PATH_MAX];
    if (item_path(&app.list, it, path) < 0) {
        dialog_message("Can't open", "The path of that item is too long.");
        return;
    }
    if (it->kind == KIND_FOLDER)
        navigate(path, true);
    else if (it->kind == KIND_SHORTCUT && !app.in_trash)
        open_shortcut(path);
    else
        open_file(path, (enum item_kind)it->kind);
}

/*
 * OPEN WITH SEVERAL SELECTED (K552), as in Windows' File Explorer: each
 * one is opened - a file with what suits it (as Enter on it alone), a
 * folder in a new Files window (the window shown stays where it is).
 * Opening many at once starts a program for each, so:
 *   - more than OPEN_MANY_ASK asks first ("Open 40 items?"), and only
 *     the person may say yes (the box's first button is
 *     KUI_PERSON_ONLY): 200 programs are never started by a slip, nor by
 *     an agent;
 *   - more than Files can keep track of (MAX_CHILDREN programs started
 *     and still running) is refused before anything starts, saying how
 *     many it can open now - never a pile of error boxes half-way;
 *   - if any of them would run as a program (in /bin, or a file that
 *     holds one), an agent's Open is refused as a whole, as for one;
 *   - in the Trash nothing opens (restore first), and without the
 *     desktop (full screen) only the focused one does: Files steps aside
 *     for one program at a time there.
 * The paths are taken when Open is pressed and kept over the question,
 * so the answer opens exactly what was asked about; each is checked
 * again as it opens (open_file), as whoever asked: an agent's list never
 * runs a program, even one swapped in while the person read the question
 * and said yes (review of K552).
 */
struct open_entry {
    char    path[FILE_PATH_MAX];
    uint8_t kind;                       /* enum item_kind                */
};
static struct open_entry *open_list;   /* waiting for the question      */
static size_t open_list_count;
static bool open_list_confirmed;
/* Who asked: an agent's list never runs a program, whoever answers the
 * question - checked again as each item opens (a file swapped for a
 * program while the question was up is still refused). */
static bool open_list_agent;

static void open_list_forget(void)
{
    free(open_list);
    open_list = NULL;
    open_list_count = 0;
    open_list_confirmed = false;
    open_list_agent = false;
}

/* How many more programs Files can start now (headless: no limit). */
static size_t open_room(void)
{
    if (app.headless)
        return MAX_CHILDREN;
    reap_children();
    return (size_t)(MAX_CHILDREN - child_count);
}

/* Open every entry of open_list (it is used up). */
static void open_list_run(void)
{
    size_t opened = 0, count = open_list_count;
    /* As the asker: open_file's gate refuses programs for an agent's list
     * even when the person said yes to the question (as a paste is run as
     * its asker, pending_paste_agent). */
    bool agent = app.agent;
    app.agent = app.agent || open_list_agent;
    for (size_t i = 0; i < count; i++) {
        const struct open_entry *e = &open_list[i];
        bool ok;
        if (e->kind == KIND_SHORTCUT && !app.in_trash) {
            open_shortcut(e->path);     /* its target is gone: it asks */
            ok = false;
        } else {
            ok = e->kind == KIND_FOLDER
                     ? launch_with("files", NULL, e->path, path_name(e->path))
                     : open_file(e->path, (enum item_kind)e->kind);
        }
        opened += ok;
        if (!ok && dialog_open())
            break;                      /* it said why; the rest waits */
    }
    app.agent = agent;
    files_activity("opened %lu of %lu selected items", (unsigned long)opened,
                   (unsigned long)count);
    char message[96];
    if (opened == count)
        snprintf(message, sizeof message, "Opened %lu items.", (unsigned long)count);
    else
        snprintf(message, sizeof message, "Opened %lu of %lu items.", (unsigned long)opened,
                 (unsigned long)count);
    set_status(message, opened != count);
    open_list_forget();
}

static bool open_many_answer(int button, const char *text)
{
    (void)text;
    if (button == 0 && !app.agent)
        open_list_confirmed = true;     /* opened in run_pending, box closed */
    else
        open_list_forget();
    return true;
}

/* run_pending: the person said yes to opening many (the box is closed). */
void open_selected_pending(void)
{
    if (open_list != NULL && open_list_confirmed)
        open_list_run();
}

/* The bytes of many selected files, read by a kui task (see WOULD OPEN
 * RUN A PROGRAM above): the task owns `paths` (NUL-separated full paths)
 * until its message came. */
static struct {
    uint64_t gen;                       /* the selection it is for         */
    char    *paths;
    size_t   count;
    int      task;                      /* > 0 while it runs               */
    bool     known, answer;             /* the answer for `gen`            */
} sniff;

static int64_t sniff_work(void *data, const kui_task *task)
{
    (void)data;                         /* (sniff's paths: the task's now) */
    const char *p = sniff.paths;
    for (size_t k = 0; k < sniff.count; k++, p += strlen(p) + 1) {
        if (kui_task_cancelled(task))
            return -ECANCELED;
        if (opens_as_program(p, KIND_FILE))
            return 1;
    }
    return 0;
}

/* The selected items whose bytes decide, as full paths, NUL-separated
 * (malloc'ed; NULL: no memory). */
static char *unsure_paths(size_t *count)
{
    size_t room = 4096, used = 0;
    char *out = malloc(room);
    *count = 0;
    char path[FILE_PATH_MAX];
    for (size_t k = 0; out != NULL && k < app.list.count; k++) {
        const struct item *it = &app.list.items[k];
        if (!it->selected || run_class(it) != 1 || item_path(&app.list, it, path) < 0)
            continue;
        size_t n = strlen(path) + 1;
        if (used + n > room) {
            char *bigger = realloc(out, room * 2 + n);
            if (bigger == NULL) {
                free(out);
                return NULL;
            }
            out = bigger;
            room = room * 2 + n;
        }
        memcpy(out + used, path, n);
        used += n;
        (*count)++;
    }
    return out;
}

/* MSG_SNIFFED: the task said (.value 1: one is a program, 0: none). */
void selection_sniffed(const struct kui_msg *m)
{
    if (sniff.task <= 0 || (int)m->last != sniff.task)
        return;
    sniff.task = 0;
    free(sniff.paths);
    sniff.paths = NULL;
    if (m->value >= 0 && sniff.gen == selection_gen) {
        sniff.known = true;
        sniff.answer = m->value > 0;
    }
}

/* The window went (its tasks with it: kui_app_destroy waited for them). */
static void sniff_forget(void)
{
    free(sniff.paths);
    memset(&sniff, 0, sizeof sniff);
}

/* Is any selected item one that would run as a program? (The view asks
 * every frame, to mark Open as the person's: see WOULD OPEN RUN A
 * PROGRAM. open_selected never relies on it.) */
bool selection_runs_programs(void)
{
    if (app.selected == 0)
        return false;
    if (app.selected == 1)
        return item_runs_itself(primary_item());
    if (selected_runs > 0)
        return true;
    if (selected_unsure == 0)
        return false;
    if (sniff.known && sniff.gen == selection_gen)
        return sniff.answer;
    if (selected_unsure <= SNIFF_HERE_MAX) {
        /* A few: read here, once for this selection. */
        bool runs = false;
        char path[FILE_PATH_MAX];
        for (size_t k = 0; k < app.list.count && !runs; k++) {
            const struct item *it = &app.list.items[k];
            if (it->selected && run_class(it) == 1)
                runs = item_path(&app.list, it, path) == 0 && opens_as_program(path, KIND_FILE);
        }
        sniff.gen = selection_gen;
        sniff.known = true;
        sniff.answer = runs;
        return runs;
    }
    /* Many: a task reads them; until it answers, the person's. One task
     * at a time: one for an older selection is stopped, and the next
     * frame after its message starts one for this. */
    if (sniff.task > 0) {
        if (sniff.gen != selection_gen)
            kui_task_cancel(app.kapp, sniff.task);
        return true;
    }
    /* The paths are set before the task starts (the worker reads only
     * them, and only until its message comes). */
    sniff.paths = unsure_paths(&sniff.count);
    sniff.gen = selection_gen;
    sniff.known = false;
    int id = sniff.paths == NULL ? -ENOMEM
           : app.kapp == NULL ? -ENOSYS
           : kui_task_start(app.kapp, MSG_SNIFFED, sniff_work, NULL);
    if (id > 0) {
        sniff.task = id;
    } else {
        free(sniff.paths);
        sniff.paths = NULL;
        static uint64_t logged_gen;
        if (logged_gen != selection_gen) {
            files_log("can't look at %lu selected files for programs (%s): Open stays "
                      "the person's", (unsigned long)selected_unsure, error_name(id));
            logged_gen = selection_gen;
        }
    }
    return true;
}

/* Open (Enter, double-click, the menu's Open) with the selection: one
 * item as before, several each (see above). */
void open_selected(void)
{
    long primary = primary_item();
    if (app.selected <= 1 || primary < 0) {
        open_item(primary);
        return;
    }
    if (files_standalone()) {
        open_item(primary);
        set_status("Without the desktop, Files opens one item at a time: the focused one "
                   "was opened.", false);
        return;
    }
    if (app.in_trash) {
        dialog_message("In the Trash", "Things in the Trash can't be opened. Restore them "
                       "first (right-click, Restore).");
        return;
    }
    size_t count = app.selected, room = open_room();
    if (count > room) {
        char message[DIALOG_TEXT_MAX];
        if (room == 0)
            snprintf(message, sizeof message, "%lu items are selected, and Files can't start "
                     "any more programs now: %d it started are still running. Close some of "
                     "them first.", (unsigned long)count, MAX_CHILDREN);
        else
            snprintf(message, sizeof message, "%lu items are selected, and Files can open "
                     "at most %lu more at once now (it keeps track of %d programs it "
                     "started). Select fewer, or close some of those programs.\n\nNothing "
                     "was opened.", (unsigned long)count, (unsigned long)room, MAX_CHILDREN);
        files_log("Open of %lu items refused: room for %lu", (unsigned long)count,
                  (unsigned long)room);
        dialog_message("Too many to open", message);
        return;
    }
    open_list_forget();
    open_list = calloc(count, sizeof *open_list);
    if (open_list == NULL) {
        set_status("Not enough memory to open those.", true);
        return;
    }
    open_list_agent = app.agent;
    size_t programs = 0;
    for (size_t k = 0; k < app.list.count && open_list_count < count; k++) {
        const struct item *it = &app.list.items[k];
        if (!it->selected)
            continue;
        struct open_entry *e = &open_list[open_list_count];
        if (item_path(&app.list, it, e->path) < 0) {
            open_list_forget();
            dialog_message("Can't open", "The path of one of those items is too long. "
                           "Nothing was opened.");
            return;
        }
        e->kind = it->kind;
        /* A shortcut stands for its target from here on (one whose target
         * is gone stays a shortcut: open_list_run lets open_shortcut say
         * so). */
        if (it->kind == KIND_SHORTCUT && !app.in_trash) {
            char target[FILE_PATH_MAX];
            enum item_kind kind;
            if (shortcut_resolve(e->path, target, &kind) == 0) {
                strlcpy(e->path, target, sizeof e->path);
                e->kind = (uint8_t)kind;
            }
        }
        /* The gate, read now (not the view's mark): a program by its
         * place, or a file whose name gives no type that holds one
         * (K1458: what open_file would run). */
        if (e->kind != KIND_FOLDER && opens_as_program(e->path, (enum item_kind)e->kind))
            programs++;
        open_list_count++;
    }
    if (programs > 0) {
        char what[96];
        snprintf(what, sizeof what, "running programs (%lu of the selected items)",
                 (unsigned long)programs);
        if (agent_refused(what)) {
            open_list_forget();
            return;
        }
    }
    if (open_list_count > OPEN_MANY_ASK) {
        char message[DIALOG_TEXT_MAX];
        snprintf(message, sizeof message, "This opens each of the %lu selected items: a "
                 "window or a program for every one of them%s.",
                 (unsigned long)open_list_count,
                 programs > 0 ? ", and it runs the programs among them" : "");
        char title[48];
        snprintf(title, sizeof title, "Open %lu items?", (unsigned long)open_list_count);
        dialog_ask_person(title, message, "Open all", "Cancel", open_many_answer);
        return;
    }
    open_list_run();
}

/* Full screen, without the desktop (never headless). */
bool files_standalone(void)
{
    return !app.headless && wm_standalone();
}

/* A Terminal window whose shell starts in `folder`. It needs the
 * desktop (standalone, the console is the terminal). */
bool terminal_possible(const char *folder)
{
    return folder[0] == '/' && !files_standalone() && !app.root_task;   /* K539 */
}

void open_terminal(const char *folder)
{
    if (terminal_possible(folder))
        launch_with("terminal", NULL, folder, path_is_root(folder) ? "/" : path_name(folder));
}

/* The folder an item or the view stands for, for "Open terminal here". */
void terminal_folder(char *out)
{
    long i = primary_item();
    if (i >= 0 && app.list.items[i].kind == KIND_FOLDER &&
        item_path(&app.list, &app.list.items[i], out) == 0)
        return;
    strlcpy(out, app.mode == MODE_FOLDER ? app.list.path : "", FILE_PATH_MAX);
}

/* ------------------------------------------------- Kondensar: archives -- */

/* What the Kondensar items of the menu can do for the selection now
 * (ARCHIVE_* bits; archive_actions in path.c decides by the names). */
unsigned selection_archive_actions(void)
{
    if (app.selected == 0 || app.in_trash || app.mode == MODE_COMPUTER)
        return 0;
    const char *names[2];
    bool folders[2];
    size_t n = 0;
    for (size_t k = 0; k < app.list.count && n < 2; k++) {
        const struct item *it = &app.list.items[k];
        if (!it->selected)
            continue;
        names[n] = item_name(&app.list, it);
        folders[n++] = it->kind == KIND_FOLDER;
    }
    /* Only "one" or "several" matters to archive_actions. */
    return archive_actions(names, folders, app.selected == 1 ? 1 : n, app.in_trash);
}

/* "Extract here": into the archive's own folder, if things can be made
 * there. */
bool extract_here_possible(void)
{
    char path[FILE_PATH_MAX], parent[FILE_PATH_MAX];
    if (!(selection_archive_actions() & ARCHIVE_EXTRACT) || !primary_path(path))
        return false;
    path_parent(path, parent);
    return app.scene || folder_write_problem(parent) == NULL;
}

/* "Extract here" / "Extract to...": the Kondensar window does it. */
void kondensar_extract(bool here)
{
    char path[FILE_PATH_MAX];
    if (primary_path(path))
        launch_with(KONDENSAR_APP, here ? "--extract-here" : "--extract-to", path,
                    path_name(path));
}

/* "Install" on a NAME.kapp: the install window (`settings --install-app
 * PATH`, settings/page_install.c) - the path as an argument, never in a
 * shell line, so any name works. It shows the package and asks root's
 * password itself (Files never sees the password). */
void install_app(void)
{
    char path[FILE_PATH_MAX];
    if (!primary_path(path))
        return;
    if (launch_with("settings", "--install-app", path, path_name(path)) && !files_standalone())
        set_status("Opening the install window.", false);
}

/* The self-test's random bytes for the list's name (NULL: the kernel's,
 * socket_random). */
int (*files_test_random)(void *out, size_t size);

/*
 * Compress's list file (audit 18 F10): one path per line, for Kondensar's
 * `--compress-list`. Made in `folder` (/tmp) under a name no other
 * program can guess (16 random hex digits; the pid, time and try number
 * while the generator isn't seeded yet), EXCLUSIVE and NOFOLLOW - a name
 * made first, or a link planted there, is never written through: another
 * name is tried - and PRIVATE (0600: the person's paths are theirs to
 * read). A path with a line break would be read back as two paths: it is
 * refused before anything is written (-EINVAL, its index in *bad). Its
 * name into out[size]; 0 or an error (nothing left behind).
 */
int compress_list_write(const char *folder, char (*paths)[FILE_PATH_MAX], size_t count,
                        size_t *bad, char *out, size_t size)
{
    out[0] = '\0';
    for (size_t k = 0; k < count; k++)
        if (strchr(paths[k], '\n') != NULL || strchr(paths[k], '\r') != NULL) {
            *bad = k;
            return -EINVAL;
        }
    int h = -EEXIST;
    for (int attempt = 0; attempt < 8 && h == -EEXIST; attempt++) {
        uint8_t r[8];
        int got = files_test_random != NULL ? files_test_random(r, sizeof r)
                                            : socket_random(r, sizeof r);
        if (got == 0)
            snprintf(out, size, "%s/kondensar-list-%02x%02x%02x%02x%02x%02x%02x%02x.txt",
                     folder, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        else
            snprintf(out, size, "%s/kondensar-list-%ld-%lu-%d.txt", folder, (long)getpid(),
                     (unsigned long)uptime_ms(), attempt);
        h = file_open(out, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW |
                               FILE_PRIVATE);
        if (h == -ELOOP)
            h = -EEXIST;                /* a link planted there: another name */
    }
    if (h < 0) {
        out[0] = '\0';
        return h;
    }
    bool ok = true;
    for (size_t k = 0; k < count && ok; k++)
        ok = file_write(h, paths[k], strlen(paths[k])) >= 0 && file_write(h, "\n", 1) == 1;
    ok = handle_close(h) == 0 && ok;
    if (!ok) {
        file_delete(out);
        out[0] = '\0';
        return -EIO;
    }
    return 0;
}

/* "Compress...": the Kondensar window, its Create page filled in with
 * the selection. More than fits on a command line goes in a list file
 * (`--compress-list FILE`, which the window reads and deletes). */
void kondensar_compress(void)
{
    if (app.root_task) {                /* before its list is written (K539) */
        dialog_message("Can't compress", "Compress is " ROOT_TASK_NOT_HERE ".");
        return;
    }
    size_t count = 0;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char *argv[SPAWN_MAX_ARGS];
    size_t argc = 0, bytes = 0;
    argv[argc++] = KONDENSAR_APP;
    argv[argc++] = "--compress";
    bool fits = count + argc <= SPAWN_MAX_ARGS;
    for (size_t k = 0; k < count && fits; k++) {
        bytes += strlen(paths[k]) + 1;
        argv[argc++] = paths[k];
    }
    fits = fits && bytes + 64 < SPAWN_MAX_ARG_BYTES;
    char list[FILE_PATH_MAX];
    if (!fits) {
        size_t bad = 0;
        int err = compress_list_write("/tmp", paths, count, &bad, list, sizeof list);
        if (err < 0) {
            char message[DIALOG_TEXT_MAX];
            if (err == -EINVAL)
                snprintf(message, sizeof message, "\"%.300s\" has a line break in its name, "
                         "and this many items go to Kondensar as a list of one name per "
                         "line. Rename it, or compress it with fewer items at once.",
                         path_name(paths[bad]));
            else
                snprintf(message, sizeof message, "The list of what to compress couldn't be "
                         "written to /tmp: %s.", error_name(err));
            files_log("Compress of %lu items: no list (%s)", (unsigned long)count,
                      error_name(err));
            free(paths);
            dialog_message("Can't compress", message);
            return;
        }
        argc = 0;
        argv[argc++] = KONDENSAR_APP;
        argv[argc++] = "--compress-list";
        argv[argc++] = list;
    }
    char target[FILE_NAME_MAX];
    if (count == 1)
        strlcpy(target, path_name(paths[0]), sizeof target);
    else
        snprintf(target, sizeof target, "%lu items", (unsigned long)count);
    if (!launch_argv(KONDENSAR_APP, argv, argc, target) && !fits)
        file_delete(list);
    free(paths);
}

/* ------------------------------------------------------------- scenes -- */

/* scene.c draws the window from a made-up home (its reference pictures):
 * these are its only ways into the state above, so a scene goes through
 * the same code as a real folder - install_listing, the context menu. */
void files_scene_install(struct listing *fresh)
{
    bool same = strcmp(app.list.path, fresh->path) == 0;
    install_listing(fresh, same, NULL);
    after_load();
}

/* The self-test's: a folder read done by hand (folder_read_work), put in
 * as a finished read is - its folder time included. */
void files_test_install_read(struct folder_read *read)
{
    bool same = strcmp(app.list.path, read->listing.path) == 0;
    install_listing(&read->listing, same, read);
    after_load();
}

void files_scene_star(const char *path)
{
    if (starred_count < STARRED_MAX && !is_starred(path))
        strlcpy(starred[starred_count++], path, sizeof starred[0]);
}

void files_scene_menu(int32_t x, int32_t y)
{
    open_context_menu(x, y);
}

/* What is in flight when the app is destroyed: kui_app_destroy has
 * waited for the workers, so their memory can go. */
static void loads_forget(void)
{
    for (int i = 0; i < LOADS_MAX; i++)
        if (in_flight[i] != NULL)
            load_free(in_flight[i]);
    newest = NULL;
    app.loading = false;
}

/* Let go of everything (after a headless app was destroyed: a scene's
 * end, the window self-test's). */
void files_scene_clear(void)
{
    menu_close();
    dialog_close();
    commands_quit();
    loads_forget();
    listing_free(&app.list);            /* first: it borrows full's names */
    listing_free(&full);
    starred_count = 0;
    back_count = forward_count = 0;
    status_timer = load_timer = children_timer = 0;   /* (the app's: gone with it) */
    load_line[0] = '\0';
    watch_valid = false;
    sniff_forget();
}

/* ----------------------------------------------------------- settings -- */

/*
 * The explorer's settings (settings.h; the defaults, explained, are in
 * res/defaults/files.conf):
 *   start.folder           where a window opens: a path, or "" for the
 *                          folder the last window was left in
 *   start.last             that folder (written by Files when it closes)
 *   view.sort              name, date, type or size
 *   view.descending        largest / newest / Z first
 *   view.icons             the icon view instead of the list
 *   window.width/height    the window's size, remembered on close
 *   recent.files           files opened from Files lately (Recent)
 *   starred.items          what you starred (Starred, and the sidebar)
 * A folder named on the command line (`files /res`) beats them all.
 */
static const char *const sort_names[] = { "name", "date", "type", "size" };

#define WINDOW_W_DEFAULT 900
#define WINDOW_H_DEFAULT 580

static enum sort_key sort_from_settings(void)
{
    const char *name = settings_get_string(files_prefs, "view", "sort", "name");
    for (size_t i = 0; i < sizeof sort_names / sizeof sort_names[0]; i++)
        if (strcmp(name, sort_names[i]) == 0)
            return (enum sort_key)i;
    return SORT_NAME;
}

/* Where to start without a folder on the command line: the folder set,
 * else the last one, else your home. */
static void start_from_settings(char *out, size_t size)
{
    const char *folder = settings_get_string(files_prefs, "start", "folder", "");
    if (folder[0] == '\0')
        folder = settings_get_string(files_prefs, "start", "last", "");
    struct file_info info;
    char home[FILE_PATH_MAX] = "/";
    struct account_entry me;
    if (identity(&me) == 0)
        snprintf(home, sizeof home, "/home/%s", me.name);
    if (mode_of(folder) != MODE_FOLDER && folder[0] != '\0') {
        strlcpy(out, folder, size);     /* a page: Recent, Starred, Computer */
        return;
    }
    /* A folder that is gone (a disk taken out) is no reason not to open. */
    if (folder[0] != '/' || strlen(folder) >= FILE_PATH_MAX || file_stat(folder, &info) < 0 ||
        info.type != FILE_TYPE_DIR)
        folder = file_stat(home, &info) == 0 && info.type == FILE_TYPE_DIR ? home : "/";
    strlcpy(out, folder, size);
}

/* Remember what the user left: the folder, the view, the window's size.
 * Only what changed is written; a failure only loses the memory of it. */
static void remember_state(void)
{
    settings_refresh(files_prefs);
    if (app.list.path[0] != '\0' &&
        strcmp(app.list.path, settings_get_string(files_prefs, "start", "last", "")) != 0)
        settings_set_string(files_prefs, "start", "last", app.list.path);
    if (app.sort != sort_from_settings())
        settings_set_string(files_prefs, "view", "sort", sort_names[app.sort]);
    if (app.descending != settings_get_bool(files_prefs, "view", "descending", false))
        settings_set_bool(files_prefs, "view", "descending", app.descending);
    if (app.icons != settings_get_bool(files_prefs, "view", "icons", false))
        settings_set_bool(files_prefs, "view", "icons", app.icons);
    if (app.width >= 400 && app.height >= 300) {
        if (app.width != settings_get_int(files_prefs, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(files_prefs, "window", "width", app.width);
        if (app.height != settings_get_int(files_prefs, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(files_prefs, "window", "height", app.height);
    }
    if (settings_dirty(files_prefs))
        settings_save(files_prefs);
}

/* -------------------------------------------------------------- main -- */

/* Where the window starts, and the note of a crash (files_start reads
 * them). */
static char start_path[FILE_PATH_MAX];
static const char *crashed_in;

/* The app's first turn (update.c's files_setup, once the app exists):
 * the places, the first folder, the crash note. */
void files_start(void)
{
    load_starred();
    load_places();                      /* the home and the Trash, first */
    navigate(start_path, false);
    if (crashed_in != NULL) {
        char text[sizeof app.status];
        snprintf(text, sizeof text, "Files closed unexpectedly last time. What happened is "
                 "in %s.", files_log_where());
        set_status(text, true);
        status_arm(uptime_ms() + 3 * STATUS_SHOW_MS);
    }
}

/* The start folder couldn't be opened (its message is up): show the root
 * behind it, so the window is never empty. */
void files_start_fallback(void)
{
    if (app.list.path[0] == '\0' && !load_pending() && !app.scene && !app.headless)
        navigate("/", false);
}

/* The window's self-test: Files headless on a real folder (no programs
 * started, the desktop not asked, the lists kept in memory). The first
 * folder is read by a task: step the app (files_scene_step) until
 * load_pending() is false. Close it with files_scene_close. */
int files_headless_open(const char *folder, kui_app **out)
{
    files_scene_clear();
    memset(&app, 0, sizeof app);
    app.headless = true;
    app.sort = SORT_NAME;
    app.focus = app.anchor = -1;
    app.volume = -1;
    crashed_in = NULL;
    if (strlcpy(start_path, folder, sizeof start_path) >= sizeof start_path)
        return -ENAMETOOLONG;
    struct kui_app_def def = files_app_def(SCENE_W, SCENE_H);
    int r = kui_app_create(&def, out);
    if (r == 0)
        r = kui_app_frame(*out, SCENE_W, SCENE_H);
    if (r < 0 && *out != NULL) {
        kui_app_destroy(*out);
        *out = NULL;
        app.kapp = NULL;
        files_scene_clear();
    }
    return r;
}

struct kui_app_def files_app_def(int32_t w, int32_t h)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Files", .icon = "folder",
        .width = w, .height = h, .resizable = true,
        .view = files_view, .update = files_update, .setup = files_setup,
        .close_msg = MSG_CLOSE, .keys_msg = MSG_KEYS, .shown_msg = MSG_SHOWN,
        .max_elements = 8192,
    };
}

static int run(void)
{
    report_hook = log_failure;
    app.sort = sort_from_settings();
    app.descending = settings_get_bool(files_prefs, "view", "descending", false);
    app.icons = settings_get_bool(files_prefs, "view", "icons", false);
    app.focus = app.anchor = -1;
    app.volume = -1;
    int32_t width = (int32_t)settings_get_int_in(files_prefs, "window", "width",
                                                 WINDOW_W_DEFAULT, 400, 4096);
    int32_t height = (int32_t)settings_get_int_in(files_prefs, "window", "height",
                                                  WINDOW_H_DEFAULT, 300, 4096);
    struct kui_app_def def = files_app_def(width, height);
    int code = kui_run_app(&def);
    if (code < 0 && app.kapp == NULL &&
        (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT)) {
        def = files_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
        code = kui_run_app(&def);       /* a remembered size the screen refuses */
    }
    bool started = app.kapp != NULL;
    /* kui_run_app has cancelled the tasks and waited for their workers:
     * what they had is ours to free now. */
    app.kapp = NULL;
    commands_quit();
    loads_forget();
    children_quit();
    if (started)
        remember_state();
    listing_free(&app.list);            /* first: it borrows full's names */
    listing_free(&full);
    if (code < 0) {
        printf("files: can't open a window: %s\n", error_name(code));
        files_log("can't open a window: %s", error_name(code));
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return files_selftest();
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "--golden-out") == 0) {
        golden_set_output(argv[3]);
        return files_selftest();
    }
    if (argc >= 3 && argc <= 5 && strcmp(argv[1], "--selftest-crash") == 0)
        return files_selftest_crash(argv[2], argc >= 4 ? argv[3] : NULL,
                                    argc >= 5 ? argv[4] : NULL);
    if (argc == 3 && strcmp(argv[1], "--selftest-case") == 0)
        return files_selftest_case(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--selftest-links") == 0)
        return files_selftest_links(argv[2]);
    /* For programs and agents: a folder as JSON, no window (json.c). */
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--help") == 0)
            return files_json(argc, argv);
    files_crash_guard();
    if (argc == 3 && strcmp(argv[1], "--properties") == 0) {
        char cwd[FILE_PATH_MAX], target[FILE_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) < 0)
            strlcpy(cwd, "/", sizeof cwd);
        if (path_resolve(cwd, argv[2], target) < 0) {
            printf("files: %s: not a valid path\n", argv[2]);
            return 2;
        }
        return properties_main(target);
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        printf("usage: files [FOLDER]        a file explorer (try: files /res)\n"
               "       files --properties PATH  show (and change) what PATH is, its size,\n"
               "                             dates and permissions\n"
               "       files --json [FOLDER]     what FOLDER holds, as JSON (for programs\n"
               "                             and agents; --help for the Trash, Starred,\n"
               "                             Recent and search)\n"
               "       files --selftest [--golden-out DIR]\n"
               "                             check the copy/move/delete/Trash code in /tmp\n"
               "                             and the window's pictures\n");
        return 2;
    }
    app.root_task = process_is_root_task() != 0;
    {
        struct process_details me;
        app.as_root = app.root_task || process_details(getpid(), &me) < 0 || me.uid == 0;
    }
    files_prefs = settings_open("files");   /* NULL: the built-in defaults */
    if (argc == 2) {
        /* Relative to the folder we were started in. */
        char cwd[FILE_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) < 0)
            strlcpy(cwd, "/", sizeof cwd);
        if (path_resolve(cwd, argv[1], start_path) < 0) {
            printf("files: %s: not a valid path\n", argv[1]);
            settings_close(files_prefs);
            return 2;
        }
    } else {
        start_from_settings(start_path, sizeof start_path);
    }
    /* The last Files crashed (log.c left a note): say so, and - unless a
     * folder was asked for - open the folder it showed. */
    static char crashed[FILE_PATH_MAX];
    bool again = false;
    if (files_crash_note(crashed, sizeof crashed, &again)) {
        files_log("starting again after a crash (it showed %s)%s",
                  crashed[0] != '\0' ? crashed : "nothing yet",
                  again ? ": it crashed there twice in a row, so it isn't opened again" : "");
        struct file_info info;
        if (argc == 1 && !again && crashed[0] == '/' && file_stat(crashed, &info) == 0 &&
            info.type == FILE_TYPE_DIR) {
            strlcpy(start_path, crashed, sizeof start_path);
            files_crash_reopened(crashed);
        }
        crashed_in = crashed;
    }
    int code = run();
    settings_close(files_prefs);
    return code;
}
