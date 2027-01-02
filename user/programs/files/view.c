/*
 * view.c - the explorer's window, described in kui (TK7).
 *
 *   +----------------+---------------------------------------------------+
 *   |  Home          | (<) (>) (^)  Home > notes       [Search]  [=][::]..|
 *   |  Desktop       |---------------------------------------------------|
 *   |  Recent        |  Name                 Modified        Type   Size |
 *   |  Starred       |  [] drafts            2026-12-03 ...  Folder      |
 *   |  Trash         |  [] notes.txt *       2026-12-04 ...  Text   2 KB |
 *   |  Projects      |                                                   |
 *   |  ------------  |                                                   |
 *   |  Drives        |                                                   |
 *   |  System (mem.) |                                                   |
 *   |  ====-------   |---------------------------------------------------|
 *   |  Local disk  ^ | 12 items, 3 selected (1.4 MB)     ===- 12.3 GB free|
 *   +----------------+---------------------------------------------------+
 *
 * files_view describes the whole window from `app` (main.c) every time
 * something changed; kui keeps the element tree, diffs it by id, lays it
 * out, draws it, takes the pointer and the keys, and tells update what
 * happened as messages (MSG_*, files.h). Nothing here touches a file: the
 * Trash's "Original location" texts are read through a small cache, and
 * that is all.
 *
 * WHAT KUI DOES, THAT FILES DID ITSELF BEFORE: the hover and press looks,
 * the focus ring, scrolling (the list shows only what is in sight: kui_list
 * hands out the visible range, so a folder of 50 000 entries costs the
 * rows on screen), the arrows, Shift and Ctrl choosing (a KUI_MULTI list),
 * type-in fields (the path, the search), tooltips, the menus and boxes,
 * and the meaning tree every element is named in - what an agent reads.
 *
 * The look is kui's (DEFAULT_LOOK.md): the sidebar's items are kui's nav
 * items with the place's symbol (a template, as Task Manager's rail), a
 * drive's has a slim usage bar under its name; the list is kui's table
 * (headings that sort, rows chosen in the accent); the icon view kui's
 * tiles; the Computer page kui's cards as tiles; the status bar kui's.
 * The pictures (widgets.c) are white shapes kui tints in the text's
 * colour, so both themes work.
 */
#include "files.h"

/* ------------------------------------------------------------ the ids -- */

static kui_id root_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("files"));
}

static kui_id path_id(const char *const *keys, size_t n)
{
    kui_id id = root_id();
    for (size_t i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

static kui_id main_id(void)
{
    static const char *const keys[] = { "main" };
    return path_id(keys, 1);
}

kui_id view_list_id(void)
{
    return kui_child_id(kui_child_id(main_id(), kui_key("page")),
                        kui_key(app.mode == MODE_COMPUTER ? "cards" : "list"));
}

kui_id view_item_id(long index)
{
    return kui_child_id(view_list_id(), kui_key_n("item", (uint64_t)index));
}

kui_id view_card_id(int card)
{
    return kui_child_id(view_list_id(), kui_key_n("item", (uint64_t)card));
}

static kui_id places_id(void)
{
    static const char *const keys[] = { "side", "places" };
    return path_id(keys, 2);
}

kui_id view_place_id(int place)
{
    /* A drive's sits in its row, beside its eject button. */
    bool drive = place >= 0 && place < app.place_count &&
                 app.places[place].kind == PLACE_DRIVE && app.places[place].volume >= 0 &&
                 app.places[place].volume < app.volume_count;
    kui_id in = drive ? kui_child_id(places_id(), kui_key_n("drive", (uint64_t)place))
                      : places_id();
    return kui_child_id(in, kui_key_n("place", (uint64_t)place));
}

kui_id view_eject_id(int place)
{
    return kui_child_id(kui_child_id(places_id(), kui_key_n("drive", (uint64_t)place)),
                        kui_key("eject"));
}

kui_id view_head_id(enum column c)
{
    return kui_child_id(kui_child_id(kui_child_id(main_id(), kui_key("page")),
                                     kui_key("heads")),
                        kui_key_n("head", (uint64_t)c));
}

static kui_id bar_id(void)
{
    return kui_child_id(main_id(), kui_key("bar"));
}

kui_id view_button_id(const char *key)
{
    return kui_child_id(bar_id(), kui_key(key));
}

kui_id view_address_id(void)
{
    return kui_child_id(kui_child_id(bar_id(), kui_key("path")), kui_key("address"));
}

kui_id view_crumb_bar_id(void)
{
    return kui_child_id(kui_child_id(bar_id(), kui_key("path")), kui_key("crumbs"));
}

kui_id view_command_id(enum command c)
{
    return kui_child_id(root_id(), kui_key_n("cmd", (uint64_t)c));
}

kui_id view_search_id(void)
{
    return kui_child_id(bar_id(), kui_key("search"));
}

/* ------------------------------------------------------------ labels -- */

const char *command_label(enum command c)
{
    static const char *const labels[CMD_COUNT] = {
        [CMD_OPEN] = "Open", [CMD_OPEN_NOTEPAD] = "Notepad",
        [CMD_OPEN_IMGVIEW] = "Photos", [CMD_OPEN_PAINT] = "Paint",
        [CMD_OPEN_MUSIC] = "Music", [CMD_OPEN_VIDEO] = "Video Player",
        [CMD_OPEN_WINDOW] = "Open in new window",
        [CMD_OPEN_LOCATION] = "Open containing folder", [CMD_NEW_FOLDER] = "New folder",
        [CMD_NEW_FILE] = "New text file", [CMD_CUT] = "Cut", [CMD_COPY] = "Copy",
        [CMD_PASTE] = "Paste", [CMD_RENAME] = "Rename...", [CMD_TRASH] = "Move to Trash",
        [CMD_DELETE] = "Delete permanently", [CMD_RESTORE] = "Restore",
        [CMD_EMPTY_TRASH] = "Empty Trash", [CMD_STAR] = "Star",
        [CMD_COPY_PATH] = "Copy path", [CMD_SELECT_ALL] = "Select all",
        [CMD_REFRESH] = "Refresh", [CMD_PROPERTIES] = "Properties",
        [CMD_TERMINAL] = "Open terminal here", [CMD_VIEW_LIST] = "List",
        [CMD_VIEW_ICONS] = "Icons", [CMD_SORT_NAME] = "Name", [CMD_SORT_DATE] = "Date modified",
        [CMD_SORT_TYPE] = "Type", [CMD_SORT_SIZE] = "Size",
        [CMD_SORT_DESCENDING] = "Reversed order",
        [CMD_INVERT_SELECTION] = "Invert selection",
        [CMD_EXTRACT_HERE] = "Extract here", [CMD_EXTRACT_TO] = "Extract to...",
        [CMD_INSTALL_APP] = "Install",
        [CMD_COMPRESS] = "Compress...", [CMD_UNDO] = "Undo", [CMD_REDO] = "Redo",
        [CMD_CREATE_SHORTCUT] = "Create shortcut",
        [CMD_SHORTCUT_DESKTOP] = "Add shortcut to desktop",
        [CMD_SHORTCUT_TARGET] = "Open target location",
        [CMD_PASTE_INTO] = "Paste into folder",
        [CMD_OPEN_DEFAULT] = "Default app", [CMD_CHOOSE_DEFAULT] = "Choose the default app...",
    };
    return c < CMD_COUNT && labels[c] != NULL ? labels[c] : "";
}

/* ------------------------------------------------------- breadcrumbs -- */

static void add_crumb(struct crumb *out, int max, int *n, const char *label, const char *target)
{
    if (*n >= max)
        return;
    struct crumb *c = &out[(*n)++];
    strlcpy(c->label, label, sizeof c->label);
    strlcpy(c->target, target, sizeof c->target);
}

/* Where the path starts, then one crumb per folder below it. */
int view_crumbs(struct crumb *out, int max)
{
    int n = 0;
    switch (app.mode) {
    case MODE_RECENT:   add_crumb(out, max, &n, "Recent", TAG_RECENT); return n;
    case MODE_STARRED:  add_crumb(out, max, &n, "Starred", TAG_STARRED); return n;
    case MODE_COMPUTER: add_crumb(out, max, &n, "Computer", TAG_COMPUTER); return n;
    case MODE_FOLDER:   break;
    }
    const char *path = app.list.path;
    if (path[0] != '/')
        return 0;
    const char *base;
    if (app.trash_files[0] != '\0' && path_is_within(path, app.trash_files)) {
        base = app.trash_files;
        add_crumb(out, max, &n, "Trash", base);
    } else if (app.home[0] != '\0' && path_is_within(path, app.home)) {
        base = app.home;
        add_crumb(out, max, &n, "Home", base);
    } else {
        /* The volume the path is on: the longest mount folder above it. */
        int best = -1;
        size_t best_length = 0;
        for (int i = 0; i < app.volume_count; i++) {
            if (app.volumes[i].offline)
                continue;                       /* no folder: path "" */
            size_t len = strlen(app.volumes[i].path);
            if (path_is_within(path, app.volumes[i].path) && (best < 0 || len > best_length)) {
                best = i;
                best_length = len;
            }
        }
        if (best < 0) {
            base = "/";
            add_crumb(out, max, &n, "/", "/");
        } else {
            base = app.volumes[best].path;
            add_crumb(out, max, &n, app.volumes[best].name, base);
        }
    }
    /* The folders below `base`, one at a time. A path deeper than the
     * crumbs can hold keeps its last ones: where you are matters most. */
    size_t at = strcmp(base, "/") == 0 ? 0 : strlen(base);
    int first_folder = n;
    while (path[at] == '/') {
        size_t start = at + 1, end = start;
        while (path[end] != '\0' && path[end] != '/')
            end++;
        if (end == start)
            break;
        if (n == max) {                 /* full: drop the oldest folder */
            memmove(&out[first_folder], &out[first_folder + 1],
                    (size_t)(max - first_folder - 1) * sizeof *out);
            n--;
        }
        char label[FILE_NAME_MAX], target[FILE_PATH_MAX];
        snprintf(label, sizeof label, "%.*s", (int)(end - start), path + start);
        snprintf(target, sizeof target, "%.*s", (int)end, path);
        add_crumb(out, max, &n, label, target);
        at = end;
    }
    return n;
}

int current_place(void)
{
    enum place_kind want;
    switch (app.mode) {
    case MODE_RECENT:   want = PLACE_RECENT; break;
    case MODE_STARRED:  want = PLACE_STARRED; break;
    case MODE_COMPUTER: want = PLACE_DRIVES; break;
    case MODE_FOLDER:
    default:
        want = PLACE_DRIVE;
        break;
    }
    if (app.mode == MODE_FOLDER) {
        if (app.in_trash)
            want = PLACE_TRASH;
        else
            for (int i = 0; i < app.place_count; i++)
                if ((app.places[i].kind == PLACE_BOOKMARK ||
                     app.places[i].kind == PLACE_DESKTOP) &&
                    strcmp(app.places[i].path, app.list.path) == 0)
                    return i;
        if (want == PLACE_DRIVE && app.home[0] != '\0' && path_is_within(app.list.path, app.home))
            want = PLACE_HOME;
    }
    for (int i = 0; i < app.place_count; i++) {
        if (app.places[i].kind != want)
            continue;
        if (want != PLACE_DRIVE || app.places[i].volume == app.volume)
            return i;
    }
    return -1;
}

/* -------------------------------------------------------- templates -- */

#define B(p) KUI_PROP_BIT(p)
#define PROPS(...) { .size = sizeof(struct kui_props), __VA_ARGS__ }
#define SETTERS(list) .setters = (list), .setter_count = sizeof(list) / sizeof((list)[0])

/* A sidebar place: kui's nav item (DEFAULT_LOOK batch 3: a pill on
 * hover, the accent "you are here", the text on it in the accent's ink)
 * with the place's symbol 12 points in and the name 12 after it. */
static const struct kui_setter nav_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
};
static const struct kui_setter nav_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_setter nav_quiet[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_3),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_setter bar_radius[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 2),
};
static const struct kui_setter bar_fill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 2),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ON_ACCENT),
};
static const struct kui_part nav_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS) | B(KUI_PR_BORDER),
      .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_NAV_ITEM_HEIGHT),
                     .pad = { .left = 12, .right = 8 }),
      SETTERS(nav_face) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .gap = 12, .align_y = KUI_CENTER) },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(nav_ink) },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(nav_ink) },
};
/* A drive: the same, 44 points tall, with a slim bar of how full it is
 * under the name (.value per mille of 1000) - or, for a drive that is not
 * mounted, a quiet second line ("Ejected") in the bar's place. */
static const struct kui_part drive_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS) | B(KUI_PR_BORDER),
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(DRIVE_H),
                     .pad = { .left = 12, .right = 8 }),
      SETTERS(nav_face) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .gap = 12, .align_y = KUI_CENTER) },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(nav_ink) },
    { .kind = KUI_COLUMN, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .gap = 6) },
    { .kind = KUI_TEXT, .depth = 3, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW), SETTERS(nav_ink) },
    { .kind = KUI_STACK, .depth = 3,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(4),
                     .background = KUI_TOKEN(KUI_C_PROGRESS_TRACK)),
      SETTERS(bar_radius) },
    { .kind = KUI_BOX, .depth = 4, .fill = KUI_FILL_VALUE,
      .props = PROPS(.height = KUI_GROW, .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(bar_fill) },
};
static const struct kui_part offline_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS) | B(KUI_PR_BORDER),
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(DRIVE_H),
                     .pad = { .left = 12, .right = 8 }),
      SETTERS(nav_face) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .gap = 12, .align_y = KUI_CENTER) },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(nav_quiet) },
    { .kind = KUI_COLUMN, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .gap = 2) },
    { .kind = KUI_TEXT, .depth = 3, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW), SETTERS(nav_quiet) },
    { .kind = KUI_TEXT, .depth = 3, .source = KUI_SRC_DETAIL,
      .props = PROPS(.width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION)),
      SETTERS(nav_quiet) },
};
/* A tool bar's icon button: kui's flat icon button (a pill on hover)
 * with the symbol as a shape in the text's colour - greyed when it can't
 * be pressed, a pill while .checked (the view chosen). */
static const struct kui_setter icon_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
/* The same, chosen (the view shown): a button has no checked state of
 * its own in kui, so the chosen one is this template, its pill always on. */
static const struct kui_setter icon_on_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_part icon_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(30), .height = KUI_FIXED(30), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(icon_face) },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(icon_ink) },
};
/* A read-only volume's bar on the Computer page: grey, never orange or
 * red (full is what a read-only volume is; the bar only says how much). */
static const struct kui_setter bar_off_radius[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
};
static const struct kui_part bar_off_parts[] = {
    { .kind = KUI_STACK, .depth = 0,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(8),
                     .background = KUI_TOKEN(KUI_C_PROGRESS_TRACK)),
      SETTERS(bar_off_radius) },
    { .kind = KUI_BOX, .depth = 1, .fill = KUI_FILL_VALUE,
      .props = PROPS(.height = KUI_GROW, .background = KUI_TOKEN(KUI_C_TEXT_3)),
      SETTERS(bar_off_radius) },
};
static const struct kui_part icon_on_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(30), .height = KUI_FIXED(30), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(icon_on_face) },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(icon_ink) },
};
#undef SETTERS
#undef PROPS
#undef B

static uint32_t nav_template, drive_template, offline_template, icon_template, icon_on_template,
                bar_off_template;

int view_templates(kui_ui *ui)
{
    static const struct {
        const char *name;
        const struct kui_part *parts;
        uint32_t count;
        uint32_t *id;
    } list[] = {
        { "files-place", nav_parts, sizeof nav_parts / sizeof nav_parts[0], &nav_template },
        { "files-drive", drive_parts, sizeof drive_parts / sizeof drive_parts[0],
          &drive_template },
        { "files-drive-offline", offline_parts, sizeof offline_parts / sizeof offline_parts[0],
          &offline_template },
        { "files-icon", icon_parts, sizeof icon_parts / sizeof icon_parts[0], &icon_template },
        { "files-icon-on", icon_on_parts, sizeof icon_on_parts / sizeof icon_on_parts[0],
          &icon_on_template },
        { "files-bar-read-only", bar_off_parts, sizeof bar_off_parts / sizeof bar_off_parts[0],
          &bar_off_template },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct kui_template t = { sizeof t, list[i].name, list[i].parts, list[i].count };
        int r = kui_template_add(ui, &t, list[i].id);
        if (r < 0)
            return r;
    }
    return 0;
}

/* --------------------------------------------------------- the tool bar -- */

static void tool(kui_ui *ui, const char *key, enum glyph g, uint32_t msg, bool enabled,
                 const char *name, const char *tip, bool checked)
{
    kui_button(ui, "", .key = kui_key(key),
               .template_id = checked ? icon_on_template : icon_template, .image = glyph_image(g),
               .msg = msg, .flags = enabled ? 0 : KUI_DISABLED, .name = name, .tooltip = tip,
               .checked = checked);
}

static void path_bar(kui_ui *ui)
{
    kui_stack(ui, KUI_KEY("path"), .width = KUI_GROW, .height = KUI_FIXED(32),
              .align_y = KUI_CENTER) {
        if (app.address_editing) {
            kui_field(ui, app.address_text, KUI_KEY("address"), .msg = MSG_ADDRESS,
                      .max_length = sizeof app.address_text - 1, .width = KUI_GROW,
                      .height = KUI_FIXED(32), .name = "Folder path",
                      .placeholder = "Type a path, Enter to go there");
        } else {
            static struct crumb crumbs[MAX_CRUMBS];
            const char *labels[MAX_CRUMBS];
            int n = view_crumbs(crumbs, MAX_CRUMBS);
            for (int i = 0; i < n; i++)
                labels[i] = crumbs[i].label;
            kui_row(ui, KUI_KEY("crumbs"), .width = KUI_GROW, .height = KUI_FIXED(32),
                    .align_y = KUI_CENTER, .name = "Path")
                kui_breadcrumb(ui, kui_key("trail"), labels, (uint32_t)n, MSG_CRUMB,
                               MSG_EDIT_PATH);
        }
    }
}

static void tool_bar(kui_ui *ui, int32_t width)
{
    kui_toolbar(ui, KUI_KEY("bar")) {
        tool(ui, "back", GLYPH_BACK, MSG_BACK, history_can(-1), "Back", "Back (Alt+Left)", false);
        tool(ui, "forward", GLYPH_FORWARD, MSG_FORWARD, history_can(1), "Forward",
             "Forward (Alt+Right)", false);
        bool up = app.mode == MODE_FOLDER && !path_is_root(app.list.path) &&
                  strcmp(app.list.path, app.trash_files) != 0;
        tool(ui, "up", GLYPH_UP, MSG_UP, up, "Up", "Up one folder (Alt+Up)", false);
        kui_box(ui, .width = KUI_FIXED(4));
        path_bar(ui);
        kui_box(ui, .width = KUI_FIXED(4));
        int32_t search_w = width >= 760 ? 220 : width >= 560 ? 160 : 110;
        char placeholder[80];
        snprintf(placeholder, sizeof placeholder, "Search %s",
                 app.mode == MODE_COMPUTER ? "Computer" : app.mode == MODE_RECENT ? "Recent"
                 : app.mode == MODE_STARRED ? "Starred"
                 : path_is_root(app.list.path) ? "/" : path_name(app.list.path));
        kui_field(ui, app.search_text, KUI_KEY("search"), .variant = KUI_FIELD_SEARCH,
                  .msg = MSG_SEARCH, .max_length = sizeof app.search_text - 1,
                  .width = KUI_FIXED(search_w), .height = KUI_FIXED(32),
                  .placeholder = placeholder, .name = "Search this folder",
                  .flags = app.mode == MODE_COMPUTER ? KUI_DISABLED : 0);
        bool views = app.mode != MODE_COMPUTER;
        tool(ui, "list", GLYPH_LIST, MSG_VIEW_LIST, views, "List view", "List (Ctrl+1)",
             !app.icons);
        tool(ui, "icons", GLYPH_GRID, MSG_VIEW_ICONS, views, "Icon view", "Icons (Ctrl+2)",
             app.icons);
        tool(ui, "more", GLYPH_MENU, MSG_FOLDER_MENU, app.mode != MODE_COMPUTER, "More",
             "What can be done in this folder", false);
        if (files_standalone())
            tool(ui, "close", GLYPH_CLOSE, MSG_CLOSE, true, "Close", "Close Files (Ctrl+W)",
                 false);
    }
    kui_toolbar_line(ui);
}

/* --------------------------------------------------------- the sidebar -- */

static enum glyph place_glyph(const struct place *p)
{
    switch ((enum place_kind)p->kind) {
    case PLACE_HOME:     return GLYPH_HOME;
    case PLACE_RECENT:   return GLYPH_RECENT;
    case PLACE_STARRED:  return GLYPH_STAR;
    case PLACE_TRASH:    return app.trash_full ? GLYPH_TRASH_FULL : GLYPH_TRASH;
    case PLACE_DRIVES:   return GLYPH_COMPUTER;
    case PLACE_DRIVE:
        if (p->volume >= 0 && p->volume < app.volume_count)
            return volume_glyph(app.volumes[p->volume].kind);
        return GLYPH_DISK;
    case PLACE_BOOKMARK:
    case PLACE_DESKTOP:
        break;
    }
    return GLYPH_FOLDER;
}

/* Does sidebar place `i` get an eject button? Only USB drives do (like
 * GNOME Files and Pear OS): a fixed disk is unmounted from its menu. */
static bool has_eject_button(int i)
{
    const struct place *p = &app.places[i];
    return p->kind == PLACE_DRIVE && p->volume >= 0 && p->volume < app.volume_count &&
           drive_action_for(&app.volumes[p->volume], app.is_root) == DRIVE_EJECT;
}

/* An offline drive's second line: "usb0p1  ·  FAT32  ·  7.5 GB". */
static void offline_detail(const struct volume *v, char *out, size_t size)
{
    char bytes[32] = "";
    if (v->bytes > 0)
        format_bytes_short(v->bytes, bytes, sizeof bytes);
    snprintf(out, size, "%s  \xC2\xB7  %s%s%s", v->device, v->fs_kind,
             bytes[0] != '\0' ? "  \xC2\xB7  " : "", bytes);
}

static void drive_item(kui_ui *ui, int i, bool here, bool drop)
{
    const struct place *p = &app.places[i];
    const struct volume *v = &app.volumes[p->volume];
    static char tips[MAX_PLACES][128];
    kui_row(ui, KUI_KEY_N("drive", (uint64_t)i), .width = KUI_GROW, .gap = 2,
            .align_y = KUI_CENTER) {
        if (v->offline) {
            snprintf(tips[i], sizeof tips[i], "%s - click to mount it",
                     v->ejected ? "Ejected" : "Not mounted");
            char detail[96];
            offline_detail(v, detail, sizeof detail);
            kui_nav(ui, p->label, .key = kui_key_n("place", (uint64_t)i),
                    .template_id = offline_template, .image = glyph_image(place_glyph(p)),
                    .detail = v->ejected ? "Ejected" : "Not mounted", .msg = MSG_PLACE,
                    .value = i, .width = KUI_GROW, .flags = KUI_ASKS_MENU,
                    .tooltip = tips[i], .name = p->label);
            (void)detail;
        } else {
            char usage[96];
            volume_usage_text(&v->fs, usage, sizeof usage);
            snprintf(tips[i], sizeof tips[i], "%s  \xC2\xB7  %s  \xC2\xB7  %s", usage, v->path,
                     v->fs.type);
            uint32_t permille = v->fs.total_bytes > 0
                              ? usage_permille(v->fs.total_bytes, v->fs.free_bytes) : 0;
            kui_nav(ui, p->label, .key = kui_key_n("place", (uint64_t)i),
                    .template_id = drive_template, .image = glyph_image(place_glyph(p)),
                    .min = 0, .max = 1000, .value = (int32_t)permille, .msg = MSG_PLACE,
                    .checked = here, .width = KUI_GROW, .flags = KUI_ASKS_MENU,
                    .tooltip = tips[i], .name = p->label,
                    .border = drop ? KUI_TOKEN(KUI_C_ACCENT) : (struct kui_color){ 0 });
        }
        if (has_eject_button(i)) {
            static char eject_names[MAX_PLACES][96];
            snprintf(eject_names[i], sizeof eject_names[i], "Eject %s", p->label);
            kui_button(ui, "", KUI_KEY("eject"), .template_id = icon_template,
                       .image = glyph_image(GLYPH_EJECT), .msg = MSG_EJECT, .value = i,
                       .name = eject_names[i], .tooltip = "Eject: safe to remove");
        }
    }
}

static void sidebar(kui_ui *ui)
{
    int here = current_place();
    kui_row(ui, KUI_KEY("side"), .width = KUI_FIXED(SIDEBAR_W), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_scroll(ui, KUI_KEY("places"), .width = KUI_GROW, .height = KUI_GROW, .gap = 2,
                   .pad = { .left = 8, .right = 7, .top = 10, .bottom = 8 },
                   .name = "Places") {
            for (int i = 0; i < app.place_count; i++) {
                const struct place *p = &app.places[i];
                bool drop = app.drop.kind == TARGET_PLACE && app.drop.index == i;
                if (p->kind == PLACE_DRIVES) {
                    /* a thin line, then the heading (it opens the Computer page) */
                    kui_column(ui, KUI_KEY("line"), .height = KUI_FIXED(13), .width = KUI_GROW,
                               .pad = { .top = 6, .bottom = 6, .left = 4, .right = 4 }) {
                        kui_separator(ui);
                    }
                }
                if (p->kind == PLACE_DRIVE && p->volume >= 0 && p->volume < app.volume_count) {
                    drive_item(ui, i, i == here, drop);
                    continue;
                }
                kui_nav(ui, p->label, .key = kui_key_n("place", (uint64_t)i),
                        .template_id = nav_template, .image = glyph_image(place_glyph(p)),
                        .msg = MSG_PLACE, .value = i, .checked = i == here, .width = KUI_GROW,
                        .flags = KUI_ASKS_MENU, .name = p->label,
                        .tooltip = p->kind == PLACE_DRIVES ? "All drives: the Computer page"
                                                           : NULL,
                        .border = drop ? KUI_TOKEN(KUI_C_ACCENT) : (struct kui_color){ 0 });
            }
        }
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
    }
}

/* ------------------------------------------------------------ the list -- */

/* The third column's heading and text: the type - or, in the Trash,
 * where it came from; in Recent and Starred, the folder it is in. */
static const char *third_column_title(void)
{
    if (app.in_trash)
        return "Original location";
    if (app.list.virtual_view)
        return "Location";
    return "Type";
}

/*
 * In the Trash, the "Original location" of an item is in a file of its
 * own (trash.c): reading it for every row at every frame would read a
 * file per row each time. So the answers are kept here, by name, in a
 * small table - the rows on screen fit easily - and forgotten when the
 * listing changes.
 */
#define ORIGIN_SLOTS 64
static struct {
    bool valid;
    char name[FILE_NAME_MAX];
    char folder[FILE_PATH_MAX];
} origins[ORIGIN_SLOTS];

void view_listing_changed(void)
{
    for (int i = 0; i < ORIGIN_SLOTS; i++)
        origins[i].valid = false;
}

static void trash_origin_folder(const char *name, char *out, size_t size)
{
    uint32_t h = 2166136261u;                   /* FNV-1a */
    for (const char *c = name; *c != '\0'; c++)
        h = (h ^ (uint8_t)*c) * 16777619u;
    unsigned slot = h % ORIGIN_SLOTS;
    if (!origins[slot].valid || strcmp(origins[slot].name, name) != 0) {
        char origin[FILE_PATH_MAX];
        origins[slot].valid = true;
        strlcpy(origins[slot].name, name, sizeof origins[slot].name);
        if (!app.scene && trash_origin(app.trash, name, origin) == 0)
            path_parent(origin, origins[slot].folder);
        else
            origins[slot].folder[0] = '\0';
    }
    strlcpy(out, origins[slot].folder, size);
}

static void third_column_text(const struct item *it, char *out, size_t size)
{
    char path[FILE_PATH_MAX];
    if (app.in_trash) {
        if (strcmp(app.list.path, app.trash_files) == 0)
            trash_origin_folder(item_name(&app.list, it), out, size);
        else
            strlcpy(out, "", size);
        return;
    }
    if (app.list.virtual_view && item_path(&app.list, it, path) == 0) {
        path_parent(path, out);
        return;
    }
    item_type_text(&app.list, it, out, size);
}

/* The columns' widths for a list `avail` points wide: the fixed ones are
 * dropped, right to left in importance, when it is too narrow; the name
 * takes what is left. */
static void column_widths(int32_t avail, int32_t w[COL_COUNT])
{
    int32_t fixed[COL_COUNT] = { 0, 140, 150, 90 };
    if (avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE] < 180)
        fixed[COL_DATE] = 0;
    if (avail - fixed[COL_TYPE] - fixed[COL_SIZE] < 180)
        fixed[COL_TYPE] = 0;
    if (avail - fixed[COL_SIZE] < 140)
        fixed[COL_SIZE] = 0;
    for (int c = 0; c < COL_COUNT; c++)
        w[c] = fixed[c];
    w[COL_NAME] = avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE];
    if (w[COL_NAME] < 60)
        w[COL_NAME] = 60;
}

static void headings(kui_ui *ui, const int32_t w[COL_COUNT])
{
    static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
    const char *titles[COL_COUNT] = { "Name", "Modified", third_column_title(), "Size" };
    bool sortable = app.mode != MODE_RECENT;    /* Recent stays newest first */
    kui_row(ui, KUI_KEY("heads"), .width = KUI_GROW,
            .height = KUI_SIZED(KUI_S_HEADER_HEIGHT), .pad = { .left = 8, .right = 20 }) {
        for (int c = 0; c < COL_COUNT; c++) {
            if (w[c] <= 0)
                continue;
            bool sorted = sortable && app.sort == keys[c];
            kui_header(ui, titles[c], KUI_KEY_N("head", (uint64_t)c),
                       .width = c == COL_NAME ? KUI_GROW : KUI_FIXED(w[c]), .height = KUI_GROW,
                       .checked = sorted, .variant = sorted && app.descending ? 1 : 0,
                       .msg = MSG_HEAD, .value = c, .flags = sortable ? 0 : KUI_DISABLED,
                       .text_align = c == COL_SIZE ? KUI_END : KUI_START,
                       .tooltip = sortable ? "Sort by this; again to reverse"
                                           : "Recent files stay newest first");
        }
    }
    kui_separator(ui);
}

/* A shortcut's mark over the icon just drawn in a stack of `icon`
 * pixels: the white tile and the accent arrow at its bottom left
 * (shortcut_badge.c draws both; the owner's look "A"). */
void shortcut_badge(kui_ui *ui, int32_t icon)
{
    int32_t b = SHORTCUT_BADGE_PX(icon);
    kui_column(ui, KUI_KEY("badge-place"), .width = KUI_GROW, .height = KUI_GROW,
               .align_y = KUI_END)
        kui_stack(ui, KUI_KEY("badge"), .width = KUI_FIXED(b), .height = KUI_FIXED(b),
                  .name = "Shortcut") {
            kui_image(ui, KUI_KEY("tile"), .image = glyph_image(GLYPH_SHORTCUT_TILE),
                      .width = KUI_FIXED(b), .height = KUI_FIXED(b),
                      .color = KUI_ARGB(0xFFFFFFFFu));
            kui_image(ui, KUI_KEY("arrow"), .image = glyph_image(GLYPH_SHORTCUT_ARROW),
                      .width = KUI_FIXED(b), .height = KUI_FIXED(b),
                      .color = KUI_TOKEN(KUI_C_ACCENT));
        }
}


static void row(kui_ui *ui, long i, const int32_t w[COL_COUNT])
{
    const struct item *it = &app.list.items[i];
    const char *name = item_name(&app.list, it);
    char shown[FILE_NAME_MAX];
    if (it->kind == KIND_SHORTCUT) {    /* "Projects", not "Projects.kshortcut" */
        shortcut_display_name(name, shown, sizeof shown);
        name = shown;
    }
    char path[FILE_PATH_MAX], buffer[FILE_PATH_MAX];
    bool starred = item_path(&app.list, it, path) == 0 && is_starred(path);
    bool drop = app.drop.kind == TARGET_ITEM && app.drop.index == i;
    enum kui_color_token ink = item_is_hidden(&app.list, it) ? KUI_C_TEXT_3 : KUI_C_TEXT;
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", (uint64_t)i), .checked = it->selected,
             .name = name, .align_y = KUI_CENTER) {
        kui_row(ui, KUI_KEY("cells"), .width = KUI_GROW, .height = KUI_GROW, .gap = 0,
                .align_y = KUI_CENTER, .pad = { .left = 10, .right = 12 },
                .border = drop ? KUI_TOKEN(KUI_C_ACCENT) : (struct kui_color){ 0 }, .radius = drop ? 6 : 0) {
            kui_stack(ui, KUI_KEY("picture"), .width = KUI_FIXED(16), .height = KUI_FIXED(16)) {
                kui_image(ui, KUI_KEY("icon"), .image = icon(icon_for_kind(item_icon_kind(it))),
                          .width = KUI_FIXED(16), .height = KUI_FIXED(16));
                if (it->kind == KIND_SHORTCUT)
                    shortcut_badge(ui, 16);
            }
            kui_box(ui, .width = KUI_FIXED(10));
            kui_row(ui, KUI_KEY("name"), .width = KUI_GROW, .height = KUI_GROW, .gap = 6,
                    .align_y = KUI_CENTER) {
                kui_text(ui, name, KUI_KEY("text"), .height = KUI_GROW, .flags = KUI_CLIP,
                         .color = KUI_TOKEN(ink));
                if (starred)
                    kui_image(ui, KUI_KEY("star"), .image = glyph_image(GLYPH_STAR_FILLED),
                              .width = KUI_FIXED(12), .height = KUI_FIXED(12),
                              .color = KUI_TOKEN(KUI_C_WARNING), .name = "Starred");
            }
            if (w[COL_DATE] > 0) {
                format_date(it->modified, buffer, sizeof buffer);
                kui_text(ui, buffer, KUI_KEY("date"), .width = KUI_FIXED(w[COL_DATE]),
                         .height = KUI_GROW, .pad = { .left = 8 }, .flags = KUI_CLIP,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            if (w[COL_TYPE] > 0) {
                third_column_text(it, buffer, sizeof buffer);
                kui_text(ui, buffer, KUI_KEY("type"), .width = KUI_FIXED(w[COL_TYPE]),
                         .height = KUI_GROW, .pad = { .left = 8 }, .flags = KUI_CLIP,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            if (w[COL_SIZE] > 0) {
                buffer[0] = '\0';
                if (it->kind != KIND_FOLDER)
                    format_size(it->size, buffer, sizeof buffer);
                kui_text(ui, buffer, KUI_KEY("size"), .width = KUI_FIXED(w[COL_SIZE] - 12),
                         .height = KUI_GROW, .text_align = KUI_END, .flags = KUI_CLIP,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
    }
}

/* One icon of the icon view: the picture, and its name under it (two
 * lines at most). */
static void cell(kui_ui *ui, long i)
{
    const struct item *it = &app.list.items[i];
    const char *name = item_name(&app.list, it);
    char shown[FILE_NAME_MAX];
    if (it->kind == KIND_SHORTCUT) {    /* "Projects", not "Projects.kshortcut" */
        shortcut_display_name(name, shown, sizeof shown);
        name = shown;
    }
    char path[FILE_PATH_MAX];
    bool starred = item_path(&app.list, it, path) == 0 && is_starred(path);
    bool drop = app.drop.kind == TARGET_ITEM && app.drop.index == i;
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", (uint64_t)i), .checked = it->selected,
             .name = name) {
        kui_column(ui, KUI_KEY("cell"), .width = KUI_GROW, .height = KUI_GROW, .gap = 6,
                   .align_x = KUI_CENTER, .pad = { .top = 10, .left = 6, .right = 6 },
                   .border = drop ? KUI_TOKEN(KUI_C_ACCENT) : (struct kui_color){ 0 }, .radius = drop ? 8 : 0) {
            kui_stack(ui, KUI_KEY("picture"), .width = KUI_FIXED(48), .height = KUI_FIXED(48)) {
                kui_image(ui, KUI_KEY("icon"),
                          .image = icon_big(icon_for_kind(item_icon_kind(it))),
                          .width = KUI_FIXED(48), .height = KUI_FIXED(48));
                if (it->kind == KIND_SHORTCUT)
                    shortcut_badge(ui, 48);
                if (starred)
                    kui_row(ui, KUI_KEY("star-place"), .width = KUI_GROW, .align_x = KUI_END)
                        kui_image(ui, KUI_KEY("star"), .image = glyph_image(GLYPH_STAR_FILLED),
                                  .width = KUI_FIXED(13), .height = KUI_FIXED(13),
                                  .color = KUI_TOKEN(KUI_C_WARNING), .name = "Starred");
            }
            kui_text(ui, name, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                     .text_align = KUI_CENTER, .flags = KUI_WRAP | KUI_CLIP,
                     .color = KUI_TOKEN(item_is_hidden(&app.list, it) ? KUI_C_TEXT_3
                                                                       : KUI_C_TEXT));
        }
    }
}

/* A big faint symbol and a sentence, for an empty folder or page (kui's
 * empty page, with the place's own symbol as a shape in the empty-page
 * grey). */
static void empty_note(kui_ui *ui)
{
    enum glyph g = GLYPH_FOLDER;
    const char *title = "This folder is empty", *hint = "";
    char text[sizeof app.search_text + 40];
    if (app.search_text[0] != '\0') {
        g = GLYPH_SEARCH;
        snprintf(text, sizeof text, "Nothing here matches \"%s\"", app.search_text);
        title = text;
        hint = "Esc in the search field shows everything again.";
    } else if (app.loading) {
        title = "Reading the folder ...";
        hint = "Esc stops.";
    } else if (app.mode == MODE_RECENT) {
        g = GLYPH_RECENT;
        title = "No recent files";
        hint = "Files you open in Files or Notepad show up here.";
    } else if (app.mode == MODE_STARRED) {
        g = GLYPH_STAR;
        title = "Nothing starred yet";
        hint = "Right-click a file or folder and choose Star to find it here.";
    } else if (app.in_trash) {
        g = GLYPH_TRASH;
        title = "The Trash is empty";
        hint = "What you delete waits here until you empty the Trash.";
    }
    /* A right-click here (or the Menu key) asks for the folder's menu, as
     * the list's empty room does. */
    kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
               .align_x = KUI_CENTER, .name = title, .msg = MSG_LIST, .value = -1,
               .flags = KUI_ASKS_MENU) {
        kui_box(ui, KUI_KEY("above"), .height = KUI_GROW_BY(1), .width = KUI_FIXED(1));
        kui_column(ui, KUI_KEY("note"), .width = KUI_GROW, .align_x = KUI_CENTER, .gap = 6,
                   .pad = { .left = 20, .right = 20 }) {
            kui_image(ui, KUI_KEY("sign"), .image = glyph_image(g), .width = KUI_FIXED(56),
                      .height = KUI_FIXED(56), .color = KUI_TOKEN(KUI_C_EMPTY_GLYPH));
            kui_box(ui, KUI_KEY("gap"), .height = KUI_FIXED(8), .width = KUI_FIXED(1));
            kui_text(ui, title, KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE),
                     .color = KUI_TOKEN(KUI_C_TEXT_2), .text_align = KUI_CENTER,
                     .width = KUI_GROW, .flags = KUI_WRAP);
            if (hint[0] != '\0')
                kui_text(ui, hint, KUI_KEY("hint"), .color = KUI_TOKEN(KUI_C_TEXT_3),
                         .text_align = KUI_CENTER, .width = KUI_GROW, .flags = KUI_WRAP);
        }
        kui_box(ui, KUI_KEY("below"), .height = KUI_GROW_BY(2), .width = KUI_FIXED(1));
    }
}

/* The items described in the last frame - the only ones kui laid out,
 * so the only ones a drop can land on (view_target_at). */
static struct kui_range shown_items;

static void folder_list(kui_ui *ui, int32_t width)
{
    int32_t w[COL_COUNT];
    column_widths(width - 16 - 20, w);  /* the list's padding, the name's own */
    if (!app.icons)
        headings(ui, w);
    if (app.list.count == 0) {
        empty_note(ui);
        return;
    }
    struct kui_range in;
    long focus = app.focus >= 0 && app.focus < (long)app.list.count ? app.focus : 0;
    const char *name = app.mode == MODE_RECENT ? "Recent files"
                     : app.mode == MODE_STARRED ? "Starred" : "Items in this folder";
    if (app.icons) {
        kui_list(ui, in, KUI_KEY("list"), .variant = KUI_LIST_TILES, .width = KUI_GROW,
                 .height = KUI_GROW, .count = (uint32_t)app.list.count, .item_width = CELL_W,
                 .item_height = CELL_H, .gap = 4, .value = (int32_t)focus, .msg = MSG_LIST,
                 .flags = KUI_MULTI | KUI_DRAG_ITEMS, .pad = KUI_EDGES(8), .name = name)
            for (uint32_t i = in.first; i < in.first + in.count && i < app.list.count; i++)
                cell(ui, (long)i);
        shown_items = in;
        return;
    }
    kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW,
             .count = (uint32_t)app.list.count, .item_height = ROW_H, .value = (int32_t)focus,
             .msg = MSG_LIST, .flags = KUI_MULTI | KUI_DRAG_ITEMS,
             .pad = { .left = 8, .right = 8, .top = 2, .bottom = 4 }, .name = name)
        for (uint32_t i = in.first; i < in.first + in.count && i < app.list.count; i++)
            row(ui, (long)i, w);
    shown_items = in;
}

/* The Computer page: a card per volume, with a bar and the numbers. */
static void computer(kui_ui *ui)
{
    kui_text(ui, "Drives", KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE),
             .width = KUI_GROW, .pad = { .left = 22, .top = 16, .bottom = 6 });
    if (app.volume_count == 0) {
        kui_text(ui, "No volumes could be read.", KUI_KEY("none"), .width = KUI_GROW,
                 .pad = { .left = 22, .top = 12 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
        return;
    }
    struct kui_range in;
    int focus = app.card_focus >= 0 && app.card_focus < app.volume_count ? app.card_focus : 0;
    kui_list(ui, in, KUI_KEY("cards"), .variant = KUI_LIST_TILES, .width = KUI_GROW,
             .height = KUI_GROW, .count = (uint32_t)app.volume_count, .item_width = CARD_W,
             .item_height = CARD_H, .gap = 16, .value = focus, .msg = MSG_CARDS,
             .pad = { .left = 22, .right = 22, .top = 8, .bottom = 8 }, .name = "Drives")
        for (uint32_t i = in.first; i < in.first + in.count && i < (uint32_t)app.volume_count;
             i++) {
            const struct volume *v = &app.volumes[i];
            char detail[128], usage[96];
            if (v->offline) {
                offline_detail(v, detail, sizeof detail);
                strlcpy(usage, v->ejected ? "Ejected - open to mount it again"
                                          : "Not mounted - open to mount it", sizeof usage);
            } else {
                snprintf(detail, sizeof detail, "%s  \xC2\xB7  %s  \xC2\xB7  %s",
                         volume_kind_text(v->kind), v->path, v->fs.type);
                volume_usage_text(&v->fs, usage, sizeof usage);
            }
            enum kui_color_token ink = v->offline ? KUI_C_TEXT_3 : KUI_C_TEXT;
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", i), .checked = (int)i == focus,
                     .name = v->name) {
                kui_row(ui, KUI_KEY("card"), .width = KUI_GROW, .height = KUI_GROW, .gap = 14,
                        .pad = { .left = 14, .right = 14, .top = 14, .bottom = 12 },
                        .background = KUI_TOKEN(KUI_C_CARD),
                        /* the chosen one outlined (Enter opens it) */
                        .border = KUI_TOKEN((int)i == focus ? KUI_C_ACCENT : KUI_C_CARD_BORDER),
                        .radius = 10) {
                    kui_stack(ui, KUI_KEY("sign"), .width = KUI_FIXED(40), .height = KUI_FIXED(40),
                              .radius = 20, .background = KUI_TOKEN(KUI_C_HOVER),
                              .align_x = KUI_CENTER, .align_y = KUI_CENTER)
                        kui_image(ui, KUI_KEY("glyph"), .image = glyph_image(volume_glyph(v->kind)),
                                  .width = KUI_FIXED(24), .height = KUI_FIXED(24),
                                  .color = KUI_TOKEN(ink));
                    kui_column(ui, KUI_KEY("texts"), .width = KUI_GROW, .gap = 4) {
                        kui_text(ui, v->name, KUI_KEY("name"), .width = KUI_GROW,
                                 .font = KUI_FONT(KUI_F_STRONG), .flags = KUI_CLIP,
                                 .color = KUI_TOKEN(ink));
                        kui_text(ui, detail, KUI_KEY("detail"), .width = KUI_GROW,
                                 .font = KUI_FONT(KUI_F_CAPTION), .flags = KUI_CLIP,
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                        if (!v->offline && v->fs.total_bytes > 0) {
                            kui_box(ui, .height = KUI_FIXED(4));
                            kui_progress(ui, KUI_KEY("used"), .width = KUI_GROW, .min = 0,
                                         .max = 1000,
                                         .value = (int32_t)usage_permille(v->fs.total_bytes,
                                                                          v->fs.free_bytes),
                                         /* read-only: full is no warning, and grey */
                                         .warn_at = v->fs.read_only ? 0 : 900,
                                         .danger_at = v->fs.read_only ? 0 : 970,
                                         .template_id = v->fs.read_only ? bar_off_template
                                                                        : 0,
                                         .name = "Used");
                        }
                        kui_text(ui, usage, KUI_KEY("usage"), .width = KUI_GROW,
                                 .font = KUI_FONT(KUI_F_CAPTION), .flags = KUI_CLIP,
                                 .color = KUI_TOKEN(KUI_C_TEXT_2));
                    }
                }
            }
        }
}

/* ------------------------------------------------------- the status bar -- */

static void status_bar(kui_ui *ui)
{
    char text[200];
    enum kui_color_token ink = KUI_C_TEXT_2;
    if (app.status[0] != '\0') {
        strlcpy(text, app.status, sizeof text);
        ink = app.status_is_error ? KUI_C_DANGER : KUI_C_TEXT;
    } else if (app.mode == MODE_COMPUTER) {
        snprintf(text, sizeof text, "%d volume%s", app.volume_count,
                 app.volume_count == 1 ? "" : "s");
    } else {
        size_t n = app.list.count;
        size_t k = (size_t)snprintf(text, sizeof text, "%lu item%s", (unsigned long)n,
                                    n == 1 ? "" : "s");
        if (app.selected > 0 && k < sizeof text) {
            /* The size counts the selected FILES (a folder's size would
             * need walking all of it). */
            k += (size_t)snprintf(text + k, sizeof text - k, ", %lu selected",
                                  (unsigned long)app.selected);
            if (app.selected_bytes > 0 && k < sizeof text) {
                char size[32];
                format_size(app.selected_bytes, size, sizeof size);
                snprintf(text + k, sizeof text - k, " (%s)", size);
            }
        }
        if (app.search_text[0] != '\0' && strlen(text) + 24 < sizeof text)
            strlcpy(text + strlen(text), "  \xC2\xB7  filtered", sizeof text - strlen(text));
    }
    kui_separator(ui);
    kui_statusbar(ui, KUI_KEY("status")) {
        kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_CLIP,
                 .color = KUI_TOKEN(ink), .name = "Status");
        if (app.mode == MODE_FOLDER && app.volume >= 0 && app.volume < app.volume_count) {
            const struct fs_info *fs = &app.volumes[app.volume].fs;
            if (fs->read_only) {
                kui_image(ui, KUI_KEY("lock"), .image = glyph_image(GLYPH_LOCK),
                          .width = KUI_FIXED(13), .height = KUI_FIXED(13),
                          .color = KUI_TOKEN(KUI_C_TEXT_3));
                kui_text(ui, "Read-only", KUI_KEY("room"), .color = KUI_TOKEN(KUI_C_TEXT_3));
            } else if (fs->total_bytes > 0) {
                char free_text[32], room[48];
                format_bytes_short(fs->free_bytes, free_text, sizeof free_text);
                snprintf(room, sizeof room, "%s free", free_text);
                kui_stack(ui, KUI_KEY("bar"), .width = KUI_FIXED(56), .align_y = KUI_CENTER)
                    kui_progress(ui, KUI_KEY("used"), .width = KUI_FIXED(56), .min = 0,
                                 .max = 1000,
                                 .value = (int32_t)usage_permille(fs->total_bytes,
                                                                  fs->free_bytes),
                                 .warn_at = 900, .danger_at = 970, .name = "Used");
                kui_text(ui, room, KUI_KEY("room"), .color = KUI_TOKEN(KUI_C_TEXT_3),
                         .name = "Free space");
            }
        }
    }
}

/* --------------------------------------------------- the window commands -- */

/* What the window can do, named for agents (the meaning tree's commands):
 * the same as the menus' items, without a key of their own - the keys
 * are update's (MSG_KEYS), as they were. Those an agent may not do are
 * KUI_PERSON_ONLY: kui refuses them, saying why. */
static void commands(kui_ui *ui)
{
    static const enum command list[] = {
        CMD_NEW_FOLDER, CMD_NEW_FILE, CMD_PASTE, CMD_REFRESH, CMD_SELECT_ALL,
        CMD_INVERT_SELECTION, CMD_COPY, CMD_CUT, CMD_RENAME, CMD_STAR, CMD_TRASH,
        CMD_DELETE, CMD_RESTORE, CMD_EMPTY_TRASH, CMD_OPEN, CMD_PROPERTIES, CMD_TERMINAL,
        CMD_COPY_PATH, CMD_UNDO, CMD_REDO, CMD_CREATE_SHORTCUT, CMD_SHORTCUT_DESKTOP,
        CMD_SHORTCUT_TARGET, CMD_PASTE_INTO,
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        enum command c = list[i];
        const char *name = command_label(c);
        kui_command(ui, KUI_KEY_N("cmd", (uint64_t)c), .name = name, .msg = MSG_COMMAND,
                    .value = (int32_t)c,
                    .flags = (command_enabled(c) ? 0 : KUI_DISABLED) |
                             (command_person_only(c) ? KUI_PERSON_ONLY : 0));
    }
}

/* ---------------------------------------------------------- the window -- */

void files_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    icons_init(kui_scale(ui));          /* nothing to do unless the scale changed */
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    bool side = w >= 600;
    kui_row(ui, KUI_KEY("files"), .width = KUI_GROW, .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_WINDOW), .name = "Files") {
        commands(ui);
        if (side)
            sidebar(ui);
        int32_t content_w = side ? w - SIDEBAR_W : w;
        kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
            tool_bar(ui, content_w);
            kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = { .top = app.mode == MODE_COMPUTER || app.icons ? 0 : 4 }) {
                shown_items.count = 0;      /* until folder_list says */
                if (app.mode == MODE_COMPUTER)
                    computer(ui);
                else
                    folder_list(ui, content_w);
            }
            status_bar(ui);
        }
    }
    menu_view(ui);
    dialog_view(ui);
}

/* ---------------------------------------------------- where things are -- */

static bool inside(kui_ui *ui, kui_id id, int32_t x, int32_t y)
{
    struct gfx_rect r;
    return kui_rect_of(ui, id, &r) && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

struct target view_target_at(kui_ui *ui, int32_t x, int32_t y)
{
    struct target t = { TARGET_NONE, 0 };
    for (int i = 0; i < app.place_count; i++)
        if (inside(ui, view_place_id(i), x, y)) {
            t.kind = TARGET_PLACE;
            t.index = i;
            return t;
        }
    if (app.mode == MODE_COMPUTER)
        return t;
    kui_id page = kui_child_id(main_id(), kui_key("page"));
    if (!inside(ui, page, x, y))
        return t;
    /* Only the items in sight: kui laid out those and no others (audit 18
     * F2: every item of a 100 000-entry folder was looked up per pointer
     * move of a drag). */
    size_t first = shown_items.first;
    size_t end = first + shown_items.count;
    if (end > app.list.count)
        end = app.list.count;
    for (size_t i = first; i < end; i++) {
        struct gfx_rect r;
        if (!kui_rect_of(ui, view_item_id((long)i), &r))
            continue;
        if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) {
            t.kind = TARGET_ITEM;
            t.index = (long)i;
            return t;
        }
    }
    t.kind = TARGET_FOLDER;
    return t;
}
