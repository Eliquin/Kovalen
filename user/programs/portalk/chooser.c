/*
 * chooser.c - the system file chooser (chooser.h): walking folders,
 * the type filter, Save's name, and its window on the toolkit.
 *
 * THE LOOK follows Files (the reference, TOOLKIT.md section 6a): a
 * sidebar of places on the sidebar colour, the path as a breadcrumb with
 * an Up button, the folder as a list (name, type, size), and at the
 * bottom what this chooser is for: Save's name box, then the buttons -
 * the default one leftmost of the pair at the right, as in every Kovalen
 * dialog (Disks). Over all of it, on the frame, the desktop draws the
 * system mark (desktop/windows.c), which says this is the system asking,
 * not the program.
 *
 * WHAT IT SHOWS is what the person may read anyway: the chooser runs as
 * them, with their rights, and nothing more. Names starting with '.' stay
 * hidden, as in Files.
 */
#include "chooser.h"

#define SIDEBAR_W   180
#define ROW_H       30
#define BOTTOM_H    56
#define NAME_H      46

const char *chooser_title(uint8_t mode)
{
    switch (mode) {
    case WM_CHOOSE_SAVE:   return "Save As";
    case WM_CHOOSE_FOLDER: return "Choose a Folder";
    default:               return "Open";
    }
}

/* ------------------------------------------------------------ filter -- */

static char lower(char ch)
{
    return ch >= 'A' && ch <= 'Z' ? (char)(ch - 'A' + 'a') : ch;
}

bool chooser_type_matches(const struct chooser *c, const char *name)
{
    if (c->type_count == 0 || c->show_all)
        return true;
    const char *dot = strrchr(name, '.');
    if (dot == NULL || dot == name || dot[1] == '\0')
        return false;
    for (int i = 0; i < c->type_count; i++) {
        const char *t = c->types[i];
        size_t n = strlen(t);
        if (strlen(dot + 1) != n)
            continue;
        size_t k = 0;
        while (k < n && lower(dot[1 + k]) == t[k])
            k++;
        if (k == n)
            return true;
    }
    return false;
}

static bool keep_item(const struct listing *l, const struct item *it, const void *context)
{
    const struct chooser *c = context;
    const char *name = item_name(l, it);
    if (name[0] == '.')
        return false;                   /* hidden, and "." / ".." */
    if (it->kind == KIND_FOLDER)
        return true;
    if (it->kind == KIND_SHORTCUT) {
        /* K800: a shortcut is shown as what it leads to - a folder's
         * always, a file's when the file would be (its target's name
         * decides the type). A broken one isn't offered. */
        enum item_kind target = item_shortcut_kind(it);
        if (target == KIND_FOLDER)
            return true;
        if (c->mode == WM_CHOOSE_FOLDER || target == KIND_COUNT)
            return false;
        char path[FILE_PATH_MAX], to[FILE_PATH_MAX];
        return item_path(l, it, path) == 0 && shortcut_resolve(path, to, NULL) == 0 &&
               chooser_type_matches(c, path_name(to));
    }
    if (c->mode == WM_CHOOSE_FOLDER)
        return false;                   /* only folders to choose among */
    return chooser_type_matches(c, name);
}

/* K800: a shortcut item stands for its target. `path` becomes the
 * target's and *kind its kind; false (with c->info said) if it is broken. */
static bool follow_shortcut(struct chooser *c, char *path, enum item_kind *kind)
{
    char target[FILE_PATH_MAX];
    enum item_kind k;
    int r = shortcut_resolve(path, target, &k);
    if (r < 0) {
        snprintf(c->info, sizeof c->info, "That shortcut leads nowhere: %s.",
                 r == -ENOENT ? "its target isn't there any more" : error_name(r));
        return false;
    }
    strlcpy(path, target, FILE_PATH_MAX);
    *kind = k;
    return true;
}

/* The view of the folder again: filter and sort (folders first, names). */
static void reshow(struct chooser *c)
{
    if (c->have_shown)
        listing_free(&c->shown);
    c->have_shown = false;
    c->chosen = -1;
    if (listing_filter(&c->shown, &c->full, keep_item, c) < 0) {
        memset(&c->shown, 0, sizeof c->shown);
        strlcpy(c->info, "Not enough memory to show this folder.", sizeof c->info);
        return;
    }
    c->have_shown = true;
    listing_sort(&c->shown, SORT_NAME, false);
}

/* ----------------------------------------------------------- folders -- */

int chooser_go(struct chooser *c, const char *folder)
{
    char canonical[FILE_PATH_MAX];
    int r = path_resolve("/", folder, canonical);
    struct listing next;
    memset(&next, 0, sizeof next);
    if (r == 0)
        r = listing_load(&next, canonical);
    if (r < 0) {
        snprintf(c->info, sizeof c->info, "Can't open %s: %s.", folder, error_name(r));
        return r;
    }
    if (c->have_shown)
        listing_free(&c->shown);
    c->have_shown = false;
    listing_free(&c->full);
    c->full = next;
    strlcpy(c->folder, canonical, sizeof c->folder);
    c->info[0] = '\0';
    c->typing_path = false;
    reshow(c);
    return 0;
}

static void add_place(struct chooser *c, const char *name, const char *path)
{
    if (c->place_count >= CHOOSER_PLACES)
        return;
    struct file_info info;
    if (file_stat(path, &info) < 0 || info.type != FILE_TYPE_DIR)
        return;
    struct chooser_place *p = &c->places[c->place_count++];
    strlcpy(p->name, name, sizeof p->name);
    strlcpy(p->path, path, sizeof p->path);
}

static void find_places(struct chooser *c)
{
    char home[FILE_PATH_MAX];
    if (home_folder(home) == 0) {
        add_place(c, "Home", home);
        static const char *const under[] = { "Desktop", "Documents", "Downloads", "Pictures",
                                             "Music", "Videos" };
        for (size_t i = 0; i < sizeof under / sizeof under[0]; i++) {
            char path[FILE_PATH_MAX];
            if (path_join(home, under[i], path) == 0)
                add_place(c, under[i], path);
        }
    }
    add_place(c, "This PC", "/");
}

static void parse_types(struct chooser *c, const char *types)
{
    c->type_count = 0;
    const char *p = types;
    while (*p != '\0' && c->type_count < CHOOSER_TYPES) {
        while (*p == ' ')
            p++;
        size_t n = 0;
        while (p[n] != '\0' && p[n] != ' ')
            n++;
        if (n > 0 && n < CHOOSER_TYPE_MAX) {
            for (size_t i = 0; i < n; i++)
                c->types[c->type_count][i] = lower(p[i]);
            c->types[c->type_count][n] = '\0';
            c->type_count++;
        }
        p += n;
    }
}

void chooser_init(struct chooser *c, uint8_t mode, const char *who, const char *types,
                  const char *name, const char *start)
{
    memset(c, 0, sizeof *c);
    c->mode = mode >= WM_CHOOSE_OPEN && mode <= WM_CHOOSE_FOLDER ? mode : WM_CHOOSE_OPEN;
    c->chosen = -1;
    strlcpy(c->who, who != NULL && who[0] ? who : "A program", sizeof c->who);
    parse_types(c, types != NULL ? types : "");
    if (c->mode == WM_CHOOSE_SAVE && name != NULL && name_problem(name) == NULL)
        strlcpy(c->name, name, sizeof c->name);
    find_places(c);
    if (start != NULL && start[0] == '/') {
        struct file_info info;
        if (c->mode == WM_CHOOSE_SAVE && file_stat(start, &info) == 0 &&
            info.type != FILE_TYPE_DIR) {
            /* Save with the file's old path: its folder, its name. */
            char folder[FILE_PATH_MAX];
            path_parent(start, folder);
            if (chooser_go(c, folder) == 0) {
                strlcpy(c->name, path_name(start), sizeof c->name);
                return;
            }
        } else if (chooser_go(c, start) == 0) {
            return;
        }
    }
    c->info[0] = '\0';                  /* a stale start is no problem    */
    if (c->place_count > 0 && chooser_go(c, c->places[0].path) == 0)
        return;
    if (chooser_go(c, "/") < 0) {
        strlcpy(c->folder, "/", sizeof c->folder);  /* empty, info says why */
    }
}

void chooser_free(struct chooser *c)
{
    if (c->have_shown)
        listing_free(&c->shown);
    c->have_shown = false;
    listing_free(&c->full);
}

/* ---------------------------------------------------------- choosing -- */

static const struct item *chosen_item(const struct chooser *c)
{
    if (!c->have_shown || c->chosen < 0 || (size_t)c->chosen >= c->shown.count)
        return NULL;
    return &c->shown.items[c->chosen];
}

/* Hand `path` to the caller; 1 when it took it. */
static int finish(struct chooser *c, const char *path)
{
    int r = c->accept != NULL ? c->accept(c, path) : 0;
    if (r < 0) {
        snprintf(c->info, sizeof c->info, "Can't %s %s: %s.",
                 c->mode == WM_CHOOSE_SAVE ? "save to" : "open", path_name(path), error_name(r));
        return 0;
    }
    strlcpy(c->result, path, sizeof c->result);
    return 1;
}

/* Save: the name typed, with the first type added when it has none
 * (Windows does the same). 0, or the reason in info. */
static int save_path(struct chooser *c, char *out)
{
    char name[FILE_NAME_MAX];
    strlcpy(name, c->name, sizeof name);
    const char *problem = name_problem(name);
    if (problem != NULL) {
        strlcpy(c->info, name[0] ? problem : "Type a name for the file.", sizeof c->info);
        return -EINVAL;
    }
    if (c->type_count > 0 && strchr(name, '.') == NULL) {
        size_t n = strlen(name);
        if (n + 1 + strlen(c->types[0]) < sizeof name)
            snprintf(name + n, sizeof name - n, ".%s", c->types[0]);
    }
    if (path_join(c->folder, name, out) < 0) {
        strlcpy(c->info, "That name is too long for this folder.", sizeof c->info);
        return -ENAMETOOLONG;
    }
    return 0;
}

int chooser_ok(struct chooser *c)
{
    c->info[0] = '\0';
    const struct item *it = chosen_item(c);
    char path[FILE_PATH_MAX];
    switch (c->mode) {
    case WM_CHOOSE_FOLDER:
        /* The chosen folder (a shortcut's target folder, K800), or (none
         * chosen) the one we are in. */
        if (it != NULL && item_path(&c->shown, it, path) == 0) {
            enum item_kind kind = (enum item_kind)it->kind;
            if (kind == KIND_SHORTCUT && !follow_shortcut(c, path, &kind))
                return 0;
            return finish(c, path);
        }
        return finish(c, c->folder);
    case WM_CHOOSE_SAVE: {
        struct file_info info;
        /* A folder's name, as typed (before a type is added): go in. */
        if (name_problem(c->name) == NULL && path_join(c->folder, c->name, path) == 0 &&
            file_stat(path, &info) == 0 && info.type == FILE_TYPE_DIR) {
            c->name[0] = '\0';
            chooser_go(c, path);
            return 0;
        }
        if (save_path(c, path) < 0)
            return 0;
        int r = file_stat(path, &info);
        if (r == 0 && info.type == FILE_TYPE_DIR) {
            c->name[0] = '\0';
            chooser_go(c, path);
            return 0;
        }
        if (r == 0) {
            c->asking_replace = true;   /* ask first */
            c->generation++;
            return 0;
        }
        if (r != -ENOENT) {
            snprintf(c->info, sizeof c->info, "Can't save to %s: %s.", path_name(path),
                     error_name(r));
            return 0;
        }
        return finish(c, path);
    }
    default:
        if (it == NULL) {
            strlcpy(c->info, "Choose a file first.", sizeof c->info);
            return 0;
        }
        if (item_path(&c->shown, it, path) < 0)
            return 0;
        enum item_kind kind = (enum item_kind)it->kind;
        if (kind == KIND_SHORTCUT && !follow_shortcut(c, path, &kind))
            return 0;
        if (kind == KIND_FOLDER) {
            chooser_go(c, path);
            return 0;
        }
        return finish(c, path);
    }
}

/* Enter or double-click on an item: a folder opens; a file is chosen. */
static int activate(struct chooser *c, int index)
{
    c->chosen = index;
    const struct item *it = chosen_item(c);
    if (it == NULL)
        return 0;
    char path[FILE_PATH_MAX];
    if (item_path(&c->shown, it, path) < 0)
        return 0;
    enum item_kind kind = (enum item_kind)it->kind;
    if (kind == KIND_SHORTCUT) {
        if (!follow_shortcut(c, path, &kind))
            return 0;
        if (kind == KIND_FOLDER) {
            chooser_go(c, path);        /* into the folder it leads to */
            return 0;
        }
        if (c->mode == WM_CHOOSE_SAVE) {
            strlcpy(c->info, "That is a shortcut: type a name, or open its folder.",
                    sizeof c->info);
            return 0;
        }
        return finish(c, path);         /* its target is the file chosen */
    }
    if (kind == KIND_FOLDER) {
        chooser_go(c, path);
        return 0;
    }
    if (c->mode == WM_CHOOSE_SAVE)
        strlcpy(c->name, item_name(&c->shown, it), sizeof c->name);
    return chooser_ok(c);
}

/* ------------------------------------------------------------ update -- */

/* The window's id of an element: the keys from kui's root down. */
static kui_id id_of(const char *const *path, size_t count)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

/* A place in the sidebar. Which one is pressed comes from the element: kui
 * sends a nav item's .value as 1, whichever it is. */
kui_id chooser_place_id(int i)
{
    static const char *const places[] = { "chooser", "body", "side", "places" };
    return kui_child_id(id_of(places, 4), kui_key_n("place", (uint64_t)i));
}

int chooser_focus(kui_ui *ui, const struct chooser *c)
{
    static const char *const name[] = { "chooser", "bottom", "name-row", "name" };
    static const char *const list[] = { "chooser", "body", "main", "list" };
    if (c->mode == WM_CHOOSE_SAVE)
        return kui_act(ui, id_of(name, 4), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (c->have_shown && c->shown.count > 0)
        return kui_act(ui, id_of(list, 4), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    return 0;                           /* nothing to give the keys to */
}

static void go_up(struct chooser *c)
{
    char up[FILE_PATH_MAX];
    path_parent(c->folder, up);
    if (strcmp(up, c->folder) != 0)
        chooser_go(c, up);
}

/* The folder of crumb i: "/" for 0, then the first i parts. */
static void crumb_folder(const char *folder, int64_t index, char *out)
{
    strlcpy(out, "/", FILE_PATH_MAX);
    if (index <= 0)
        return;
    const char *p = folder;
    int64_t parts = 0;
    while (*p != '\0') {
        if (*p == '/' && p != folder && ++parts == index)
            break;
        p++;
    }
    size_t n = (size_t)(p - folder);
    if (n == 0 || n >= FILE_PATH_MAX)
        return;
    memcpy(out, folder, n);
    out[n] = '\0';
}

/* K1442 (chooser.h, THE ARMING DELAY): may this message act? The name
 * and path boxes only from the person; anything that chooses only from
 * the person, and only once armed. Everything else (folders, the filter,
 * Esc and Cancel) from anyone at any time. */
bool chooser_may(const struct chooser *c, const struct kui_msg *m)
{
    bool person = m->source == KUI_SOURCE_PERSON;
    switch (m->msg) {
    case MSG_NAME:
    case MSG_PATH:
        /* Typing at once is fine; the Enter that submits chooses. */
        return person && (m->value != KUI_EDIT_SUBMIT || c->armed);
    case MSG_OK:
    case MSG_REPLACE_YES:
        return person && c->armed;
    case MSG_PICK:
        /* A press only marks a row; an activation (double-click, Enter)
         * may open the file. */
        return m->what != KUI_WHAT_ACTIVATE || (person && c->armed);
    default:
        return true;
    }
}

void chooser_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct chooser *c = state;
    int done = 0;
    /* The window in front, and the arming timer: ours alone (K1442). */
    if (m->msg == MSG_SHOWN || m->msg == MSG_ARM) {
        if (m->source != KUI_SOURCE_PROGRAM)
            return;
        if (m->msg == MSG_SHOWN && m->value == 1) {
            if (!c->armed && c->arm_timer == 0) {
                int id = kui_timer_start(app, MSG_ARM, CHOOSER_ARM_MS, false);
                c->arm_timer = id > 0 ? id : 0;     /* none: never armed - fails closed */
            }
        } else if (m->msg == MSG_SHOWN) {
            /* Out of the front before it was armed: starts over. Once
             * armed it stays armed (the person has seen it). */
            if (!c->armed && c->arm_timer != 0)
                (void)kui_timer_stop(app, c->arm_timer);
            if (!c->armed)
                c->arm_timer = 0;
        } else if (c->arm_timer != 0 && m->value == c->arm_timer) {
            c->arm_timer = 0;
            c->armed = true;
        }
        return;
    }
    if (!chooser_may(c, m))
        return;
    switch (m->msg) {
    case MSG_PLACE:
        for (int i = 0; i < c->place_count; i++)
            if (m->element == chooser_place_id(i))
                chooser_go(c, c->places[i].path);
        break;
    case MSG_CRUMB: {
        char path[FILE_PATH_MAX];
        crumb_folder(c->folder, m->value, path);
        chooser_go(c, path);
        break;
    }
    case MSG_EDIT_PATH:
        c->typing_path = true;
        strlcpy(c->typed_path, c->folder, sizeof c->typed_path);
        break;
    case MSG_PATH: {
        size_t n = m->text_len < sizeof c->typed_path - 1 ? m->text_len
                                                          : sizeof c->typed_path - 1;
        memcpy(c->typed_path, m->text, n);
        c->typed_path[n] = '\0';
        if (m->value != KUI_EDIT_SUBMIT)
            break;
        char path[FILE_PATH_MAX];
        if (path_resolve(c->folder, c->typed_path, path) < 0) {
            strlcpy(c->info, "That isn't a path.", sizeof c->info);
            break;
        }
        struct file_info info;
        int r = file_stat(path, &info);
        if (r == 0 && info.type == FILE_TYPE_DIR) {
            chooser_go(c, path);
        } else if (r == 0 && c->mode == WM_CHOOSE_OPEN) {
            c->typing_path = false;
            done = finish(c, path);
        } else if (c->mode == WM_CHOOSE_SAVE && (r == 0 || r == -ENOENT)) {
            /* A file's path for Save: its folder, and its name in the box. */
            char folder[FILE_PATH_MAX];
            path_parent(path, folder);
            if (chooser_go(c, folder) == 0) {
                strlcpy(c->name, path_name(path), sizeof c->name);
                done = chooser_ok(c);
            }
        } else {
            snprintf(c->info, sizeof c->info, "Can't open %s: %s.", c->typed_path,
                     error_name(r < 0 ? r : -ENOTDIR));
        }
        break;
    }
    case MSG_UP:
        go_up(c);
        break;
    case MSG_PICK:
        if (m->what == KUI_WHAT_ACTIVATE) {
            done = activate(c, (int)m->value);
        } else if (m->what == KUI_WHAT_PRESS && m->value >= 0 && c->have_shown &&
                   (size_t)m->value < c->shown.count) {
            c->chosen = (int)m->value;
            const struct item *it = chosen_item(c);
            if (c->mode == WM_CHOOSE_SAVE && it != NULL && it->kind != KIND_FOLDER)
                strlcpy(c->name, item_name(&c->shown, it), sizeof c->name);
        }
        break;
    case MSG_NAME: {
        size_t n = m->text_len < sizeof c->name - 1 ? m->text_len : sizeof c->name - 1;
        memcpy(c->name, m->text, n);
        c->name[n] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            done = chooser_ok(c);
        break;
    }
    case MSG_ALL:
        c->show_all = m->value != 0;
        reshow(c);
        break;
    case MSG_OK:
        done = chooser_ok(c);
        break;
    case MSG_REPLACE_YES: {
        c->asking_replace = false;
        char path[FILE_PATH_MAX];
        if (save_path(c, path) == 0)
            done = finish(c, path);
        break;
    }
    case MSG_REPLACE_NO:
        c->asking_replace = false;
        break;
    case MSG_INFO_CLOSE:
        c->info[0] = '\0';
        break;
    case MSG_KEYS:
        if (m->what != KUI_WHAT_KEY)
            break;
        if (m->value == KUI_KEY_ESCAPE) {
            if (c->asking_replace)
                c->asking_replace = false;
            else if (c->typing_path)
                c->typing_path = false;
            else
                kui_quit(app, 0);
        } else if (m->value == KUI_KEY_BACKSPACE && m->last == 0) {
            go_up(c);
        } else if (m->value == KUI_KEY_UP && (m->last & KUI_MOD_ALT)) {
            go_up(c);
        }
        break;
    case MSG_CANCEL:
        kui_quit(app, 0);
        break;
    case MSG_FOCUS:
        /* The timer may come before the first frame (-ENOENT): again,
         * a little later, a few times at most. */
        if (chooser_focus(kui_app_ui(app), c) == -ENOENT && ++c->focus_tries < 50)
            (void)kui_timer_start(app, MSG_FOCUS, 20, false);
        break;
    }
    if (done)
        kui_quit(app, 1);
}

/* -------------------------------------------------------------- view -- */

static void sidebar(kui_ui *ui, const struct chooser *c)
{
    kui_row(ui, KUI_KEY("side"), .width = KUI_FIXED(SIDEBAR_W), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_column(ui, KUI_KEY("places"), .width = KUI_GROW, .height = KUI_GROW, .gap = 2,
                   .pad = { .left = 8, .right = 7, .top = 8 }) {
            kui_text(ui, "PLACES", KUI_KEY("caption"), .width = KUI_GROW,
                     .height = KUI_FIXED(20), .pad = { .left = 10, .right = 10 },
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
            for (int i = 0; i < c->place_count; i++)
                kui_nav(ui, c->places[i].name, KUI_KEY_N("place", (uint64_t)i),
                        .msg = MSG_PLACE, .width = KUI_GROW,
                        .checked = strcmp(c->folder, c->places[i].path) == 0);
        }
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
    }
}

static void path_bar(kui_ui *ui, const struct chooser *c)
{
    kui_toolbar(ui, KUI_KEY("path")) {
        kui_button(ui, "", KUI_KEY("up"), .msg = MSG_UP, .variant = KUI_BUTTON_ICON,
                   .mark = KUI_MARK_CHEVRON_UP, .width = KUI_FIXED(30), .height = KUI_FIXED(30),
                   .name = "Up one folder", .tooltip = "Up one folder (Backspace)",
                   .flags = strcmp(c->folder, "/") == 0 ? KUI_DISABLED : 0);
        if (c->typing_path) {
            kui_field(ui, c->typed_path, KUI_KEY("typed"), .msg = MSG_PATH,
                      .max_length = FILE_PATH_MAX - 1, .width = KUI_GROW,
                      .height = KUI_FIXED(LOOK_FIELD_H), .name = "Folder path");
        } else {
            /* "This PC", then each part of the path. */
            static char parts[33][FILE_NAME_MAX];
            const char *crumbs[33];
            uint32_t n = 0;
            strlcpy(parts[n], "This PC", sizeof parts[n]);
            crumbs[n] = parts[n];
            n++;
            const char *p = c->folder;
            while (*p != '\0' && n < 33) {
                while (*p == '/')
                    p++;
                size_t len = 0;
                while (p[len] != '\0' && p[len] != '/')
                    len++;
                if (len == 0)
                    break;
                size_t keep = len < FILE_NAME_MAX - 1 ? len : FILE_NAME_MAX - 1;
                memcpy(parts[n], p, keep);
                parts[n][keep] = '\0';
                crumbs[n] = parts[n];
                n++;
                p += len;
            }
            kui_row(ui, KUI_KEY("crumbs"), .width = KUI_GROW, .height = KUI_FIXED(30),
                    .align_y = KUI_CENTER)
                kui_breadcrumb(ui, kui_key("trail"), crumbs, n, MSG_CRUMB, MSG_EDIT_PATH);
        }
    }
    kui_toolbar_line(ui);
}

static void folder_list(kui_ui *ui, const struct chooser *c)
{
    if (!c->have_shown || c->shown.count == 0) {
        kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW)
            kui_empty(ui, c->mode == WM_CHOOSE_FOLDER ? "No folders here" : "Nothing to show here",
                      c->type_count > 0 && !c->show_all && c->mode == WM_CHOOSE_OPEN
                          ? "Only files of the asked types are shown."
                          : "This folder is empty.",
                      KUI_KEY("sign"), .mark = KUI_MARK_SEARCH);
        return;
    }
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW,
             .count = (uint32_t)c->shown.count, .item_height = ROW_H, .value = c->chosen,
             .msg = MSG_PICK, .name = "Files", .pad = KUI_EDGES_XY(8, 6))
        for (uint32_t i = in.first; i < in.first + in.count && i < c->shown.count; i++) {
            const struct item *it = &c->shown.items[i];
            const char *name = item_name(&c->shown, it);
            char type[40], size[24] = "";
            item_type_text(&c->shown, it, type, sizeof type);
            if (it->kind != KIND_FOLDER)
                format_size(it->size, size, sizeof size);
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", i), .checked = (int)i == c->chosen,
                     .name = name)
                kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .gap = 8,
                        .pad = { .left = 8, .right = 8 }, .align_y = KUI_CENTER) {
                    kui_mark(ui, .mark = it->kind == KIND_FOLDER ? KUI_MARK_CHEVRON_RIGHT
                                                                 : KUI_MARK_NONE,
                             .width = KUI_FIXED(12), .height = KUI_FIXED(12),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                    kui_text(ui, name, .width = KUI_GROW, .height = KUI_GROW);
                    kui_text(ui, type, .width = KUI_FIXED(130), .height = KUI_GROW,
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                    kui_text(ui, size, .width = KUI_FIXED(70), .height = KUI_GROW,
                             .text_align = KUI_END, .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
        }
}

static void bottom(kui_ui *ui, const struct chooser *c)
{
    kui_separator(ui);
    kui_column(ui, KUI_KEY("bottom"), .width = KUI_GROW, .pad = KUI_EDGES_XY(16, 12),
               .gap = 10, .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        if (c->mode == WM_CHOOSE_SAVE)
            kui_row(ui, KUI_KEY("name-row"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_FIELD_H),
                    .gap = 12, .align_y = KUI_CENTER) {
                kui_text(ui, "File name", .width = KUI_FIXED(90), .height = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_field(ui, c->name, KUI_KEY("name"), .msg = MSG_NAME,
                          .max_length = FILE_NAME_MAX - 1, .width = KUI_GROW,
                          .height = KUI_FIXED(LOOK_FIELD_H), .name = "File name");
            }
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
                .align_y = KUI_CENTER) {
            if (c->type_count > 0 && c->mode != WM_CHOOSE_FOLDER) {
                char shown[96] = "";
                size_t used = 0;
                for (int i = 0; i < c->type_count && used < sizeof shown; i++)
                    used += (size_t)snprintf(shown + used, sizeof shown - used, "%s.%s",
                                             i ? ", " : "", c->types[i]);
                kui_text(ui, shown, KUI_KEY("types"), .height = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_3), .font = KUI_FONT(KUI_F_CAPTION));
                kui_checkbox(ui, "Show all files", KUI_KEY("all"), .msg = MSG_ALL,
                             .checked = c->show_all);
            }
            kui_box(ui, .width = KUI_GROW, .height = KUI_FIXED(1));
            const char *ok = c->mode == WM_CHOOSE_SAVE     ? "Save"
                             : c->mode == WM_CHOOSE_FOLDER ? "Choose Folder"
                                                           : "Open";
            kui_button(ui, ok, KUI_KEY("ok"), .msg = MSG_OK, .variant = KUI_BUTTON_PRIMARY,
                       .width = KUI_FIXED(130), .height = KUI_FIXED(32));
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_CANCEL,
                       .width = KUI_FIXED(110), .height = KUI_FIXED(32));
        }
    }
}

static void replace_dialog(kui_ui *ui, const struct chooser *c)
{
    if (!c->asking_replace)
        return;
    char text[FILE_NAME_MAX + 80];
    snprintf(text, sizeof text, "\"%s\" is already here. Replacing it overwrites what it holds.",
             c->name);
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("replace", c->generation),
                              .msg = MSG_REPLACE_NO, .width = KUI_FIXED(420),
                              .height = KUI_FIXED(190),
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    "Replace the file?");
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW, .pad = { .top = 6 }) {
        kui_text(ui, text, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_FIXED(48),
                 .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_box(ui, .height = KUI_GROW);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
                .align_x = KUI_END) {
            kui_button(ui, "Replace", KUI_KEY("yes"), .msg = MSG_REPLACE_YES,
                       .variant = KUI_BUTTON_DANGER, .width = KUI_FIXED(120),
                       .height = KUI_FIXED(32));
            kui_button(ui, "Cancel", KUI_KEY("no"), .msg = MSG_REPLACE_NO,
                       .width = KUI_FIXED(120), .height = KUI_FIXED(32));
        }
    }
    kui_close(ui);
}

void chooser_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct chooser *c = state;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    kui_command(ui, KUI_KEY("edit-path"), .name = "Type a path", .msg = MSG_EDIT_PATH,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'l'));
    char asking[WM_TITLE_MAX + 64];
    snprintf(asking, sizeof asking, "%s asks for %s.", c->who,
             c->mode == WM_CHOOSE_SAVE     ? "a place to save a file"
             : c->mode == WM_CHOOSE_FOLDER ? "a folder"
                                           : "a file");
    kui_column(ui, KUI_KEY("chooser"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        kui_row(ui, KUI_KEY("asking"), .width = KUI_GROW, .height = KUI_FIXED(34),
                .pad = { .left = 16, .right = 16 }, .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR))
            kui_text(ui, asking, KUI_KEY("who"), .width = KUI_GROW, .height = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG), .name = asking);
        path_bar(ui, c);
        if (c->info[0])
            kui_infobar(ui, kui_key("info"), KUI_C_WARNING, c->info, MSG_INFO_CLOSE);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            sidebar(ui, c);
            kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW)
                folder_list(ui, c);
        }
        bottom(ui, c);
    }
    replace_dialog(ui, c);
}
