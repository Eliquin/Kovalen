/*
 * main.c - the explorer itself: start-up, the event loop, the keyboard
 * and the mouse, the sidebar's places, the commands (open, new folder,
 * rename, star, move to Trash, cut / copy / paste, back / forward / up),
 * and ejecting and mounting drives.
 *
 * See files.h for the big picture. In short: `ui` (struct explorer) is
 * everything on screen; every change to it also marks what must be
 * repainted (invalidate*), and once per batch of events view_flush()
 * repaints exactly that.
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
 * `full` holds the folder as read, sorted; `ui.list` is the part of it
 * the search field lets through (a view that borrows full's names). So
 * typing a search or clicking a column never reads the disk again, and
 * a slow read runs on a thread (load_folder) while the window stays
 * live. The folder shown is read again when it changes (watch_folder:
 * its modification time, checked every 2 s), when the window gets the
 * focus back, and after every operation here. Copying, moving and
 * deleting run on a worker thread (THE JOB, jobs.c), one at a time, so
 * browsing goes on during a long copy.
 *
 * PROGRAMS WE START
 * Opening a picture starts Photos (imgview), a text file Notepad, a
 * program itself. They are our children, so we must collect their exit
 * codes (else they stay "zombies" in the process table): the event loop
 * wakes at least twice a second while any are running and asks with
 * WAIT_NO_HANG, never blocking. A child that crashed or failed gets a
 * message - its own error went to the console, which nobody sees under
 * the desktop.
 *
 * Standalone (no desktop, our window IS the screen) a child can't get
 * the screen while we hold it. So there we step aside: close our window,
 * run the child, wait for it, and come back - like a full-screen game
 * launcher.
 */
#include "files.h"
#include "golden.h"

struct explorer ui = {
    .address = LOOK_EDIT_ON(ui.address_text),
    .search = LOOK_EDIT_ON(ui.search_text),
};

/* A new text in a field, scrolled back to its start. */
static void field_set(struct look_edit *f, int32_t *scroll, const char *text)
{
    look_edit_set(f, text);
    *scroll = 0;
}

#define HISTORY_MAX     32
#define MAX_CHILDREN    16
#define DOUBLE_CLICK_MS 500
#define FIND_RESET_MS   1000
#define STATUS_SHOW_MS  6000
#define REFRESH_ON_FOCUS_MS 1000
#define RECENT_MAX      12
#define STARRED_MAX     32
#define LIST_BUDGET     900     /* bytes of paths in one settings line   */

static bool quit_requested;             /* close / Ctrl+W / Alt+F4       */
static bool screen_gone;                /* WM_EVENT_GONE                 */
static uint64_t last_load;              /* when the listing was read     */
static struct settings *prefs;
/* The folder (or page) as read, sorted; ui.list is the part of it the
 * search lets through (listing_filter: it borrows full's names). */
static struct listing full;
#define LOAD_QUIET_MS   120     /* a read this quick shows no "Reading..." */
#define LOAD_SLOW_LOG_MS 1500   /* a read this slow is logged              */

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

void set_status(const char *text, bool error)
{
    strlcpy(ui.status, text, sizeof ui.status);
    ui.status_is_error = error;
    ui.status_until = uptime_ms() + STATUS_SHOW_MS;
    invalidate(DIRTY_STATUS);
}

/* Paste follows the clipboard: possible when it holds files - also files
 * copied in another Files window. Checked after every batch of events
 * (one cheap system call). */
static void watch_clipboard(void)
{
    static uint64_t seen;
    uint64_t now = clipboard_sequence();
    if (now != seen) {
        seen = now;
        invalidate(DIRTY_NAV);
    }
}

static void expire_status(void)
{
    if (ui.status[0] != '\0' && uptime_ms() >= ui.status_until) {
        ui.status[0] = '\0';
        invalidate(DIRTY_STATUS);
    }
}

/* --------------------------------------------------------- selection -- */

static void set_selected(long i, bool on)
{
    if (i < 0 || i >= (long)ui.list.count) {
        files_log("internal: selecting item %ld of %lu (ignored)", i,
                  (unsigned long)ui.list.count);
        return;
    }
    struct item *it = &ui.list.items[i];
    if (it->selected == on)
        return;
    it->selected = on;
    if (on) {
        ui.selected++;
        ui.selected_bytes += it->size;
    } else {
        ui.selected--;
        ui.selected_bytes -= it->size;
    }
    invalidate_row(i);
    invalidate(DIRTY_STATUS);
}

static void clear_selection(void)
{
    if (ui.selected == 0)
        return;
    for (size_t i = 0; i < ui.list.count && ui.selected > 0; i++)
        set_selected((long)i, false);
}

static void set_focus(long i)
{
    if (i == ui.focus)
        return;
    if (ui.focus >= 0)
        invalidate_row(ui.focus);
    ui.focus = i;
    if (i >= 0)
        invalidate_row(i);
}

/* Select only `i` and give it the focus. */
static void select_only(long i)
{
    clear_selection();
    if (i < 0 || i >= (long)ui.list.count)
        return;
    set_selected(i, true);
    set_focus(i);
    ui.anchor = i;
    list_ensure_visible(i);
}

/* Shift+click / Shift+arrow: exactly the range anchor..i is selected. */
static void select_range_to(long i)
{
    long a = ui.anchor >= 0 ? ui.anchor : 0;
    long from = a < i ? a : i, to = a < i ? i : a;
    clear_selection();
    for (long k = from; k <= to; k++)
        set_selected(k, true);
    set_focus(i);
    list_ensure_visible(i);
}

/* The item the commands act on when only one is meant: the focused one
 * if selected, else the first selected one; -1 if none. */
static long primary_item(void)
{
    if (ui.focus >= 0 && ui.focus < (long)ui.list.count && ui.list.items[ui.focus].selected)
        return ui.focus;
    for (size_t i = 0; i < ui.list.count && ui.selected > 0; i++)
        if (ui.list.items[i].selected)
            return (long)i;
    return -1;
}

/* The full path of the primary item; false if there is none. */
static bool primary_path(char *out)
{
    long i = primary_item();
    return i >= 0 && item_path(&ui.list, &ui.list.items[i], out) == 0;
}

/* Full paths of the selected items, in a new block (free it). NULL with
 * a message if there's no memory. */
static char (*selected_paths(size_t *count))[FILE_PATH_MAX]
{
    *count = 0;
    if (ui.selected == 0)
        return NULL;
    char (*paths)[FILE_PATH_MAX] = malloc(ui.selected * FILE_PATH_MAX);
    if (paths == NULL) {
        dialog_message("Not enough memory", "There isn't enough memory to remember the "
                       "selected items. Select fewer, or close other programs.");
        return NULL;
    }
    for (size_t i = 0; i < ui.list.count && *count < ui.selected; i++) {
        if (!ui.list.items[i].selected)
            continue;
        if (item_path(&ui.list, &ui.list.items[i], paths[*count]) == 0)
            (*count)++;
        else
            files_log("%s/%s: the path is too long, left out of the selection",
                      ui.list.path, item_name(&ui.list, &ui.list.items[i]));
    }
    return paths;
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
    while (slots < count * 2)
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
static void select_names(const char *const *names, size_t count, const char *focus_name)
{
    long first = -1;
    if (count > 0) {
        struct name_set set;
        if (name_set_make(&set, names, count)) {
            for (size_t i = 0; i < ui.list.count; i++)
                if (name_set_has(&set, item_name(&ui.list, &ui.list.items[i]))) {
                    set_selected((long)i, true);
                    if (first < 0)
                        first = (long)i;
                }
            free(set.slots);
        }
    }
    long focus = first;
    if (focus_name != NULL)
        for (size_t i = 0; i < ui.list.count; i++)
            if (strcmp(item_name(&ui.list, &ui.list.items[i]), focus_name) == 0) {
                focus = (long)i;
                break;
            }
    if (focus >= 0) {
        set_focus(focus);
        ui.anchor = focus;
        list_ensure_visible(focus);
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
    int err = settings_set_list(prefs, section, key, kept, n);
    if (err == 0)
        err = settings_save(prefs);     /* a failure only loses the list */
    if (err < 0)
        files_log("can't save the %s list in the settings: %s", section, error_name(err));
}

static char starred[STARRED_MAX][FILE_PATH_MAX];
static size_t starred_count;

static void load_starred(void)
{
    starred_count = read_list(prefs, "starred", "items", starred, STARRED_MAX);
}

bool is_starred(const char *path)
{
    for (size_t i = 0; i < starred_count; i++)
        if (strcmp(starred[i], path) == 0)
            return true;
    return false;
}

/* Star `path` (newest first), or unstar it. */
static void set_starred(const char *path, bool on)
{
    settings_refresh(prefs);
    load_starred();
    const char *list[STARRED_MAX];
    size_t n = 0;
    if (on)
        list[n++] = path;
    for (size_t i = 0; i < starred_count && n < STARRED_MAX; i++)
        if (strcmp(starred[i], path) != 0)
            list[n++] = starred[i];
    char keep[FILE_PATH_MAX];
    strlcpy(keep, path, sizeof keep);       /* `path` may point into starred[] */
    if (on)
        list[0] = keep;
    write_list("starred", "items", list, n);
    load_starred();
}

/* A file was opened from here: first in Recent. */
static void remember_recent(const char *path)
{
    char recent[RECENT_MAX][FILE_PATH_MAX];
    settings_refresh(prefs);
    size_t count = read_list(prefs, "recent", "files", recent, RECENT_MAX);
    const char *list[RECENT_MAX];
    size_t n = 0;
    list[n++] = path;
    for (size_t i = 0; i < count && n < RECENT_MAX; i++)
        if (strcmp(recent[i], path) != 0)
            list[n++] = recent[i];
    write_list("recent", "files", list, n);
}

/* What Recent shows: ours, then Notepad's own recent files (opened from
 * its File menu or saved there), each once. */
static int load_recent_listing(struct listing *out)
{
    static char paths[2 * RECENT_MAX][FILE_PATH_MAX];
    settings_refresh(prefs);
    size_t n = read_list(prefs, "recent", "files", paths, RECENT_MAX);
    struct settings *notepad = settings_open("notepad");
    if (notepad != NULL) {
        char theirs[RECENT_MAX][FILE_PATH_MAX];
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
    const char *list[2 * RECENT_MAX];
    for (size_t i = 0; i < n; i++)
        list[i] = paths[i];
    return listing_load_paths(out, TAG_RECENT, list, n);
}

static int load_starred_listing(struct listing *out)
{
    settings_refresh(prefs);
    load_starred();
    const char *list[STARRED_MAX];
    for (size_t i = 0; i < starred_count; i++)
        list[i] = starred[i];
    return listing_load_paths(out, TAG_STARRED, list, starred_count);
}

/* ------------------------------------------------------------ places -- */

static struct place *add_place(enum place_kind kind, const char *path, const char *label)
{
    if (ui.place_count >= MAX_PLACES)
        return NULL;
    struct place *p = &ui.places[ui.place_count++];
    memset(p, 0, sizeof *p);
    p->kind = (uint8_t)kind;
    p->volume = -1;
    strlcpy(p->path, path, sizeof p->path);
    strlcpy(p->label, label, sizeof p->label);
    return p;
}

/*
 * The sidebar: Home, Recent, Starred, Trash, your starred folders, then
 * the drives. The kernel has no "list the mounts" call, but every mount
 * point is a folder of /, and fs_info describes each (volumes.c); drives
 * that are not mounted (ejected) come from volume_list. Read again with
 * every folder change, and whenever the drives change (watch_drives) - a
 * USB drive may have come or gone.
 */
static void load_places(void)
{
    /* The last scan's names: an ejected drive keeps its label's name. */
    static struct volume before[MAX_VOLUMES];
    int before_count = ui.volume_count;
    memcpy(before, ui.volumes, sizeof before);
    ui.volume_count = volumes_scan(ui.volumes, MAX_VOLUMES);
    volumes_keep_names(ui.volumes, ui.volume_count, before, before_count);
    ui.place_count = 0;

    /* Your home: /home/NAME, which only you (and root) can see. */
    struct account_entry me;
    struct file_info info;
    ui.home[0] = '\0';
    bool known = identity(&me) == 0;
    ui.is_root = known && me.uid == 0;      /* may unmount fixed disks too */
    if (known &&
        snprintf(ui.home, sizeof ui.home, "/home/%s", me.name) < (int)sizeof ui.home &&
        file_stat(ui.home, &info) == 0 && info.type == FILE_TYPE_DIR)
        add_place(PLACE_HOME, ui.home, "Home");
    else
        ui.home[0] = '\0';
    /* The desktop's folder (its icons on the wallpaper), when there is one;
     * the desktop makes it, Files only shows it. */
    char desktop[FILE_PATH_MAX];
    if (ui.home[0] != '\0' && desktop_folder(desktop, false) == 0)
        add_place(PLACE_DESKTOP, desktop, "Desktop");
    add_place(PLACE_RECENT, TAG_RECENT, "Recent");
    add_place(PLACE_STARRED, TAG_STARRED, "Starred");
    ui.trash[0] = ui.trash_files[0] = '\0';
    if (ui.home[0] != '\0' && trash_folder(ui.trash) == 0 &&
        trash_files_folder(ui.trash, ui.trash_files) == 0) {
        add_place(PLACE_TRASH, ui.trash_files, "Trash");
        ui.trash_full = trash_has_items(ui.trash);     /* not a count: one entry */
    } else {
        ui.trash[0] = ui.trash_files[0] = '\0';
    }

    /* Starred folders, as bookmarks. */
    int bookmarks = 0;
    for (size_t i = 0; i < starred_count && bookmarks < MAX_BOOKMARKS; i++)
        if (file_stat(starred[i], &info) == 0 && info.type == FILE_TYPE_DIR &&
            add_place(PLACE_BOOKMARK, starred[i], path_name(starred[i])) != NULL)
            bookmarks++;

    add_place(PLACE_DRIVES, TAG_COMPUTER, "Drives");
    for (int i = 0; i < ui.volume_count; i++) {
        if (ui.volumes[i].kind == VOLUME_SYSTEM)
            continue;                   /* /bin and /res: on the Computer page */
        struct place *p = add_place(PLACE_DRIVE, ui.volumes[i].path, ui.volumes[i].name);
        if (p != NULL)
            p->volume = (int8_t)i;
    }
    ui.volume = ui.mode == MODE_FOLDER ? volume_holding(ui.volumes, ui.volume_count,
                                                        ui.list.path)
                                       : -1;
    if (ui.card_focus >= ui.volume_count)
        ui.card_focus = 0;
    invalidate(DIRTY_PLACES | DIRTY_NAV | DIRTY_STATUS |
               (ui.mode == MODE_COMPUTER ? DIRTY_LIST : 0));    /* the cards */
}

/* ----------------------------------------------------------- loading -- */

static void update_title(void)
{
    char title[WM_TITLE_MAX];
    const char *name = crumb_count > 0 ? crumbs[crumb_count - 1].label : "Files";
    if (ui.mode == MODE_FOLDER && path_is_root(ui.list.path))
        name = "/";
    snprintf(title, sizeof title, "%s - Files", name);
    if (ui.window != NULL)
        wm_window_set_title(ui.window, title);
}

static bool matches_search(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return name_contains(item_name(l, it), ui.search.text);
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

/*
 * Look at the input while waiting for something (a folder being read,
 * a long copy): repaint, and keep the window correct (resize, minimize).
 * Returns false when the user wants to stop: Esc, or closing the window
 * (which also quits). Other input is dropped: the user is waiting.
 */
static bool pump_events(void)
{
    bool keep_going = true;
    struct wm_event e;
    while (ui.window != NULL && wm_wait_event(&e, 0) == 1) {
        switch (e.type) {
        case WM_EVENT_KEY:
            if (e.input.key == KEY_ESCAPE && e.input.action == KEY_ACTION_PRESS)
                keep_going = false;
            break;
        case WM_EVENT_CLOSE:
            quit_requested = true;
            keep_going = false;
            break;
        case WM_EVENT_GONE:
            screen_gone = true;
            quit_requested = true;
            keep_going = false;
            break;
        case WM_EVENT_RESIZE:
            menu_close();
            invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_VISIBLE:
            ui.visible = e.on;
            invalidate(DIRTY_ALL);
            break;
        default:
            break;
        }
    }
    view_flush();
    return keep_going && !screen_gone;
}

/* Show a progress line in the status bar (not timed out while it works). */
static void show_progress(const char *text)
{
    strlcpy(ui.status, text, sizeof ui.status);
    ui.status_is_error = false;
    ui.status_until = uptime_ms() + STATUS_SHOW_MS;
    invalidate(DIRTY_STATUS);
}

/*
 * Read folder `path`. On a thread (loader.c): if it isn't done within
 * LOAD_QUIET_MS, the window goes on painting, says how far the read got,
 * and Esc or closing the window stops waiting (-ECANCELED; the reader
 * stops at its next entry and cleans up after itself). Without a thread
 * (too many, no memory) it is read here, as before.
 */
static int load_folder(struct listing *out, const char *path)
{
    files_activity("reading the folder %s", path);
    uint64_t start = uptime_ms();
    struct folder_job *job;
    int err = folder_job_start(&job, path);
    if (err < 0) {
        err = listing_load(out, path);
    } else if (folder_job_wait(job, LOAD_QUIET_MS) || ui.window == NULL) {
        err = folder_job_finish(job, out);
    } else {
        bool waiting = true;
        while (waiting && !folder_job_wait(job, 50)) {
            char text[sizeof ui.status];
            snprintf(text, sizeof text, "Reading %s ...   %lu items so far.   Esc to stop",
                     path_is_root(path) ? "/" : path_name(path),
                     (unsigned long)folder_job_progress(job));
            show_progress(text);
            waiting = pump_events();
        }
        ui.status[0] = '\0';
        invalidate(DIRTY_STATUS);
        if (waiting) {
            err = folder_job_finish(job, out);
        } else {
            files_log("stopped reading %s after %lu ms (%lu entries read)", path,
                      (unsigned long)(uptime_ms() - start),
                      (unsigned long)folder_job_progress(job));
            folder_job_abandon(job);
            memset(out, 0, sizeof *out);
            err = -ECANCELED;
        }
    }
    uint64_t took = uptime_ms() - start;
    if (err == 0 && took >= LOAD_SLOW_LOG_MS)
        files_log("slow: reading %s took %lu ms (%lu entries)", path, (unsigned long)took,
                  (unsigned long)out->count);
    files_activity("showing %s", path);
    return err;
}

/* Read `path` (a folder or a page tag) into `out`. */
static int load_any(struct listing *out, const char *path)
{
    switch (mode_of(path)) {
    case MODE_RECENT:   return load_recent_listing(out);
    case MODE_STARRED:  return load_starred_listing(out);
    case MODE_COMPUTER:
        memset(out, 0, sizeof *out);
        strlcpy(out->path, TAG_COMPUTER, sizeof out->path);
        out->virtual_view = true;
        return 0;
    case MODE_FOLDER:   break;
    }
    return load_folder(out, path);
}

/* ------------------------------------------- the view of the listing -- */

/* The view's selection goes back into `full` (before the view is made
 * again, or `full` sorted). */
static void selection_to_full(void)
{
    for (size_t i = 0; i < ui.list.count; i++) {
        const struct item *it = &ui.list.items[i];
        if (it->origin < full.count)
            full.items[it->origin].selected = it->selected;
    }
}

/* ui.list = the items of `full` the search lets through, in full's order,
 * selected as they are in `full`. No disk access: typing in the search
 * field filters thousands of entries instantly. */
static void build_view(void)
{
    listing_free(&ui.list);
    int err = listing_filter(&ui.list, &full,
                             ui.search.length > 0 ? matches_search : NULL, NULL);
    if (err < 0) {
        files_log("no memory to show %s (%lu entries)", full.path, (unsigned long)full.count);
        set_status("There isn't enough memory to show this folder.", true);
        strlcpy(ui.list.path, full.path, sizeof ui.list.path);
    }
    ui.selected = 0;
    ui.selected_bytes = 0;
    for (size_t i = 0; i < ui.list.count; i++)
        if (ui.list.items[i].selected) {
            ui.selected++;
            ui.selected_bytes += ui.list.items[i].size;
        }
    view_listing_changed();
}

/* Make the view again (the search changed, or `full` was sorted),
 * keeping the selection and - if it is still shown - the focused item. */
static void rebuild_view(void)
{
    char focus_name[FILE_NAME_MAX] = "";
    if (ui.focus >= 0 && ui.focus < (long)ui.list.count)
        strlcpy(focus_name, item_name(&ui.list, &ui.list.items[ui.focus]), sizeof focus_name);
    selection_to_full();
    build_view();
    ui.focus = ui.anchor = -1;
    if (focus_name[0] != '\0')
        for (size_t i = 0; i < ui.list.count; i++)
            if (strcmp(item_name(&ui.list, &ui.list.items[i]), focus_name) == 0) {
                ui.focus = ui.anchor = (long)i;
                break;
            }
    list_scroll_to(ui.top);             /* clamps if the list got shorter */
    if (ui.focus >= 0)
        list_ensure_visible(ui.focus);
    invalidate(DIRTY_ALL);
}

/* The folder shown, watched for changes made elsewhere (a program saving
 * a file, the Terminal, another Files window): its modification time,
 * as when it was read. */
static int64_t watch_modified, watch_read_at;
static bool watch_valid;

static void watch_remember(void)
{
    struct file_info info;
    watch_valid = ui.mode == MODE_FOLDER && file_stat(full.path, &info) == 0;
    watch_modified = watch_valid ? info.modified : 0;
    watch_read_at = 0;
    unix_time(&watch_read_at);
}

/* Replace the shown listing with `fresh` (taking it over): reset the
 * view state, filter, sort, update everything that depends on it. */
static void install_listing(struct listing *fresh)
{
    listing_free(&ui.list);             /* first: it borrows full's names */
    listing_free(&full);
    full = *fresh;
    memset(fresh, 0, sizeof *fresh);
    ui.mode = mode_of(full.path);
    ui.in_trash = ui.mode == MODE_FOLDER && ui.trash_files[0] != '\0' &&
                  path_is_within(full.path, ui.trash_files);
    if (ui.mode == MODE_FOLDER && ui.home[0] != '\0' && strcmp(full.path, ui.home) == 0)
        listing_keep(&full, not_the_trash, NULL);       /* it has its own place */
    if (ui.mode != MODE_RECENT)         /* Recent stays newest first */
        listing_sort(&full, ui.sort, ui.descending);
    for (size_t i = 0; i < full.count; i++)
        full.items[i].selected = false;
    build_view();
    ui.focus = ui.anchor = -1;
    ui.top = 0;
    ui.hover.kind = HIT_NONE;
    ui.read_only = ui.mode != MODE_FOLDER ||
                   (!ui.scene && folder_write_problem(ui.list.path) != NULL);
    if (!ui.address_focused)
        field_set(&ui.address, &ui.address_scroll, ui.mode == MODE_FOLDER ? ui.list.path : "");
    last_load = uptime_ms();
    if (!ui.scene) {                    /* a made-up folder: nothing to watch */
        watch_remember();
        files_showing(full.path);
    }
    invalidate(DIRTY_ALL);
}

/* A sentence for a folder that can't be listed (and a line in the log:
 * a folder that can't be read is worth knowing about). */
static void explain_load_error(const char *path, int err, char *out, size_t size)
{
    if (err != -ENOENT)
        files_log("can't list %s: %s", path, error_name(err));
    if (err == -ENOMEM)
        snprintf(out, size, "There isn't enough memory to list %s. Close other programs "
                 "and try again.", path);
    else if (err == -ENOENT)
        snprintf(out, size, "%s doesn't exist.", path);
    else if (err == -ENOTDIR)
        snprintf(out, size, "%s isn't a folder.", path);
    else if (err == -EACCES || err == -EPERM)
        snprintf(out, size, "You aren't allowed to look into %s.", path);
    else if (err == -EIO)
        snprintf(out, size, "%s can't be read: the drive reported an error. If it is a USB "
                 "drive, it may have been pulled out, or be failing.", path);
    else
        snprintf(out, size, "%s can't be opened: %s.", path, error_name(err));
}

/* After the listing changed: the sidebar, the title, the path bar. */
static void after_load(void)
{
    load_places();
    struct layout l;
    struct gfx_surface *s = ui.window != NULL ? wm_window_surface(ui.window) : NULL;
    layout_compute(&l, s != NULL ? s->width : 800, s != NULL ? s->height : 600);
    update_title();
}

void navigate(const char *input, bool remember)
{
    char path[FILE_PATH_MAX];
    char message[DIALOG_TEXT_MAX];
    char select[FILE_NAME_MAX] = "";
    if (mode_of(input) != MODE_FOLDER) {
        strlcpy(path, input, sizeof path);
    } else {
        const char *base = ui.list.path[0] == '/' ? ui.list.path : "/";
        int err = path_resolve(base, input, path);
        if (err < 0) {
            snprintf(message, sizeof message, "\"%s\" isn't a valid path: %s.", input,
                     error_name(err));
            dialog_message("Files", message);
            return;
        }
        /* A file: show its folder, with the file selected. */
        struct file_info info;
        if (file_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR) {
            strlcpy(select, path_name(path), sizeof select);
            path_parent(path, path);
        }
    }
    /* A new place: the search starts afresh. */
    if (strcmp(path, ui.list.path) != 0 && ui.search.length > 0) {
        field_set(&ui.search, &ui.search_scroll, "");
        ui.search_focused = false;
    }
    struct listing fresh;
    int err = load_any(&fresh, path);
    if (err == -ECANCELED) {
        set_status("Stopped: the folder wasn't opened.", false);
        return;
    }
    if (err < 0) {
        explain_load_error(path, err, message, sizeof message);
        dialog_message("Files", message);
        return;
    }
    if (remember && ui.list.path[0] != '\0' && strcmp(ui.list.path, path) != 0) {
        stack_push(back_stack, &back_count, ui.list.path);
        forward_count = 0;
    }
    install_listing(&fresh);
    after_load();
    if (select[0] != '\0') {
        const char *names[1] = { select };
        select_names(names, 1, select);
    }
}

/* Is the folder that `path` was on - its top-level folder, the mount
 * point - gone? (Ejecting a drive removes its /diskN.) */
static bool drive_gone(const char *path)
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

/* The folder shown was on a drive that is gone (ejected here or in
 * another window, or pulled out): show Home - or / when there is no
 * home - and say why in the status bar, not in a box: the person
 * ejecting it knows. Not remembered in the history (Back can't go
 * there any more). */
static void leave_drive(const char *why)
{
    files_log("the drive of %s is gone (ejected or removed): showing %s instead",
              ui.list.path, ui.home[0] != '\0' ? ui.home : "/");
    navigate(ui.home[0] != '\0' ? ui.home : "/", false);
    if (why != NULL)
        set_status(why, false);
}

/*
 * Read the current folder again, keeping the selection, the focus and
 * the scroll position (by name: entries may have come or gone).
 * `select` (if count > 0) replaces the selection by these names instead.
 * If the folder is gone, go up to the nearest folder that still exists.
 */
static void reload(const char *const *select, size_t select_count)
{
    struct listing fresh;
    int err = load_any(&fresh, ui.list.path);
    if (err == -ECANCELED) {
        set_status("Stopped: the folder shown wasn't read again.", false);
        return;
    }
    if (err == -ENOMEM) {
        char message[DIALOG_TEXT_MAX];
        explain_load_error(ui.list.path, err, message, sizeof message);
        dialog_message("Files", message);
        return;
    }
    if (err < 0 && ui.mode == MODE_FOLDER && drive_gone(ui.list.path)) {
        leave_drive("The drive that folder was on was ejected or removed.");
        return;
    }
    if (err < 0) {
        /* Gone (deleted, or its disk removed): climb until a folder can
         * be listed. The root always can. */
        char missing[FILE_PATH_MAX], path[FILE_PATH_MAX];
        strlcpy(missing, ui.list.path, sizeof missing);
        strlcpy(path, ui.list.path, sizeof path);
        files_log("%s can't be listed any more (%s): going up", missing, error_name(err));
        do {
            path_parent(path, path);
            err = load_folder(&fresh, path);
        } while (err < 0 && err != -ECANCELED && !path_is_root(path));
        if (err == -ECANCELED) {
            set_status("Stopped.", false);
            return;
        }
        if (err < 0) {
            char message[DIALOG_TEXT_MAX];
            explain_load_error(path, err, message, sizeof message);
            dialog_message("Files", message);
            return;
        }
        install_listing(&fresh);
        after_load();
        char message[DIALOG_TEXT_MAX];
        snprintf(message, sizeof message, "%s can't be opened any more (it was deleted or "
                 "its drive was removed). Showing %s instead.", missing, path);
        dialog_message("Folder not found", message);
        return;
    }

    /* Remember what was selected (names point into the OLD listing,
     * which stays alive until install_listing replaces it - so the
     * names are copied into one block first). */
    size_t keep_count = select_count > 0 ? select_count : ui.selected;
    char (*kept)[FILE_NAME_MAX] = NULL;
    const char **names = NULL;
    char focus_name[FILE_NAME_MAX] = "";
    if (ui.focus >= 0 && ui.focus < (long)ui.list.count && select_count == 0)
        strlcpy(focus_name, item_name(&ui.list, &ui.list.items[ui.focus]), sizeof focus_name);
    long old_top = ui.top;
    if (keep_count > 0) {
        kept = malloc(keep_count * FILE_NAME_MAX);
        names = malloc(keep_count * sizeof *names);
        if (kept == NULL || names == NULL) {
            keep_count = 0;             /* no memory: just lose the selection */
        } else if (select_count > 0) {
            for (size_t i = 0; i < select_count; i++)
                strlcpy(kept[i], select[i], FILE_NAME_MAX);
        } else {
            size_t n = 0;
            for (size_t i = 0; i < ui.list.count && n < keep_count; i++)
                if (ui.list.items[i].selected)
                    strlcpy(kept[n++], item_name(&ui.list, &ui.list.items[i]), FILE_NAME_MAX);
            keep_count = n;
        }
        for (size_t i = 0; names != NULL && i < keep_count; i++)
            names[i] = kept[i];
    }
    install_listing(&fresh);
    after_load();
    ui.top = old_top;
    list_scroll_to(old_top);            /* clamps if the list got shorter */
    select_names(names, keep_count, focus_name[0] != '\0' ? focus_name : NULL);
    free(kept);
    free(names);
}

static void go_history(int direction)
{
    char (*from)[FILE_PATH_MAX] = direction < 0 ? back_stack : forward_stack;
    char (*to)[FILE_PATH_MAX] = direction < 0 ? forward_stack : back_stack;
    int *from_count = direction < 0 ? &back_count : &forward_count;
    int *to_count = direction < 0 ? &forward_count : &back_count;
    /* Skip entries that can't be opened any more (deleted since). */
    while (*from_count > 0) {
        char target[FILE_PATH_MAX];
        strlcpy(target, from[--*from_count], sizeof target);
        struct listing fresh;
        if (ui.search.length > 0) {
            field_set(&ui.search, &ui.search_scroll, "");
            ui.search_focused = false;
        }
        int err = load_any(&fresh, target);
        if (err == -ECANCELED) {
            stack_push(from, from_count, target);       /* still there to go to */
            set_status("Stopped: the folder wasn't opened.", false);
            return;
        }
        if (err < 0)
            continue;
        stack_push(to, to_count, ui.list.path);
        char previous[FILE_NAME_MAX];
        strlcpy(previous, path_name(ui.list.path), sizeof previous);
        bool was_child = ui.mode == MODE_FOLDER && mode_of(target) == MODE_FOLDER &&
                         path_is_within(ui.list.path, target);
        install_listing(&fresh);
        after_load();
        /* Going back up to a parent: select the folder we came from. */
        if (was_child) {
            const char *names[1] = { previous };
            select_names(names, 1, previous);
        }
        return;
    }
    set_status(direction < 0 ? "There's nowhere to go back to."
                             : "There's nowhere to go forward to.", false);
}

static void go_up(void)
{
    if (ui.mode != MODE_FOLDER || path_is_root(ui.list.path) ||
        strcmp(ui.list.path, ui.trash_files) == 0)     /* the Trash is a place of its own */
        return;
    char parent[FILE_PATH_MAX], previous[FILE_NAME_MAX];
    path_parent(ui.list.path, parent);
    strlcpy(previous, path_name(ui.list.path), sizeof previous);
    navigate(parent, true);
    /* Explorer selects the folder you came out of. */
    if (strcmp(ui.list.path, parent) == 0) {
        const char *names[1] = { previous };
        select_names(names, 1, previous);
    }
}

/* ---------------------------------------------------------- children -- */

struct child {
    int64_t pid;
    char    program[32];                /* for messages: "imgview"      */
    char    target[FILE_NAME_MAX];      /* the file it was given         */
};
static struct child children[MAX_CHILDREN];
static int child_count;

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
        snprintf(message, sizeof message, "%s stopped working while opening \"%s\" (%s).",
                 program, target, how);
    else if (code == EXIT_KILLED)
        return;                         /* someone ended it on purpose */
    else
        snprintf(message, sizeof message, "%s couldn't open \"%s\" (%s).", program, target,
                 how);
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
        snprintf(out, size, "There's no program to open \"%s\" with: \"%s\" is neither "
                 "a system program nor an installed app (some, such as the Video Player, "
                 "come as an app: install its .kapp).", target, program);
    else if (err == -ENOEXEC)
        snprintf(out, size, "\"%s\" isn't a program Kovalen can run.", target);
    else if (err == -EAGAIN)
        snprintf(out, size, "Too many programs are running. Close one and try again.");
    else if (err == -ENOMEM)
        snprintf(out, size, "There isn't enough memory to start %s.", program);
    else
        snprintf(out, size, "%s couldn't be started: %s.", program, error_name(err));
}

/* Reopen our window after stepping aside (standalone). */
static bool reopen_window(void)
{
    int err = 0;
    ui.window = wm_window_open("Files", 900, 580, WM_FLAG_RESIZABLE, "folder", &err);
    if (ui.window == NULL) {
        files_log("can't open the window again: %s", error_name(err));
        return false;
    }
    ui.visible = true;
    update_title();
    invalidate(DIRTY_ALL);
    return true;
}

/* Run `program` with `argv` (argv[0]: its name) for `target` (a name,
 * for messages). True if it was started. */
static bool launch_argv(const char *program, const char *const *argv, size_t argc,
                        const char *target)
{
    char message[DIALOG_TEXT_MAX];

    if (files_standalone()) {
        /* The screen is ours: give it to the child until it's done. */
        wm_window_close(ui.window);
        ui.window = NULL;
        int64_t pid = spawn(program, argv, argc);
        int code = 0;
        if (pid >= 0)
            wait_child(pid, &code);
        if (!reopen_window()) {
            quit_requested = true;
            screen_gone = true;
            return false;
        }
        if (pid < 0) {
            explain_spawn_error(program, target, (int)pid, message, sizeof message);
            dialog_message("Can't open", message);
            return false;
        }
        report_child_end(path_name(program), target, code);
        return true;
    }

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
    snprintf(message, sizeof message, "Opened %s with %s.", target, c->program);
    set_status(message, false);
    return true;
}

/* Run `program` [option] [argument] for `target` (a name, for messages).
 * True if it was started. */
static bool launch_with(const char *program, const char *option, const char *argument,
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

static void launch(const char *program, const char *argument, const char *target)
{
    launch_with(program, NULL, argument, target);
}

/* The Properties window of `path` (a process of its own: Files keeps
 * working meanwhile, and several can be open). */
static void show_properties(const char *path)
{
    const char *name = path_is_root(path) ? "/" : path_name(path);
    if (launch_with("files", "--properties", path, name) && !files_standalone()) {
        char message[FILE_NAME_MAX + 48];
        snprintf(message, sizeof message, "Showing the properties of %s.", name);
        set_status(message, false);
    }
}

/* Open a file (not a folder) with what suits it; remember it in Recent. */
static void open_file(const char *path, enum item_kind kind)
{
    const char *name = path_name(path);
    char program[FILE_PATH_MAX];
    open_program_for(path, kind, program);      /* drop.c: the desktop's choice too */
    if (strcmp(program, path) == 0) {
        launch(path, NULL, name);
        return;
    }
    if (ui.in_trash) {
        dialog_message("In the Trash", "Files in the Trash can't be opened. Restore it first "
                       "(right-click, Restore).");
        return;
    }
    remember_recent(path);
    launch(program, path, name);
}

/* ------------------------------------------------- Kondensar: archives -- */

/* What the Kondensar items of the menu can do for the selection now
 * (ARCHIVE_* bits; archive_actions in path.c decides by the names). */
static unsigned selection_archive_actions(void)
{
    if (ui.selected == 0 || ui.in_trash || ui.mode == MODE_COMPUTER)
        return 0;
    const char *names[2];
    bool folders[2];
    size_t n = 0;
    for (size_t k = 0; k < ui.list.count && n < 2; k++) {
        const struct item *it = &ui.list.items[k];
        if (!it->selected)
            continue;
        names[n] = item_name(&ui.list, it);
        folders[n++] = it->kind == KIND_FOLDER;
    }
    /* Only "one" or "several" matters to archive_actions. */
    return archive_actions(names, folders, ui.selected == 1 ? 1 : n, ui.in_trash);
}

/* "Extract here": into the archive's own folder, if things can be made
 * there. */
static bool extract_here_possible(void)
{
    char path[FILE_PATH_MAX], parent[FILE_PATH_MAX];
    if (!(selection_archive_actions() & ARCHIVE_EXTRACT) || !primary_path(path))
        return false;
    path_parent(path, parent);
    return folder_write_problem(parent) == NULL;
}

/* "Extract here" / "Extract to...": the Kondensar window does it. */
static void kondensar_extract(bool here)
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
static void install_app(void)
{
    char path[FILE_PATH_MAX];
    if (!primary_path(path))
        return;
    if (launch_with("settings", "--install-app", path, path_name(path)) && !files_standalone())
        set_status("Opening the install window.", false);
}

/* "Compress...": the Kondensar window, its Create page filled in with
 * the selection. More than fits on a command line goes in a list file
 * (`--compress-list FILE`, which the window reads and deletes). */
static void kondensar_compress(void)
{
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
        snprintf(list, sizeof list, "/tmp/kondensar-list-%ld-%lu.txt", (long)getpid(),
                 (unsigned long)uptime_ms());
        int h = file_open(list, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        bool ok = h >= 0;
        for (size_t k = 0; k < count && ok; k++)
            ok = file_write(h, paths[k], strlen(paths[k])) >= 0 && file_write(h, "\n", 1) == 1;
        if (h >= 0)
            ok = handle_close(h) == 0 && ok;
        if (!ok) {
            file_delete(list);
            free(paths);
            dialog_message("Can't compress", "The list of what to compress couldn't be "
                           "written to /tmp.");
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

static void open_item(long index)
{
    if (index < 0 || index >= (long)ui.list.count)
        return;
    const struct item *it = &ui.list.items[index];
    char path[FILE_PATH_MAX];
    if (item_path(&ui.list, it, path) < 0) {
        dialog_message("Can't open", "The path of that item is too long.");
        return;
    }
    if (it->kind == KIND_FOLDER)
        navigate(path, true);
    else
        open_file(path, (enum item_kind)it->kind);
}

/* ---------------------------------------------------------- progress -- */

/* The status bar's line about long work: "Copying photo.jpg ...  42%: 1.2
 * GB of 2.9 GB, 310 files.  Esc to cancel" (with a total, a copy says
 * how much of it is done). */
static void progress_line(const char *verb, const char *name, unsigned files, uint64_t bytes,
                          uint64_t total, char *out, size_t size)
{
    char done[32];
    format_bytes_short(bytes, done, sizeof done);
    if (total > 0 && strcmp(verb, "Copying") == 0) {
        char all[32];
        format_bytes_short(total, all, sizeof all);
        unsigned percent = bytes >= total ? 100 : (unsigned)(bytes * 100 / total);
        snprintf(out, size, "%s %s ...   %u%%: %s of %s, %u files.   Esc to cancel", verb,
                 name, percent, done, all, files);
    } else if (strcmp(verb, "Counting") == 0) {
        snprintf(out, size, "Counting %s ...   Esc to cancel", name);
    } else {
        snprintf(out, size, "%s %s ...   %u files, %s done.   Esc to cancel", verb, name,
                 files, done);
    }
}

/*
 * Called while Delete counts what it would remove, before it asks (on
 * this thread: the question needs the answer). Shows how far it got in
 * the status bar, and looks at the input without blocking: Esc cancels,
 * closing the window cancels and then quits. Other input is dropped -
 * the user is waiting - except what keeps the window correct (resize,
 * minimize). The work itself runs on a worker (THE JOB, below).
 */
static bool on_progress(void *context, const struct op_report *r, const char *verb,
                        const char *current)
{
    (void)context;
    char text[200];
    progress_line(verb, path_name(current), r->files, r->bytes, 0, text, sizeof text);
    show_progress(text);
    view_flush();
    return pump_events();
}

/* ------------------------------------------------------------ the job -- */

/*
 * Copying, moving and deleting run on a worker thread (jobs.c), one job
 * at a time: `job` is it, from file_job_start until the window has read
 * its results (job_finish, once the worker has finished and no box or
 * menu is open). Meanwhile the window goes on as usual: the event loop
 * wakes every JOB_SHOW_MS to show the progress, and Esc on the list
 * cancels. A second paste or delete is refused (job_busy) - one job at a
 * time keeps one status bar honest.
 */
#define JOB_SHOW_MS     100
#define JOB_MESSAGE_MS  2500    /* another message stays this long over it */

static struct file_job *job;
static char job_line[sizeof ui.status];  /* the progress line shown last   */

/* Is a job running? Then say so (`what` was refused) and true. */
static bool job_busy(const char *what)
{
    if (job == NULL)
        return false;
    char text[sizeof ui.status];
    snprintf(text, sizeof text, "%s must wait: Files is still busy with the work before it "
             "(Esc on the list cancels that).", what);
    set_status(text, true);
    return true;
}

/* The job's progress in the status bar - unless another message came
 * meanwhile (a Copy, a rename's...): that one is left up for a while. */
static void show_job_progress(void)
{
    struct file_job_progress p;
    file_job_progress(job, &p);
    char text[sizeof ui.status];
    if (file_job_cancelling(job))
        strlcpy(text, "Cancelling ...", sizeof text);
    else if (p.verb[0] == '\0')
        strlcpy(text, "Starting ...   Esc to cancel", sizeof text);
    else
        progress_line(p.verb, p.current, p.files, p.bytes, p.total, text, sizeof text);
    uint64_t now = uptime_ms();
    bool other = ui.status[0] != '\0' && strcmp(ui.status, job_line) != 0 &&
                 now + STATUS_SHOW_MS < ui.status_until + JOB_MESSAGE_MS;
    strlcpy(job_line, text, sizeof job_line);
    if (!other)
        show_progress(text);
}

/* Start `j` (filled in by the caller). On failure nothing was done: say
 * so and free it. */
static void job_begin(struct file_job *j)
{
    if (j == NULL) {
        set_status("Not enough memory to start that.", true);
        return;
    }
    int err = file_job_start(j);
    if (err < 0) {
        files_log("could not start a worker thread: %s", error_name(err));
        char text[200];
        snprintf(text, sizeof text, "Files could not start the work (%s). Nothing was "
                 "changed.", error_name(err));
        dialog_message("Files", text);
        file_job_free(j);
        return;
    }
    job = j;
    job_line[0] = '\0';
    show_job_progress();
}

/* Esc on the list: stop the job (it ends at the next file or 64 KiB). */
static bool job_cancel(void)
{
    if (job == NULL || file_job_finished(job))
        return false;
    file_job_cancel(job);
    show_job_progress();
    return true;
}

/* "3 folders and 25 files", "1 folder", "25 files", "nothing": counts in
 * words, leaving out a count of zero. */
static void count_text(unsigned folders, unsigned files, char *out, size_t size)
{
    if (folders > 0 && files > 0)
        snprintf(out, size, "%u folder%s and %u file%s", folders, folders == 1 ? "" : "s",
                 files, files == 1 ? "" : "s");
    else if (folders > 0)
        snprintf(out, size, "%u folder%s", folders, folders == 1 ? "" : "s");
    else if (files > 0)
        snprintf(out, size, "%u file%s", files, files == 1 ? "" : "s");
    else
        strlcpy(out, "nothing", size);
}

/* A summary of a report for a message box: the counts, then the lines. */
static void report_text(const struct op_report *r, const char *headline, char *out,
                        size_t size)
{
    size_t n = (size_t)snprintf(out, size, "%s", headline);
    for (int i = 0; i < REPORT_LINES && n < size; i++)
        if (r->lines[i][0] != '\0')
            n += (size_t)snprintf(out + n, size - n, "\n\n%s", r->lines[i]);
    if (r->failures > REPORT_LINES && n < size)
        snprintf(out + n, size - n, "\n\n... and %u more problems.", r->failures - REPORT_LINES);
}

/* ---------------------------------------------------------- commands -- */

static char pending_path[FILE_PATH_MAX];       /* rename: the item         */

/* Every failure of an operation goes into the log (the message box only
 * has room for the first few). A burst is limited in log.c. */
static void log_failure(const char *line)
{
    files_log("%s", line);
}

static bool can_change_here(void)
{
    if (ui.mode != MODE_FOLDER) {
        dialog_message("Can't change this page", "Recent and Starred only show files that "
                       "are elsewhere: open a folder to add things to it.");
        return false;
    }
    const char *problem = folder_write_problem(ui.list.path);
    if (problem != NULL) {
        dialog_message("Can't change this folder", problem);
        return false;
    }
    return true;
}

/* Can the folder holding `path` be changed (rename, delete...)? */
static bool can_change_parent_of(const char *path)
{
    char parent[FILE_PATH_MAX];
    path_parent(path, parent);
    const char *problem = folder_write_problem(parent);
    if (problem != NULL) {
        dialog_message("Can't change this folder", problem);
        return false;
    }
    return true;
}

/* Remove spaces around a typed name (in place). */
static char *trim(char *text)
{
    while (*text == ' ')
        text++;
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ')
        text[--n] = '\0';
    return text;
}

static bool new_file_is_folder;

static bool new_item_done(int button, const char *typed)
{
    if (button != 0)
        return true;
    char text[FIELD_MAX];
    strlcpy(text, typed, sizeof text);
    char *name = trim(text);
    const char *problem = name_problem(name);
    if (problem != NULL) {
        dialog_set_error(problem);
        return false;
    }
    char path[FILE_PATH_MAX];
    if (path_join(ui.list.path, name, path) < 0) {
        dialog_set_error("That name makes the path too long.");
        return false;
    }
    int err;
    struct file_info info;
    if (new_file_is_folder) {
        err = dir_create(path);
    } else if (file_stat(path, &info) == 0) {
        err = -EEXIST;
    } else {
        int h = file_open(path, FILE_WRITE | FILE_CREATE);
        err = h < 0 ? h : handle_close(h);
    }
    if (err == -EEXIST) {
        dialog_set_error("There is already a file or folder with that name.");
        return false;
    }
    if (err < 0) {
        char message[200];
        snprintf(message, sizeof message, "The %s couldn't be created: %s.",
                 new_file_is_folder ? "folder" : "file", error_name(err));
        dialog_set_error(message);
        return false;
    }
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void new_item(bool folder)
{
    if (!can_change_here())
        return;
    new_file_is_folder = folder;
    const char *base = folder ? "New folder" : "New text file.txt";
    char path[FILE_PATH_MAX];
    const char *initial = base;
    if (free_destination(ui.list.path, base, folder, false, path) == 0)
        initial = path_name(path);
    size_t select_to = strlen(initial);
    const char *ext = folder ? "" : name_extension(initial);
    if (ext[0] != '\0')
        select_to = (size_t)(ext - initial) - 1;
    dialog_input(folder ? "New folder" : "New text file",
                 folder ? "Name of the new folder:" : "Name of the new file:", initial,
                 select_to, new_item_done);
}

static bool rename_done(int button, const char *typed)
{
    if (button != 0)
        return true;
    char text[FIELD_MAX];
    strlcpy(text, typed, sizeof text);
    char *name = trim(text);
    if (strcmp(name, path_name(pending_path)) == 0)
        return true;                    /* unchanged */
    const char *problem = name_problem(name);
    if (problem != NULL) {
        dialog_set_error(problem);
        return false;
    }
    char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
    path_parent(pending_path, parent);
    if (path_join(parent, name, target) < 0) {
        dialog_set_error("That name makes the path too long.");
        return false;
    }
    struct file_info info;
    /* Exists already - unless only the case changes ("a.txt" -> "A.txt":
     * on a volume that ignores case, the name finds the item itself). */
    const char *old_name = path_name(pending_path);
    bool case_only = strlen(name) == strlen(old_name) &&
                     name_starts_with(name, old_name, strlen(old_name));
    if (!case_only && file_lstat(target, &info) == 0) {
        dialog_set_error("There is already a file or folder with that name.");
        return false;
    }
    int err = file_rename(pending_path, target);
    if (err < 0) {
        char message[200];
        if (err == -EBUSY)
            snprintf(message, sizeof message, "It's in use (open in a program): close it "
                     "first.");
        else
            snprintf(message, sizeof message, "It couldn't be renamed: %s.", error_name(err));
        dialog_set_error(message);
        return false;
    }
    /* A starred item keeps its star under the new name. */
    if (is_starred(pending_path)) {
        set_starred(pending_path, false);
        set_starred(target, true);
    }
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void rename_item(void)
{
    long i = primary_item();
    if (i < 0 || item_path(&ui.list, &ui.list.items[i], pending_path) < 0)
        return;
    if (path_is_top_level(pending_path)) {
        dialog_message("Rename", "The folders right under / are volumes: they can't be "
                       "renamed.");
        return;
    }
    if (!can_change_parent_of(pending_path))
        return;
    const struct item *it = &ui.list.items[i];
    const char *name = item_name(&ui.list, it);
    /* Select the name without its extension, like Explorer, so typing
     * replaces just the name. */
    size_t select_to = strlen(name);
    const char *ext = name_extension(name);
    if (it->kind != KIND_FOLDER && ext[0] != '\0')
        select_to = (size_t)(ext - name) - 1;
    dialog_input("Rename", "New name:", name, select_to, rename_done);
}

/*
 * DELETING
 * Delete (the key, or "Move to Trash") moves the selection to the Trash:
 * nothing is lost, so nothing is asked. Shift+Delete, "Delete
 * permanently", and Delete inside the Trash remove things for good -
 * after a question that says exactly what will go. Emptying the Trash
 * asks too. The paths are kept here between the question and the answer;
 * the work itself runs after the box has closed (run_pending).
 */
enum pending_kind { PENDING_NONE, PENDING_DELETE, PENDING_EMPTY_TRASH };
static char (*delete_paths)[FILE_PATH_MAX];
static size_t delete_count;
static enum pending_kind pending_work;
static bool pending_confirmed;

static void forget_delete(void)
{
    free(delete_paths);
    delete_paths = NULL;
    delete_count = 0;
    pending_work = PENDING_NONE;
    pending_confirmed = false;
}

static bool delete_answer(int button, const char *text)
{
    (void)text;
    if (button == 0)
        pending_confirmed = true;       /* done in run_pending, box closed */
    else
        forget_delete();
    return true;
}

/* None of `paths` is a volume (they can't be deleted or trashed). */
static bool none_is_volume(const char *verb)
{
    for (size_t i = 0; i < delete_count; i++)
        if (path_is_root(delete_paths[i]) || path_is_top_level(delete_paths[i])) {
            char message[200];
            snprintf(message, sizeof message, "The folders right under / are volumes: they "
                     "can't be %s.", verb);
            dialog_message("Files", message);
            return false;
        }
    return true;
}

static void delete_selected(void)
{
    if (ui.selected == 0 || job_busy("Deleting"))
        return;
    forget_delete();
    delete_paths = selected_paths(&delete_count);
    if (delete_paths == NULL)
        return;
    if (!none_is_volume("deleted") || !can_change_parent_of(delete_paths[0])) {
        forget_delete();
        return;
    }

    /* Count what will go, so the question says it plainly. */
    struct tree_count total = { 0, 0, 0 };
    struct op_context ctx = { on_progress, NULL, uptime_ms() };
    int count_error = 0;
    for (size_t i = 0; i < delete_count && count_error == 0; i++) {
        struct tree_count one;
        count_error = tree_count(delete_paths[i], &one, &ctx);
        total.files += one.files;
        total.folders += one.folders;
        total.bytes += one.bytes;
    }
    ui.status[0] = '\0';
    invalidate(DIRTY_STATUS);
    if (count_error == -EINTR) {
        forget_delete();
        set_status("Delete cancelled.", false);
        return;
    }
    char size[32], counts[96], what[160], message[DIALOG_TEXT_MAX];
    format_size(total.bytes, size, sizeof size);
    count_text(total.folders, total.files, counts, sizeof counts);
    snprintf(what, sizeof what, "%s, %s", counts, size);
    const char *name = path_name(delete_paths[0]);
    size_t n;
    if (delete_count == 1 && total.folders == 0)
        n = (size_t)snprintf(message, sizeof message, "Delete \"%s\" (%s) for good?", name,
                             size);
    else if (delete_count == 1)
        n = (size_t)snprintf(message, sizeof message, "Delete the folder \"%s\" and everything "
                             "in it for good?\n\nIn all: %s.", name, what);
    else
        n = (size_t)snprintf(message, sizeof message, "Delete these %lu items for good?\n\n"
                             "In all: %s.", (unsigned long)delete_count, what);
    if (count_error < 0 && n < sizeof message)
        n += (size_t)snprintf(message + n, sizeof message - n, "\n\n(Not everything could be "
                              "counted: %s.)", error_name(count_error));
    if (n < sizeof message)
        snprintf(message + n, sizeof message - n, "\n\nThis can't be undone.");
    pending_work = PENDING_DELETE;
    dialog_ask_danger("Delete permanently", message, "Delete", "Cancel", delete_answer);
}

/* After a change to the selection's items: keep the focus about where
 * it was, on the item that moved up into its place. */
static void refocus_after_removal(long focus)
{
    if (ui.selected == 0 && ui.list.count > 0) {
        if (focus >= (long)ui.list.count)
            focus = (long)ui.list.count - 1;
        set_focus(focus < 0 ? 0 : focus);
        ui.anchor = ui.focus;
    }
}

/* A job over delete_paths (which it takes), with the Trash's folders. */
static struct file_job *delete_job(enum file_job_kind kind)
{
    struct file_job *j = file_job_new(kind, delete_paths, delete_count);
    delete_paths = NULL;                /* the job's now, whatever happened */
    delete_count = 0;
    forget_delete();
    if (j != NULL) {
        strlcpy(j->trash, ui.trash, sizeof j->trash);
        strlcpy(j->trash_files, ui.trash_files, sizeof j->trash_files);
    }
    return j;
}

static void run_delete(void)
{
    if (job_busy("Deleting")) {
        forget_delete();
        return;
    }
    files_activity("deleting %lu items in %s for good", (unsigned long)delete_count,
                   ui.list.path);
    job_begin(delete_job(FILE_JOB_DELETE));
}

static void finish_delete(struct file_job *j)
{
    const struct op_report *r = &j->report;
    /* What is gone is no longer starred. */
    for (size_t i = 0; i < j->count; i++) {
        struct file_info info;
        if (is_starred(j->paths[i]) && file_lstat(j->paths[i], &info) == -ENOENT)
            set_starred(j->paths[i], false);
    }
    files_log_report("delete for good", r);
    long focus = ui.focus;
    reload(NULL, 0);
    refocus_after_removal(focus);
    char text[DIALOG_TEXT_MAX], headline[300], counts[96];
    count_text(r->folders, r->files, counts, sizeof counts);
    if (r->failures == 0 && !r->cancelled) {
        snprintf(headline, sizeof headline, "Deleted %s.", counts);
        set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were deleted completely (%s "
             "deleted in all).",
             r->cancelled ? "Cancelled." : "Not everything could be deleted.", r->items,
             (unsigned long)j->count, counts);
    report_text(r, headline, text, sizeof text);
    dialog_message(r->cancelled ? "Delete cancelled" : "Delete", text);
}

/* Why the selection can't go to the Trash (NULL: it can). */
static const char *trash_problem(void)
{
    if (ui.trash[0] == '\0')
        return "You have no home folder, so there is no Trash. Use Shift+Delete to delete "
               "for good.";
    return NULL;
}

static void trash_delete_paths(void);

static void trash_selected(void)
{
    if (ui.selected == 0)
        return;
    if (ui.in_trash) {
        delete_selected();              /* already there: for good */
        return;
    }
    const char *problem = trash_problem();
    if (problem != NULL) {
        dialog_message("Move to Trash", problem);
        return;
    }
    if (job_busy("Moving to the Trash"))
        return;
    forget_delete();
    delete_paths = selected_paths(&delete_count);
    if (delete_paths == NULL)
        return;
    if (!none_is_volume("moved to the Trash") || !can_change_parent_of(delete_paths[0])) {
        forget_delete();
        return;
    }
    trash_delete_paths();
}

/* Move delete_paths to the Trash (on the worker): Delete's work, and a
 * drop on the Trash's (checked by the caller). */
static void trash_delete_paths(void)
{
    if (job_busy("Moving to the Trash")) {
        forget_delete();
        return;
    }
    files_activity("moving %lu items from %s to the Trash", (unsigned long)delete_count,
                   ui.list.path);
    job_begin(delete_job(FILE_JOB_TRASH));
}

static unsigned done_count(const struct file_job *j)
{
    unsigned n = 0;
    for (size_t i = 0; i < j->count; i++)
        n += j->done[i];
    return n;
}

static void finish_trash(struct file_job *j)
{
    const struct op_report *r = &j->report;
    unsigned moved = done_count(j);
    for (size_t i = 0; i < j->count; i++)
        if (j->done[i] && is_starred(j->paths[i]))
            set_starred(j->paths[i], false);
    files_log_report("move to the Trash", r);
    long focus = ui.focus;
    reload(NULL, 0);
    refocus_after_removal(focus);
    char text[DIALOG_TEXT_MAX], headline[300];
    if (r->failures == 0 && !r->cancelled) {
        if (moved == 1)
            snprintf(headline, sizeof headline, "\"%s\" was moved to the Trash.",
                     path_name(j->paths[0]));
        else
            snprintf(headline, sizeof headline, "%u items were moved to the Trash.", moved);
        set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were moved to the Trash.",
             r->cancelled ? "Cancelled." : "Not everything could be moved to the Trash.",
             moved, (unsigned long)j->count);
    report_text(r, headline, text, sizeof text);
    dialog_message("Move to Trash", text);
}

static void restore_selected(void)
{
    if (!ui.in_trash || ui.selected == 0 || strcmp(ui.list.path, ui.trash_files) != 0)
        return;
    if (job_busy("Restoring"))
        return;
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    files_activity("restoring %lu items from the Trash", (unsigned long)count);
    struct file_job *j = file_job_new(FILE_JOB_RESTORE, paths, count);
    if (j != NULL)
        strlcpy(j->trash, ui.trash, sizeof j->trash);
    job_begin(j);
}

static void finish_restore(struct file_job *j)
{
    const struct op_report *r = &j->report;
    unsigned restored = done_count(j);
    files_log_report("restore from the Trash", r);
    long focus = ui.focus;
    reload(NULL, 0);
    refocus_after_removal(focus);
    char text[DIALOG_TEXT_MAX], headline[300], folder[FILE_PATH_MAX];
    if (r->failures == 0 && !r->cancelled) {
        path_parent(j->restored_to, folder);
        if (restored == 1)
            snprintf(headline, sizeof headline, "Restored \"%s\" to %s.",
                     path_name(j->restored_to), folder);
        else
            snprintf(headline, sizeof headline, "Restored %u items.", restored);
        set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were restored.",
             r->cancelled ? "Cancelled." : "Not everything could be restored.", restored,
             (unsigned long)j->count);
    report_text(r, headline, text, sizeof text);
    dialog_message("Restore", text);
}

static void empty_trash(void)
{
    if (ui.trash[0] == '\0' || job_busy("Emptying the Trash"))
        return;
    size_t n = trash_count(ui.trash);
    if (n == 0) {
        set_status("The Trash is already empty.", false);
        return;
    }
    char message[300];
    snprintf(message, sizeof message, "Delete the %lu item%s in the Trash for good?\n\nThis "
             "can't be undone.", (unsigned long)n, n == 1 ? "" : "s");
    forget_delete();
    pending_work = PENDING_EMPTY_TRASH;
    dialog_ask_danger("Empty Trash", message, "Empty Trash", "Cancel", delete_answer);
}

static void run_empty_trash(void)
{
    forget_delete();
    if (job_busy("Emptying the Trash"))
        return;
    files_activity("emptying the Trash");
    struct file_job *j = file_job_new(FILE_JOB_EMPTY_TRASH, NULL, 0);
    if (j != NULL)
        strlcpy(j->trash, ui.trash, sizeof j->trash);
    job_begin(j);
}

static void finish_empty_trash(struct file_job *j)
{
    const struct op_report *r = &j->report;
    files_log_report("empty the Trash", r);
    reload(NULL, 0);
    if (r->failures == 0 && !r->cancelled) {
        set_status("The Trash was emptied.", false);
        return;
    }
    char text[DIALOG_TEXT_MAX];
    report_text(r, r->cancelled ? "Cancelled: the Trash was emptied only in part."
                                : "Not everything in the Trash could be deleted.",
                text, sizeof text);
    dialog_message("Empty Trash", text);
}

/*
 * THE CLIPBOARD
 * Cut and Copy put the selected paths on the system clipboard
 * (clipboard.h), as files AND as text - so they paste as files into any
 * Files window, and as their paths into Notepad. Paste reads them back
 * at the moment of pasting (another program may have copied something
 * since) into the list below, which run_paste() works through.
 */
static char (*clip_paths)[FILE_PATH_MAX];
static size_t clip_count;
static bool clip_cut;
static uint64_t clip_sequence;          /* the clip they came from */

static void clipboard_set(bool cut)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc(count * sizeof *list);
    int err = -ENOMEM;
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = paths[i];
        err = clipboard_put_files(list, count, cut, NULL);
        free(list);
    }
    free(paths);
    char text[160];
    if (err < 0) {
        snprintf(text, sizeof text, "Could not put the selection on the clipboard (%s).",
                 err == -EFBIG ? "too many items" : error_name(err));
        files_log("can't put %lu paths on the clipboard: %s", (unsigned long)count,
                  error_name(err));
    }
    else
        snprintf(text, sizeof text, "%lu item%s %s. Open the destination folder and press "
                 "Ctrl+V (Paste).", (unsigned long)count, count == 1 ? "" : "s",
                 cut ? "to move" : "copied");
    set_status(text, err < 0);
}

/* Copy path: the paths of the selection (or of the folder) as text. */
static void copy_path(void)
{
    size_t count = 0;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    char *text = malloc(count > 0 ? count * FILE_PATH_MAX : FILE_PATH_MAX);
    if (text == NULL) {
        free(paths);
        return;
    }
    text[0] = '\0';
    if (count == 0)
        strlcpy(text, ui.list.path, FILE_PATH_MAX);
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (i > 0)
            text[used++] = '\n';
        size_t n = strlen(paths[i]);
        memcpy(text + used, paths[i], n);
        used += n;
        text[used] = '\0';
    }
    if (count == 0)
        used = strlen(text);
    int err = clipboard_put_text(text, used);
    char status[FILE_PATH_MAX + 32];
    if (err < 0)
        snprintf(status, sizeof status, "Could not copy the path (%s).", error_name(err));
    else if (count <= 1)
        snprintf(status, sizeof status, "Copied %s", text);
    else
        snprintf(status, sizeof status, "Copied %lu paths.", (unsigned long)count);
    set_status(status, err < 0);
    free(text);
    free(paths);
}

/* Read the clipboard's files into clip_paths. false (with a message) if
 * there are none or they can't be read. */
static bool clipboard_load(void)
{
    free(clip_paths);
    clip_paths = NULL;
    clip_count = 0;
    struct clipboard_files f;
    int err = clipboard_get_files(&f);
    if (err == -ENOENT) {
        set_status("The clipboard holds no files: select some and press Ctrl+C first.",
                   false);
        return false;
    }
    if (err == 0 && f.count > 0) {
        clip_paths = malloc(f.count * FILE_PATH_MAX);
        if (clip_paths != NULL) {
            for (size_t i = 0; i < f.count; i++)
                strlcpy(clip_paths[i], f.paths[i], FILE_PATH_MAX);
            clip_count = f.count;
            clip_cut = f.cut;
            clip_sequence = f.sequence;
        }
    }
    clipboard_files_free(&f);
    if (clip_count == 0) {
        set_status("The clipboard could not be read (out of memory).", true);
        return false;
    }
    return true;
}

/* After pasting what was Cut: what was moved is gone from where it was,
 * so take it off the clipboard - but only if nobody copied something
 * else meanwhile. What failed stays on it, to try again. */
static void clipboard_after_move(void)
{
    if (clip_count == 0) {
        clipboard_clear(clip_sequence);
        return;
    }
    if (clipboard_sequence() != clip_sequence)
        return;
    const char **list = malloc(clip_count * sizeof *list);
    if (list == NULL)
        return;
    for (size_t i = 0; i < clip_count; i++)
        list[i] = clip_paths[i];
    clipboard_put_files(list, clip_count, true, &clip_sequence);
    free(list);
}

static bool pending_paste;

/* What a paste or a drop copies or moves (clip_paths, clip_count,
 * clip_cut) goes into this folder; from the clipboard (a paste) or
 * dropped (DRAG AND DROP, below). */
static char transfer_dest[FILE_PATH_MAX];
static bool transfer_from_clipboard;
static bool pending_drop;
/* A drop on the Trash place: delete_paths go to the Trash (run_pending). */
static bool pending_trash_drop;

/*
 * Copy (or move, clip_cut) clip_paths into transfer_dest, on the worker
 * (jobs.c), with progress in the status bar (Esc cancels), never
 * overwriting (free_destination); finish_transfer says how it went. A
 * paste, or a drop from another window or the desktop: the same work,
 * the same checks (paste_problem per item). A copy counts its sources
 * first: one that can't fit is refused before it writes anything, and
 * the progress can say how much of it is done.
 */
static bool job_from_clipboard;         /* the job's paths came from it   */
static uint64_t job_clip_sequence;      /* ...from this clip              */

static void run_transfer(void)
{
    if (job_busy(transfer_from_clipboard ? "Pasting" : clip_cut ? "Moving" : "Copying"))
        return;
    char (*paths)[FILE_PATH_MAX] = malloc((clip_count > 0 ? clip_count : 1) * FILE_PATH_MAX);
    if (paths == NULL) {
        set_status("Not enough memory to start that.", true);
        return;
    }
    memcpy(paths, clip_paths, clip_count * FILE_PATH_MAX);
    struct file_job *j = file_job_new(FILE_JOB_TRANSFER, paths, clip_count);
    if (j != NULL) {
        strlcpy(j->dest, transfer_dest, sizeof j->dest);
        j->move = clip_cut;
        j->check_room = !clip_cut;  /* a move on one volume writes nothing; */
                                    /* across, it's checked as it goes      */
    }
    job_from_clipboard = transfer_from_clipboard;
    job_clip_sequence = clip_sequence;
    files_activity("%s %lu items into %s", clip_cut ? "moving" : "copying",
                   (unsigned long)clip_count, transfer_dest);
    job_begin(j);
}

/* A copy that couldn't fit: nothing was written. */
static void say_no_room(const struct file_job *j)
{
    char need[32], room[32], message[DIALOG_TEXT_MAX];
    format_bytes_short(j->need, need, sizeof need);
    format_bytes_short(j->room, room, sizeof room);
    snprintf(message, sizeof message, "There isn't enough room in %s: what you are pasting "
             "takes %s, and only %s is free.\n\nNothing was copied.", j->dest, need, room);
    files_log("paste into %s refused: needs %lu bytes, %lu free", j->dest,
              (unsigned long)j->need, (unsigned long)j->room);
    dialog_message("Not enough room", message);
}

static void finish_transfer(struct file_job *j)
{
    const struct op_report *r = &j->report;
    if (j->no_room) {
        say_no_room(j);
        return;
    }
    if (j->cancelled_counting) {
        set_status("Paste cancelled.", false);
        return;
    }
    /* What was moved is gone from where it was: drop it from the
     * clipboard (what failed stays, to try again) - unless something
     * else was put on it meanwhile (clipboard_after_move checks). */
    if (j->move && job_from_clipboard) {
        char (*kept)[FILE_PATH_MAX] = malloc((j->count > 0 ? j->count : 1) * FILE_PATH_MAX);
        if (kept != NULL) {
            size_t n = 0;
            for (size_t i = 0; i < j->count; i++)
                if (!j->done[i])
                    memcpy(kept[n++], j->paths[i], FILE_PATH_MAX);
            free(clip_paths);
            clip_paths = kept;
            clip_count = n;
            clip_cut = true;
            clip_sequence = job_clip_sequence;
            clipboard_after_move();
        }
    }
    files_log_report(job_from_clipboard ? (j->move ? "move (paste)" : "copy (paste)")
                                        : (j->move ? "move (drop)" : "copy (drop)"), r);
    /* Into the folder shown: select what came; elsewhere (a folder row, a
     * place, or another folder opened meanwhile), just read it again. */
    const char **names = malloc((j->made_count > 0 ? j->made_count : 1) * sizeof *names);
    if (names != NULL && ui.mode == MODE_FOLDER && strcmp(j->dest, ui.list.path) == 0) {
        for (size_t i = 0; i < j->made_count; i++)
            names[i] = j->made[i];
        reload(names, j->made_count);
    } else {
        reload(NULL, 0);
    }
    free(names);

    char headline[300], text[DIALOG_TEXT_MAX];
    const char *verb = j->move ? "Moved" : "Copied";
    char size[32], counts[96];
    format_size(r->bytes, size, sizeof size);
    count_text(r->folders, r->files, counts, sizeof counts);
    if (r->failures == 0 && j->refused == 0 && !r->cancelled) {
        snprintf(headline, sizeof headline, "%s %s, %s%s.", verb, counts, size,
                 r->renamed > 0 ? "; some got a new name, as the old one was taken" : "");
        set_status(headline, false);
        return;
    }
    size_t n;
    if (j->refused == j->count)
        n = (size_t)snprintf(headline, sizeof headline, "Nothing was %s.",
                             job_from_clipboard ? "pasted" : j->move ? "moved" : "copied");
    else
        n = (size_t)snprintf(headline, sizeof headline, "%s%s %u of %lu items completely "
                             "(%s, %s in all).",
                             r->cancelled ? "Cancelled. " : "", verb, r->items,
                             (unsigned long)j->count, counts, size);
    for (size_t i = 0; i < j->refused && i < JOB_REFUSALS && n < sizeof headline; i++)
        n += (size_t)snprintf(headline + n, sizeof headline - n, "\n\n%s", j->refusals[i]);
    if (j->refused > JOB_REFUSALS && n < sizeof headline)
        snprintf(headline + n, sizeof headline - n, "\n\n(%lu items were refused in all.)",
                 (unsigned long)j->refused);
    report_text(r, headline, text, sizeof text);
    const char *title = job_from_clipboard ? "Paste" : j->move ? "Move" : "Copy";
    char caption[40];
    snprintf(caption, sizeof caption, "%s%s", title, r->cancelled ? " cancelled" : "");
    dialog_message(caption, text);
}

/* The job has finished: join its worker, read the folder again and say
 * how it went - once no box or menu is open (the answer is a box, and a
 * menu belongs to the listing a reload replaces). */
static void job_finish(void)
{
    struct file_job *j = job;
    job = NULL;
    file_job_wait(j);
    if (ui.status[0] != '\0' && strcmp(ui.status, job_line) == 0) {
        ui.status[0] = '\0';
        invalidate(DIRTY_STATUS);
    }
    switch (j->kind) {
    case FILE_JOB_TRANSFER:    finish_transfer(j); break;
    case FILE_JOB_DELETE:      finish_delete(j); break;
    case FILE_JOB_TRASH:       finish_trash(j); break;
    case FILE_JOB_RESTORE:     finish_restore(j); break;
    case FILE_JOB_EMPTY_TRASH: finish_empty_trash(j); break;
    }
    file_job_free(j);
}

/* Once per pass of the event loop: the job's progress, or its end. */
static void watch_job(void)
{
    static uint64_t shown;
    if (job == NULL)
        return;
    if (file_job_finished(job)) {
        if (!dialog_open() && !menu_is_open())
            job_finish();
        return;
    }
    uint64_t now = uptime_ms();
    if (now - shown >= JOB_SHOW_MS) {
        shown = now;
        show_job_progress();
    }
}

/* Files is closing: stop the job and wait for its worker (a half-copied
 * file is removed by it), keeping its problems in the log. */
static void job_quit(void)
{
    if (job == NULL)
        return;
    file_job_cancel(job);
    file_job_wait(job);
    files_log_report("work stopped as Files closed", &job->report);
    file_job_free(job);
    job = NULL;
}

static void run_paste(void)
{
    if (job_busy("Pasting") || !can_change_here() || !clipboard_load())
        return;
    strlcpy(transfer_dest, ui.list.path, sizeof transfer_dest);
    transfer_from_clipboard = true;
    run_transfer();
}

/* Work that starts after a dialog has closed (the question's box, or a
 * message about the drop). */
static void run_eject(void);
static int eject_choice;                /* defined with the eject code      */

static void run_pending(void)
{
    if (pending_confirmed && !dialog_open()) {
        pending_confirmed = false;
        if (pending_work == PENDING_DELETE)
            run_delete();
        else if (pending_work == PENDING_EMPTY_TRASH)
            run_empty_trash();
    }
    if (eject_choice >= 0 && !dialog_open())
        run_eject();
    if (pending_paste && !dialog_open()) {
        pending_paste = false;
        run_paste();
    }
    if (pending_drop && !dialog_open()) {
        pending_drop = false;
        run_transfer();
    }
    if (pending_trash_drop && !dialog_open()) {
        pending_trash_drop = false;
        if (delete_paths != NULL && pending_work == PENDING_NONE)
            trash_delete_paths();
    }
}

/* ------------------------------------------------------ DRAG AND DROP -- */

/*
 * Files dragged between windows and the desktop (protocol.h, "DRAG AND
 * DROP"; the rules are fileops' drop_decide, the same the desktop uses).
 *
 * As a SOURCE: a press on an item that moves DRAG_PIXELS with the button
 * held drags the selection (the item is selected first if it wasn't) -
 * not from the Trash (Restore takes things out) nor the Computer page.
 * Moving is allowed only out of folders that can be changed. When the
 * drag ends, the folder is read again (things may have moved away).
 *
 * As a TARGET, a drop goes into: a folder's row or icon; a place in the
 * sidebar (Home, Desktop, a starred folder, a drive); anywhere else on
 * the list, the folder shown. Not into Recent, Starred or the Computer
 * page, nor onto the Trash's list. While a drag is over the window, that
 * folder is outlined and the status bar says what a drop would do (or
 * why not). The copy or move itself is a paste's (run_transfer), run
 * once the event is handled.
 *
 * The sidebar's Trash place takes a drop too: always "move to the
 * Trash" (fileops' trash_drop_decide, whatever Ctrl and Shift say), done
 * as Delete does it (trash_delete_paths) and refused in Delete's words.
 */
#define DRAG_PIXELS 6

static int32_t press_x, press_y;        /* where the left button went down */
static bool    drag_tried;              /* this press tried to drag already */
static long    collapse_on_release = -1;   /* a click on one of several:   */
                                           /* select just it, unless dragged */
static uint32_t own_drag;               /* the drag this window started    */

static void invalidate_hit(struct hit h);      /* (with the pointer, below) */

static void start_drag(void)
{
    drag_tried = true;
    if (ui.in_trash || ui.mode == MODE_COMPUTER || ui.selected == 0)
        return;
    if (ui.selected > WM_DRAG_SHARED_PATHS_MAX) {
        char text[120];
        snprintf(text, sizeof text, "Too many items to drag (at most %d): use Cut and "
                 "Paste.", WM_DRAG_SHARED_PATHS_MAX);
        set_status(text, true);
        return;
    }
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc((count + 1) * sizeof *list);
    if (list == NULL) {
        free(paths);
        return;
    }
    uint32_t actions = WM_DRAG_COPY | WM_DRAG_MOVE;
    for (size_t i = 0; i < count; i++) {
        list[i] = paths[i];
        char parent[FILE_PATH_MAX];
        path_parent(paths[i], parent);
        if (folder_write_problem(parent) != NULL)
            actions = WM_DRAG_COPY;     /* can't take it out of there */
    }
    int err = count > 0 ? wm_drag_start(ui.window, list, count, actions, &own_drag) : -EINVAL;
    free(list);
    free(paths);
    if (err == 0) {
        /* The desktop has the pointer until the drag ends. */
        collapse_on_release = -1;
        invalidate_hit(ui.pressed);
        ui.pressed.kind = HIT_NONE;
        files_activity("dragging %lu items", (unsigned long)count);
    } else if (err == -E2BIG) {
        char text[120];
        snprintf(text, sizeof text, "The selection's names are too long to drag together "
                 "(%d MiB at most): use Cut and Paste.", WM_DRAG_SHARED_BYTES_MAX >> 20);
        set_status(text, true);
    } else if (err != -ECANCELED && err != -EPERM) {
        char text[120];
        snprintf(text, sizeof text, "Couldn't start dragging (%s).", error_name(err));
        set_status(text, true);
    }
}

/* Our drag ended: dropped somewhere, things may have moved away. */
static void drag_done(const struct wm_drag_info *d)
{
    if (d->id != own_drag)
        return;
    own_drag = 0;
    if (d->result == WM_DRAG_DROPPED)
        reload(NULL, 0);
}

/* Where a drop at (x, y) would go: 0 and the folder in `dest`, with the
 * thing to outline in *what; or -1 (nowhere). The Trash place gives the
 * Trash folder (ui.trash): drop_on_trash says so. */
static int drop_destination(int32_t x, int32_t y, char *dest, struct hit *what)
{
    struct hit h = hit_test(x, y);
    what->kind = HIT_NONE;
    if (h.kind == HIT_PLACE && h.index < ui.place_count &&
        ui.places[h.index].kind == PLACE_TRASH) {
        if (ui.trash[0] == '\0')
            return -1;
        strlcpy(dest, ui.trash, FILE_PATH_MAX);
        *what = h;
        return 0;
    }
    if (h.kind == HIT_PLACE && h.index < ui.place_count) {
        const struct place *p = &ui.places[h.index];
        bool folder = p->kind == PLACE_HOME || p->kind == PLACE_DESKTOP ||
                      p->kind == PLACE_BOOKMARK ||
                      (p->kind == PLACE_DRIVE && p->volume >= 0 &&
                       !ui.volumes[p->volume].offline);
        if (!folder)
            return -1;
        strlcpy(dest, p->path, FILE_PATH_MAX);
        *what = h;
        return 0;
    }
    if (ui.mode == MODE_COMPUTER)
        return -1;
    if (h.kind == HIT_ROW && h.index < (long)ui.list.count &&
        ui.list.items[h.index].kind == KIND_FOLDER && !ui.in_trash &&
        item_path(&ui.list, &ui.list.items[h.index], dest) == 0) {
        *what = h;
        return 0;
    }
    if (h.kind == HIT_ROW || h.kind == HIT_LIST_EMPTY || h.kind == HIT_HEADER ||
        h.kind == HIT_SCROLL_TRACK || h.kind == HIT_SCROLL_THUMB) {
        if (ui.mode != MODE_FOLDER || ui.in_trash)
            return -1;                  /* Recent, Starred, the Trash */
        strlcpy(dest, ui.list.path, FILE_PATH_MAX);
        what->kind = HIT_LIST_EMPTY;
        what->index = 0;
        return 0;
    }
    return -1;
}

/* Is drop_destination's `dest` the Trash (its sidebar place)? */
static bool drop_on_trash(const char *dest)
{
    return ui.trash[0] != '\0' && strcmp(dest, ui.trash) == 0;
}

static void set_drop_hit(struct hit h)
{
    if (h.kind == ui.drop.kind && h.index == ui.drop.index)
        return;
    invalidate_hit(ui.drop);
    ui.drop = h;
    invalidate_hit(h);
}

/* The last answer, so a pointer moving over the same folder costs no
 * file_stat calls. */
static struct {
    uint32_t id;
    char     dest[FILE_PATH_MAX];
    uint32_t modifiers;
    uint32_t action;
} drop_cache;

static void drag_over(const struct wm_drag_info *d, bool entering)
{
    char dest[FILE_PATH_MAX];
    struct hit what;
    uint32_t action = 0;
    char why[REPORT_LINE_MAX] = "";
    if (dialog_open() || menu_is_open() || d->count == 0 ||
        drop_destination(d->x, d->y, dest, &what) < 0) {
        what.kind = HIT_NONE;
        dest[0] = '\0';
    } else if (!entering && drop_cache.id == d->id && drop_cache.modifiers == d->modifiers &&
               strcmp(drop_cache.dest, dest) == 0) {
        action = drop_cache.action;
    } else {
        bool trash = drop_on_trash(dest);
        if (trash)
            action = trash_drop_decide(d->paths, d->count, ui.trash, d->actions, why,
                                       sizeof why);
        else
            action = drop_decide(d->paths, d->count, dest, (d->modifiers & MOD_CTRL) != 0,
                                 (d->modifiers & MOD_SHIFT) != 0, d->actions, why, sizeof why);
        drop_cache.id = d->id;
        drop_cache.modifiers = d->modifiers;
        drop_cache.action = action;
        strlcpy(drop_cache.dest, dest, sizeof drop_cache.dest);
        /* Say what a drop would do (once per folder, not per move). */
        char text[sizeof ui.status];
        if (action != 0 && trash)
            snprintf(text, sizeof text, "Move %lu item%s to the Trash", (unsigned long)d->count,
                     d->count == 1 ? "" : "s");
        else if (action != 0)
            snprintf(text, sizeof text, "%s %lu item%s to %s", action == DROP_MOVE ? "Move"
                     : "Copy", (unsigned long)d->count, d->count == 1 ? "" : "s",
                     path_name(dest)[0] != '\0' ? path_name(dest) : dest);
        else
            strlcpy(text, why[0] != '\0' ? why : "Can't drop here.", sizeof text);
        set_status(text, false);
    }
    set_drop_hit(action != 0 ? what : (struct hit){ HIT_NONE, 0 });
    wm_drag_answer(ui.window, d->id, action);
}

static void drag_leave(void)
{
    set_drop_hit((struct hit){ HIT_NONE, 0 });
    drop_cache.id = 0;
    if (ui.status[0] != '\0') {
        ui.status[0] = '\0';
        invalidate(DIRTY_STATUS);
    }
}

/* A drop on the Trash place: checked again now (things may have changed
 * since the pointer came), then moved to the Trash once this event is
 * handled (run_pending), as Delete moves the selection. */
static void drop_on_the_trash(const struct wm_drag_info *d)
{
    char why[REPORT_LINE_MAX];
    if (trash_drop_problem((const char *const *)d->paths, d->count, ui.trash, d->actions, why,
                           sizeof why) != NULL) {
        dialog_message("Move to Trash", why);
        return;
    }
    forget_delete();
    delete_paths = malloc(d->count * FILE_PATH_MAX);
    if (delete_paths == NULL) {
        set_status("Not enough memory for the drop.", true);
        return;
    }
    for (size_t i = 0; i < d->count; i++)
        strlcpy(delete_paths[i], d->paths[i], FILE_PATH_MAX);
    delete_count = d->count;
    pending_trash_drop = true;
}

/* The drop: copy the paths now (the event's are borrowed), do the work
 * once this event is handled (run_pending), with the checks of a paste. */
static void drop(const struct wm_drag_info *d)
{
    char dest[FILE_PATH_MAX];
    struct hit what;
    drag_leave();
    if (d->paths == NULL || d->count == 0 || dialog_open() ||
        (d->action != DROP_COPY && d->action != DROP_MOVE) ||
        drop_destination(d->x, d->y, dest, &what) < 0)
        return;
    if (drop_on_trash(dest)) {
        drop_on_the_trash(d);
        return;
    }
    free(clip_paths);
    clip_count = 0;
    clip_paths = malloc(d->count * FILE_PATH_MAX);
    if (clip_paths == NULL) {
        set_status("Not enough memory for the drop.", true);
        return;
    }
    for (size_t i = 0; i < d->count; i++)
        strlcpy(clip_paths[i], d->paths[i], FILE_PATH_MAX);
    clip_count = d->count;
    clip_cut = d->action == DROP_MOVE;
    strlcpy(transfer_dest, dest, sizeof transfer_dest);
    transfer_from_clipboard = false;
    /* What isn't allowed (any more) is said at once, as a whole. */
    char why[REPORT_LINE_MAX];
    if (drop_problem((const char *const *)d->paths, d->count, dest, d->action, why,
                     sizeof why) != NULL) {
        dialog_message(clip_cut ? "Can't move" : "Can't copy", why);
        clip_count = 0;
        return;
    }
    pending_drop = true;
}

/* Star the selection, or - when all of it is starred - unstar it. */
static bool selection_all_starred(void)
{
    if (ui.selected == 0)
        return false;
    for (size_t i = 0; i < ui.list.count; i++) {
        char path[FILE_PATH_MAX];
        if (ui.list.items[i].selected &&
            (item_path(&ui.list, &ui.list.items[i], path) < 0 || !is_starred(path)))
            return false;
    }
    return true;
}

static void star_selected(void)
{
    if (ui.selected == 0 || ui.in_trash)
        return;
    bool on = !selection_all_starred();
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    for (size_t i = count; i-- > 0;)    /* the first ends up first */
        set_starred(paths[i], on);
    char text[160];
    if (count == 1)
        snprintf(text, sizeof text, "\"%s\" was %s.", path_name(paths[0]),
                 on ? "starred: find it under Starred" : "unstarred");
    else
        snprintf(text, sizeof text, "%lu items were %s.", (unsigned long)count,
                 on ? "starred" : "unstarred");
    free(paths);
    set_status(text, false);
    if (ui.mode == MODE_STARRED)
        reload(NULL, 0);
    else
        load_places();                  /* starred folders are in the sidebar */
    invalidate(DIRTY_LIST);
}

static void set_view(bool icons)
{
    if (ui.icons == icons)
        return;
    ui.icons = icons;
    ui.top = 0;
    list_ensure_visible(ui.focus);
    invalidate(DIRTY_ALL);
}

/* Sort what was read again (in memory: the disk isn't read again),
 * keeping the selection and the focus. */
static void resort(void)
{
    if (ui.mode == MODE_RECENT)
        return;                         /* newest first, always */
    uint64_t start = uptime_ms();
    selection_to_full();
    listing_sort(&full, ui.sort, ui.descending);
    rebuild_view();
    uint64_t took = uptime_ms() - start;
    if (took >= LOAD_SLOW_LOG_MS)
        files_log("slow: sorting %lu entries took %lu ms", (unsigned long)full.count,
                  (unsigned long)took);
}

static void sort_by(enum sort_key key, bool flip_if_same)
{
    if (ui.mode == MODE_RECENT)
        return;
    ui.descending = ui.sort == key && flip_if_same ? !ui.descending : ui.sort == key && ui.descending;
    if (ui.sort != key)
        ui.descending = false;
    ui.sort = key;
    resort();
}

/* A Terminal window whose shell starts in `folder`. It needs the
 * desktop (standalone, the console is the terminal). */
bool files_standalone(void)
{
    return !ui.scene && wm_standalone();
}

static bool terminal_possible(const char *folder)
{
    return folder[0] == '/' && !files_standalone();
}

static void open_terminal(const char *folder)
{
    if (terminal_possible(folder))
        launch_with("terminal", NULL, folder, path_is_root(folder) ? "/" : path_name(folder));
}

/* The folder an item or the view stands for, for "Open terminal here". */
static void terminal_folder(char *out)
{
    long i = primary_item();
    if (i >= 0 && ui.list.items[i].kind == KIND_FOLDER &&
        item_path(&ui.list, &ui.list.items[i], out) == 0)
        return;
    strlcpy(out, ui.mode == MODE_FOLDER ? ui.list.path : "", FILE_PATH_MAX);
}

bool command_enabled(enum command c)
{
    long i = primary_item();
    enum item_kind kind = i >= 0 ? (enum item_kind)ui.list.items[i].kind : KIND_COUNT;
    bool folder_view = ui.mode == MODE_FOLDER;
    char path[FILE_PATH_MAX];
    switch (c) {
    case CMD_OPEN:          return ui.selected > 0;
    case CMD_OPEN_NOTEPAD:  return ui.selected == 1 && kind != KIND_FOLDER && !ui.in_trash;
    case CMD_OPEN_IMGVIEW:
    case CMD_OPEN_PAINT:    return ui.selected == 1 && kind == KIND_IMAGE && !ui.in_trash;
    case CMD_OPEN_MUSIC:    return ui.selected == 1 && kind == KIND_AUDIO && !ui.in_trash;
    case CMD_OPEN_VIDEO:    return ui.selected == 1 && kind == KIND_VIDEO && !ui.in_trash;
    case CMD_OPEN_WINDOW:   return ui.selected == 1 && kind == KIND_FOLDER && !files_standalone();
    case CMD_OPEN_LOCATION: return ui.selected == 1 && ui.list.virtual_view;
    case CMD_NEW_FOLDER:
    case CMD_NEW_FILE:      return folder_view && !ui.read_only && !ui.in_trash;
    case CMD_CUT:           return ui.selected > 0 && !ui.in_trash &&
                                   (!folder_view || !ui.read_only);
    case CMD_COPY:          return ui.selected > 0;
    case CMD_PASTE:         return clipboard_has(CLIPBOARD_FILES) && folder_view &&
                                   !ui.read_only && !ui.in_trash;
    case CMD_RENAME:        return ui.selected == 1 && !ui.in_trash &&
                                   (!folder_view || !ui.read_only);
    case CMD_TRASH:         return ui.selected > 0 && !ui.in_trash && ui.trash[0] != '\0' &&
                                   (!folder_view || !ui.read_only);
    case CMD_DELETE:        return ui.selected > 0 && (!folder_view || !ui.read_only);
    case CMD_RESTORE:       return ui.selected > 0 && ui.in_trash &&
                                   strcmp(ui.list.path, ui.trash_files) == 0;
    case CMD_EMPTY_TRASH:   return ui.trash[0] != '\0' && ui.trash_full;
    case CMD_STAR:          return ui.selected > 0 && !ui.in_trash;
    case CMD_COPY_PATH:     return ui.selected > 0 || folder_view;
    case CMD_SELECT_ALL:
    case CMD_INVERT_SELECTION: return ui.list.count > 0;
    case CMD_EXTRACT_HERE:  return extract_here_possible();
    case CMD_EXTRACT_TO:    return (selection_archive_actions() & ARCHIVE_EXTRACT) != 0;
    case CMD_COMPRESS:      return (selection_archive_actions() & ARCHIVE_COMPRESS) != 0;
    case CMD_INSTALL_APP:   return (selection_archive_actions() & ARCHIVE_INSTALL) != 0;
    case CMD_REFRESH:       return true;
    case CMD_PROPERTIES:    return ui.selected > 0 || folder_view;
    case CMD_TERMINAL:      terminal_folder(path); return terminal_possible(path);
    case CMD_VIEW_LIST:
    case CMD_VIEW_ICONS:    return ui.mode != MODE_COMPUTER;
    case CMD_SORT_NAME: case CMD_SORT_DATE: case CMD_SORT_TYPE: case CMD_SORT_SIZE:
    case CMD_SORT_DESCENDING:
        return ui.mode != MODE_RECENT && ui.mode != MODE_COMPUTER;
    case CMD_COUNT:         break;
    }
    return false;
}

bool command_run(enum command c)
{
    char path[FILE_PATH_MAX];
    long i = primary_item();
    switch (c) {
    case CMD_OPEN:          open_item(i); break;
    case CMD_OPEN_NOTEPAD:
    case CMD_OPEN_IMGVIEW:
    case CMD_OPEN_PAINT:
    case CMD_OPEN_MUSIC:
    case CMD_OPEN_VIDEO:
        if (primary_path(path)) {
            remember_recent(path);
            launch(c == CMD_OPEN_NOTEPAD ? "notepad" : c == CMD_OPEN_PAINT ? "paint"
                   : c == CMD_OPEN_MUSIC ? "music" : c == CMD_OPEN_VIDEO ? "video" : "imgview",
                   path, path_name(path));
        }
        break;
    case CMD_OPEN_WINDOW:
        if (primary_path(path))
            launch("files", path, path_name(path));
        break;
    case CMD_OPEN_LOCATION:
        if (primary_path(path))
            navigate(path, true);       /* a file: its folder, with it selected */
        break;
    case CMD_NEW_FOLDER:    new_item(true); break;
    case CMD_NEW_FILE:      new_item(false); break;
    case CMD_CUT:
        if (ui.selected > 0 && (ui.mode != MODE_FOLDER || can_change_here()))
            clipboard_set(true);
        break;
    case CMD_COPY:          if (ui.selected > 0) clipboard_set(false); break;
    case CMD_PASTE:
        if (!clipboard_has(CLIPBOARD_FILES))
            set_status("The clipboard holds no files: select some and press Ctrl+C first.",
                       false);
        else
            pending_paste = true;
        break;
    case CMD_RENAME:        rename_item(); break;
    case CMD_TRASH:         trash_selected(); break;
    case CMD_DELETE:        delete_selected(); break;
    case CMD_RESTORE:       restore_selected(); break;
    case CMD_EMPTY_TRASH:   empty_trash(); break;
    case CMD_STAR:          star_selected(); break;
    case CMD_COPY_PATH:     copy_path(); break;
    case CMD_SELECT_ALL:
        for (size_t k = 0; k < ui.list.count; k++)
            set_selected((long)k, true);
        break;
    case CMD_REFRESH:       reload(NULL, 0); set_status("Refreshed.", false); break;
    case CMD_PROPERTIES:
        /* The selected item's (the focused one of several), else the
         * folder's own. */
        if (!primary_path(path))
            strlcpy(path, ui.list.path, sizeof path);
        if (path[0] == '/')
            show_properties(path);
        break;
    case CMD_TERMINAL:      terminal_folder(path); open_terminal(path); break;
    case CMD_VIEW_LIST:     set_view(false); break;
    case CMD_VIEW_ICONS:    set_view(true); break;
    case CMD_SORT_NAME:     sort_by(SORT_NAME, false); break;
    case CMD_SORT_DATE:     sort_by(SORT_DATE, false); break;
    case CMD_SORT_TYPE:     sort_by(SORT_TYPE, false); break;
    case CMD_SORT_SIZE:     sort_by(SORT_SIZE, false); break;
    case CMD_SORT_DESCENDING:
        ui.descending = !ui.descending;
        resort();
        break;
    case CMD_INVERT_SELECTION:
        for (size_t k = 0; k < ui.list.count; k++)
            set_selected((long)k, !ui.list.items[k].selected);
        break;
    case CMD_EXTRACT_HERE:  kondensar_extract(true); break;
    case CMD_EXTRACT_TO:    kondensar_extract(false); break;
    case CMD_COMPRESS:      kondensar_compress(); break;
    case CMD_INSTALL_APP:   install_app(); break;
    case CMD_COUNT:         return false;
    }
    return true;
}

/* ------------------------------------------------ drives: eject, mount -- */

/*
 * Ejecting writes out what the drive still holds and unmounts it
 * (SYS_VOLUME; the kernel refuses with -EBUSY while files are open
 * there). Afterwards no view may stay inside it: this window goes Home
 * at once, other Files windows notice on their next look at the drives
 * (watch_drives). The toast says it is safe to pull the stick out; the
 * drive stays in the sidebar, greyed, so it can be mounted again.
 */
static int volume_at(const char *path)
{
    for (int i = 0; i < ui.volume_count; i++)
        if (!ui.volumes[i].offline && strcmp(ui.volumes[i].path, path) == 0)
            return i;
    return -1;
}

/* Eject one volume; `announce`: say it is safe to remove (the last of a
 * whole drive, or a single one). 0, or the error (already shown). */
static int eject_one(const char *path, bool announce)
{
    int i = volume_at(path);
    if (i < 0) {
        load_places();                  /* gone already: just show that */
        return 0;
    }
    char name[sizeof ui.volumes[i].name], mount[FILE_PATH_MAX];
    strlcpy(name, ui.volumes[i].name, sizeof name);
    strlcpy(mount, path, sizeof mount);
    bool unmount = drive_action_for(&ui.volumes[i], ui.is_root) == DRIVE_UNMOUNT;
    set_status(unmount ? "Unmounting..." : "Ejecting...", false);
    view_flush();                       /* writing out the data takes a moment */
    int err = volume_eject(mount);
    char message[DIALOG_TEXT_MAX];
    if (err < 0) {
        ui.status[0] = '\0';
        invalidate(DIRTY_STATUS);
        eject_problem_text(err, name, unmount, message, sizeof message);
        files_log("can't %s %s (%s): %s", unmount ? "unmount" : "eject", name, mount,
                  error_name(err));
        dialog_message(unmount ? "Unmount" : "Eject", message);
        return err;
    }
    char device[sizeof ui.volumes[i].fs.device];
    strlcpy(device, ui.volumes[i].fs.device, sizeof device);
    if (ui.mode == MODE_FOLDER && path_is_within(ui.list.path, mount))
        leave_drive(NULL);
    else
        load_places();
    /* On the Computer page the focus stays on the drive, now greyed:
     * Enter mounts it again. */
    for (int k = 0; k < ui.volume_count; k++)
        if (ui.volumes[k].offline && strcmp(ui.volumes[k].device, device) == 0)
            ui.card_focus = k;
    if (!announce)
        return 0;
    if (unmount)
        snprintf(message, sizeof message, "%s is no longer mounted.", name);
    else
        snprintf(message, sizeof message, "%s can be unplugged now.", name);
    /* No desktop (standalone): the status bar says it instead. */
    if (wm_notify(unmount ? "Drive unmounted" : "Safe to remove", message, "disk") < 0)
        set_status(message, false);
    else
        set_status(unmount ? "Unmounted." : "Ejected.", false);
    return 0;
}

/*
 * THE WHOLE STICK (owner, December 2026). A USB stick with several
 * partitions mounts each one; ejecting one leaves the others mounted, and
 * pulling the stick out then loses what they still hold (the Legion lost
 * 8 KiB that way). So ejecting one partition of a stick whose other
 * partitions are mounted asks first: all of them, or only this one.
 */
static char eject_path[FILE_PATH_MAX];  /* the partition asked about        */
static char eject_disk[16];             /* its drive: "usb1"                */
static int  eject_choice = -1;          /* 0 all, 1 only this, -1 none      */

/* The mounted volumes on drive `disk` other than `except`: their paths
 * into `paths` (up to max), their names joined into `names`. */
static int others_on_drive(const char *disk, const char *except,
                           char (*paths)[FILE_PATH_MAX], int max, char *names, size_t size)
{
    int n = 0;
    names[0] = '\0';
    for (int i = 0; i < ui.volume_count && n < max; i++) {
        const struct volume *v = &ui.volumes[i];
        if (v->offline || v->fs.device[0] == '\0' || strcmp(v->path, except) == 0 ||
            drive_action_for(v, ui.is_root) != DRIVE_EJECT)
            continue;
        char d[sizeof eject_disk];
        volume_drive_of(v->fs.device, d, sizeof d);
        if (strcmp(d, disk) != 0)
            continue;
        strlcpy(paths[n++], v->path, FILE_PATH_MAX);
        size_t used = strlen(names);
        if (used < size)
            snprintf(names + used, size - used, "%s%s", used > 0 ? ", " : "", v->name);
    }
    return n;
}

static bool eject_answer(int button, const char *text)
{
    (void)text;
    eject_choice = button == 0 ? 0 : button == 1 ? 1 : -1;
    return true;
}

static void eject_drive(const char *path)
{
    int i = volume_at(path);
    if (i < 0 || drive_action_for(&ui.volumes[i], ui.is_root) != DRIVE_EJECT) {
        eject_one(path, true);
        return;
    }
    static char others[MAX_VOLUMES][FILE_PATH_MAX];
    char names[DIALOG_TEXT_MAX / 2];
    volume_drive_of(ui.volumes[i].fs.device, eject_disk, sizeof eject_disk);
    int n = others_on_drive(eject_disk, path, others, MAX_VOLUMES, names, sizeof names);
    if (n == 0) {
        eject_one(path, true);
        return;
    }
    strlcpy(eject_path, path, sizeof eject_path);
    char text[DIALOG_TEXT_MAX];
    snprintf(text, sizeof text, "This drive has %d more partition%s mounted: %s. Unplugging it "
             "with %s still mounted can lose what %s still hold%s. Eject the whole drive?",
             n, n == 1 ? "" : "s", names, n == 1 ? "it" : "them", n == 1 ? "it" : "they",
             n == 1 ? "s" : "");
    dialog_ask("Eject the whole drive?", text, "Eject all", "Only this one", eject_answer);
}

/* After the question has closed (run_pending). */
static void run_eject(void)
{
    int choice = eject_choice;
    eject_choice = -1;
    if (choice == 1) {
        eject_one(eject_path, true);
        return;
    }
    if (choice != 0)
        return;
    /* The list first: each eject reads the drives again. */
    static char all[MAX_VOLUMES + 1][FILE_PATH_MAX];
    char names[DIALOG_TEXT_MAX / 2];
    int n = others_on_drive(eject_disk, eject_path, all, MAX_VOLUMES, names, sizeof names);
    strlcpy(all[n++], eject_path, FILE_PATH_MAX);
    for (int k = 0; k < n; k++)
        if (eject_one(all[k], k == n - 1) < 0)
            return;                     /* its message says why; the rest stay */
}

/* Mount a drive that is not mounted (ejected, say) and open it. */
static void mount_drive(const char *device)
{
    char name[64] = "";
    for (int i = 0; i < ui.volume_count; i++)
        if (ui.volumes[i].offline && strcmp(ui.volumes[i].device, device) == 0)
            strlcpy(name, ui.volumes[i].name, sizeof name);
    if (name[0] == '\0')
        strlcpy(name, device, sizeof name);
    char path[FILE_PATH_MAX] = "";
    int err = volume_mount(device, path);
    if (err < 0) {
        char message[DIALOG_TEXT_MAX];
        mount_problem_text(err, name, message, sizeof message);
        files_log("can't mount %s (%s): %s", name, device, error_name(err));
        dialog_message("Mount", message);
        load_places();                  /* it may have gone meanwhile */
        return;
    }
    if (path[0] == '/') {
        navigate(path, true);           /* reads the drives again, too */
    } else {
        load_places();
    }
    int i = volume_at(path);            /* its name now: from its label */
    char message[160];
    snprintf(message, sizeof message, "%s is mounted at %s.",
             i >= 0 ? ui.volumes[i].name : name, path);
    set_status(message, false);
}

/* Open volume `i`: its folder, or - not mounted - mount it first. */
static void open_volume(int i)
{
    if (i < 0 || i >= ui.volume_count)
        return;
    char target[FILE_PATH_MAX];
    if (ui.volumes[i].offline) {
        strlcpy(target, ui.volumes[i].device, sizeof target);
        mount_drive(target);
    } else {
        strlcpy(target, ui.volumes[i].path, sizeof target);
        navigate(target, true);
    }
}

/*
 * Drives come and go without a word to us: a stick plugged in or pulled
 * out, one ejected in another window or with the shell's `umount`. So
 * now and then (the event loop wakes every DRIVES_CHECK_MS while the
 * window is shown) the kernel's list is read - one cheap system call -
 * and if anything about the drives changed, the sidebar is read again;
 * a view left on a drive that is gone goes Home.
 */
#define DRIVES_CHECK_MS 2000

static uint32_t drives_signature(void)
{
    struct volume_device devices[MAX_VOLUMES];
    long n = volume_list(devices, MAX_VOLUMES);
    if (n > MAX_VOLUMES)
        n = MAX_VOLUMES;
    uint32_t hash = 2166136261u ^ (uint32_t)(n < 0 ? 0 : n);    /* FNV-1a */
    for (long i = 0; i < n; i++) {
        devices[i].name[sizeof devices[i].name - 1] = '\0';
        devices[i].path[sizeof devices[i].path - 1] = '\0';
        const char *parts[2] = { devices[i].name, devices[i].path };
        for (int k = 0; k < 2; k++)
            for (const char *c = parts[k]; *c != '\0'; c++)
                hash = (hash ^ (uint8_t)*c) * 16777619u;
        hash = (hash ^ devices[i].flags) * 16777619u;
    }
    return hash;
}

static void watch_drives(bool force)
{
    static uint64_t last_check;
    static uint32_t seen;
    static bool have_seen;
    uint64_t now = uptime_ms();
    if (!force && now - last_check < DRIVES_CHECK_MS)
        return;
    last_check = now;
    if (dialog_open() || menu_is_open())
        return;                         /* not under the user's hands: later */
    uint32_t signature = drives_signature();
    if (have_seen && signature == seen)
        return;
    bool first = !have_seen;
    seen = signature;
    have_seen = true;
    if (first)
        return;                         /* the sidebar was read at start-up */
    /* The disk the folder shown is on, before and after: if it is not
     * there any more (the folder is gone, or only an empty folder of
     * memory is left where the drive was mounted), go Home. */
    char was[sizeof ui.volumes[0].fs.device] = "";
    if (ui.mode == MODE_FOLDER && ui.volume >= 0 && ui.volume < ui.volume_count)
        strlcpy(was, ui.volumes[ui.volume].fs.device, sizeof was);
    load_places();
    if (ui.mode == MODE_FOLDER &&
        (drive_gone(ui.list.path) ||
         (was[0] != '\0' && (ui.volume < 0 ||
                             strcmp(ui.volumes[ui.volume].fs.device, was) != 0))))
        leave_drive("The drive that folder was on was ejected or removed.");
}

/*
 * The folder shown changes without a word to us too: a program saves a
 * file there, the Terminal makes one, another window deletes one. The
 * file systems note the time of the last change in the folder itself,
 * so one file_stat now and then (with the drives' check) tells whether
 * to read it again. A change within the second it was read can't be
 * told from the read itself: then it is read once more, a second later.
 * A folder that disappeared is noticed the same way (reload goes up).
 * Not while a copy or delete runs (THE JOB): the folder may change with
 * every file then, and it is read again when the job ends. (There are no
 * change notifications from the kernel yet: K164's other half.)
 */
static void watch_folder(void)
{
    static uint64_t last_check;
    uint64_t now_ms = uptime_ms();
    if (now_ms - last_check < DRIVES_CHECK_MS)
        return;
    last_check = now_ms;
    if (!watch_valid || ui.mode != MODE_FOLDER || dialog_open() || menu_is_open() ||
        pending_confirmed || pending_paste || job != NULL)
        return;
    struct file_info info;
    int64_t now = 0;
    unix_time(&now);
    if (file_stat(full.path, &info) == 0 && info.type == FILE_TYPE_DIR &&
        info.modified == watch_modified &&
        !folder_time_unsure(watch_modified, watch_read_at, now))
        return;                         /* nothing new */
    reload(NULL, 0);
}

/* ------------------------------------------------------ context menus -- */

/* Menu actions: the commands, and a few for the sidebar's places. */
enum {
    ACTION_PLACE_OPEN = CMD_COUNT, ACTION_PLACE_WINDOW, ACTION_PLACE_PROPERTIES,
    ACTION_PLACE_TERMINAL, ACTION_PLACE_UNSTAR, ACTION_PLACE_EMPTY_TRASH, ACTION_CARD_OPEN,
    ACTION_EJECT, ACTION_MOUNT,
};
static char menu_place[FILE_PATH_MAX];     /* the place right-clicked */
static char menu_device[16];               /* ...when it is not mounted */

static void menu_action(int action)
{
    switch (action) {
    case ACTION_PLACE_OPEN:
    case ACTION_CARD_OPEN:       navigate(menu_place, true); return;
    case ACTION_PLACE_WINDOW:    launch("files", menu_place, path_name(menu_place)); return;
    case ACTION_PLACE_PROPERTIES: show_properties(menu_place); return;
    case ACTION_PLACE_TERMINAL:  open_terminal(menu_place); return;
    case ACTION_PLACE_UNSTAR:
        set_starred(menu_place, false);
        load_places();
        if (ui.mode == MODE_STARRED)
            reload(NULL, 0);
        set_status("Unstarred.", false);
        return;
    case ACTION_PLACE_EMPTY_TRASH: empty_trash(); return;
    case ACTION_EJECT:           eject_drive(menu_place); return;
    case ACTION_MOUNT:           mount_drive(menu_device); return;
    default:
        break;
    }
    if (action >= 0 && action < CMD_COUNT && command_enabled((enum command)action))
        command_run((enum command)action);
}

static struct menu_item command_item(enum command c, const char *shortcut)
{
    struct menu_item it = { command_label(c), shortcut, (int)c, command_enabled(c), false,
                            false, false, NULL, 0 };
    return it;
}

static const struct menu_item separator = { NULL, NULL, -1, false, false, false, false, NULL, 0 };

/* Submenus must outlive menu_show(): they live here. */
static struct menu_item open_with_items[3], sort_items[6], view_items[2];

static int fill_sort_menu(void)
{
    static const enum command keys[4] = { CMD_SORT_NAME, CMD_SORT_DATE, CMD_SORT_TYPE,
                                          CMD_SORT_SIZE };
    for (int k = 0; k < 4; k++) {
        sort_items[k] = command_item(keys[k], NULL);
        sort_items[k].checked = ui.sort == (enum sort_key)k;
    }
    sort_items[4] = separator;
    sort_items[5] = command_item(CMD_SORT_DESCENDING, NULL);
    sort_items[5].checked = ui.descending;
    return 6;
}

static void fill_view_menu(void)
{
    view_items[0] = command_item(CMD_VIEW_ICONS, NULL);
    view_items[0].checked = ui.icons;
    view_items[1] = command_item(CMD_VIEW_LIST, NULL);
    view_items[1].checked = !ui.icons;
}

/* The menu for the selected item(s), or - nothing selected - for the
 * folder shown, at (x, y). */
static void open_context_menu(int32_t x, int32_t y)
{
    struct menu_item items[24];
    int n = 0;
    if (ui.mode == MODE_COMPUTER)
        return;
    long i = primary_item();
    if (ui.selected > 0 && ui.in_trash) {
        items[n] = command_item(CMD_RESTORE, NULL);
        items[n++].bold = true;
        items[n++] = separator;
        items[n++] = command_item(CMD_COPY, "Ctrl+C");
        items[n++] = command_item(CMD_COPY_PATH, NULL);
        items[n++] = separator;
        items[n] = command_item(CMD_DELETE, "Delete");
        items[n++].danger = true;
        items[n++] = separator;
        items[n++] = command_item(CMD_PROPERTIES, "Alt+Enter");
    } else if (ui.selected > 0) {
        enum item_kind kind = (enum item_kind)ui.list.items[i].kind;
        items[n] = command_item(CMD_OPEN, "Enter");
        items[n++].bold = true;
        if (kind == KIND_FOLDER) {
            items[n++] = command_item(CMD_OPEN_WINDOW, NULL);
            items[n++] = command_item(CMD_TERMINAL, NULL);
        } else {
            int k = 0;
            open_with_items[k++] = command_item(CMD_OPEN_NOTEPAD, NULL);
            if (kind == KIND_IMAGE) {
                open_with_items[k++] = command_item(CMD_OPEN_IMGVIEW, NULL);
                open_with_items[k++] = command_item(CMD_OPEN_PAINT, NULL);
            }
            if (kind == KIND_AUDIO)
                open_with_items[k++] = command_item(CMD_OPEN_MUSIC, NULL);
            if (kind == KIND_VIDEO)
                open_with_items[k++] = command_item(CMD_OPEN_VIDEO, NULL);
            items[n] = command_item(CMD_OPEN_NOTEPAD, NULL);
            items[n].label = "Open with";
            items[n].enabled = ui.selected == 1;
            items[n].submenu = open_with_items;
            items[n++].submenu_count = k;
        }
        if (ui.list.virtual_view)
            items[n++] = command_item(CMD_OPEN_LOCATION, NULL);
        /* Kondensar: extract an archive, compress anything. */
        unsigned archive = selection_archive_actions();
        if (archive != 0)
            items[n++] = separator;
        if (archive & ARCHIVE_EXTRACT) {
            items[n++] = command_item(CMD_EXTRACT_HERE, NULL);
            items[n++] = command_item(CMD_EXTRACT_TO, NULL);
        }
        if (archive & ARCHIVE_INSTALL)
            items[n++] = command_item(CMD_INSTALL_APP, NULL);
        if (archive & ARCHIVE_COMPRESS)
            items[n++] = command_item(CMD_COMPRESS, NULL);
        items[n++] = separator;
        items[n++] = command_item(CMD_CUT, "Ctrl+X");
        items[n++] = command_item(CMD_COPY, "Ctrl+C");
        items[n++] = separator;
        items[n++] = command_item(CMD_RENAME, "F2");
        items[n] = command_item(CMD_STAR, "Ctrl+D");
        items[n++].label = selection_all_starred() ? "Unstar" : "Star";
        items[n++] = command_item(CMD_COPY_PATH, NULL);
        items[n++] = separator;
        items[n++] = command_item(CMD_TRASH, "Delete");
        items[n++] = separator;
        items[n++] = command_item(CMD_PROPERTIES, "Alt+Enter");
    } else {
        if (!ui.list.virtual_view && !ui.in_trash) {
            items[n++] = command_item(CMD_NEW_FOLDER, "Ctrl+Shift+N");
            items[n++] = command_item(CMD_NEW_FILE, NULL);
            items[n++] = separator;
            items[n++] = command_item(CMD_PASTE, "Ctrl+V");
        }
        items[n++] = command_item(CMD_SELECT_ALL, "Ctrl+A");
        items[n++] = command_item(CMD_INVERT_SELECTION, "Ctrl+I");
        items[n++] = separator;
        if (ui.mode != MODE_RECENT) {
            int k = fill_sort_menu();
            items[n] = command_item(CMD_SORT_NAME, NULL);
            items[n].label = "Sort by";
            items[n].submenu = sort_items;
            items[n++].submenu_count = k;
        }
        fill_view_menu();
        items[n] = command_item(CMD_VIEW_ICONS, NULL);
        items[n].label = "View as";
        items[n].submenu = view_items;
        items[n++].submenu_count = 2;
        items[n++] = command_item(CMD_REFRESH, "F5");
        if (ui.in_trash) {
            items[n++] = separator;
            items[n] = command_item(CMD_EMPTY_TRASH, NULL);
            items[n++].danger = true;
        } else if (ui.mode == MODE_FOLDER) {
            items[n++] = separator;
            items[n++] = command_item(CMD_TERMINAL, NULL);
            items[n++] = command_item(CMD_COPY_PATH, NULL);
            items[n++] = command_item(CMD_PROPERTIES, "Alt+Enter");
        }
    }
    menu_show(x, y, items, n, menu_action);
}

/* A drive's "Eject" / "Unmount" item, if it may be taken away. */
static bool add_eject_item(struct menu_item *items, int *n, const struct volume *v)
{
    enum drive_action a = drive_action_for(v, ui.is_root);
    if (a == DRIVE_KEEP)
        return false;
    items[(*n)++] = (struct menu_item){ a == DRIVE_EJECT ? "Eject" : "Unmount", NULL,
                                        ACTION_EJECT, true, false, false, false, NULL, 0 };
    return true;
}

/* The menu of a drive that is not mounted: all it can do is mount. */
static void open_offline_menu(const struct volume *v, int32_t x, int32_t y)
{
    strlcpy(menu_device, v->device, sizeof menu_device);
    const struct menu_item items[] = {
        { "Mount", NULL, ACTION_MOUNT, true, true, false, false, NULL, 0 },
    };
    menu_show(x, y, items, 1, menu_action);
}

static void open_place_menu(int place, int32_t x, int32_t y)
{
    if (place < 0 || place >= ui.place_count)
        return;
    const struct place *p = &ui.places[place];
    const struct volume *v = p->kind == PLACE_DRIVE && p->volume >= 0 &&
                             p->volume < ui.volume_count ? &ui.volumes[p->volume] : NULL;
    if (v != NULL && v->offline) {
        open_offline_menu(v, x, y);
        return;
    }
    strlcpy(menu_place, p->path, sizeof menu_place);
    bool real = p->path[0] == '/';
    struct menu_item items[10];
    int n = 0;
    items[n++] = (struct menu_item){ "Open", NULL, ACTION_PLACE_OPEN, true, true, false, false,
                                     NULL, 0 };
    if (real) {
        items[n++] = (struct menu_item){ "Open in new window", NULL, ACTION_PLACE_WINDOW,
                                         !files_standalone(), false, false, false, NULL, 0 };
        items[n++] = (struct menu_item){ "Open terminal here", NULL, ACTION_PLACE_TERMINAL,
                                         terminal_possible(menu_place), false, false, false,
                                         NULL, 0 };
    }
    if (p->kind == PLACE_BOOKMARK) {
        items[n++] = separator;
        items[n++] = (struct menu_item){ "Unstar", NULL, ACTION_PLACE_UNSTAR, true, false,
                                         false, false, NULL, 0 };
    }
    if (p->kind == PLACE_TRASH) {
        items[n++] = separator;
        items[n++] = (struct menu_item){ "Empty Trash", NULL, ACTION_PLACE_EMPTY_TRASH,
                                         ui.trash_full, false, false, true, NULL, 0 };
    }
    if (v != NULL) {
        items[n++] = separator;
        if (!add_eject_item(items, &n, v))
            n--;                        /* no separator for nothing */
    }
    if (real && p->kind != PLACE_TRASH) {
        items[n++] = separator;
        items[n++] = (struct menu_item){ "Properties", NULL, ACTION_PLACE_PROPERTIES, true,
                                         false, false, false, NULL, 0 };
    }
    menu_show(x, y, items, n, menu_action);
}

static void open_card_menu(int card, int32_t x, int32_t y)
{
    if (card < 0 || card >= ui.volume_count)
        return;
    const struct volume *v = &ui.volumes[card];
    if (v->offline) {
        open_offline_menu(v, x, y);
        return;
    }
    strlcpy(menu_place, v->path, sizeof menu_place);
    struct menu_item items[8] = {
        { "Open", NULL, ACTION_CARD_OPEN, true, true, false, false, NULL, 0 },
        { "Open in new window", NULL, ACTION_PLACE_WINDOW, !files_standalone(), false, false,
          false, NULL, 0 },
        { "Open terminal here", NULL, ACTION_PLACE_TERMINAL, terminal_possible(menu_place),
          false, false, false, NULL, 0 },
        separator,
    };
    int n = 4;
    if (add_eject_item(items, &n, v))
        items[n++] = separator;
    items[n++] = (struct menu_item){ "Properties", NULL, ACTION_PLACE_PROPERTIES, true, false,
                                     false, false, NULL, 0 };
    menu_show(x, y, items, n, menu_action);
}

/* The Menu key / Shift+F10: the menu at the focused item (or the top of
 * the list), as if it had been right-clicked there. */
static void open_context_menu_at_focus(void)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    if (ui.mode == MODE_COMPUTER) {
        struct gfx_rect r = card_rect(&l, ui.card_focus);
        open_card_menu(ui.card_focus, r.x + 40, r.y + r.h / 2);
        return;
    }
    int32_t x = l.rows.x + 40, y = l.rows.y + 4;
    if (ui.selected > 0 && ui.focus >= 0) {
        list_ensure_visible(ui.focus);
        struct gfx_rect r = item_rect(&l, ui.focus);
        x = r.x + (l.columns > 1 ? r.w / 2 : 40);
        y = r.y + r.h;
    }
    open_context_menu(x, y);
}

/* The toolbar's menu button: the menu of the folder itself. */
static void open_folder_menu(void)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    clear_selection();
    open_context_menu(l.menu_button.x + l.menu_button.w, l.menu_button.y + l.menu_button.h + 4);
}

/* ---------------------------------------------------------- keyboard -- */

static char find_text[64];
static size_t find_length;
static uint64_t find_time;

/* Type-to-find: jump to the next item whose name starts with what was
 * typed in the last second. */
static void type_to_find(uint32_t codepoint)
{
    uint64_t now = uptime_ms();
    if (now - find_time > FIND_RESET_MS)
        find_length = 0;
    find_time = now;
    char bytes[4];
    size_t n = gfx_utf8_encode(codepoint, bytes);
    if (n == 0 || find_length + n >= sizeof find_text)
        return;
    memcpy(find_text + find_length, bytes, n);
    find_length += n;
    size_t count = ui.list.count;
    if (count == 0)
        return;
    /* A single letter steps to the NEXT match (pressing "d" again goes
     * to the next "d..."); a longer prefix refines from the current. */
    size_t start = ui.focus < 0 ? 0 : (size_t)ui.focus + (find_length == n ? 1 : 0);
    for (size_t k = 0; k < count; k++) {
        size_t i = (start + k) % count;
        if (name_starts_with(item_name(&ui.list, &ui.list.items[i]), find_text, find_length)) {
            select_only((long)i);
            return;
        }
    }
}

static void move_focus(long to, uint16_t modifiers)
{
    long count = (long)ui.list.count;
    if (count == 0)
        return;
    if (to < 0)
        to = 0;
    if (to >= count)
        to = count - 1;
    if (modifiers & MOD_SHIFT) {
        select_range_to(to);
    } else if (modifiers & MOD_CTRL) {
        set_focus(to);                  /* move without selecting */
        list_ensure_visible(to);
    } else {
        select_only(to);
    }
}

static void focus_address(bool on)
{
    if (ui.address_focused == on)
        return;
    ui.address_focused = on;
    if (on) {
        ui.search_focused = false;
        field_set(&ui.address, &ui.address_scroll, ui.mode == MODE_FOLDER ? ui.list.path : "");
        look_edit_select(&ui.address, 0, ui.address.length);
    }
    invalidate(DIRTY_NAV | DIRTY_LIST);
}

static void focus_search(bool on)
{
    if (ui.search_focused == on)
        return;
    ui.search_focused = on;
    if (on) {
        ui.address_focused = false;
        look_edit_select(&ui.search, 0, ui.search.length);
    }
    invalidate(DIRTY_NAV | DIRTY_LIST);
}

static void address_key(const struct input_event *e)
{
    switch (e->key) {
    case KEY_ENTER:
    case KEY_KP_ENTER: {
        char typed[FIELD_MAX];
        strlcpy(typed, ui.address.text, sizeof typed);
        focus_address(false);
        if (typed[0] != '\0')
            navigate(typed, true);
        return;
    }
    case KEY_ESCAPE:
    case KEY_TAB:
        focus_address(false);
        return;
    default:
        if (look_edit_key(&ui.address, e))
            invalidate(DIRTY_NAV);
    }
}

/* The search filters as you type: in memory, from what was read (the
 * folder isn't read again - on a slow disk that took seconds a key). */
static void search_changed(void)
{
    rebuild_view();
}

static void search_key(const struct input_event *e)
{
    switch (e->key) {
    case KEY_ESCAPE:
        if (ui.search.length > 0) {
            field_set(&ui.search, &ui.search_scroll, "");
            search_changed();
        }
        focus_search(false);
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_TAB:
    case KEY_DOWN:
        /* To the results: the first one selected. */
        focus_search(false);
        if (ui.list.count > 0 && ui.selected == 0)
            select_only(0);
        return;
    default:
        break;
    }
    size_t before = ui.search.length;
    char old[FIELD_MAX];
    strlcpy(old, ui.search.text, sizeof old);
    if (look_edit_key(&ui.search, e)) {
        invalidate(DIRTY_NAV);
        if (ui.search.length != before || strcmp(old, ui.search.text) != 0)
            search_changed();
    }
}

/* Arrows on the Computer page move between the cards. */
static void computer_key(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    int per = 1;
    if (ui.volume_count > 1)
        per = card_rect(&l, 1).y == card_rect(&l, 0).y ?
              (l.content.w - 40 + 16) / (card_rect(&l, 0).w + 16) : 1;
    if (per < 1)
        per = 1;
    int to = ui.card_focus;
    switch (e->key) {
    case KEY_LEFT:  to--; break;
    case KEY_RIGHT: to++; break;
    case KEY_UP:    to -= per; break;
    case KEY_DOWN:  to += per; break;
    case KEY_HOME:  to = 0; break;
    case KEY_END:   to = ui.volume_count - 1; break;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        open_volume(ui.card_focus);     /* mounts it first if it isn't */
        return;
    default:
        return;
    }
    if (to >= 0 && to < ui.volume_count && to != ui.card_focus) {
        ui.card_focus = to;
        invalidate(DIRTY_LIST);
    }
}

static void list_key(const struct input_event *e)
{
    uint16_t mods = e->modifiers;
    bool ctrl = (mods & MOD_CTRL) != 0, alt = (mods & MOD_LEFT_ALT) != 0;
    bool shift = (mods & MOD_SHIFT) != 0;
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    long per_line = l.columns;
    long page = (visible_rows(&l) - 1 > 0 ? visible_rows(&l) - 1 : 1) * per_line;
    long focus = ui.focus;

    if (alt) {
        if (e->key == KEY_LEFT)
            go_history(-1);
        else if (e->key == KEY_RIGHT)
            go_history(1);
        else if (e->key == KEY_UP)
            go_up();
        else if (e->key == KEY_D)
            focus_address(true);
        else if (e->key == KEY_HOME && ui.home[0] != '\0')
            navigate(ui.home, true);
        else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
            command_run(CMD_PROPERTIES);
        else if (e->key == KEY_F4)
            quit_requested = true;
        return;
    }
    /* Shortcuts that work on every page. */
    switch (e->key) {
    case KEY_BACKSPACE: go_up(); return;
    case KEY_F5:        command_run(CMD_REFRESH); return;
    case KEY_F4:
    case KEY_TAB:       focus_address(true); return;
    case KEY_MENU:      open_context_menu_at_focus(); return;
    case KEY_F10:
        if (shift) {
            open_context_menu_at_focus();
            return;
        }
        break;
    default:
        break;
    }
    if (ctrl) {
        switch (e->key) {
        case KEY_L: focus_address(true); return;
        case KEY_F: focus_search(true); return;
        case KEY_W: quit_requested = true; return;
        case KEY_R: command_run(CMD_REFRESH); return;
        case KEY_1: set_view(false); return;
        case KEY_2: set_view(true); return;
        default: break;
        }
    }
    if (ui.mode == MODE_COMPUTER) {
        computer_key(e);
        return;
    }
    switch (e->key) {
    case KEY_UP:        move_focus(focus < 0 ? 0 : focus - per_line, mods); return;
    case KEY_DOWN:      move_focus(focus < 0 ? 0 : focus + per_line, mods); return;
    case KEY_LEFT:
        if (per_line > 1)
            move_focus(focus < 0 ? 0 : focus - 1, mods);
        return;
    case KEY_RIGHT:
        if (per_line > 1)
            move_focus(focus < 0 ? 0 : focus + 1, mods);
        return;
    case KEY_HOME:      move_focus(0, mods); return;
    case KEY_END:       move_focus((long)ui.list.count - 1, mods); return;
    case KEY_PAGE_UP:   move_focus(focus < 0 ? 0 : focus - page, mods); return;
    case KEY_PAGE_DOWN: move_focus(focus < 0 ? 0 : focus + page, mods); return;
    case KEY_ENTER:
    case KEY_KP_ENTER:  command_run(CMD_OPEN); return;
    case KEY_F2:        if (command_enabled(CMD_RENAME)) command_run(CMD_RENAME); return;
    case KEY_DELETE:
        if (shift) {
            if (command_enabled(CMD_DELETE))
                command_run(CMD_DELETE);
        } else if (ui.in_trash) {
            if (command_enabled(CMD_DELETE))
                command_run(CMD_DELETE);
        } else if (command_enabled(CMD_TRASH)) {
            command_run(CMD_TRASH);
        } else if (ui.selected > 0 && ui.trash[0] == '\0') {
            command_run(CMD_DELETE);    /* no Trash at all: ask, then for good */
        }
        return;
    case KEY_ESCAPE:
        if (job_cancel())
            return;                     /* the copy (or delete) first */
        find_length = 0;
        if (ui.selected == 0 && ui.search.length > 0) {
            field_set(&ui.search, &ui.search_scroll, "");
            search_changed();
        }
        clear_selection();
        return;
    case KEY_SPACE:
        if (focus >= 0 && (ctrl || !ui.list.items[focus].selected)) {
            set_selected(focus, ctrl ? !ui.list.items[focus].selected : true);
            ui.anchor = focus;
            return;
        }
        break;
    default:
        break;
    }
    if (ctrl) {
        switch (e->key) {
        case KEY_A: command_run(CMD_SELECT_ALL); return;
        case KEY_I: command_run(CMD_INVERT_SELECTION); return;
        case KEY_C: command_run(CMD_COPY); return;
        case KEY_X: if (command_enabled(CMD_CUT)) command_run(CMD_CUT); return;
        case KEY_V: command_run(CMD_PASTE); return;
        case KEY_D: if (command_enabled(CMD_STAR)) command_run(CMD_STAR); return;
        case KEY_N:
            if (shift)
                command_run(CMD_NEW_FOLDER);
            return;
        default:
            return;
        }
    }
    if (e->codepoint >= 0x20 && e->codepoint != 0x7F)
        type_to_find(e->codepoint);
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (dialog_open()) {
        dialog_key(e);
        return;
    }
    if (menu_is_open()) {
        menu_key(e);
        return;
    }
    if (ui.address_focused)
        address_key(e);
    else if (ui.search_focused)
        search_key(e);
    else
        list_key(e);
}

/* ------------------------------------------------------------- mouse -- */

static uint64_t last_click_time;
static long last_click_row = -1;
static int32_t last_click_x, last_click_y;

/* Mark what a hover change touches for repainting. */
static void invalidate_hit(struct hit h)
{
    switch (h.kind) {
    case HIT_BACK: case HIT_FORWARD: case HIT_UP: case HIT_CRUMB: case HIT_PATHBAR:
    case HIT_SEARCH: case HIT_SEARCH_CLEAR: case HIT_VIEW_LIST: case HIT_VIEW_ICONS:
    case HIT_MENU_BUTTON: case HIT_CLOSE:
        invalidate(DIRTY_NAV);
        break;
    case HIT_PLACE: case HIT_EJECT:
        invalidate(DIRTY_ALL);          /* a drive's tooltip lies over the list */
        break;
    case HIT_HEADER: case HIT_SCROLL_THUMB: case HIT_CARD:
        invalidate(DIRTY_LIST);
        break;
    case HIT_ROW:
        invalidate_row(h.index);
        break;
    case HIT_NONE: case HIT_LIST_EMPTY: case HIT_SCROLL_TRACK:
        break;
    }
}

static void drag_thumb(int32_t y)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    struct gfx_rect thumb = scroll_thumb(&l);
    int32_t range = l.scrollbar.h - thumb.h;
    long max_top = total_lines(&l) - visible_rows(&l);
    if (range <= 0 || max_top <= 0)
        return;
    int64_t offset = (int64_t)y - ui.drag_offset - l.scrollbar.y;
    if (offset < 0)
        offset = 0;
    if (offset > range)
        offset = range;
    list_scroll_to((long)((offset * max_top + range / 2) / range));
}

/* Is this click the second of a double-click on the same thing? */
static bool double_click(long target, const struct input_event *e)
{
    uint64_t now = uptime_ms();
    bool twice = target == last_click_row && now - last_click_time < DOUBLE_CLICK_MS &&
                 e->x - last_click_x < 5 && last_click_x - e->x < 5 &&
                 e->y - last_click_y < 5 && last_click_y - e->y < 5;
    last_click_row = twice ? -1 : target;      /* a third click starts afresh */
    last_click_time = now;
    last_click_x = e->x;
    last_click_y = e->y;
    return twice;
}

static void click_row(long row, const struct input_event *e)
{
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    if (double_click(row, e) && !ctrl && !shift) {
        select_only(row);
        open_item(row);
        return;
    }
    if (shift) {
        select_range_to(row);
    } else if (ctrl) {
        set_selected(row, !ui.list.items[row].selected);
        set_focus(row);
        ui.anchor = row;
    } else if (ui.list.items[row].selected && ui.selected > 1) {
        /* One of several: they may be about to be dragged together, so
         * the selection stays until the button goes up (as in Explorer). */
        set_focus(row);
        ui.anchor = row;
        collapse_on_release = row;
    } else {
        select_only(row);
    }
}

static void press(struct hit h, const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    if (h.kind != HIT_PATHBAR && h.kind != HIT_CRUMB)
        focus_address(false);
    if (h.kind != HIT_SEARCH && h.kind != HIT_SEARCH_CLEAR)
        focus_search(false);
    switch (h.kind) {
    case HIT_PATHBAR:
        if (!ui.address_focused)
            focus_address(true);        /* beside the crumbs: type a path */
        else
            field_click(&ui.address, ui.address_scroll, gfx_rect_make(l.pathbar.x + 12, l.pathbar.y,
                                                   l.pathbar.w - 24, l.pathbar.h),
                        e->x, (e->modifiers & MOD_SHIFT) != 0);
        invalidate(DIRTY_NAV);
        break;
    case HIT_SEARCH:
        if (!ui.search_focused)
            focus_search(true);
        else
            field_click(&ui.search, ui.search_scroll, gfx_rect_make(l.search.x + 30, l.search.y,
                                                  l.search.w - 58, l.search.h),
                        e->x, (e->modifiers & MOD_SHIFT) != 0);
        invalidate(DIRTY_NAV);
        break;
    case HIT_ROW:
        click_row(h.index, e);
        break;
    case HIT_LIST_EMPTY:
        if (!(e->modifiers & (MOD_CTRL | MOD_SHIFT)))
            clear_selection();
        break;
    case HIT_CARD:
        if (ui.card_focus != h.index) {
            ui.card_focus = h.index;
            invalidate(DIRTY_LIST);
        }
        if (double_click(-2 - h.index, e))
            open_volume(h.index);
        break;
    case HIT_SCROLL_THUMB:
        ui.dragging_thumb = true;
        ui.drag_offset = e->y - scroll_thumb(&l).y;
        invalidate(DIRTY_LIST);
        break;
    case HIT_SCROLL_TRACK:
        list_scroll_to(ui.top + h.index * (visible_rows(&l) - 1));
        break;
    default:
        break;                          /* buttons act on release */
    }
}

/* The button went up over what it went down on: a click. */
static void release(struct hit h)
{
    switch (h.kind) {
    case HIT_BACK:    go_history(-1); break;
    case HIT_FORWARD: go_history(1); break;
    case HIT_UP:      go_up(); break;
    case HIT_CLOSE:   quit_requested = true; break;
    case HIT_CRUMB:
        if (h.index < crumb_count) {
            char target[FILE_PATH_MAX];
            strlcpy(target, crumbs[h.index].target, sizeof target);
            navigate(target, true);
        }
        break;
    case HIT_SEARCH_CLEAR:
        field_set(&ui.search, &ui.search_scroll, "");
        focus_search(false);
        search_changed();
        break;
    case HIT_VIEW_LIST:   set_view(false); break;
    case HIT_VIEW_ICONS:  set_view(true); break;
    case HIT_MENU_BUTTON: open_folder_menu(); break;
    case HIT_PLACE:
        if (h.index < ui.place_count && ui.places[h.index].kind == PLACE_DRIVE) {
            open_volume(ui.places[h.index].volume);     /* mounts one that isn't */
        } else if (h.index < ui.place_count) {
            char target[FILE_PATH_MAX];
            strlcpy(target, ui.places[h.index].path, sizeof target);
            navigate(target, true);
        }
        break;
    case HIT_EJECT:
        if (h.index < ui.place_count && ui.places[h.index].kind == PLACE_DRIVE) {
            char target[FILE_PATH_MAX];
            strlcpy(target, ui.places[h.index].path, sizeof target);
            eject_drive(target);
        }
        break;
    case HIT_HEADER: {
        static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE,
                                                       SORT_SIZE };
        sort_by(keys[h.index], true);
        break;
    }
    default:
        break;
    }
}

static void on_pointer(const struct input_event *e)
{
    ui.pointer_x = e->x;
    ui.pointer_y = e->y;
    if (dialog_open()) {
        dialog_pointer(e);
        return;
    }
    if (menu_is_open()) {
        menu_pointer(e);
        return;
    }
    struct hit h = hit_test(e->x, e->y);
    if (h.kind != ui.hover.kind || h.index != ui.hover.index) {
        invalidate_hit(ui.hover);
        invalidate_hit(h);
        ui.hover = h;
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (left_down) {
        ui.pressed = h;
        press_x = e->x;
        press_y = e->y;
        drag_tried = false;
        collapse_on_release = -1;
        invalidate_hit(h);
        press(h, e);
        if (ui.window == NULL)
            return;                     /* a program took the screen and we lost it */
    } else if (left_up) {
        struct hit was = ui.pressed;
        ui.pressed.kind = HIT_NONE;
        invalidate_hit(was);
        if (ui.dragging_thumb) {
            ui.dragging_thumb = false;
            invalidate(DIRTY_LIST);
        } else if (was.kind == h.kind && was.index == h.index) {
            release(h);
        }
        if (collapse_on_release >= 0 && collapse_on_release < (long)ui.list.count)
            select_only(collapse_on_release);   /* a click, not a drag */
        collapse_on_release = -1;
    } else if (e->buttons & BUTTON_LEFT) {
        struct gfx_surface *s = wm_window_surface(ui.window);
        struct layout l;
        layout_compute(&l, s->width, s->height);
        int32_t dx = e->x - press_x, dy = e->y - press_y;
        if (ui.dragging_thumb) {
            drag_thumb(e->y);
        } else if (ui.pressed.kind == HIT_ROW && !drag_tried &&
                   dx * dx + dy * dy >= DRAG_PIXELS * DRAG_PIXELS) {
            if (ui.pressed.index < (long)ui.list.count &&
                !ui.list.items[ui.pressed.index].selected)
                select_only(ui.pressed.index);
            start_drag();
        } else if (ui.pressed.kind == HIT_PATHBAR && ui.address_focused) {
            field_click(&ui.address, ui.address_scroll, gfx_rect_make(l.pathbar.x + 12, l.pathbar.y,
                                                   l.pathbar.w - 24, l.pathbar.h),
                        e->x, true);    /* drag-select */
            invalidate(DIRTY_NAV);
        } else if (ui.pressed.kind == HIT_SEARCH && ui.search_focused) {
            field_click(&ui.search, ui.search_scroll, gfx_rect_make(l.search.x + 30, l.search.y,
                                                  l.search.w - 58, l.search.h),
                        e->x, true);
            invalidate(DIRTY_NAV);
        }
    }
    /* Right button: down selects what is under it (a right-click on an
     * unselected item selects only that one), up opens the menu for it. */
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (right_down && !(e->buttons & BUTTON_LEFT)) {
        focus_address(false);
        focus_search(false);
        if (h.kind == HIT_ROW && !ui.list.items[h.index].selected)
            select_only(h.index);
        else if (h.kind == HIT_ROW)
            set_focus(h.index);
        else if (h.kind == HIT_LIST_EMPTY && !(e->modifiers & (MOD_CTRL | MOD_SHIFT)))
            clear_selection();
        else if (h.kind == HIT_CARD && ui.card_focus != h.index) {
            ui.card_focus = h.index;
            invalidate(DIRTY_LIST);
        }
    } else if (right_up && !(e->buttons & BUTTON_LEFT)) {
        if (h.kind == HIT_ROW || h.kind == HIT_LIST_EMPTY || h.kind == HIT_HEADER)
            open_context_menu(e->x, e->y);
        else if (h.kind == HIT_PLACE || h.kind == HIT_EJECT)
            open_place_menu(h.index, e->x, e->y);
        else if (h.kind == HIT_CARD)
            open_card_menu(h.index, e->x, e->y);
        return;
    }
    if (e->wheel != 0 && (h.kind == HIT_ROW || h.kind == HIT_LIST_EMPTY ||
                          h.kind == HIT_HEADER || h.kind == HIT_SCROLL_THUMB ||
                          h.kind == HIT_SCROLL_TRACK)) {
        struct gfx_surface *s = wm_window_surface(ui.window);
        struct layout l;
        layout_compute(&l, s->width, s->height);
        list_scroll_to(ui.top - (long)e->wheel * (l.columns > 1 ? 1 : 3));
    }
    if ((e->changed & BUTTON_BACK) && (e->buttons & BUTTON_BACK))
        go_history(-1);
    if ((e->changed & BUTTON_FORWARD) && (e->buttons & BUTTON_FORWARD))
        go_history(1);
}

/* ------------------------------------------------------------- scenes -- */

/* scene.c draws the window from a made-up home (its reference pictures):
 * these are its only ways into the state above, so a scene goes through
 * the same code as a real folder - install_listing, the context menu. */
void files_scene_install(struct listing *fresh)
{
    install_listing(fresh);
}

void files_scene_star(const char *path)
{
    if (starred_count < STARRED_MAX)
        strlcpy(starred[starred_count++], path, sizeof starred[0]);
}

void files_scene_menu(int32_t x, int32_t y)
{
    open_context_menu(x, y);
}

void files_scene_clear(void)
{
    menu_close();
    listing_free(&ui.list);             /* first: it borrows full's names */
    listing_free(&full);
    starred_count = 0;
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
    const char *name = settings_get_string(prefs, "view", "sort", "name");
    for (size_t i = 0; i < sizeof sort_names / sizeof sort_names[0]; i++)
        if (strcmp(name, sort_names[i]) == 0)
            return (enum sort_key)i;
    return SORT_NAME;
}

/* Where to start without a folder on the command line: the folder set,
 * else the last one, else your home. */
static void start_from_settings(char *out, size_t size)
{
    const char *folder = settings_get_string(prefs, "start", "folder", "");
    if (folder[0] == '\0')
        folder = settings_get_string(prefs, "start", "last", "");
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
    if (folder[0] != '/' || file_stat(folder, &info) < 0 || info.type != FILE_TYPE_DIR)
        folder = file_stat(home, &info) == 0 && info.type == FILE_TYPE_DIR ? home : "/";
    strlcpy(out, folder, size);
}

/* Remember what the user left: the folder, the view, the window's size.
 * Only what changed is written; a failure only loses the memory of it. */
static void remember_state(void)
{
    settings_refresh(prefs);
    if (ui.list.path[0] != '\0' &&
        strcmp(ui.list.path, settings_get_string(prefs, "start", "last", "")) != 0)
        settings_set_string(prefs, "start", "last", ui.list.path);
    if (ui.sort != sort_from_settings())
        settings_set_string(prefs, "view", "sort", sort_names[ui.sort]);
    if (ui.descending != settings_get_bool(prefs, "view", "descending", false))
        settings_set_bool(prefs, "view", "descending", ui.descending);
    if (ui.icons != settings_get_bool(prefs, "view", "icons", false))
        settings_set_bool(prefs, "view", "icons", ui.icons);
    const struct gfx_surface *surface = ui.window ? wm_window_surface(ui.window) : NULL;
    if (surface != NULL) {
        if (surface->width != settings_get_int(prefs, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(prefs, "window", "width", surface->width);
        if (surface->height != settings_get_int(prefs, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(prefs, "window", "height", surface->height);
    }
    if (settings_dirty(prefs))
        settings_save(prefs);
}

/* -------------------------------------------------------------- main -- */

static int run(const char *start, const char *crashed_in)
{
    ui_init();
    report_hook = log_failure;
    ui.sort = sort_from_settings();
    ui.descending = settings_get_bool(prefs, "view", "descending", false);
    ui.icons = settings_get_bool(prefs, "view", "icons", false);
    ui.focus = ui.anchor = -1;
    ui.volume = -1;
    ui.focused = true;
    load_starred();
    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 400, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  300, 4096);
    ui.window = wm_window_open("Files", width, height, WM_FLAG_RESIZABLE, "folder", &err);
    if (ui.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        ui.window = wm_window_open("Files", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                   WM_FLAG_RESIZABLE, "folder", &err);
    if (ui.window == NULL) {
        printf("files: can't open a window: %s\n", error_name(err));
        files_log("can't open a window: %s", error_name(err));
        return 1;
    }
    ui.visible = true;
    load_places();                      /* the home and the Trash, first */
    navigate(start, false);
    if (ui.list.path[0] == '\0') {
        /* The start folder couldn't be opened (the message is up): show
         * the root behind it. */
        struct listing fresh;
        if (listing_load(&fresh, "/") == 0)
            install_listing(&fresh);
        after_load();
    }
    if (crashed_in != NULL) {
        char text[sizeof ui.status];
        snprintf(text, sizeof text, "Files closed unexpectedly last time. What happened is "
                 "in %s.", files_log_where());
        set_status(text, true);
        ui.status_until = uptime_ms() + 3 * STATUS_SHOW_MS;
    }
    invalidate(DIRTY_ALL);
    view_flush();

    while (!quit_requested) {
        /* Wake up regularly while something time-based is pending:
         * children to collect, a status message to clear - and, while
         * the window is shown, now and then to look at the drives. */
        uint64_t timeout = ui.visible ? DRIVES_CHECK_MS : TIMEOUT_FOREVER;
        if (child_count > 0 || ui.status[0] != '\0')
            timeout = 500;
        if (job != NULL)
            timeout = JOB_SHOW_MS;      /* its progress, and its end */
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0) {
            screen_gone = true;
            break;
        }
        /* Handle everything that is queued before repainting once. */
        while (r == 1 && !quit_requested) {
            switch (e.type) {
            case WM_EVENT_KEY:
                on_key(&e.input);
                break;
            case WM_EVENT_POINTER:
                on_pointer(&e.input);
                break;
            case WM_EVENT_CLOSE:
                quit_requested = true;
                break;
            case WM_EVENT_TRAY:         /* no tray icons */
            case WM_EVENT_FRAME:        /* never asks for frames */
            case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
            case WM_EVENT_ATTENTION:     /* only for the secure screen */
            case WM_EVENT_TRAY_MENU:     /* no tray menus */
            case WM_EVENT_SUMMON:        /* only Search is summoned */
                break;
            case WM_EVENT_DRAG_ENTER:
            case WM_EVENT_DRAG_OVER:
                drag_over(&e.drag, e.type == WM_EVENT_DRAG_ENTER);
                break;
            case WM_EVENT_DRAG_LEAVE:
                drag_leave();
                break;
            case WM_EVENT_DROP:
                drop(&e.drag);
                break;
            case WM_EVENT_CHOSEN:        /* we ask for no files (wm_choose) */
            case WM_EVENT_SAVED:
            case WM_EVENT_SETTINGS:         /* not on kui yet (K483) */
                break;
            case WM_EVENT_DRAG_DONE:
                drag_done(&e.drag);
                break;
            case WM_EVENT_GONE:
                screen_gone = true;
                quit_requested = true;
                break;
            case WM_EVENT_RESIZE:
                menu_close();
                list_scroll_to(ui.top);     /* clamp to the new height */
                invalidate(DIRTY_ALL);
                break;
            case WM_EVENT_VISIBLE:
                ui.visible = e.on;
                if (e.on)
                    invalidate(DIRTY_ALL);
                break;
            case WM_EVENT_FOCUS:
                ui.focused = e.on;
                if (!e.on) {
                    menu_close();           /* clicked elsewhere */
                    if (ui.hover.kind != HIT_NONE) {
                        invalidate_hit(ui.hover);
                        ui.hover.kind = HIT_NONE;
                    }
                }
                /* Coming back to the window: things may have changed
                 * meanwhile (a program saved a file, a folder was
                 * deleted, another window starred something). Cheap to
                 * check, so check. */
                if (e.on && !dialog_open() && uptime_ms() - last_load > REFRESH_ON_FOCUS_MS) {
                    settings_refresh(prefs);
                    load_starred();
                    reload(NULL, 0);
                }
                invalidate(DIRTY_LIST);
                break;
            }
            run_pending();
            if (quit_requested || ui.window == NULL)
                break;
            r = wm_wait_event(&e, 0);
        }
        reap_children();
        watch_job();
        expire_status();
        watch_clipboard();
        if (ui.window != NULL)
            watch_drives(false);
        if (ui.window != NULL && ui.visible && uptime_ms() - last_load >= DRIVES_CHECK_MS)
            watch_folder();             /* one file_stat every 2 s at most */
        if (ui.window != NULL)
            view_flush();
    }

    job_quit();
    reap_children();
    if (!screen_gone)
        remember_state();
    if (ui.window != NULL)
        wm_window_close(ui.window);
    listing_free(&ui.list);             /* first: it borrows full's names */
    listing_free(&full);
    free(clip_paths);
    forget_delete();
    if (screen_gone && files_standalone())
        printf("files: the screen was taken back (Ctrl+Alt+Backspace)\n");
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
    if (argc == 3 && strcmp(argv[1], "--selftest-crash") == 0)
        return files_selftest_crash(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--selftest-links") == 0)
        return files_selftest_links(argv[2]);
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
               "       files --selftest [--golden-out DIR]\n"
               "                             check the copy/move/delete/Trash code in /tmp\n"
               "                             and the window's pictures\n");
        return 2;
    }
    prefs = settings_open("files");     /* NULL: the built-in defaults */
    char start[FILE_PATH_MAX];
    if (argc == 2) {
        /* Relative to the folder we were started in. */
        char cwd[FILE_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) < 0)
            strlcpy(cwd, "/", sizeof cwd);
        if (path_resolve(cwd, argv[1], start) < 0) {
            printf("files: %s: not a valid path\n", argv[1]);
            return 2;
        }
    } else {
        start_from_settings(start, sizeof start);
    }
    /* The last Files crashed (log.c left a note): say so, and - unless a
     * folder was asked for - open the folder it showed. */
    char crashed[FILE_PATH_MAX];
    bool crashed_before = files_crash_note(crashed, sizeof crashed);
    if (crashed_before) {
        files_log("starting again after a crash (it showed %s)",
                  crashed[0] != '\0' ? crashed : "nothing yet");
        struct file_info info;
        if (argc == 1 && crashed[0] == '/' && file_stat(crashed, &info) == 0 &&
            info.type == FILE_TYPE_DIR)
            strlcpy(start, crashed, sizeof start);
    }
    int code = run(start, crashed_before ? crashed : NULL);
    settings_close(prefs);
    return code;
}
