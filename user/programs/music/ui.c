/*
 * ui.c - Music's window on Kovalen UI (TK7): the view of `app`, described
 * again after every message (main.c is the update).
 *
 *   +----------+--------------------------------------------+
 *   | (o) Music|  Songs                     [> Play all] [x Shuffle]
 *   | [search] |  #  Title        Artist    Album  Year Time |
 *   | Songs    |  1  ...                                     |
 *   | Albums   |                                             |
 *   | Artists  |  (or the tiles of albums, artists, folders) |
 *   | Folders  |                                             |
 *   | Queue  6 |                                             |
 *   | LIBRARY  |                                             |
 *   +----------+--------------------------------------------+
 *   | [cover] Title     (shuffle) |< (>) >| (repeat)   vis  vol |
 *   |         Artist    0:42 ======o--------- 3:07             |
 *   +-------------------------------------------------------+
 *
 * The sizes are the window's before kui (music.h); the controls are kui's
 * own in the decided look (docs/DEFAULT_LOOK.md): the search box, the
 * sidebar's views (nav items with Music's icons, through a template made
 * from the built-in one), the buttons, the column headers, the list's rows
 * and tiles, the sliders, the info bar, the menus and the dialogs. Music
 * paints only what no element is (art.c): covers, the playing mark, the
 * visualiser, and the bar's round transport buttons.
 *
 * Only the rows and tiles in sight are described (kui_list), so a library
 * of 20 000 songs is described as fast as one of 20. Each element has a
 * name for the meaning tree, and the state agents read (what plays, where
 * in it, the queue) is in those names and values; agents act through the
 * same elements (kui_act), never around them.
 */
#include "music.h"
#include "kui_textgrow.h"

/* A button's fixed width, grown with the text size (K583). */
#define GROWN(label, points) KUI_FIXED(kui_text_grown(ui, KUI_F_BODY, (label), (points)))

#define ROWS_SHOWN   256            /* rows or tiles a frame can show         */
#define TABLE_X      12             /* the table's left, in the main area     */

static const char *const view_names[VIEW_COUNT] = { "Songs", "Albums", "Artists", "Folders",
                                                    "Queue", "Playlists" };
static const char *const column_names[COL_COUNT] = { "#", "Title", "Artist", "Album", "Year",
                                                     "Time", "Format" };

/* ------------------------------------------------------------- the ids -- */

static kui_id root_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("music"));
}

static kui_id main_id(void)
{
    kui_id body = kui_child_id(root_id(), kui_key("body"));
    return kui_child_id(kui_child_id(body, kui_key("top")), kui_key("main"));
}

kui_id ui_list_id(void)
{
    return kui_child_id(main_id(), kui_key_n("list", app.list_generation));
}

kui_id ui_search_id(void)
{
    kui_id body = kui_child_id(root_id(), kui_key("body"));
    kui_id side = kui_child_id(kui_child_id(body, kui_key("top")), kui_key("side"));
    return kui_child_id(kui_child_id(side, kui_key("find")), kui_key("search"));
}

/* The sidebar's item for a view (what a click or an agent presses). */
kui_id ui_view_id(int view)
{
    kui_id body = kui_child_id(root_id(), kui_key("body"));
    kui_id side = kui_child_id(kui_child_id(body, kui_key("top")), kui_key("side"));
    return kui_child_id(kui_child_id(side, kui_key("views")), kui_key_n("view", (uint64_t)view));
}

kui_id ui_bar_id(const char *key)
{
    kui_id body = kui_child_id(root_id(), kui_key("body"));
    kui_id bar = kui_child_id(body, kui_key("bar"));
    if (strcmp(key, "seek") == 0 || strcmp(key, "play") == 0 || strcmp(key, "shuffle") == 0 ||
        strcmp(key, "prev") == 0 || strcmp(key, "next") == 0 || strcmp(key, "repeat") == 0) {
        kui_id mid = kui_child_id(bar, kui_key("middle"));
        if (strcmp(key, "seek") == 0)
            return kui_child_id(kui_child_id(mid, kui_key("times")), kui_key("seek"));
        return kui_child_id(kui_child_id(mid, kui_key("buttons")), kui_key(key));
    }
    if (strcmp(key, "now") == 0)
        return kui_child_id(kui_child_id(bar, kui_key("left")), kui_key("now"));
    return kui_child_id(kui_child_id(bar, kui_key("right")), kui_key(key));
}

/* ---------------------------------------------------------- templates -- */

static uint32_t nav_template, primary_icon_template, normal_icon_template;

/* The icon in the colour of the text beside it (white on the accent). */
static const struct kui_setter nav_icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_setter nav_count_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_3),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_setter primary_icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_COLOR, KUI_V_TOKEN_ALPHA, KUI_C_ON_ACCENT | 0x90u << 16),
};
static const struct kui_setter normal_icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};

/* The sidebar's view: kui's nav item, with Music's 18-point icon before
 * the label (its .image) and the queue's length after it (its .detail). */
static int add_nav_template(kui_ui *ui)
{
    const struct kui_template *base = kui_template_builtin(KUI_NAV, 0);
    if (base == NULL || base->part_count != 2 || base->parts[1].kind != KUI_TEXT)
        return -EINVAL;
    struct kui_part parts[5];
    parts[0] = base->parts[0];                  /* the face: kui's look */
    parts[1] = (struct kui_part){
        .kind = KUI_ROW, .depth = 1,
        .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW,
                   .gap = 12, .align_y = KUI_CENTER },
    };
    parts[2] = (struct kui_part){
        .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE,
        .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(18),
                   .height = KUI_FIXED(18) },
        .setters = nav_icon_ink, .setter_count = 2,
    };
    parts[3] = base->parts[1];                  /* the label, as kui draws it */
    parts[3].depth = 2;
    parts[4] = (struct kui_part){
        .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_DETAIL,
        .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(50),
                   .height = KUI_GROW, .pad = { .right = 0 },
                   .font = KUI_FONT(KUI_F_CAPTION), .text_align = KUI_END },
        .setters = nav_count_ink, .setter_count = 2,
    };
    struct kui_template t = { sizeof t, "music-nav", parts, 5 };
    return kui_template_add(ui, &t, &nav_template);
}

/* A button with an icon before its label (Play all, Shuffle): kui's face
 * and label, the two centred in a row. */
static int add_icon_button_template(kui_ui *ui, uint8_t variant, const char *name,
                                    const struct kui_setter *ink, int32_t icon, int32_t left,
                                    uint32_t *id)
{
    const struct kui_template *base = kui_template_builtin(KUI_BUTTON, variant);
    if (base == NULL || base->part_count != 2 || base->parts[1].kind != KUI_TEXT)
        return -EINVAL;
    struct kui_part parts[3];
    parts[0] = base->parts[0];
    parts[0].kind = KUI_ROW;
    parts[0].props.gap = 6;                     /* as before kui: the icon at the */
    parts[0].props.pad.left = (uint16_t)left;    /* left, the label 6 after it     */
    parts[0].props.align_x = KUI_START;
    parts[0].props.align_y = KUI_CENTER;
    parts[1] = (struct kui_part){
        .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
        .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(icon),
                   .height = KUI_FIXED(icon) },
        .setters = ink, .setter_count = 2,
    };
    parts[2] = base->parts[1];
    parts[2].props.width = (struct kui_length){ 0 };    /* as wide as the label */
    struct kui_template t = { sizeof t, name, parts, 3 };
    return kui_template_add(ui, &t, id);
}

int ui_setup(kui_ui *ui)
{
    int err = add_nav_template(ui);
    if (err == 0)
        err = add_icon_button_template(ui, KUI_BUTTON_PRIMARY, "music-primary-icon",
                                       primary_icon_ink, 16, 14, &primary_icon_template);
    if (err == 0)
        err = add_icon_button_template(ui, KUI_BUTTON_NORMAL, "music-icon", normal_icon_ink,
                                       24, 8, &normal_icon_template);
    return err;
}

/* ------------------------------------------------------------ columns -- */

/* Columns: fixed ones first, the text ones share what is left; narrow
 * windows drop Format, then Year, then Album. As before kui, in points. */
void columns_for(int32_t lw, struct columns *c)
{
    columns_for_sized(lw, 100, c);
}

void columns_for_sized(int32_t lw, uint32_t text_size, struct columns *c)
{
    /* At a bigger text size the fixed columns and the widths at which
     * columns are dropped grow with the text (K583: "Year" and "Time"
     * were cut at 150%). */
    uint32_t t = text_size < 100 ? 100 : text_size > 200 ? 200 : text_size;
#define T(points) ((int32_t)(((points) * (int32_t)t + 50) / 100))
    const int32_t fixed[COL_COUNT] = { T(44), 0, 0, 0, T(56), T(60), T(76) };
    bool show[COL_COUNT] = { true, true, true, lw >= T(470), lw >= T(600), true,
                             lw >= T(680) };
#undef T
    memset(c, 0, sizeof *c);
    int32_t rest = lw;
    for (int i = 0; i < COL_COUNT; i++)
        if (show[i])
            rest -= fixed[i];
    if (rest < 120)
        rest = 120;
    int32_t share_total = 45 + 28 + (show[COL_ALBUM] ? 27 : 0);
    c->w[COL_NUMBER] = fixed[COL_NUMBER];
    c->w[COL_TITLE] = rest * 45 / share_total;
    c->w[COL_ARTIST] = rest * 28 / share_total;
    c->w[COL_ALBUM] = show[COL_ALBUM] ? rest - c->w[COL_TITLE] - c->w[COL_ARTIST] : 0;
    for (int i = COL_YEAR; i < COL_COUNT; i++)
        c->w[i] = show[i] ? fixed[i] : 0;
    int32_t x = 0;
    for (int i = 0; i < COL_COUNT; i++) {
        c->x[i] = x;
        x += c->w[i];
    }
    c->x[COL_COUNT] = x;
}

/* --------------------------------------------------------- painter slots -- */

/* What the painters of this frame show, copied here by the view: the
 * slots stay put until kui has painted (art.c). */
static struct art_ref tile_refs[ROWS_SHOWN];
static struct kui_painter tile_painters[ROWS_SHOWN];
static struct art_ref now_ref, prop_ref;
static struct kui_painter now_p, prop_p;
static struct mark_ref mark_ref;
static struct kui_painter mark_p;
static const struct kui_painter nothing_p = { 0 };
static uint8_t grip_edge[ROWS_SHOWN];
static struct kui_painter grip_painters[ROWS_SHOWN];

/* A queue row's drop line: at its top (1) or bottom (2), or none. */
static void paint_grip(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    uint8_t edge = *(const uint8_t *)user;
    int32_t h = kui_scaled(3, scale);
    if (edge == 1)
        gfx_fill_rect(s, gfx_rect_make(r.x, r.y, r.w, h), kui_theme_color(theme, KUI_C_ACCENT));
    else if (edge == 2)
        gfx_fill_rect(s, gfx_rect_make(r.x, r.y + r.h - h, r.w, h),
                      kui_theme_color(theme, KUI_C_ACCENT));
}

static const struct kui_painter *grip_painter(uint32_t slot, uint8_t edge)
{
    grip_edge[slot] = edge;
    grip_painters[slot] = (struct kui_painter){ .paint = paint_grip, .user = &grip_edge[slot],
                                                .version = edge };
    return &grip_painters[slot];
}

/* ---------------------------------------------------------- the sidebar -- */

static void library_lines(char *line1, size_t size1, char *line2, size_t size2)
{
    line2[0] = '\0';
    if (app.lib.scanning) {
        snprintf(line1, size1, "Looking for music... %u found", (unsigned)app.lib.scan_found);
        const char *now = strrchr(app.lib.scan_now, '/');
        strlcpy(line2, now && now[1] ? now + 1 : app.lib.scan_now, size2);
        return;
    }
    size_t songs = app.library_songs;
    snprintf(line1, size1, "%zu song%s", songs, songs == 1 ? "" : "s");
    uint64_t minutes = app.library_ms / 60000;
    if (songs > 0 && minutes >= 120)
        snprintf(line2, size2, "%llu hours %llu min of music",
                 (unsigned long long)(minutes / 60), (unsigned long long)(minutes % 60));
    else if (songs > 0)
        snprintf(line2, size2, "%llu min of music", (unsigned long long)minutes);
}

static void sidebar(kui_ui *ui)
{
    /* Wider at a bigger text size, as far as the search's hint grew
     * (K583: it was cut); SIDE_W at 100%. */
    app.side_w = kui_text_grown(ui, KUI_F_BODY, "Search  (Ctrl+F)", SIDE_W);
    kui_column(ui, KUI_KEY("side"), .width = KUI_FIXED(app.side_w - 1), .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .pad = { .top = 10, .bottom = 8 }) {
        kui_row(ui, KUI_KEY("name"), .width = KUI_GROW, .height = KUI_FIXED(36), .gap = 10,
                .pad = { .left = 14 }, .align_y = KUI_CENTER) {
            kui_custom(ui, KUI_KEY("logo"), .width = KUI_FIXED(28), .height = KUI_FIXED(28),
                       .painter = bar_painter(BP_LOGO));
            kui_text(ui, "Music", KUI_KEY("title"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_SUBTITLE));
        }
        kui_column(ui, KUI_KEY("find"), .width = KUI_GROW, .pad = { .left = 12, .right = 12,
                                                                     .top = 10, .bottom = 12 })
            kui_field(ui, app.search, KUI_KEY("search"), .variant = KUI_FIELD_SEARCH,
                      .width = KUI_GROW, .height = KUI_FIXED(30), .msg = MSG_SEARCH,
                      .max_length = SEARCH_MAX - 1, .name = "Search the library",
                      .placeholder = "Search  (Ctrl+F)");
        kui_column(ui, KUI_KEY("views"), .width = KUI_GROW, .gap = 2,
                   .pad = { .left = 8, .right = 8, .top = 2 }) {
            for (int i = 0; i < VIEW_COUNT; i++) {
                char count[24] = "";
                if (i == VIEW_QUEUE && app.queue.count > 0)
                    snprintf(count, sizeof count, "%zu", app.queue.count);
                char tip[48];
                snprintf(tip, sizeof tip, "%s (Ctrl+%d)", view_names[i], i + 1);
                kui_nav(ui, view_names[i], KUI_KEY_N("view", (uint64_t)i), .width = KUI_GROW,
                        /* one message per view: kui sends a nav item's
                         * value as 1, so the view is in the message */
                        .height = KUI_FIXED(NAV_ITEM_H), .msg = MSG_VIEW + i,
                        .checked = app.view == (enum view)i,
                        .template_id = nav_template, .image = nav_icon((enum view)i),
                        .image_version = icons_version(),
                        .detail = count[0] ? count : NULL, .tooltip = tip);
            }
        }
        kui_text(ui, "LIBRARY", KUI_KEY("library"), .width = KUI_GROW, .height = KUI_FIXED(34),
                 .pad = { .left = 16, .top = 16 }, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_column(ui, KUI_KEY("folders"), .width = KUI_GROW, .height = KUI_GROW,
                   .flags = KUI_CLIP, .pad = { .left = 16, .right = 12, .top = 2 }) {
            for (size_t i = 0; i < app.lib.folder_count; i++)
                kui_row(ui, KUI_KEY_N("folder", i), .width = KUI_GROW, .height = KUI_FIXED(20),
                        .gap = 6, .align_y = KUI_CENTER) {
                    kui_image(ui, KUI_KEY("icon"), .width = KUI_FIXED(14),
                              .height = KUI_FIXED(14), .image = folder_icon(),
                              .image_version = icons_version(),
                              .color = KUI_TOKEN(KUI_C_TEXT_3));
                    kui_text(ui, app.lib.folders[i], KUI_KEY("path"), .width = KUI_GROW,
                             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
            if (app.lib.folder_count == 0)
                kui_text(ui, "No folders yet", KUI_KEY("none"), .width = KUI_GROW,
                         .height = KUI_FIXED(20), .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        kui_column(ui, KUI_KEY("manage"), .width = KUI_GROW, .pad = { .left = 12, .right = 12,
                                                                       .bottom = 10 })
            kui_button(ui, "Library folders...", KUI_KEY("folders-button"), .width = KUI_GROW,
                       .msg = MSG_FOLDERS_BUTTON,
                       .tooltip = "Choose the folders Music looks in");
        char line1[96], line2[96];
        library_lines(line1, sizeof line1, line2, sizeof line2);
        kui_column(ui, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_FIXED(36),
                   .pad = { .left = 16, .right = 12 }) {
            kui_text(ui, line1, KUI_KEY("line1"), .width = KUI_GROW, .height = KUI_FIXED(16),
                     .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(app.lib.scanning ? KUI_C_ACCENT_HOVER : KUI_C_TEXT_3));
            kui_text(ui, line2, KUI_KEY("line2"), .width = KUI_GROW, .height = KUI_FIXED(16),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
    kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
}

/* --------------------------------------------------------- the header -- */

static void header_text(char *sub, size_t size, const char **title)
{
    *title = view_names[app.view];
    sub[0] = '\0';
    if (app.group_open >= 0 && (size_t)app.group_open < app.group_count) {
        const struct group *g = &app.groups[app.group_open];
        *title = g->name[0] ? g->name : "Unknown";
        char length[24];
        format_duration(g->duration_ms, length, sizeof length);
        if ((app.view == VIEW_ALBUMS || app.view == VIEW_FOLDERS) && g->sub != NULL && g->sub[0])
            snprintf(sub, size, "%s  \xC2\xB7  %u song%s, %s", g->sub, g->songs,
                     g->songs == 1 ? "" : "s", length);
        else
            snprintf(sub, size, "%u song%s, %s", g->songs, g->songs == 1 ? "" : "s", length);
        if (app.view == VIEW_ALBUMS && g->year > 0) {
            size_t n = strlen(sub);
            snprintf(sub + n, size - n, "  \xC2\xB7  %u", g->year);
        }
        if (app.view == VIEW_PLAYLISTS && app.search_length == 0 && app.row_count < g->songs) {
            size_t n = strlen(sub);
            snprintf(sub + n, size - n, "  \xC2\xB7  %u not found (kept)",
                     g->songs - (uint32_t)app.row_count);
        }
    } else if (showing_tiles()) {
        snprintf(sub, size, "%zu %s", app.tile_count,
                 app.view == VIEW_ALBUMS ? (app.tile_count == 1 ? "album" : "albums")
                 : app.view == VIEW_ARTISTS ? (app.tile_count == 1 ? "artist" : "artists")
                 : app.view == VIEW_PLAYLISTS ? (app.tile_count == 1 ? "playlist" : "playlists")
                 : (app.tile_count == 1 ? "folder" : "folders"));
    } else {
        char length[24];
        uint64_t ms = app.header_ms;
        format_duration((uint32_t)(ms > 0xFFFFFFFFu ? 0xFFFFFFFFu : ms), length, sizeof length);
        snprintf(sub, size, "%zu song%s%s%s", app.row_count, app.row_count == 1 ? "" : "s",
                 app.row_count ? ", " : "", app.row_count ? length : "");
        if (app.view == VIEW_QUEUE && app.queue.shuffle) {
            size_t n = strlen(sub);
            snprintf(sub + n, size - n, "  \xC2\xB7  shuffled");
        }
    }
    if (app.search_length > 0) {
        size_t n = strlen(sub);
        snprintf(sub + n, size - n, "  \xC2\xB7  matching \xE2\x80\x9C%s\xE2\x80\x9D", app.search);
    }
}

static void header(kui_ui *ui)
{
    const char *title;
    char sub[TAG_TEXT_MAX * 2 + SEARCH_MAX + 64];
    header_text(sub, sizeof sub, &title);
    bool group = app.group_open >= 0;
    kui_row(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(HEADER_H),
            .pad = { .left = group ? 16 : 24, .right = 24, .top = 12 }, .gap = 10) {
        if (group)
            kui_button(ui, "", KUI_KEY("back"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CHEVRON_LEFT, .width = KUI_FIXED(32),
                       .height = KUI_FIXED(32), .msg = MSG_BACK, .name = "Back",
                       .tooltip = "Back (Backspace)");
        kui_column(ui, KUI_KEY("titles"), .width = KUI_GROW, .height = KUI_FIXED(50)) {
            kui_text(ui, title, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(30),
                     .font = KUI_FONT(KUI_F_TITLE));
            kui_text(ui, sub, KUI_KEY("sub"), .width = KUI_GROW, .height = KUI_FIXED(20),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        bool any = app.row_count > 0;
        kui_row(ui, KUI_KEY("actions"), .height = KUI_FIXED(42), .gap = 10, .pad = { .top = 10 }) {
            if (app.view == VIEW_PLAYLISTS && showing_tiles()) {
                kui_button(ui, "New playlist", KUI_KEY("new-playlist"),
                           .width = GROWN("New playlist", 132),
                           .height = KUI_FIXED(32), .variant = KUI_BUTTON_PRIMARY,
                           .msg = MSG_NEW_PLAYLIST,
                           .flags = app.playlists.count < PLAYLISTS_MAX ? 0 : KUI_DISABLED,
                           .tooltip = app.playlists.count < PLAYLISTS_MAX
                                    ? "Make an empty playlist"
                                    : "Music keeps at most 100 playlists");
            } else if (app.view == VIEW_QUEUE) {
                if (can_undo_clear())
                    kui_button(ui, "Undo", KUI_KEY("undo"), .width = GROWN("Undo", 96),
                               .height = KUI_FIXED(32), .msg = MSG_UNDO,
                               .tooltip = "Put back the songs just cleared (Ctrl+Z)");
                kui_button(ui, "Save as playlist", KUI_KEY("save-queue"),
                           .width = GROWN("Save as playlist", 148),
                           .height = KUI_FIXED(32), .msg = MSG_SAVE_QUEUE,
                           .flags = app.queue.count ? 0 : KUI_DISABLED,
                           .tooltip = "Keep these songs, in this order, as a playlist");
                kui_button(ui, "Clear queue", KUI_KEY("clear"), .width = GROWN("Clear queue", 120),
                           .height = KUI_FIXED(32), .msg = MSG_CLEAR_QUEUE,
                           .flags = app.queue.count ? 0 : KUI_DISABLED,
                           .tooltip = "Stop and empty the queue");
            } else if (!showing_tiles()) {
                kui_button(ui, "Play all", KUI_KEY("play-all"), .width = GROWN("Play all", 96),
                           .height = KUI_FIXED(32), .variant = KUI_BUTTON_PRIMARY,
                           .template_id = primary_icon_template, .image = button_icon(false),
                           .image_version = icons_version(), .msg = MSG_PLAY_ALL,
                           .flags = any ? 0 : KUI_DISABLED,
                           .tooltip = "Play these songs in order");
                kui_button(ui, "Shuffle", KUI_KEY("shuffle-all"), .width = GROWN("Shuffle", 112),
                           .height = KUI_FIXED(32), .template_id = normal_icon_template,
                           .image = button_icon(true), .image_version = icons_version(),
                           .msg = MSG_SHUFFLE_ALL, .flags = any ? 0 : KUI_DISABLED,
                           .tooltip = "Play these songs in a random order");
            }
        }
    }
}

/* ------------------------------------------------------ the song table -- */

static void table_header(kui_ui *ui, const struct columns *c)
{
    static const enum sort_column by[COL_COUNT] = { SORT_TRACK, SORT_TITLE, SORT_ARTIST,
                                                    SORT_ALBUM, SORT_YEAR, SORT_TIME,
                                                    SORT_FORMAT };
    bool queue = ordered_view();             /* places, not a sort */
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(TABLE_HEAD_H),
            .pad = { .left = TABLE_X }) {
        for (int i = 0; i < COL_COUNT; i++) {
            if (c->w[i] == 0)
                continue;
            bool sorted = !queue && app.sort == by[i];
            char name[48];
            snprintf(name, sizeof name, "Sort by %s", i == COL_NUMBER ? "track" : column_names[i]);
            kui_header(ui, queue && i == COL_NUMBER ? "" : column_names[i],
                       KUI_KEY_N("col", (uint64_t)i), .width = KUI_FIXED(c->w[i]),
                       .height = KUI_GROW, .checked = sorted,
                       .variant = sorted && app.descending ? 1 : 0, .msg = MSG_SORT + (uint32_t)i,
                       .flags = queue ? KUI_DISABLED : 0, .name = queue ? NULL : name,
                       .text_align = i == COL_TIME || i == COL_YEAR ? KUI_END : KUI_START);
        }
    }
    kui_column(ui, .width = KUI_GROW, .pad = { .left = TABLE_X, .right = LIST_BAR_ROOM })
        kui_separator(ui);
}

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w, bool right,
                 uint8_t font, enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w), .height = KUI_GROW,
             .pad = { .left = 8, .right = 8 }, .font = font,
             .text_align = right ? KUI_END : KUI_START, .color = KUI_TOKEN(color));
}

static void song_row(kui_ui *ui, uint32_t row, uint32_t slot, const struct columns *c)
{
    const struct song *song = row_song(row);
    bool current = row_is_current(row);
    bool playable = song_can_play(song, NULL, 0);
    bool chosen = (long)row == app.selected;
    enum kui_color_token main = !playable ? KUI_C_DISABLED
                              : current && !chosen ? KUI_C_ACCENT_HOVER : KUI_C_TEXT;
    enum kui_color_token second = !playable ? KUI_C_DISABLED
                                : current && !chosen ? KUI_C_ACCENT_HOVER : KUI_C_TEXT_2;
    char name[TAG_TEXT_MAX * 2 + 64];
    if (song == NULL)
        strlcpy(name, "A song no longer in the library", sizeof name);
    else
        snprintf(name, sizeof name, "%s%s%s%s%s", song_title(song),
                 song_artist(song)[0] ? ", " : "", song_artist(song),
                 current ? (app.player.state == PLAYER_PLAYING ? ", playing"
                            : app.player.state == PLAYER_PAUSED ? ", paused" : ", current")
                         : "",
                 playable ? "" : ", can't be played");
    bool drag = ordered_view() && app.search_length == 0;
    kui_item(ui, .value = (int32_t)row, KUI_KEY_N("row", row), .checked = chosen,
             .name = name) {
        kui_stack(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_row(ui, KUI_KEY("cells"), .width = KUI_GROW, .height = KUI_GROW,
                    .align_y = KUI_CENTER) {
                if (song != NULL) {
                    char text[64];
                    for (int i = 0; i < COL_COUNT; i++) {
                        if (c->w[i] == 0)
                            continue;
                        uint64_t key = kui_key_n("c", (uint64_t)i);
                        const char *t = "";
                        text[0] = '\0';
                        switch (i) {
                        case COL_NUMBER:
                            if (current && app.player.state != PLAYER_STOPPED) {
                                mark_painter(&mark_p, &mark_ref,
                                             app.player.state == PLAYER_PLAYING, 0);
                                kui_custom(ui, .key = key, .width = KUI_FIXED(c->w[i]),
                                           .height = KUI_GROW, .pad = { .left = 10 },
                                           .painter = &mark_p);
                                continue;
                            }
                            if (ordered_view())
                                snprintf(text, sizeof text, "%u", app.rows[row] + 1);
                            else if (song->track > 0)
                                snprintf(text, sizeof text, "%u", song->track);
                            t = text;
                            break;
                        case COL_TITLE:  t = song_title(song); break;
                        case COL_ARTIST: t = song_artist(song); break;
                        case COL_ALBUM:  t = song_album(song); break;
                        case COL_YEAR:
                            if (song->year > 0)
                                snprintf(text, sizeof text, "%u", song->year);
                            t = text;
                            break;
                        case COL_TIME:
                            if (song->duration_ms > 0)
                                format_duration(song->duration_ms, text, sizeof text);
                            t = text;
                            break;
                        case COL_FORMAT: {
                            /* "M4A (AAC/ALAC)" -> "M4A": the column is narrow */
                            strlcpy(text, format_name((enum audio_format)song->format),
                                    sizeof text);
                            char *paren = strstr(text, " (");
                            if (paren != NULL)
                                *paren = '\0';
                            t = text;
                            break;
                        }
                        }
                        bool title = i == COL_TITLE;
                        cell(ui, key, t, c->w[i], i == COL_YEAR || i == COL_TIME,
                             title ? KUI_FONT(KUI_F_BODY) : KUI_FONT(KUI_F_CAPTION),
                             title ? main : second);
                    }
                }
            }
            /* The queue's rows follow the pointer: a press chooses (two
             * play), a drag moves the song (main.c). */
            if (drag) {
                /* where a dragged row would land: a line of the accent */
                uint8_t edge = 0;
                if (app.dragging && app.drop_row == (long)row && app.drop_row != app.drag_row)
                    edge = app.drop_row > app.drag_row ? 2 : 1;
                /* (the wheel is the list's: kui 1.6 KUI_WHEEL_PASSES; it
                 * was swallowed here, so the queue didn't scroll under
                 * the pointer) */
                kui_custom(ui, KUI_KEY("grip"), .width = KUI_GROW, .height = KUI_GROW,
                           .painter = grip_painter(slot, edge), .msg = MSG_ROW_BASE + row,
                           .flags = KUI_TRACK | KUI_WHEEL_PASSES,
                           .name = "Drag to move in the queue");
            }
        }
    }
}

/* ------------------------------------------------------------- tiles -- */

static void tile(kui_ui *ui, uint32_t t, uint32_t slot)
{
    size_t gi = app.tiles[t];
    const struct group *g = gi < app.group_count ? &app.groups[gi] : NULL;
    struct art_ref *a = &tile_refs[slot];
    memset(a, 0, sizeof *a);
    const char *name = g != NULL && g->name[0] ? g->name : "Unknown";
    strlcpy(a->name, g != NULL ? g->name : "", sizeof a->name);
    a->kind = app.view == VIEW_ARTISTS ? ART_ARTIST : app.view == VIEW_FOLDERS ? ART_FOLDER
                                                                                : ART_COVER;
    a->radius = 8;
    if (a->kind == ART_COVER && g != NULL && g->first_song < app.lib.count) {
        const struct song *first = &app.lib.songs[g->first_song];
        a->cover = cover_for(first);
        a->cover_id = first->id;
    }
    art_painter(&tile_painters[slot], a);
    char sub[TAG_TEXT_MAX * 2];
    if (g != NULL && app.view == VIEW_ALBUMS && g->sub != NULL && g->sub[0])
        strlcpy(sub, g->sub, sizeof sub);
    else
        snprintf(sub, sizeof sub, "%u song%s", g ? g->songs : 0, g && g->songs == 1 ? "" : "s");
    char label[TAG_TEXT_MAX * 4 + 8];
    snprintf(label, sizeof label, "%s, %s", name, sub);
    kui_item(ui, .value = (int32_t)t, KUI_KEY_N("tile", t), .checked = (long)t == app.selected,
             .name = label) {
        kui_stack(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_column(ui, KUI_KEY("face"), .width = KUI_GROW, .height = KUI_GROW) {
                kui_custom(ui, KUI_KEY("art"), .width = KUI_FIXED(TILE_W),
                           .height = KUI_FIXED(TILE_W), .painter = &tile_painters[slot]);
                kui_text(ui, name, KUI_KEY("name"), .width = KUI_FIXED(TILE_W),
                         .height = KUI_FIXED(24), .pad = { .left = 2, .right = 2, .top = 6 },
                         .font = KUI_FONT(KUI_F_STRONG));
                kui_text(ui, sub, KUI_KEY("sub"), .width = KUI_FIXED(TILE_W),
                         .height = KUI_FIXED(20), .pad = { .left = 2, .right = 2 },
                         .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        }
    }
}

/* -------------------------------------------------------------- the list -- */

static void empty_page(kui_ui *ui)
{
    const char *title, *hint;
    char text[MUSIC_PATH_MAX + 160];
    if (app.search_length > 0) {
        title = "Nothing matches the search";
        hint = "Search looks in titles, artists, albums and file names. Esc clears it.";
    } else if (app.view == VIEW_PLAYLISTS && showing_tiles()) {
        title = "No playlists yet";
        hint = "Make one with New playlist, or save the queue as a playlist from the Queue "
               "page. Right-click songs, albums or artists and choose Add to playlist.";
    } else if (app.view == VIEW_PLAYLISTS) {
        title = "This playlist is empty";
        hint = "Right-click songs, albums or artists and choose Add to playlist. Songs whose "
               "files are gone are kept in the list and come back with their disk.";
    } else if (app.view == VIEW_QUEUE) {
        title = "The queue is empty";
        hint = "Double-click a song to play it with the songs around it, or right-click "
               "songs and choose Add to queue.";
    } else if (app.lib.scanning) {
        title = "Looking for music...";
        hint = "Songs appear here as they are found.";
    } else {
        title = "No music yet";
        snprintf(text, sizeof text, "Put MP3, FLAC or WAV files in %s/Music, or add a folder "
                 "with Library folders... (a disk is /disk0, /disk1...).", app.home);
        hint = text;
    }
    kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW)
        kui_empty(ui, title, hint, KUI_KEY("sign"), .image = big_note_icon(), .image_version = icons_version());
}

static void body(kui_ui *ui)
{
    int32_t list_w = app.main_w - TABLE_X - LIST_BAR_ROOM;
    struct columns c;
    columns_for_sized(list_w > 0 ? list_w : 0, kui_get_choices(ui)->text_size, &c);
    bool tiles = showing_tiles();
    if (!tiles)
        table_header(ui, &c);
    if (item_count() == 0) {
        empty_page(ui);
        return;
    }
    struct kui_range in;
    uint32_t count = (uint32_t)item_count();
    char name[48];
    snprintf(name, sizeof name, "%s%s", app.group_open >= 0 ? "Songs in " : "",
             app.group_open >= 0 ? (app.group_name[0] ? app.group_name : "Unknown")
                                 : view_names[app.view]);
    kui_list(ui, in, .key = kui_key_n("list", app.list_generation), .width = KUI_GROW,
             .height = KUI_GROW, .count = count, .value = (int32_t)app.selected,
             .msg = MSG_PICK, .flags = KUI_ARROWS_OUT, .name = name,
             .variant = tiles ? KUI_LIST_TILES : 0,
             .item_height = tiles ? TILE_H : ROW_H, .item_width = tiles ? TILE_W : 0,
             .gap = tiles ? TILE_GAP : 0,
             .pad = tiles ? (struct kui_edges){ .left = 16, .top = 8, .right = LIST_BAR_ROOM }
                          : (struct kui_edges){ .left = TABLE_X, .right = LIST_BAR_ROOM }) {
        for (uint32_t i = in.first; i < in.first + in.count && i < count; i++) {
            if (i - in.first >= ROWS_SHOWN)
                break;
            if (tiles)
                tile(ui, i, i - in.first);
            else
                song_row(ui, i, i - in.first, &c);
        }
    }
}

static void main_area(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        /* the main area's width, for the columns (an invisible line) */
        kui_custom(ui, KUI_KEY("measure"), .width = KUI_GROW, .height = KUI_FIXED(0),
                   .painter = &nothing_p, .msg = MSG_WIDTH, .flags = KUI_TELL_SIZE);
        header(ui);
        if (app.message[0] != '\0')
            kui_column(ui, KUI_KEY("message"), .width = KUI_GROW,
                       .pad = { .left = 16, .right = 16, .bottom = 6 })
                kui_infobar(ui, kui_key("info"), app.message_error ? KUI_C_DANGER : KUI_C_ACCENT,
                            app.message, MSG_MESSAGE_CLOSE);
        body(ui);
    }
}

/* ------------------------------------------------------------ the bar -- */

static int32_t seek_width(void)
{
    int32_t w = app.window_w * 34 / 100;
    return w > 560 ? 560 : w < 160 ? 160 : w;
}

static void bar_left(kui_ui *ui)
{
    const struct song *song = current_song();
    memset(&now_ref, 0, sizeof now_ref);
    char label[TAG_TEXT_MAX * 3 + 32];
    if (song != NULL) {
        now_ref.song_id = song->id;
        now_ref.cover = cover_for(song);
        now_ref.cover_id = song->id;
        strlcpy(now_ref.name, song_album(song)[0] ? song_album(song) : song_title(song),
                sizeof now_ref.name);
        strlcpy(now_ref.text, song_title(song), sizeof now_ref.text);
        const char *artist = song_artist(song), *album = song_album(song);
        if (artist[0] && album[0])
            snprintf(now_ref.sub, sizeof now_ref.sub, "%s \xC2\xB7 %s", artist, album);
        else
            strlcpy(now_ref.sub, artist[0] ? artist : album, sizeof now_ref.sub);
        snprintf(label, sizeof label, "%s: %s%s%s. Show it in the queue",
                 app.player.state == PLAYER_PLAYING ? "Playing"
                 : app.player.state == PLAYER_PAUSED ? "Paused" : "Next to play",
                 song_title(song), artist[0] ? " by " : "", artist);
    } else {
        strlcpy(now_ref.text, app.no_device ? "No sound device" : "Not playing",
                sizeof now_ref.text);
        strlcpy(label, now_ref.text, sizeof label);
    }
    now_painter(&now_p, &now_ref);
    kui_row(ui, KUI_KEY("left"), .width = KUI_GROW, .height = KUI_GROW,
            .pad = { .left = 16, .right = 16 }, .align_y = KUI_CENTER) {
        kui_custom(ui, KUI_KEY("now"), .width = KUI_GROW, .height = KUI_FIXED(64),
                   .painter = &now_p, .msg = song != NULL ? MSG_NOW : 0,
                   .flags = song != NULL ? KUI_FOCUSABLE : 0, .name = label,
                   .tooltip = song != NULL ? "Show the queue" : NULL);
    }
}

static void bar_middle(kui_ui *ui)
{
    const struct song *song = current_song();
    uint64_t length = current_length_ms(), position = current_position_ms();
    uint32_t permille = length > 0 ? (uint32_t)(position * 1000 / length) : 0;
    if (permille > 1000)
        permille = 1000;
    if (app.seek_dragging) {
        permille = app.seek_permille;
        position = length * permille / 1000;
    }
    bool have = app.queue.count > 0 || app.row_count > 0;
    bool playing = app.player.state == PLAYER_PLAYING;
    int32_t seek_w = seek_width();
    static const char *const repeat_names[3] = { "Repeat: off", "Repeat: all", "Repeat: one" };
    kui_column(ui, KUI_KEY("middle"), .width = KUI_FIXED(seek_w + 116), .height = KUI_GROW,
               .pad = { .top = 9 }) {
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(40), .gap = 12,
                .align_x = KUI_CENTER, .align_y = KUI_CENTER) {
            kui_custom(ui, KUI_KEY("shuffle"), .width = KUI_FIXED(34), .height = KUI_FIXED(34),
                       .painter = bar_painter(BP_SHUFFLE), .msg = MSG_SHUFFLE,
                       .flags = KUI_FOCUSABLE,
                       .name = app.queue.shuffle ? "Shuffle: on" : "Shuffle: off",
                       .tooltip = "Shuffle (S)");
            kui_custom(ui, KUI_KEY("prev"), .width = KUI_FIXED(34), .height = KUI_FIXED(34),
                       .painter = bar_painter(BP_PREV), .msg = MSG_PREV,
                       .flags = KUI_FOCUSABLE | (have ? 0 : KUI_DISABLED), .name = "Previous",
                       .tooltip = "Previous (Ctrl+Left)");
            kui_custom(ui, KUI_KEY("play"), .width = KUI_FIXED(40), .height = KUI_FIXED(40),
                       .painter = bar_painter(BP_PLAY), .msg = MSG_PLAY, .flags = KUI_FOCUSABLE,
                       .name = playing ? "Pause" : "Play",
                       .tooltip = playing ? "Pause (Space)" : "Play (Space)");
            kui_custom(ui, KUI_KEY("next"), .width = KUI_FIXED(34), .height = KUI_FIXED(34),
                       .painter = bar_painter(BP_NEXT), .msg = MSG_NEXT,
                       .flags = KUI_FOCUSABLE | (have ? 0 : KUI_DISABLED), .name = "Next",
                       .tooltip = "Next (Ctrl+Right)");
            kui_custom(ui, KUI_KEY("repeat"), .width = KUI_FIXED(34), .height = KUI_FIXED(34),
                       .painter = bar_painter(BP_REPEAT), .msg = MSG_REPEAT,
                       .flags = KUI_FOCUSABLE, .name = repeat_names[app.queue.repeat % 3],
                       .tooltip = "Repeat: off, all, one (R)");
        }
        char now[24] = "", total[24] = "";
        if (song != NULL) {
            format_duration((uint32_t)(position > UINT32_MAX ? UINT32_MAX : position), now,
                            sizeof now);
            if (length > 0)
                format_duration((uint32_t)(length > UINT32_MAX ? UINT32_MAX : length), total,
                                sizeof total);
            else
                strlcpy(total, "--:--", sizeof total);
        }
        char seek_name[80];
        snprintf(seek_name, sizeof seek_name, "Position: %s of %s", now[0] ? now : "0:00",
                 total[0] ? total : "0:00");
        kui_row(ui, KUI_KEY("times"), .width = KUI_GROW, .height = KUI_FIXED(30), .gap = 8,
                .pad = { .top = 4 }, .align_y = KUI_CENTER) {
            kui_text(ui, now, KUI_KEY("now"), .width = KUI_FIXED(50),
                     .font = KUI_FONT(KUI_F_CAPTION), .text_align = KUI_END,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_slider(ui, KUI_KEY("seek"), .width = KUI_FIXED(seek_w), .min = 0, .max = 1000,
                       .step = 1, .value = (int32_t)permille, .msg = MSG_SEEK, .name = seek_name,
                       .flags = song != NULL && length > 0 ? 0 : KUI_DISABLED);
            kui_text(ui, total, KUI_KEY("total"), .width = KUI_FIXED(50),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
}

static void bar_right(kui_ui *ui)
{
    /* As before: the visualiser goes when it would meet the times, then
     * the volume (points, from the window's middle). */
    int32_t w = app.window_w, cx = w / 2, used = cx + seek_width() / 2 + 58 + 16;
    bool show_volume = w - 16 - 104 - 40 >= used;
    bool show_vis = w - 16 - 104 - 40 - 12 - 84 >= used;
    kui_row(ui, KUI_KEY("right"), .width = KUI_GROW, .height = KUI_GROW,
            .pad = { .right = 16 }, .align_x = KUI_END, .align_y = KUI_CENTER) {
        if (show_vis) {
            kui_custom(ui, KUI_KEY("visualiser"), .width = KUI_FIXED(84),
                       .height = KUI_FIXED(44), .painter = bar_painter(BP_VIS),
                       .msg = MSG_VISUALISER, .flags = KUI_FOCUSABLE,
                       .name = app.visualiser ? "Visualiser: on" : "Visualiser: off",
                       .tooltip = app.visualiser ? "Turn the visualiser off"
                                                 : "Turn the visualiser on");
            kui_box(ui, .width = KUI_FIXED(12));
        }
        if (show_volume) {
            char vol[48];
            snprintf(vol, sizeof vol, "Music volume: %u%%%s", app.volume, app.muted ? ", muted" : "");
            kui_custom(ui, KUI_KEY("mute"), .width = KUI_FIXED(32), .height = KUI_FIXED(32),
                       .painter = bar_painter(BP_MUTE), .msg = MSG_MUTE,
                       .flags = KUI_FOCUSABLE | KUI_TRACK | (app.no_device ? KUI_DISABLED : 0),
                       .name = app.muted ? "Unmute Music" : "Mute Music",
                       .tooltip = "Mute Music (M); the other sound plays on");
            kui_box(ui, .width = KUI_FIXED(8));
            kui_column(ui, KUI_KEY("level"), .width = KUI_FIXED(104), .height = KUI_FIXED(44),
                       .align_y = KUI_CENTER) {
                kui_slider(ui, KUI_KEY("volume"), .width = KUI_GROW, .min = 0, .max = 100,
                           .step = 1, .value = app.muted ? 0 : (int32_t)app.volume,
                           .msg = MSG_VOLUME, .name = vol,
                           .flags = app.no_device ? KUI_DISABLED : 0);
                if (app.no_device)
                    kui_text(ui, "No sound device", KUI_KEY("none"), .width = KUI_GROW,
                             .height = KUI_FIXED(16), .font = KUI_FONT(KUI_F_CAPTION),
                             .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        }
    }
}

static void bar(kui_ui *ui)
{
    kui_box(ui, .width = KUI_GROW, .height = KUI_FIXED(1),
            .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
    kui_row(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(BAR_H - 1),
            .background = KUI_TOKEN(KUI_C_EDITOR), .name = "Now playing") {
        bar_left(ui);
        bar_middle(ui);
        bar_right(ui);
    }
}

/* ------------------------------------------------------------ the menu -- */

static void menu(kui_ui *ui)
{
    if (!app.menu_open)
        return;
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .msg = MSG_MENU,
             .placement = KUI_PLACE_AT, .at_x = app.menu_x, .at_y = app.menu_y,
             .width = KUI_FIXED(240), .name = app.menu_tile ? "Group" : "Song") {
        for (int i = 0; i < app.menu_count; i++) {
            const struct menu_item *it = &app.menu[i];
            if (it->label == NULL) {
                kui_menu_separator(ui);
                continue;
            }
            kui_menu_item(ui, it->label, KUI_KEY_N("item", (uint64_t)i), .msg = MSG_ACTION,
                          .value = (int32_t)it->action, .detail = it->shortcut,
                          .flags = it->enabled ? 0 : KUI_DISABLED);
        }
    }
}

/* ------------------------------------------------------------ the view -- */

void music_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    app.view_stamp++;                   /* covers shown in this frame stay */
    app.cover_loads = 0;
    app.covers_pending = false;
    kui_row(ui, KUI_KEY("music"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_GROW) {
                sidebar(ui);
                main_area(ui);
            }
            bar(ui);
        }
        /* the window's height, for the settings (no width: never hit) */
        kui_custom(ui, KUI_KEY("height"), .width = KUI_FIXED(0), .height = KUI_GROW,
                   .painter = &nothing_p, .msg = MSG_HEIGHT, .flags = KUI_TELL_SIZE);
    }
    menu(ui);
    dialog_view(ui, &prop_ref, &prop_p);
    if (app.covers_pending && app.cover_timer <= 0 && app.kui != NULL) {
        /* the rest of the covers in a moment (art.c's per-frame limit) */
        int t = kui_timer_start(app.kui, MSG_COVERS, 30, false);
        app.cover_timer = t > 0 ? t : 0;
    }
}
