/*
 * dialogs.c - Music's right-click menu, the Properties box and the
 * Library folders dialog. All are drawn inside the window, over what is
 * there (the window is redrawn whole while one is open).
 */
#include "music.h"

/* --------------------------------------------------------------- menu -- */

static struct {
    bool open;
    bool tile;                      /* for a tile (group), not a song row   */
    long target;
    int  count;
    struct menu_item items[MENU_ITEMS_MAX];
    struct gfx_rect box;
    int  hover;
} menu;

#define MENU_W 240

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    if (menu.open)
        app_invalidate(DIRTY_ALL);
    menu.open = false;
}

static void add_item(const char *label, const char *shortcut, enum action a, bool enabled)
{
    if (menu.count < MENU_ITEMS_MAX)
        menu.items[menu.count++] = (struct menu_item){ label, shortcut, a, enabled };
}

static void add_separator(void)
{
    if (menu.count > 0 && menu.count < MENU_ITEMS_MAX)
        menu.items[menu.count++] = (struct menu_item){ NULL, NULL, ACT_COUNT, false };
}

static int32_t item_height(const struct menu_item *it)
{
    return it->label == NULL ? LOOK_MENU_SEPARATOR : LOOK_MENU_ROW;
}

static void place_menu(int32_t x, int32_t y)
{
    int32_t h = 2 * LOOK_MENU_PAD;
    for (int i = 0; i < menu.count; i++)
        h += item_height(&menu.items[i]);
    struct gfx_surface *s = app_surface();
    int32_t w = s ? s->width : 800, wh = s ? s->height : 600;
    if (x + MENU_W > w - 4)
        x = w - 4 - MENU_W;
    if (y + h > wh - 4)
        y = wh - 4 - h;
    if (x < 4)
        x = 4;
    if (y < 4)
        y = 4;
    menu.box = gfx_rect_make(x, y, MENU_W, h);
    menu.hover = -1;
    menu.open = true;
    app_invalidate(DIRTY_ALL);
}

void menu_open_for_row(long row, int32_t x, int32_t y)
{
    const struct song *s = row_song(row);
    if (s == NULL)
        return;
    bool ok = song_can_play(s, NULL, 0);
    menu.count = 0;
    menu.tile = false;
    menu.target = row;
    add_item("Play", "Enter", ACT_PLAY, ok);
    add_item("Play next", NULL, ACT_PLAY_NEXT, ok);
    add_item("Add to queue", NULL, ACT_ADD_TO_QUEUE, ok);
    if (app.view == VIEW_QUEUE) {
        bool can_move = app.search_length == 0;
        add_separator();
        add_item("Move up", "Alt+Up", ACT_MOVE_UP, can_move && app.rows[row] > 0);
        add_item("Move down", "Alt+Down", ACT_MOVE_DOWN,
                 can_move && app.rows[row] + 1 < app.queue.count);
        add_item("Remove from queue", "Del", ACT_REMOVE_FROM_QUEUE, true);
    }
    add_separator();
    add_item("Open file location", NULL, ACT_OPEN_LOCATION, !app_standalone());
    add_item("Properties", "Alt+Enter", ACT_PROPERTIES, true);
    place_menu(x, y);
}

void menu_open_for_tile(long tile, int32_t x, int32_t y)
{
    if (tile < 0 || (size_t)tile >= app.tile_count)
        return;
    menu.count = 0;
    menu.tile = true;
    menu.target = tile;
    add_item("Play", NULL, ACT_PLAY_GROUP, true);
    add_item("Shuffle", NULL, ACT_SHUFFLE_GROUP, true);
    add_separator();
    add_item("Play next", NULL, ACT_PLAY_GROUP_NEXT, true);
    add_item("Add to queue", NULL, ACT_QUEUE_GROUP, true);
    place_menu(x, y);
}

void menu_draw(struct gfx_surface *s)
{
    if (!menu.open)
        return;
    look_menu(s, menu.box);
    int32_t y = menu.box.y + LOOK_MENU_PAD;
    for (int i = 0; i < menu.count; i++) {
        const struct menu_item *it = &menu.items[i];
        if (it->label == NULL) {
            look_menu_separator(s, menu.box.x, y, menu.box.w);
        } else {
            struct gfx_rect row = gfx_rect_make(menu.box.x, y, menu.box.w, LOOK_MENU_ROW);
            unsigned flags = (i == menu.hover && it->enabled ? LOOK_HOT : 0) |
                             (it->enabled ? 0 : LOOK_OFF);
            look_menu_item(s, row, it->label, it->shortcut, flags);
        }
        y += item_height(it);
    }
}

static int item_at(int32_t x, int32_t y)
{
    if (!gfx_rect_contains(menu.box, x, y))
        return -1;
    int32_t top = menu.box.y + LOOK_MENU_PAD;
    for (int i = 0; i < menu.count; i++) {
        int32_t h = item_height(&menu.items[i]);
        if (y >= top && y < top + h)
            return menu.items[i].label != NULL ? i : -1;
        top += h;
    }
    return -1;
}

static void choose(int i)
{
    if (i < 0 || i >= menu.count || !menu.items[i].enabled)
        return;
    enum action a = menu.items[i].action;
    long target = menu.target;
    menu_close();
    do_action(a, target);
}

bool menu_pointer(const struct input_event *e)
{
    int i = item_at(e->x, e->y);
    if (i != menu.hover) {
        menu.hover = i;
        app_invalidate(DIRTY_ALL);
    }
    bool down = (e->changed & (BUTTON_LEFT | BUTTON_RIGHT)) &&
                (e->buttons & (BUTTON_LEFT | BUTTON_RIGHT));
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (down && !gfx_rect_contains(menu.box, e->x, e->y)) {
        menu_close();
        return true;
    }
    if ((up || down) && i >= 0 && (up || (e->buttons & BUTTON_LEFT)))
        choose(i);
    return true;
}

bool menu_key(const struct input_event *e)
{
    int step = 0;
    switch (e->key) {
    case KEY_ESCAPE:
        menu_close();
        return true;
    case KEY_UP:
        step = -1;
        break;
    case KEY_DOWN:
        step = 1;
        break;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_SPACE:
        choose(menu.hover);
        return true;
    default:
        return true;
    }
    int i = menu.hover;
    for (int tries = 0; tries < menu.count; tries++) {
        i = (i + step + menu.count) % menu.count;
        if (i < 0)
            i = 0;
        if (menu.items[i].label != NULL && menu.items[i].enabled) {
            menu.hover = i;
            break;
        }
    }
    return true;
}

/* ------------------------------------------------------------ dialogs -- */

enum dialog_kind { DIALOG_NONE, DIALOG_PROPERTIES, DIALOG_FOLDERS };

#define PROP_LINES   16
#define SUGGEST_MAX  10

static struct {
    enum dialog_kind kind;
    struct gfx_rect box;
    int hot;                        /* the button under the pointer          */
    /* Properties */
    char title[TAG_TEXT_MAX];
    char label[PROP_LINES][24];
    char value[PROP_LINES][MUSIC_PATH_MAX];
    int  lines;
    uint32_t song_id;
    /* Library folders */
    char field[MUSIC_PATH_MAX];
    size_t field_length;
    char suggest[SUGGEST_MAX][MUSIC_PATH_MAX];
    int  suggest_count;
    char problem[160];
} dlg;

/* Buttons the dialogs have (dlg.hot). */
enum {
    B_NONE = -1,
    B_OK = 0, B_ADD = 1, B_RESCAN = 2, B_FIELD = 3,
    B_REMOVE = 100,                 /* + folder index                       */
    B_SUGGEST = 200,                /* + suggestion index                   */
};

bool dialog_is_open(void)
{
    return dlg.kind != DIALOG_NONE;
}

void dialog_close(void)
{
    dlg.kind = DIALOG_NONE;
    app_invalidate(DIRTY_ALL);
}

static void prop(const char *label, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void prop(const char *label, const char *format, ...)
{
    if (dlg.lines >= PROP_LINES)
        return;
    va_list args;
    va_start(args, format);
    vsnprintf(dlg.value[dlg.lines], sizeof dlg.value[0], format, args);
    va_end(args);
    if (dlg.value[dlg.lines][0] == '\0')
        return;
    strlcpy(dlg.label[dlg.lines], label, sizeof dlg.label[0]);
    dlg.lines++;
}

static void size_text(uint64_t bytes, char *out, size_t size)
{
    if (bytes >= 1024 * 1024)
        snprintf(out, size, "%llu.%llu MB", (unsigned long long)(bytes / (1024 * 1024)),
                 (unsigned long long)(bytes % (1024 * 1024) * 10 / (1024 * 1024)));
    else if (bytes >= 1024)
        snprintf(out, size, "%llu KB", (unsigned long long)(bytes / 1024));
    else
        snprintf(out, size, "%llu bytes", (unsigned long long)bytes);
}

void dialog_properties(long row)
{
    const struct song *s = row_song(row);
    if (s == NULL)
        return;
    menu_close();
    memset(&dlg, 0, sizeof dlg);
    dlg.kind = DIALOG_PROPERTIES;
    dlg.song_id = s->id;
    strlcpy(dlg.title, song_title(s), sizeof dlg.title);
    char why[160];
    if (!song_can_play(s, why, sizeof why))
        prop("Can't play", "%s.", why);
    prop("Title", "%s", s->title ? s->title : "");
    prop("Artist", "%s", s->artist ? s->artist : "");
    prop("Album", "%s", s->album ? s->album : "");
    if (s->album_artist && (!s->artist || strcmp(s->album_artist, s->artist) != 0))
        prop("Album artist", "%s", s->album_artist);
    if (s->track > 0)
    {
        if (s->disc > 0)
            prop("Track", "%u (disc %u)", s->track, s->disc);
        else
            prop("Track", "%u", s->track);
    }
    if (s->year > 0)
        prop("Year", "%u", s->year);
    prop("Genre", "%s", s->genre ? s->genre : "");
    char length[24] = "";
    if (s->duration_ms > 0)
        format_duration(s->duration_ms, length, sizeof length);
    prop("Length", "%s", length);
    char detail[96];
    snprintf(detail, sizeof detail, "%s", format_name((enum audio_format)s->format));
    if (s->rate > 0) {
        size_t n = strlen(detail);
        snprintf(detail + n, sizeof detail - n, ", %u.%u kHz, %s", s->rate / 1000,
                 s->rate % 1000 / 100, s->channels == 1 ? "mono" : s->channels == 2 ? "stereo"
                 : "multichannel");
    }
    prop("Format", "%s", detail);
    if (s->bits > 0)
        prop("Bits", "%u per sample", s->bits);
    if (s->bitrate > 0)
        prop("Bit rate", "%u kbit/s", (s->bitrate + 500) / 1000);
    char size[32];
    size_text(s->file_size, size, sizeof size);
    prop("File size", "%s", size);
    prop("File", "%s", s->path);
    if (s->cover_size > 0)
        prop("Cover", "Picture, %s", (size_text(s->cover_size, size, sizeof size), size));
    app_invalidate(DIRTY_ALL);
}

/* Folders worth suggesting: the home's Music, the home, and the disks. */
void dialog_refresh(void)
{
    if (dlg.kind != DIALOG_FOLDERS)
        return;
    dlg.suggest_count = 0;
    char candidates[SUGGEST_MAX + 3][MUSIC_PATH_MAX];
    int n = 0;
    snprintf(candidates[n++], MUSIC_PATH_MAX, "%s/Music", app.home);
    snprintf(candidates[n++], MUSIC_PATH_MAX, "%s", app.home);
    snprintf(candidates[n++], MUSIC_PATH_MAX, "/disk");
    for (int d = 0; d < 8 && n < SUGGEST_MAX + 3; d++)
        snprintf(candidates[n++], MUSIC_PATH_MAX, "/disk%d", d);
    for (int i = 0; i < n && dlg.suggest_count < SUGGEST_MAX; i++) {
        struct file_info info;
        /* a scene's folders "exist" whatever disks this computer has */
        bool there = app.scene ? strncmp(candidates[i], "/home/", 6) == 0 ||
                                 strcmp(candidates[i], "/disk0") == 0 ||
                                 strcmp(candidates[i], "/disk1") == 0
                               : file_stat(candidates[i], &info) == 0 &&
                                 info.type == FILE_TYPE_DIR;
        if (!there)
            continue;
        bool have = false;
        for (size_t f = 0; f < app.lib.folder_count; f++)
            if (strcmp(app.lib.folders[f], candidates[i]) == 0)
                have = true;
        if (!have)
            strlcpy(dlg.suggest[dlg.suggest_count++], candidates[i], MUSIC_PATH_MAX);
    }
    app_invalidate(DIRTY_ALL);
}

void dialog_folders(void)
{
    menu_close();
    memset(&dlg, 0, sizeof dlg);
    dlg.kind = DIALOG_FOLDERS;
    dlg.hot = B_NONE;
    strlcpy(dlg.field, app.last_folder[0] ? app.last_folder : "/disk0", sizeof dlg.field);
    dlg.field_length = strlen(dlg.field);
    dialog_refresh();
}

/* ------------------------------------------------- dialog geometry -- */

struct dialog_layout {
    struct gfx_rect ok, add, rescan, field;
    struct gfx_rect remove[LIBRARY_MAX_FOLDERS];
    struct gfx_rect folder_row[LIBRARY_MAX_FOLDERS];
    struct gfx_rect suggest[SUGGEST_MAX];
    int32_t list_y, field_y, suggest_y, problem_y;
};

static void dialog_layout(const struct layout *l, struct dialog_layout *d)
{
    memset(d, 0, sizeof *d);
    int32_t w, h;
    if (dlg.kind == DIALOG_PROPERTIES) {
        w = 560;
        h = 76 + dlg.lines * 24 + 64;
    } else {
        w = 600;
        int rows = app.lib.folder_count > 0 ? (int)app.lib.folder_count : 1;
        int srows = (dlg.suggest_count + 2) / 3;
        h = 70 + rows * 36 + 34 + 44 + (srows > 0 ? 30 + srows * 36 : 0) + 30 + 64;
    }
    if (w > l->all.w - 24)
        w = l->all.w - 24;
    if (h > l->all.h - 24)
        h = l->all.h - 24;
    dlg.box = gfx_rect_make((l->all.w - w) / 2, (l->all.h - h) / 2, w, h);
    struct gfx_rect b = dlg.box;
    d->ok = gfx_rect_make(b.x + b.w - 22 - 96, b.y + b.h - 22 - LOOK_BUTTON_H, 96,
                          LOOK_BUTTON_H);
    if (dlg.kind != DIALOG_FOLDERS)
        return;
    d->rescan = gfx_rect_make(d->ok.x - 12 - 120, d->ok.y, 120, LOOK_BUTTON_H);
    int32_t y = b.y + 66;
    d->list_y = y;
    for (size_t i = 0; i < app.lib.folder_count; i++) {
        d->folder_row[i] = gfx_rect_make(b.x + 22, y, b.w - 44, 32);
        d->remove[i] = gfx_rect_make(b.x + b.w - 22 - 90, y + 1, 90, LOOK_BUTTON_H);
        y += 36;
    }
    if (app.lib.folder_count == 0)
        y += 36;
    y += 10;
    d->field_y = y;
    y += 24;
    d->field = gfx_rect_make(b.x + 22, y, b.w - 44 - 100, LOOK_FIELD_H);
    d->add = gfx_rect_make(b.x + b.w - 22 - 90, y, 90, LOOK_BUTTON_H);
    y += 44;
    if (dlg.suggest_count > 0) {
        d->suggest_y = y;
        y += 24;
        int32_t sw = (b.w - 44 - 2 * 10) / 3;
        for (int i = 0; i < dlg.suggest_count; i++) {
            d->suggest[i] = gfx_rect_make(b.x + 22 + (i % 3) * (sw + 10), y + (i / 3) * 36, sw,
                                          LOOK_BUTTON_H);
        }
        y += ((dlg.suggest_count + 2) / 3) * 36;
    }
    d->problem_y = y + 4;
}

void dialog_draw(struct gfx_surface *s, const struct layout *l)
{
    if (dlg.kind == DIALOG_NONE)
        return;
    struct dialog_layout d;
    dialog_layout(l, &d);
    look_dim(s, l->all);
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    struct gfx_rect b = dlg.box;
    struct gfx_rect saved = s->clip;
    if (dlg.kind == DIALOG_PROPERTIES) {
        int32_t y = look_dialog(s, b, dlg.title) + 10;
        const struct song *song = NULL;
        long i = library_find_id(&app.lib, dlg.song_id);
        if (i >= 0)
            song = &app.lib.songs[i];
        int32_t text_w = b.w - 44;
        if (song != NULL && b.w >= 480) {
            struct gfx_rect art = gfx_rect_make(b.x + b.w - 22 - 112, y, 112, 112);
            draw_cover_or_initials(s, art, song, song_album(song)[0] ? song_album(song)
                                                                     : song_title(song), 8);
            text_w -= 124;
        }
        gfx_set_clip(s, gfx_rect_intersect(saved, b));
        for (int k = 0; k < dlg.lines; k++) {
            int32_t w = k < 5 ? text_w : b.w - 44;
            gfx_draw_text_in(s, small, gfx_rect_make(b.x + 22, y, 100, 22), dlg.label[k],
                             GFX_ALIGN_LEFT, LOOK_TEXT_3);
            gfx_draw_text_in(s, font, gfx_rect_make(b.x + 126, y, w - 104, 22), dlg.value[k],
                             GFX_ALIGN_LEFT,
                             strcmp(dlg.label[k], "Can't play") == 0 ? LOOK_WARNING : LOOK_TEXT);
            y += 24;
        }
        s->clip = saved;
        look_button(s, d.ok, "Close", LOOK_BUTTON_PRIMARY, dlg.hot == B_OK ? LOOK_HOT : 0);
        return;
    }

    look_dialog(s, b, "Library folders");
    gfx_set_clip(s, gfx_rect_intersect(saved, b));
    gfx_draw_text(s, small, b.x + 22, d.list_y - 18,
                  "Music looks for songs in these folders and the folders inside them.",
                  LOOK_TEXT_3);
    for (size_t i = 0; i < app.lib.folder_count; i++) {
        struct gfx_rect r = d.folder_row[i];
        gfx_fill_round_rect(s, r, 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x08));
        gfx_draw_text_fit(s, font, r.x + 12, r.y + 7, app.lib.folders[i], r.w - 130, LOOK_TEXT);
        look_button(s, d.remove[i], "Remove", LOOK_BUTTON_NORMAL,
                    dlg.hot == B_REMOVE + (int)i ? LOOK_HOT : 0);
    }
    if (app.lib.folder_count == 0)
        gfx_draw_text(s, font, b.x + 34, d.list_y + 8, "No folders: the library is empty.",
                      LOOK_TEXT_3);
    gfx_draw_text(s, small, b.x + 22, d.field_y, "Add a folder (type its path):", LOOK_TEXT_2);
    look_field(s, d.field, dlg.field, dlg.field_length, dlg.field_length, dlg.field_length,
               "/disk0/Music", LOOK_FOCUS);
    look_button(s, d.add, "Add", LOOK_BUTTON_PRIMARY, dlg.hot == B_ADD ? LOOK_HOT : 0);
    if (dlg.suggest_count > 0) {
        gfx_draw_text(s, small, b.x + 22, d.suggest_y, "Or add one of these:", LOOK_TEXT_2);
        for (int i = 0; i < dlg.suggest_count; i++) {
            char label[MUSIC_PATH_MAX + 4];
            snprintf(label, sizeof label, "+ %s", dlg.suggest[i]);
            look_button(s, d.suggest[i], NULL, LOOK_BUTTON_NORMAL,
                        dlg.hot == B_SUGGEST + i ? LOOK_HOT : 0);
            gfx_draw_text_in(s, font, gfx_rect_inset(d.suggest[i], 8), label, GFX_ALIGN_CENTER,
                             LOOK_TEXT);
        }
    }
    if (dlg.problem[0] != '\0')
        gfx_draw_text_fit(s, font, b.x + 22, d.problem_y, dlg.problem, b.w - 44, LOOK_WARNING);
    else if (app.lib.scanning)
        gfx_draw_text_fit(s, font, b.x + 22, d.problem_y, "Looking for music...", b.w - 44,
                          LOOK_ACCENT_HOVER);
    s->clip = saved;
    look_button(s, d.rescan, "Scan again", LOOK_BUTTON_NORMAL,
                (dlg.hot == B_RESCAN ? LOOK_HOT : 0) | (app.lib.scanning ? LOOK_OFF : 0));
    look_button(s, d.ok, "Done", LOOK_BUTTON_NORMAL, dlg.hot == B_OK ? LOOK_HOT : 0);
}

static int dialog_hit(const struct dialog_layout *d, int32_t x, int32_t y)
{
    if (gfx_rect_contains(d->ok, x, y))
        return B_OK;
    if (dlg.kind != DIALOG_FOLDERS)
        return B_NONE;
    if (gfx_rect_contains(d->add, x, y))
        return B_ADD;
    if (gfx_rect_contains(d->rescan, x, y))
        return B_RESCAN;
    for (size_t i = 0; i < app.lib.folder_count; i++)
        if (gfx_rect_contains(d->remove[i], x, y))
            return B_REMOVE + (int)i;
    for (int i = 0; i < dlg.suggest_count; i++)
        if (gfx_rect_contains(d->suggest[i], x, y))
            return B_SUGGEST + i;
    return B_NONE;
}

static void try_add(const char *path)
{
    char clean[MUSIC_PATH_MAX];
    strlcpy(clean, path, sizeof clean);
    size_t n = strlen(clean);
    while (n > 0 && (clean[n - 1] == ' ' || clean[n - 1] == '\n'))
        clean[--n] = '\0';
    if (clean[0] != '/') {
        snprintf(dlg.problem, sizeof dlg.problem, "Type a whole path, starting with / "
                 "(like /disk0/Music).");
        return;
    }
    int err = add_library_folder(clean);
    if (err == -EEXIST)
        snprintf(dlg.problem, sizeof dlg.problem, "%s is already in the library.", clean);
    else if (err == -ENOSPC)
        snprintf(dlg.problem, sizeof dlg.problem, "The library can have at most %d folders.",
                 LIBRARY_MAX_FOLDERS);
    else if (err == -ENOTDIR)
        snprintf(dlg.problem, sizeof dlg.problem, "%s is a file, not a folder.", clean);
    else if (err < 0)
        snprintf(dlg.problem, sizeof dlg.problem, "%s can't be added: %s.", clean,
                 error_name(-err));
    else {
        dlg.problem[0] = '\0';
        app_message(false, "Added %s to the library; looking for music in it.", clean);
    }
    dialog_refresh();
}

static void press(int b)
{
    if (b == B_OK) {
        dialog_close();
    } else if (b == B_ADD) {
        try_add(dlg.field);
    } else if (b == B_RESCAN && !app.lib.scanning) {
        library_folders_changed();
    } else if (b >= B_SUGGEST && b < B_SUGGEST + dlg.suggest_count) {
        char path[MUSIC_PATH_MAX];
        strlcpy(path, dlg.suggest[b - B_SUGGEST], sizeof path);
        if (strncmp(path, app.home, strlen(app.home)) == 0 && strstr(path, "/Music") != NULL) {
            struct file_info info;
            if (file_stat(path, &info) < 0)
                dir_create(path);
        }
        try_add(path);
    } else if (b >= B_REMOVE && b < B_REMOVE + (int)app.lib.folder_count) {
        size_t i = (size_t)(b - B_REMOVE);
        char name[MUSIC_PATH_MAX];
        strlcpy(name, app.lib.folders[i], sizeof name);
        if (library_remove_folder(&app.lib, i)) {
            app_message(false, "Removed %s from the library (the files are still there).", name);
            library_folders_changed();
        }
    }
}

void dialog_pointer(const struct input_event *e)
{
    struct gfx_surface *s = app_surface();
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    struct dialog_layout d;
    dialog_layout(&l, &d);
    int b = dialog_hit(&d, e->x, e->y);
    if (b != dlg.hot) {
        dlg.hot = b;
        app_invalidate(DIRTY_ALL);
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT))
        press(b);
}

void dialog_key(const struct input_event *e)
{
    if (e->key == KEY_ESCAPE) {
        dialog_close();
        return;
    }
    if (dlg.kind == DIALOG_PROPERTIES) {
        if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_SPACE)
            dialog_close();
        return;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        try_add(dlg.field);
        return;
    }
    if (e->key == KEY_BACKSPACE) {
        if (dlg.field_length > 0) {
            do
                dlg.field_length--;
            while (dlg.field_length > 0 &&
                   ((unsigned char)dlg.field[dlg.field_length] & 0xC0) == 0x80);
            dlg.field[dlg.field_length] = '\0';
        }
        return;
    }
    if (e->codepoint >= 0x20 && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        char bytes[4];
        size_t n = gfx_utf8_encode(e->codepoint, bytes);
        if (n > 0 && dlg.field_length + n < sizeof dlg.field) {
            memcpy(dlg.field + dlg.field_length, bytes, n);
            dlg.field_length += n;
            dlg.field[dlg.field_length] = '\0';
            dlg.problem[0] = '\0';
        }
    }
}
