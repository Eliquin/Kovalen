/*
 * main.c - the explorer itself: start-up, the event loop, the keyboard
 * and the mouse, and the commands (open, new folder, rename, delete,
 * cut / copy / paste, back / forward / up).
 *
 * See files.h for the big picture. In short: `ui` (struct explorer) is
 * everything on screen; every change to it also marks what must be
 * repainted (invalidate*), and once per batch of events view_flush()
 * repaints exactly that.
 *
 * PROGRAMS WE START
 * Opening a picture starts the Image Viewer, a text file Notepad, a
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

struct explorer ui;

#define HISTORY_MAX     32
#define MAX_CHILDREN    16
#define DOUBLE_CLICK_MS 500
#define FIND_RESET_MS   1000
#define STATUS_SHOW_MS  6000
#define REFRESH_ON_FOCUS_MS 1000

static bool quit_requested;             /* close / Ctrl+W / Alt+F4       */
static bool screen_gone;                /* WM_EVENT_GONE                 */
static uint64_t last_load;              /* when the listing was read     */

/* ----------------------------------------------------------- history -- */

/* Two stacks of folders: where Back and Forward lead. When full, the
 * oldest entry is forgotten. */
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

/* The Paste button follows the clipboard: lit when it holds files - also
 * files copied in another Files window. Checked after every batch of
 * events (one cheap system call); switching to this window is an event,
 * so the button is right by the time you can click it. */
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
    invalidate(DIRTY_STATUS | DIRTY_NAV);       /* counts, command buttons */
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
    for (size_t i = 0; i < ui.list.count && *count < ui.selected; i++)
        if (ui.list.items[i].selected &&
            path_join(ui.list.path, item_name(&ui.list, &ui.list.items[i]),
                      paths[*count]) == 0)
            (*count)++;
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

/* ------------------------------------------------------------ places -- */

/* A friendly name for the usual top-level places. */
static const char *place_label(const char *name)
{
    static const struct { const char *name, *label; } known[] = {
        { "bin", "Programs" }, { "res", "Resources" }, { "tmp", "Temporary files" },
        { "disk", "Disk" }, { "home", "Homes" }, { "config", "Settings" },
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (strcmp(name, known[i].name) == 0)
            return known[i].label;
    return NULL;
}

static void describe_volume(const char *path, char *out, size_t size, bool with_type)
{
    struct fs_info fs;
    if (fs_info(path, &fs) < 0) {
        strlcpy(out, "not available", size);
        return;
    }
    fs.type[sizeof fs.type - 1] = '\0';
    if (fs.read_only) {
        snprintf(out, size, "%s%sread-only", with_type ? fs.type : "", with_type ? ", " : "");
        return;
    }
    char free_text[32];
    format_bytes_short(fs.free_bytes, free_text, sizeof free_text);
    snprintf(out, size, "%s%s%s free", with_type ? fs.type : "", with_type ? ", " : "",
             free_text);
}

/* The places pane: the root, then every folder right under it - the
 * volumes mounted there (the kernel has no "list the mounts" call, but
 * every mount point is a folder of /, and fs_info describes each). */
static void load_places(void)
{
    ui.place_count = 0;
    struct place *p = &ui.places[ui.place_count++];
    strlcpy(p->path, "/", sizeof p->path);
    strlcpy(p->label, "Computer", sizeof p->label);
    strlcpy(p->detail, "/  (all volumes)", sizeof p->detail);

    /* Your home: /home/NAME, which only you (and root) can see. */
    struct account_entry me;
    struct file_info home_info;
    char home[FILE_PATH_MAX];
    if (identity(&me) == 0 &&
        snprintf(home, sizeof home, "/home/%s", me.name) < (int)sizeof home &&
        file_stat(home, &home_info) == 0 && home_info.type == FILE_TYPE_DIR) {
        p = &ui.places[ui.place_count++];
        strlcpy(p->path, home, sizeof p->path);
        snprintf(p->label, sizeof p->label, "Home (%s)", me.name);
        snprintf(p->detail, sizeof p->detail, "%s  (yours alone)", home);
    }

    struct listing root;
    if (listing_load(&root, "/") == 0) {
        listing_sort(&root, SORT_NAME, false);
        for (size_t i = 0; i < root.count && ui.place_count < MAX_PLACES; i++) {
            if (root.items[i].kind != KIND_FOLDER)
                continue;
            const char *name = item_name(&root, &root.items[i]);
            p = &ui.places[ui.place_count++];
            if (path_join("/", name, p->path) < 0) {
                ui.place_count--;
                continue;
            }
            const char *label = place_label(name);
            if (label != NULL)
                snprintf(p->label, sizeof p->label, "%s (%s)", label, p->path);
            else
                strlcpy(p->label, p->path, sizeof p->label);
            describe_volume(p->path, p->detail, sizeof p->detail, true);
        }
        listing_free(&root);
    }
    invalidate(DIRTY_PLACES);
}

/* ----------------------------------------------------------- loading -- */

static void update_title(void)
{
    char title[WM_TITLE_MAX];
    const char *name = path_is_root(ui.list.path) ? "Computer" : path_name(ui.list.path);
    snprintf(title, sizeof title, "%s - Files", name);
    if (ui.window != NULL)
        wm_window_set_title(ui.window, title);
}

/* Replace the shown listing with `fresh` (taking it over): reset the
 * view state, sort, update everything that depends on the folder. */
static void install_listing(struct listing *fresh)
{
    listing_free(&ui.list);
    ui.list = *fresh;
    memset(fresh, 0, sizeof *fresh);
    listing_sort(&ui.list, ui.sort, ui.descending);
    for (size_t i = 0; i < ui.list.count; i++)
        ui.list.items[i].selected = false;
    ui.selected = 0;
    ui.selected_bytes = 0;
    ui.focus = ui.anchor = -1;
    ui.top = 0;
    ui.hover.kind = HIT_NONE;
    ui.read_only = folder_write_problem(ui.list.path) != NULL;
    describe_volume(ui.list.path, ui.free_text, sizeof ui.free_text, false);
    if (!ui.address_focused)
        field_set(&ui.address, ui.list.path);
    last_load = uptime_ms();
    update_title();
    invalidate(DIRTY_ALL);
}

/* A sentence for a folder that can't be listed. */
static void explain_load_error(const char *path, int err, char *out, size_t size)
{
    if (err == -ENOMEM)
        snprintf(out, size, "There isn't enough memory to list %s. Close other programs "
                 "and try again.", path);
    else if (err == -ENOENT)
        snprintf(out, size, "%s doesn't exist.", path);
    else if (err == -ENOTDIR)
        snprintf(out, size, "%s isn't a folder.", path);
    else
        snprintf(out, size, "%s can't be opened: %s.", path, error_name(err));
}

void navigate(const char *input, bool remember)
{
    char path[FILE_PATH_MAX];
    char message[DIALOG_TEXT_MAX];
    int err = path_resolve(ui.list.path[0] != '\0' ? ui.list.path : "/", input, path);
    if (err < 0) {
        snprintf(message, sizeof message, "\"%s\" isn't a valid path: %s.", input,
                 error_name(err));
        dialog_message("Files", message);
        return;
    }
    /* A file: show its folder, with the file selected. */
    char select[FILE_NAME_MAX] = "";
    struct file_info info;
    if (file_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR) {
        strlcpy(select, path_name(path), sizeof select);
        path_parent(path, path);
    }
    struct listing fresh;
    err = listing_load(&fresh, path);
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
    load_places();
    if (select[0] != '\0') {
        const char *names[1] = { select };
        select_names(names, 1, select);
    }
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
    int err = listing_load(&fresh, ui.list.path);
    if (err == -ENOMEM) {
        char message[DIALOG_TEXT_MAX];
        explain_load_error(ui.list.path, err, message, sizeof message);
        dialog_message("Files", message);
        return;
    }
    if (err < 0) {
        /* Gone (deleted, or its disk removed): climb until a folder can
         * be listed. The root always can. */
        char missing[FILE_PATH_MAX], path[FILE_PATH_MAX];
        strlcpy(missing, ui.list.path, sizeof missing);
        strlcpy(path, ui.list.path, sizeof path);
        do {
            path_parent(path, path);
            err = listing_load(&fresh, path);
        } while (err < 0 && !path_is_root(path));
        if (err < 0) {
            char message[DIALOG_TEXT_MAX];
            explain_load_error(path, err, message, sizeof message);
            dialog_message("Files", message);
            return;
        }
        install_listing(&fresh);
        load_places();
        char message[DIALOG_TEXT_MAX];
        snprintf(message, sizeof message, "%s can't be opened any more (it was deleted or "
                 "its volume was removed). Showing %s instead.", missing, path);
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
    ui.top = old_top;
    list_scroll_to(old_top);            /* clamps if the list got shorter */
    select_names(names, keep_count, focus_name[0] != '\0' ? focus_name : NULL);
    free(kept);
    free(names);
    load_places();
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
        if (listing_load(&fresh, target) < 0)
            continue;
        stack_push(to, to_count, ui.list.path);
        char previous[FILE_NAME_MAX];
        strlcpy(previous, path_name(ui.list.path), sizeof previous);
        bool was_child = path_is_within(ui.list.path, target);
        install_listing(&fresh);
        load_places();
        /* Going back up to a parent: select the folder we came from. */
        if (was_child) {
            const char *names[1] = { previous };
            select_names(names, 1, previous);
        }
        return;
    }
    set_status("There's nowhere to go back to.", false);
}

static void go_up(void)
{
    if (path_is_root(ui.list.path))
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
    if (err == -ENOENT && strchr(program, '/') == NULL)
        snprintf(out, size, "There's no program to open \"%s\" with: /bin/%s isn't "
                 "installed.", target, program);
    else if (err == -ENOEXEC)
        snprintf(out, size, "\"%s\" isn't a program LearnOS can run.", target);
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
    ui.window = wm_window_open("Files", 860, 560, WM_FLAG_RESIZABLE, "folder", &err);
    if (ui.window == NULL) {
        printf("files: can't open the window again: %s\n", error_name(err));
        return false;
    }
    ui.visible = true;
    update_title();
    invalidate(DIRTY_ALL);
    return true;
}

/*
 * Start `program` ("imgview", or a full path) with `argument` (or none).
 * `target` names what is opened, for messages.
 */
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
    char message[DIALOG_TEXT_MAX];

    if (wm_standalone()) {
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

static void launch(const char *program, const char *argument, const char *target)
{
    launch_with(program, NULL, argument, target);
}

/* The Properties window of `path` (a process of its own: Files keeps
 * working meanwhile, and several can be open). */
static void show_properties(const char *path)
{
    const char *name = path_is_root(path) ? "Computer" : path_name(path);
    if (launch_with("files", "--properties", path, name) && !wm_standalone()) {
        char message[FILE_NAME_MAX + 48];
        snprintf(message, sizeof message, "Showing the properties of %s.", name);
        set_status(message, false);
    }
}



/* Does the file start like an ELF program? */
static bool is_program_file(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    char magic[4];
    long n = file_read(h, magic, sizeof magic);
    handle_close(h);
    return n == 4 && memcmp(magic, "\x7f" "ELF", 4) == 0;
}

static void open_item(long index)
{
    if (index < 0 || index >= (long)ui.list.count)
        return;
    const struct item *it = &ui.list.items[index];
    char path[FILE_PATH_MAX];
    const char *name = item_name(&ui.list, it);
    if (path_join(ui.list.path, name, path) < 0) {
        dialog_message("Can't open", "The path of that item is too long.");
        return;
    }
    switch ((enum item_kind)it->kind) {
    case KIND_FOLDER:
        navigate(path, true);
        return;
    case KIND_IMAGE:
        launch("imgview", path, name);
        return;
    case KIND_PROGRAM:
        launch(path, NULL, name);
        return;
    case KIND_TEXT:
    case KIND_FILE:
    case KIND_COUNT:
        break;
    }
    if (is_program_file(path))
        launch(path, NULL, name);
    else
        launch("notepad", path, name);
}

/* ---------------------------------------------------------- progress -- */

/*
 * Called during long operations (fileops.c). Shows how far it got in
 * the status bar, and looks at the input without blocking: Esc cancels,
 * closing the window cancels and then quits. Other input is dropped -
 * the user is waiting for the operation - except what keeps the window
 * correct (resize, minimize).
 */
static bool on_progress(void *context, const struct op_report *r, const char *verb,
                        const char *current)
{
    (void)context;
    char size[32], text[200];
    format_bytes_short(r->bytes, size, sizeof size);
    snprintf(text, sizeof text, "%s %s ...   %u files, %s done.   Esc to cancel", verb,
             path_name(current), r->files, size);
    strlcpy(ui.status, text, sizeof ui.status);
    ui.status_is_error = false;
    ui.status_until = uptime_ms() + STATUS_SHOW_MS;
    invalidate(DIRTY_STATUS);
    view_flush();

    bool keep_going = true;
    struct wm_event e;
    while (wm_wait_event(&e, 0) == 1) {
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

static bool can_change_here(void)
{
    const char *problem = folder_write_problem(ui.list.path);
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

static bool new_folder_done(int button, const char *typed)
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
    int err = dir_create(path);
    if (err == -EEXIST) {
        dialog_set_error("There is already a file or folder with that name.");
        return false;
    }
    if (err < 0) {
        char message[200];
        snprintf(message, sizeof message, "The folder couldn't be created: %s.",
                 error_name(err));
        dialog_set_error(message);
        return false;
    }
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void new_folder(void)
{
    if (!can_change_here())
        return;
    char path[FILE_PATH_MAX];
    const char *initial = "New folder";
    if (free_destination(ui.list.path, "New folder", true, false, path) == 0)
        initial = path_name(path);
    dialog_input("New folder", "Name of the new folder:", initial, strlen(initial),
                 new_folder_done);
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
    if (!case_only && file_stat(target, &info) == 0) {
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
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void rename_item(void)
{
    long i = primary_item();
    if (i < 0 || !can_change_here())
        return;
    const struct item *it = &ui.list.items[i];
    const char *name = item_name(&ui.list, it);
    if (path_join(ui.list.path, name, pending_path) < 0)
        return;
    if (path_is_top_level(pending_path)) {
        dialog_message("Rename", "The folders right under / are volumes: they can't be "
                       "renamed.");
        return;
    }
    /* Select the name without its extension, like Explorer, so typing
     * replaces just the name. */
    size_t select_to = strlen(name);
    const char *ext = name_extension(name);
    if (it->kind != KIND_FOLDER && ext[0] != '\0')
        select_to = (size_t)(ext - name) - 1;
    dialog_input("Rename", "New name:", name, select_to, rename_done);
}

/* Delete: the paths are kept here between the question and the answer;
 * the work itself runs after the box has closed (run_pending). */
static char (*delete_paths)[FILE_PATH_MAX];
static size_t delete_count;
static bool delete_confirmed;

static void forget_delete(void)
{
    free(delete_paths);
    delete_paths = NULL;
    delete_count = 0;
    delete_confirmed = false;
}

static bool delete_answer(int button, const char *text)
{
    (void)text;
    if (button == 0)
        delete_confirmed = true;        /* done in run_pending, box closed */
    else
        forget_delete();
    return true;
}

static void delete_selected(void)
{
    if (ui.selected == 0 || !can_change_here())
        return;
    forget_delete();
    delete_paths = selected_paths(&delete_count);
    if (delete_paths == NULL)
        return;
    for (size_t i = 0; i < delete_count; i++)
        if (path_is_top_level(delete_paths[i])) {
            dialog_message("Delete", "The folders right under / are volumes: they can't be "
                           "deleted.");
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
        n = (size_t)snprintf(message, sizeof message, "Delete the file \"%s\" (%s)?", name, size);
    else if (delete_count == 1)
        n = (size_t)snprintf(message, sizeof message, "Delete the folder \"%s\" and everything "
                             "in it?\n\nIn all: %s.", name, what);
    else
        n = (size_t)snprintf(message, sizeof message, "Delete these %lu items?\n\nIn all: %s.",
                             (unsigned long)delete_count, what);
    if (count_error < 0 && n < sizeof message)
        n += (size_t)snprintf(message + n, sizeof message - n, "\n\n(Not everything could be "
                              "counted: %s.)", error_name(count_error));
    if (n < sizeof message)
        snprintf(message + n, sizeof message - n, "\n\n%s removed for good: LearnOS has "
                 "no Recycle Bin.", delete_count == 1 ? "It is" : "They are");
    dialog_ask("Delete", message, "Yes", "No", delete_answer);
}

static void run_delete(void)
{
    struct op_report r;
    report_init(&r);
    struct op_context ctx = { on_progress, NULL, 0 };
    for (size_t i = 0; i < delete_count && !r.cancelled; i++)
        delete_tree(delete_paths[i], &r, &ctx);
    size_t asked = delete_count;
    forget_delete();
    ui.status[0] = '\0';
    long focus = ui.focus;
    reload(NULL, 0);
    /* What couldn't be deleted stays selected. Otherwise keep the focus
     * about where it was: on the item that moved up into its place. */
    if (ui.selected == 0 && ui.list.count > 0) {
        if (focus >= (long)ui.list.count)
            focus = (long)ui.list.count - 1;
        set_focus(focus < 0 ? 0 : focus);
        ui.anchor = ui.focus;
    }
    char text[DIALOG_TEXT_MAX], headline[300], counts[96];
    count_text(r.folders, r.files, counts, sizeof counts);
    if (r.failures == 0 && !r.cancelled) {
        snprintf(headline, sizeof headline, "Deleted %s.", counts);
        set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were deleted completely (%s "
             "deleted in all).",
             r.cancelled ? "Cancelled." : "Not everything could be deleted.", r.items,
             (unsigned long)asked, counts);
    report_text(&r, headline, text, sizeof text);
    dialog_message(r.cancelled ? "Delete cancelled" : "Delete", text);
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
    if (err < 0)
        snprintf(text, sizeof text, "Could not put the selection on the clipboard (%s).",
                 err == -EFBIG ? "too many items" : error_name(err));
    else
        snprintf(text, sizeof text, "%lu item%s %s. Open the destination folder and press "
                 "Ctrl+V (Paste).", (unsigned long)count, count == 1 ? "" : "s",
                 cut ? "to move" : "copied");
    set_status(text, err < 0);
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

static void run_paste(void)
{
    if (!can_change_here() || !clipboard_load())
        return;
    struct op_report r;
    report_init(&r);
    struct op_context ctx = { on_progress, NULL, 0 };
    /* Names of what was pasted, to select them afterwards. */
    char (*pasted)[FILE_NAME_MAX] = malloc(clip_count * FILE_NAME_MAX);
    const char **names = malloc(clip_count * sizeof *names);
    size_t pasted_count = 0, refused = 0;
    char refusals[3][REPORT_LINE_MAX];
    bool *done = calloc(clip_count, sizeof *done);
    for (size_t i = 0; i < clip_count && !r.cancelled; i++) {
        char why[REPORT_LINE_MAX];
        const char *problem = paste_problem(clip_paths[i], ui.list.path, clip_cut, why,
                                            sizeof why);
        if (problem != NULL) {
            if (refused < 3)
                strlcpy(refusals[refused], problem, REPORT_LINE_MAX);
            refused++;
            continue;
        }
        char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
        path_parent(clip_paths[i], parent);
        struct file_info info;
        bool is_folder = file_stat(clip_paths[i], &info) == 0 && info.type == FILE_TYPE_DIR;
        int err = free_destination(ui.list.path, path_name(clip_paths[i]), is_folder,
                                   strcmp(parent, ui.list.path) == 0, target);
        if (err < 0) {
            report_failure(&r, "find a free name for", clip_paths[i], err);
            continue;
        }
        if (strcmp(path_name(target), path_name(clip_paths[i])) != 0)
            r.renamed++;
        err = clip_cut ? move_tree(clip_paths[i], target, &r, &ctx)
                       : copy_tree(clip_paths[i], target, &r, &ctx);
        if (err == 0 && done != NULL)
            done[i] = true;
        /* Even a partly copied folder exists now: select it too. */
        if (pasted != NULL && names != NULL && file_stat(target, &info) == 0) {
            strlcpy(pasted[pasted_count], path_name(target), FILE_NAME_MAX);
            names[pasted_count] = pasted[pasted_count];
            pasted_count++;
        }
    }
    size_t asked = clip_count;
    /* What was moved is gone from where it was: drop it from the
     * clipboard (what failed stays, to try again). */
    if (clip_cut && done != NULL) {
        size_t kept = 0;
        for (size_t i = 0; i < clip_count; i++)
            if (!done[i])
                memmove(clip_paths[kept++], clip_paths[i], FILE_PATH_MAX);
        clip_count = kept;
        clipboard_after_move();
    }
    free(done);
    ui.status[0] = '\0';
    reload(names, pasted_count);
    free(pasted);
    free(names);

    char headline[300], text[DIALOG_TEXT_MAX];
    const char *verb = clip_cut ? "Moved" : "Copied";
    char size[32], counts[96];
    format_size(r.bytes, size, sizeof size);
    count_text(r.folders, r.files, counts, sizeof counts);
    if (r.failures == 0 && refused == 0 && !r.cancelled) {
        snprintf(headline, sizeof headline, "%s %s, %s%s.", verb, counts, size,
                 r.renamed > 0 ? "; some got a new name, as the old one was taken" : "");
        set_status(headline, false);
        return;
    }
    size_t n;
    if (refused == asked)
        n = (size_t)snprintf(headline, sizeof headline, "Nothing was pasted.");
    else
        n = (size_t)snprintf(headline, sizeof headline, "%s%s %u of %lu items completely "
                             "(%s, %s in all).",
                             r.cancelled ? "Cancelled. " : "", verb, r.items,
                             (unsigned long)asked, counts, size);
    for (size_t i = 0; i < refused && i < 3 && n < sizeof headline; i++)
        n += (size_t)snprintf(headline + n, sizeof headline - n, "\n\n%s", refusals[i]);
    if (refused > 3 && n < sizeof headline)
        snprintf(headline + n, sizeof headline - n, "\n\n(%lu items were refused in all.)",
                 (unsigned long)refused);
    report_text(&r, headline, text, sizeof text);
    dialog_message(r.cancelled ? "Paste cancelled" : "Paste", text);
}

/* Work that must happen after a dialog has closed (so the box isn't
 * left on screen during a long operation). */
static void run_pending(void)
{
    if (delete_confirmed && !dialog_open()) {
        delete_confirmed = false;
        run_delete();
    }
    if (pending_paste && !dialog_open()) {
        pending_paste = false;
        run_paste();
    }
}

bool command_enabled(enum command c)
{
    switch (c) {
    case CMD_OPEN:       return ui.selected > 0;
    case CMD_NEW_FOLDER: return !ui.read_only;
    case CMD_CUT:        return ui.selected > 0 && !ui.read_only;
    case CMD_COPY:       return ui.selected > 0;
    case CMD_PASTE:      return clipboard_has(CLIPBOARD_FILES) && !ui.read_only;
    case CMD_RENAME:     return ui.selected == 1 && !ui.read_only;
    case CMD_DELETE:     return ui.selected > 0 && !ui.read_only;
    case CMD_REFRESH:    return true;
    case CMD_PROPERTIES: return ui.list.path[0] != '\0';
    case CMD_COUNT:      break;
    }
    return false;
}

bool command_run(enum command c)
{
    switch (c) {
    case CMD_OPEN:       open_item(primary_item()); break;
    case CMD_NEW_FOLDER: new_folder(); break;
    case CMD_CUT:        if (ui.selected > 0 && can_change_here()) clipboard_set(true); break;
    case CMD_COPY:       if (ui.selected > 0) clipboard_set(false); break;
    case CMD_PASTE:
        if (!clipboard_has(CLIPBOARD_FILES))
            set_status("The clipboard holds no files: select some and press Ctrl+C first.",
                       false);
        else
            pending_paste = true;
        break;
    case CMD_RENAME:     rename_item(); break;
    case CMD_DELETE:     delete_selected(); break;
    case CMD_REFRESH:    reload(NULL, 0); set_status("Refreshed.", false); break;
    case CMD_PROPERTIES: {
        /* The selected item's (the focused one of several), else the
         * folder's own. */
        long i = primary_item();
        char path[FILE_PATH_MAX];
        if (i < 0)
            strlcpy(path, ui.list.path, sizeof path);
        else if (path_join(ui.list.path, item_name(&ui.list, &ui.list.items[i]), path) < 0)
            break;
        show_properties(path);
        break;
    }
    case CMD_COUNT:      return false;
    }
    return true;
}

/* ------------------------------------------------------ context menus -- */

/* Menu actions: the commands, a few for the places pane, and the
 * terminal. */
enum { ACTION_PLACE_OPEN = CMD_COUNT, ACTION_PLACE_PROPERTIES, ACTION_PLACE_TERMINAL,
       ACTION_TERMINAL };
static char menu_place[FILE_PATH_MAX];     /* the place right-clicked */

/* A Terminal window whose shell starts in `folder`. It needs the
 * desktop (standalone, the console is the terminal). */
static bool terminal_possible(const char *folder)
{
    return folder[0] != '\0' && !wm_standalone();
}

static void open_terminal(const char *folder)
{
    if (terminal_possible(folder))
        launch_with("terminal", NULL, folder, path_is_root(folder) ? "/" : path_name(folder));
}

static void menu_action(int action)
{
    if (action == ACTION_PLACE_OPEN)
        navigate(menu_place, true);
    else if (action == ACTION_PLACE_PROPERTIES)
        show_properties(menu_place);
    else if (action == ACTION_PLACE_TERMINAL)
        open_terminal(menu_place);
    else if (action == ACTION_TERMINAL)
        open_terminal(ui.list.path);
    else if (action >= 0 && action < CMD_COUNT && command_enabled((enum command)action))
        command_run((enum command)action);
}

static struct menu_item command_item(enum command c, const char *shortcut, bool bold)
{
    struct menu_item it = { command_label(c), shortcut, (int)c, command_enabled(c), bold };
    return it;
}

static const struct menu_item separator = { NULL, NULL, -1, false, false };

/* The menu for the selected item(s), or - nothing selected - for the
 * folder shown, at (x, y). */
static void open_context_menu(int32_t x, int32_t y)
{
    struct menu_item items[12];
    int n = 0;
    if (ui.selected > 0) {
        items[n++] = command_item(CMD_OPEN, "Enter", true);
        items[n++] = separator;
        items[n++] = command_item(CMD_CUT, "Ctrl+X", false);
        items[n++] = command_item(CMD_COPY, "Ctrl+C", false);
        items[n++] = separator;
        items[n++] = command_item(CMD_DELETE, "Delete", false);
        items[n++] = command_item(CMD_RENAME, "F2", false);
    } else {
        items[n++] = command_item(CMD_REFRESH, "F5", false);
        items[n++] = separator;
        items[n++] = command_item(CMD_PASTE, "Ctrl+V", false);
        items[n++] = command_item(CMD_NEW_FOLDER, "Ctrl+Shift+N", false);
        items[n++] = separator;
        items[n++] = (struct menu_item){ "Open terminal here", NULL, ACTION_TERMINAL,
                                         terminal_possible(ui.list.path), false };
    }
    items[n++] = separator;
    items[n++] = command_item(CMD_PROPERTIES, "Alt+Enter", false);
    menu_show(x, y, items, n, menu_action);
}

static void open_place_menu(int place, int32_t x, int32_t y)
{
    if (place < 0 || place >= ui.place_count)
        return;
    strlcpy(menu_place, ui.places[place].path, sizeof menu_place);
    const struct menu_item items[] = {
        { "Open", NULL, ACTION_PLACE_OPEN, true, true },
        { "Open terminal here", NULL, ACTION_PLACE_TERMINAL, terminal_possible(menu_place),
          false },
        separator,
        { "Properties", NULL, ACTION_PLACE_PROPERTIES, true, false },
    };
    menu_show(x, y, items, 4, menu_action);
}

/* The Menu key / Shift+F10: the menu at the focused row (or the top of
 * the list), as if it had been right-clicked there. */
static void open_context_menu_at_focus(void)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    int32_t x = l.rows.x + 40, y = l.rows.y + 4;
    if (ui.selected > 0 && ui.focus >= 0) {
        list_ensure_visible(ui.focus);
        y = l.rows.y + (int32_t)(ui.focus - ui.top) * ROW_H + ROW_H;
    }
    open_context_menu(x, y);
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
    if (on)
        field_select(&ui.address, 0, ui.address.length);
    else
        field_set(&ui.address, ui.list.path);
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
        if (field_key(&ui.address, e))
            invalidate(DIRTY_NAV);
    }
}

static void list_key(const struct input_event *e)
{
    uint16_t mods = e->modifiers;
    bool ctrl = (mods & MOD_CTRL) != 0, alt = (mods & MOD_LEFT_ALT) != 0;
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    long page = visible_rows(&l) - 1 > 0 ? visible_rows(&l) - 1 : 1;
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
        else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
            command_run(CMD_PROPERTIES);
        else if (e->key == KEY_F4)
            quit_requested = true;
        return;
    }
    switch (e->key) {
    case KEY_UP:        move_focus(focus < 0 ? 0 : focus - 1, mods); return;
    case KEY_DOWN:      move_focus(focus < 0 ? 0 : focus + 1, mods); return;
    case KEY_HOME:      move_focus(0, mods); return;
    case KEY_END:       move_focus((long)ui.list.count - 1, mods); return;
    case KEY_PAGE_UP:   move_focus(focus < 0 ? 0 : focus - page, mods); return;
    case KEY_PAGE_DOWN: move_focus(focus < 0 ? 0 : focus + page, mods); return;
    case KEY_ENTER:
    case KEY_KP_ENTER:  command_run(CMD_OPEN); return;
    case KEY_BACKSPACE: go_up(); return;
    case KEY_F5:        command_run(CMD_REFRESH); return;
    case KEY_F2:        command_run(CMD_RENAME); return;
    case KEY_MENU:      open_context_menu_at_focus(); return;
    case KEY_F10:
        if (mods & MOD_SHIFT) {
            open_context_menu_at_focus();
            return;
        }
        break;
    case KEY_DELETE:    command_run(CMD_DELETE); return;
    case KEY_F4:        focus_address(true); return;
    case KEY_TAB:       focus_address(true); return;
    case KEY_ESCAPE:
        find_length = 0;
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
        case KEY_A:
            for (size_t i = 0; i < ui.list.count; i++)
                set_selected((long)i, true);
            return;
        case KEY_C: command_run(CMD_COPY); return;
        case KEY_X: command_run(CMD_CUT); return;
        case KEY_V: command_run(CMD_PASTE); return;
        case KEY_R: command_run(CMD_REFRESH); return;
        case KEY_L: focus_address(true); return;
        case KEY_W: quit_requested = true; return;
        case KEY_N:
            if (mods & MOD_SHIFT)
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
    case HIT_BACK: case HIT_FORWARD: case HIT_UP: case HIT_ADDRESS: case HIT_CLOSE:
    case HIT_COMMAND:
        invalidate(DIRTY_NAV);
        break;
    case HIT_PLACE:
        invalidate(DIRTY_PLACES);
        break;
    case HIT_HEADER: case HIT_SCROLL_THUMB:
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
    long max_top = (long)ui.list.count - visible_rows(&l);
    if (range <= 0 || max_top <= 0)
        return;
    int64_t offset = (int64_t)y - ui.drag_offset - l.scrollbar.y;
    if (offset < 0)
        offset = 0;
    if (offset > range)
        offset = range;
    list_scroll_to((long)((offset * max_top + range / 2) / range));
}

static void click_row(long row, const struct input_event *e)
{
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    uint64_t now = uptime_ms();
    bool double_click = row == last_click_row && now - last_click_time < DOUBLE_CLICK_MS &&
                        e->x - last_click_x < 5 && last_click_x - e->x < 5 &&
                        e->y - last_click_y < 5 && last_click_y - e->y < 5;
    last_click_row = row;
    last_click_time = now;
    last_click_x = e->x;
    last_click_y = e->y;
    if (double_click && !ctrl && !shift) {
        last_click_row = -1;            /* a third click starts afresh */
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
    } else {
        select_only(row);
    }
}

static void press(struct hit h, const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    if (h.kind != HIT_ADDRESS)
        focus_address(false);
    switch (h.kind) {
    case HIT_ADDRESS:
        if (!ui.address_focused)
            focus_address(true);        /* first click selects it all */
        else
            field_click(&ui.address, l.address, e->x, (e->modifiers & MOD_SHIFT) != 0);
        invalidate(DIRTY_NAV);
        break;
    case HIT_ROW:
        click_row(h.index, e);
        break;
    case HIT_LIST_EMPTY:
        if (!(e->modifiers & (MOD_CTRL | MOD_SHIFT)))
            clear_selection();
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
    case HIT_COMMAND:
        if (command_enabled((enum command)h.index))
            command_run((enum command)h.index);
        break;
    case HIT_PLACE:
        if (h.index < ui.place_count)
            navigate(ui.places[h.index].path, true);
        break;
    case HIT_HEADER: {
        static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE,
                                                       SORT_SIZE };
        enum sort_key key = keys[h.index];
        ui.descending = ui.sort == key ? !ui.descending : false;
        ui.sort = key;
        /* Re-sorting moves items: keep the focused one in view, by name. */
        reload(NULL, 0);
        break;
    }
    default:
        break;
    }
}

static void on_pointer(const struct input_event *e)
{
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
    } else if (e->buttons & BUTTON_LEFT) {
        if (ui.dragging_thumb)
            drag_thumb(e->y);
        else if (ui.pressed.kind == HIT_ADDRESS && ui.address_focused) {
            struct gfx_surface *s = wm_window_surface(ui.window);
            struct layout l;
            layout_compute(&l, s->width, s->height);
            field_click(&ui.address, l.address, e->x, true);    /* drag-select */
            invalidate(DIRTY_NAV);
        }
    }
    /* Right button: down selects what is under it (like Windows: a
     * right-click on an unselected item selects only that one), up
     * opens the menu for it. */
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (right_down && !(e->buttons & BUTTON_LEFT)) {
        focus_address(false);
        if (h.kind == HIT_ROW && !ui.list.items[h.index].selected)
            select_only(h.index);
        else if (h.kind == HIT_ROW)
            set_focus(h.index);
        else if (h.kind == HIT_LIST_EMPTY && !(e->modifiers & (MOD_CTRL | MOD_SHIFT)))
            clear_selection();
    } else if (right_up && !(e->buttons & BUTTON_LEFT)) {
        if (h.kind == HIT_ROW || h.kind == HIT_LIST_EMPTY)
            open_context_menu(e->x, e->y);
        else if (h.kind == HIT_PLACE)
            open_place_menu(h.index, e->x, e->y);
        return;
    }
    if (e->wheel != 0 && (h.kind == HIT_ROW || h.kind == HIT_LIST_EMPTY ||
                          h.kind == HIT_HEADER || h.kind == HIT_SCROLL_THUMB ||
                          h.kind == HIT_SCROLL_TRACK))
        list_scroll_to(ui.top - (long)e->wheel * 3);
    if ((e->changed & BUTTON_BACK) && (e->buttons & BUTTON_BACK))
        go_history(-1);
    if ((e->changed & BUTTON_FORWARD) && (e->buttons & BUTTON_FORWARD))
        go_history(1);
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
 *   window.width/height    the window's size, remembered on close
 * A folder named on the command line (`files /res`) beats them all.
 */
static struct settings *prefs;
static const char *const sort_names[] = { "name", "date", "type", "size" };

#define WINDOW_W_DEFAULT 860
#define WINDOW_H_DEFAULT 560

static enum sort_key sort_from_settings(void)
{
    const char *name = settings_get_string(prefs, "view", "sort", "name");
    for (size_t i = 0; i < sizeof sort_names / sizeof sort_names[0]; i++)
        if (strcmp(name, sort_names[i]) == 0)
            return (enum sort_key)i;
    return SORT_NAME;
}

/* Where to start without a folder on the command line. */
static void start_from_settings(char *out, size_t size)
{
    const char *folder = settings_get_string(prefs, "start", "folder", "");
    if (folder[0] == '\0')
        folder = settings_get_string(prefs, "start", "last", "/");
    struct file_info info;
    /* A folder that is gone (a disk taken out) is no reason not to open. */
    if (folder[0] != '/' || file_stat(folder, &info) < 0 || info.type != FILE_TYPE_DIR)
        folder = "/";
    strlcpy(out, folder, size);
}

/* Remember what the user left: the folder, the sort, the window's size.
 * Only what changed is written; a failure only loses the memory of it. */
static void remember_state(void)
{
    if (ui.list.path[0] == '/' &&
        strcmp(ui.list.path, settings_get_string(prefs, "start", "last", "")) != 0)
        settings_set_string(prefs, "start", "last", ui.list.path);
    if (ui.sort != sort_from_settings())
        settings_set_string(prefs, "view", "sort", sort_names[ui.sort]);
    if (ui.descending != settings_get_bool(prefs, "view", "descending", false))
        settings_set_bool(prefs, "view", "descending", ui.descending);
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

static int run(const char *start)
{
    ui_init();
    ui.sort = sort_from_settings();
    ui.descending = settings_get_bool(prefs, "view", "descending", false);
    ui.focus = ui.anchor = -1;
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
        return 1;
    }
    ui.visible = true;
    field_set(&ui.address, "/");
    navigate(start, false);
    if (ui.list.path[0] == '\0') {
        /* The start folder couldn't be opened (the message is up): show
         * the root behind it. */
        struct listing fresh;
        if (listing_load(&fresh, "/") == 0)
            install_listing(&fresh);
        load_places();
    }
    invalidate(DIRTY_ALL);
    view_flush();

    while (!quit_requested) {
        /* Wake up regularly while something time-based is pending:
         * children to collect, a status message to clear. */
        uint64_t timeout = TIMEOUT_FOREVER;
        if (child_count > 0 || ui.status[0] != '\0')
            timeout = 500;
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
                if (!e.on)
                    menu_close();           /* clicked elsewhere */
                /* Coming back to the window: things may have changed
                 * meanwhile (a program saved a file, a folder was
                 * deleted). Cheap to check, so check. */
                if (e.on && !dialog_open() && uptime_ms() - last_load > REFRESH_ON_FOCUS_MS)
                    reload(NULL, 0);
                invalidate(DIRTY_LIST);
                break;
            }
            run_pending();
            if (quit_requested || ui.window == NULL)
                break;
            r = wm_wait_event(&e, 0);
        }
        reap_children();
        expire_status();
        watch_clipboard();
        if (ui.window != NULL)
            view_flush();
    }

    reap_children();
    if (!screen_gone)
        remember_state();
    if (ui.window != NULL)
        wm_window_close(ui.window);
    listing_free(&ui.list);
    free(clip_paths);
    forget_delete();
    if (screen_gone && wm_standalone())
        printf("files: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return files_selftest();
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
               "       files --selftest      check the copy/move/delete code in /tmp\n");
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
    int code = run(start);
    settings_close(prefs);
    return code;
}
