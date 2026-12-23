/*
 * dialogs.c - Music's two dialogs on kui: Properties (what is known about
 * a song, with its cover) and Library folders (the folders Music looks
 * in: remove one, type a path, take a suggestion, or browse with the
 * system's folder chooser).
 *
 * The state is in `app` (music.h); ui.c calls dialog_view, main.c hands
 * the dialogs' messages to dialog_update. Both are kui dialogs: modal
 * layers in the window's middle, Esc closes them, Tab moves between their
 * controls, and agents see and press the same buttons a person does.
 * Removing a folder from the library deletes nothing on the disk (the
 * message says so) and can be undone by adding it again, so it needs no
 * confirmation.
 */
#include "music.h"
#include "wm/wm.h"

void dialog_close(void)
{
    app.dialog = DIALOG_NONE;
    app.dialog_generation++;
}

/* --------------------------------------------------------- Properties -- */

static void prop(const char *label, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void prop(const char *label, const char *format, ...)
{
    if (app.prop_lines >= PROP_LINES)
        return;
    va_list args;
    va_start(args, format);
    vsnprintf(app.prop_value[app.prop_lines], sizeof app.prop_value[0], format, args);
    va_end(args);
    if (app.prop_value[app.prop_lines][0] == '\0')
        return;
    strlcpy(app.prop_label[app.prop_lines], label, sizeof app.prop_label[0]);
    app.prop_lines++;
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
    dialog_close();
    app.dialog = DIALOG_PROPERTIES;
    app.prop_lines = 0;
    app.prop_song_id = s->id;
    strlcpy(app.prop_title, song_title(s), sizeof app.prop_title);
    char why[160];
    if (!song_can_play(s, why, sizeof why))
        prop("Can't play", "%s.", why);
    prop("Title", "%s", s->title ? s->title : "");
    prop("Artist", "%s", s->artist ? s->artist : "");
    prop("Album", "%s", s->album ? s->album : "");
    if (s->album_artist && (!s->artist || strcmp(s->album_artist, s->artist) != 0))
        prop("Album artist", "%s", s->album_artist);
    if (s->track > 0) {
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
    if (s->cover_size > 0) {
        size_text(s->cover_size, size, sizeof size);
        prop("Cover", "Picture, %s", size);
    }
}

/* ----------------------------------------------------- Library folders -- */

/* Folders worth suggesting: the home's Music, the home, and the disks. */
void dialog_refresh(void)
{
    if (app.dialog != DIALOG_FOLDERS)
        return;
    app.suggest_count = 0;
    char candidates[SUGGEST_MAX + 3][MUSIC_PATH_MAX];
    int n = 0;
    snprintf(candidates[n++], MUSIC_PATH_MAX, "%s/Music", app.home);
    snprintf(candidates[n++], MUSIC_PATH_MAX, "%s", app.home);
    snprintf(candidates[n++], MUSIC_PATH_MAX, "/disk");
    for (int d = 0; d < 8 && n < SUGGEST_MAX + 3; d++)
        snprintf(candidates[n++], MUSIC_PATH_MAX, "/disk%d", d);
    for (int i = 0; i < n && app.suggest_count < SUGGEST_MAX; i++) {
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
            strlcpy(app.suggest[app.suggest_count++], candidates[i], MUSIC_PATH_MAX);
    }
}

void dialog_folders(void)
{
    menu_close();
    dialog_close();
    app.dialog = DIALOG_FOLDERS;
    app.problem[0] = '\0';
    strlcpy(app.field, app.last_folder[0] ? app.last_folder : "/disk0", sizeof app.field);
    dialog_refresh();
    /* the path box takes the keys, as before (after the frame that has it) */
    kui_id d = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                            kui_key_n("dialog", app.dialog_generation));
    focus_soon(kui_child_id(kui_child_id(kui_child_id(d, kui_key("content")), kui_key("add")),
                            kui_key("path")));
}

/* Add the folder at `path` (typed, suggested or chosen): its problem in
 * words under the field, or a message that the scan has started. */
static void try_add(const char *path)
{
    char clean[MUSIC_PATH_MAX];
    strlcpy(clean, path, sizeof clean);
    size_t n = strlen(clean);
    while (n > 0 && (clean[n - 1] == ' ' || clean[n - 1] == '\n'))
        clean[--n] = '\0';
    while (n > 1 && clean[n - 1] == '/')        /* "/disk0/Music/" is the same folder */
        clean[--n] = '\0';
    if (clean[0] != '/') {
        snprintf(app.problem, sizeof app.problem, "Type a whole path, starting with / "
                 "(like /disk0/Music).");
        return;
    }
    int err = add_library_folder(clean);
    if (err == -EEXIST)
        snprintf(app.problem, sizeof app.problem, "%s is already in the library.", clean);
    else if (err == -ENOSPC)
        snprintf(app.problem, sizeof app.problem, "The library can have at most %d folders.",
                 LIBRARY_MAX_FOLDERS);
    else if (err == -ENOTDIR)
        snprintf(app.problem, sizeof app.problem, "%s is a file, not a folder.", clean);
    else if (err < 0)
        snprintf(app.problem, sizeof app.problem, "%s can't be added: %s.", clean,
                 error_name(-err));
    else {
        app.problem[0] = '\0';
        app_message(false, "Added %s to the library; looking for music in it.", clean);
    }
    dialog_refresh();
}

/* A suggestion: the home's Music folder is made if it is missing. */
static void add_suggestion(int i)
{
    if (i < 0 || i >= app.suggest_count)
        return;
    char path[MUSIC_PATH_MAX], music[MUSIC_PATH_MAX];
    strlcpy(path, app.suggest[i], sizeof path);
    snprintf(music, sizeof music, "%s/Music", app.home);
    if (app.home[0] == '/' && strcmp(path, music) == 0 && !app.scene) {
        struct file_info info;
        if (file_stat(path, &info) == -ENOENT) {
            int err = dir_create(path);
            if (err < 0 && err != -EEXIST) {
                snprintf(app.problem, sizeof app.problem, "%s can't be made: %s.", path,
                         error_name(-err));
                return;
            }
        }
    }
    try_add(path);
}

static void remove_folder(size_t i)
{
    if (i >= app.lib.folder_count)
        return;
    char name[MUSIC_PATH_MAX];
    strlcpy(name, app.lib.folders[i], sizeof name);
    if (library_remove_folder(&app.lib, i)) {
        app_message(false, "Removed %s from the library (the files are still there).", name);
        library_folders_changed();
    }
}

/* The dialogs' messages: true if it was one of theirs. */
bool dialog_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_DIALOG:
        if (m->what == KUI_WHAT_CLOSE) {
            lists_dialog_closed();
            dialog_close();
        }
        return true;
    case MSG_DLG_DONE:
        lists_dialog_closed();
        dialog_close();
        return true;
    case MSG_DLG_FIELD:
        if (m->text != NULL) {
            size_t n = m->text_len < sizeof app.field - 1 ? m->text_len : sizeof app.field - 1;
            memcpy(app.field, m->text, n);
            app.field[n] = '\0';
            app.problem[0] = '\0';
            if (m->value == KUI_EDIT_SUBMIT)
                try_add(app.field);
        }
        return true;
    case MSG_DLG_ADD:
        try_add(app.field);
        return true;
    case MSG_DLG_RESCAN:
        if (!app.lib.scanning)
            library_folders_changed();
        return true;
    case MSG_DLG_BROWSE: {
        int r = app.scene ? -ENOSYS
                          : kui_choose(app.kui, MSG_DLG_CHOSEN, WM_CHOOSE_FOLDER,
                                       app.field[0] == '/' ? app.field : app.home, NULL, NULL);
        if (r < 0)
            snprintf(app.problem, sizeof app.problem, "The folder chooser can't open: %s.",
                     error_name(-r));
        return true;
    }
    case MSG_DLG_CHOSEN:
        if (m->what != KUI_WHAT_CHOSEN)
            return true;
        if (m->value >= 0)
            handle_close((int)m->value);    /* only the path is wanted */
        if (m->value == -ECANCELED)
            return true;
        if (m->value < 0) {
            snprintf(app.problem, sizeof app.problem, "No folder was chosen: %s.",
                     error_name((int)-m->value));
            return true;
        }
        if (m->text != NULL && m->text_len > 0 && m->text_len < sizeof app.field) {
            memcpy(app.field, m->text, m->text_len);
            app.field[m->text_len] = '\0';
            if (app.dialog == DIALOG_FOLDERS)
                try_add(app.field);
        }
        return true;
    default:
        break;
    }
    if (m->msg >= MSG_DLG_REMOVE && m->msg < MSG_DLG_REMOVE + LIBRARY_MAX_FOLDERS) {
        remove_folder(m->msg - MSG_DLG_REMOVE);
        return true;
    }
    if (m->msg >= MSG_DLG_SUGGEST && m->msg < MSG_DLG_SUGGEST + SUGGEST_MAX) {
        add_suggestion((int)(m->msg - MSG_DLG_SUGGEST));
        return true;
    }
    return lists_dialog_update(m);
}

/* ---------------------------------------------------------- the views -- */

static void properties_view(kui_ui *ui, struct art_ref *ref, struct kui_painter *painter)
{
    const struct song *song = song_by_id(app.prop_song_id);
    int32_t w = 560, h = 76 + app.prop_lines * 24 + 64;
    if (w > app.window_w - 24)
        w = app.window_w - 24;
    if (h > app.window_h - 24)
        h = app.window_h - 24;
    bool art = song != NULL && w >= 480;
    if (art) {
        memset(ref, 0, sizeof *ref);
        ref->kind = ART_COVER;
        ref->radius = 8;
        ref->cover = cover_for(song);
        ref->cover_id = song->id;
        strlcpy(ref->name, song_album(song)[0] ? song_album(song) : song_title(song),
                sizeof ref->name);
        art_painter(painter, ref);
    }
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", app.dialog_generation),
                              .msg = MSG_DIALOG, .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = 22, .top = 18, .right = 22, .bottom = 22 },
                              .name = "Song properties"),
                    app.prop_title);
    /* The cover at the top right, the lines beside it and then under it
     * at the dialog's whole width (a long path is seen whole, as before) */
    kui_stack(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW, .flags = KUI_CLIP) {
        kui_column(ui, KUI_KEY("lines"), .width = KUI_GROW, .height = KUI_GROW) {
            for (int k = 0; k < app.prop_lines; k++) {
                bool warn = strcmp(app.prop_label[k], "Can't play") == 0;
                bool beside = art && (k + 1) * 24 <= 112 + 12;
                kui_row(ui, KUI_KEY_N("line", (uint64_t)k), .width = KUI_GROW,
                        .height = KUI_FIXED(24), .gap = 4, .align_y = KUI_CENTER,
                        .pad = { .right = beside ? 124 : 0 }) {
                    kui_text(ui, app.prop_label[k], KUI_KEY("label"), .width = KUI_FIXED(100),
                             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
                    kui_text(ui, app.prop_value[k], KUI_KEY("value"), .width = KUI_GROW,
                             .color = KUI_TOKEN(warn ? KUI_C_WARNING : KUI_C_TEXT),
                             .name = app.prop_label[k]);
                }
            }
        }
        if (art)
            kui_row(ui, KUI_KEY("art"), .width = KUI_GROW, .height = KUI_FIXED(112),
                    .align_x = KUI_END)
                kui_custom(ui, KUI_KEY("cover"), .width = KUI_FIXED(112),
                           .height = KUI_FIXED(112), .painter = painter,
                           .name = "Cover");
    }
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32),
            .align_x = KUI_END) {
        kui_button(ui, "Close", KUI_KEY("close"), .msg = MSG_DLG_DONE,
                   .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(96),
                   .height = KUI_FIXED(32));
    }
    kui_close(ui);
}

static void folders_view(kui_ui *ui)
{
    int32_t w = 600;
    int rows = app.lib.folder_count > 0 ? (int)app.lib.folder_count : 1;
    int srows = (app.suggest_count + 2) / 3;
    int32_t h = 70 + rows * 36 + 34 + 44 + (srows > 0 ? 30 + srows * 36 : 0) + 30 + 64;
    if (w > app.window_w - 24)
        w = app.window_w - 24;
    if (h > app.window_h - 24)
        h = app.window_h - 24;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", app.dialog_generation),
                              .msg = MSG_DIALOG, .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = 22, .top = 18, .right = 22, .bottom = 22 },
                              .name = "Library folders"),
                    "Library folders");
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW, .flags = KUI_CLIP) {
        kui_text(ui, "Music looks for songs in these folders and the folders inside them.",
                 KUI_KEY("intro"), .width = KUI_GROW, .height = KUI_FIXED(22),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        for (size_t i = 0; i < app.lib.folder_count; i++) {
            char remove_name[MUSIC_PATH_MAX + 16];
            snprintf(remove_name, sizeof remove_name, "Remove %s", app.lib.folders[i]);
            kui_row(ui, KUI_KEY_N("folder", i), .width = KUI_GROW, .height = KUI_FIXED(36),
                    .pad = { .bottom = 4 }) {
                kui_row(ui, KUI_KEY("face"), .width = KUI_GROW, .height = KUI_GROW,
                        .pad = { .left = 12, .right = 4 }, .gap = 8, .align_y = KUI_CENTER,
                        .radius = 6, .background = KUI_TOKEN(KUI_C_HOVER)) {
                    kui_text(ui, app.lib.folders[i], KUI_KEY("path"), .width = KUI_GROW);
                    kui_button(ui, "Remove", KUI_KEY("remove"), .width = KUI_FIXED(90),
                               .msg = MSG_DLG_REMOVE + (uint32_t)i, .name = remove_name,
                               .tooltip = "Stop looking in this folder (the files stay)");
                }
            }
        }
        if (app.lib.folder_count == 0)
            kui_text(ui, "No folders: the library is empty.", KUI_KEY("none"),
                     .width = KUI_GROW, .height = KUI_FIXED(36), .pad = { .left = 12 },
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_text(ui, "Add a folder (type its path):", KUI_KEY("add-label"), .width = KUI_GROW,
                 .height = KUI_FIXED(34), .pad = { .top = 10 }, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("add"), .width = KUI_GROW, .height = KUI_FIXED(44), .gap = 8) {
            kui_field(ui, app.field, KUI_KEY("path"), .width = KUI_GROW, .height = KUI_FIXED(30),
                      .msg = MSG_DLG_FIELD, .max_length = MUSIC_PATH_MAX - 1,
                      .placeholder = "/disk0/Music", .name = "Folder to add");
            kui_button(ui, "Browse...", KUI_KEY("browse"), .width = KUI_FIXED(96),
                       .msg = MSG_DLG_BROWSE, .flags = app_standalone() ? KUI_DISABLED : 0,
                       .tooltip = "Choose a folder");
            kui_button(ui, "Add", KUI_KEY("add-button"), .width = KUI_FIXED(90),
                       .variant = KUI_BUTTON_PRIMARY, .msg = MSG_DLG_ADD);
        }
        if (app.suggest_count > 0) {
            kui_text(ui, "Or add one of these:", KUI_KEY("suggest-label"), .width = KUI_GROW,
                     .height = KUI_FIXED(24), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            for (int r = 0; r < srows; r++)
                kui_row(ui, KUI_KEY_N("suggest-row", (uint64_t)r), .width = KUI_GROW,
                        .height = KUI_FIXED(36), .gap = 10) {
                    for (int k = r * 3; k < r * 3 + 3; k++) {
                        if (k >= app.suggest_count) {
                            kui_box(ui, .width = KUI_GROW);
                            continue;
                        }
                        char label[MUSIC_PATH_MAX + 4];
                        snprintf(label, sizeof label, "+ %s", app.suggest[k]);
                        kui_button(ui, label, KUI_KEY_N("suggest", (uint64_t)k),
                                   .width = KUI_GROW, .msg = MSG_DLG_SUGGEST + (uint32_t)k,
                                   .tooltip = app.suggest[k]);
                    }
                }
        }
        const char *line = app.problem[0] ? app.problem
                         : app.lib.scanning ? "Looking for music..." : "";
        kui_text(ui, line, KUI_KEY("problem"), .width = KUI_GROW, .height = KUI_FIXED(26),
                 .pad = { .top = 4 },
                 .color = KUI_TOKEN(app.problem[0] ? KUI_C_WARNING : KUI_C_ACCENT_HOVER));
    }
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 12,
            .align_x = KUI_END) {
        kui_button(ui, "Scan again", KUI_KEY("rescan"), .width = KUI_FIXED(120),
                   .height = KUI_FIXED(32), .msg = MSG_DLG_RESCAN,
                   .flags = app.lib.scanning ? KUI_DISABLED : 0,
                   .tooltip = "Look through the folders again");
        kui_button(ui, "Done", KUI_KEY("done"), .width = KUI_FIXED(96), .height = KUI_FIXED(32),
                   .msg = MSG_DLG_DONE);
    }
    kui_close(ui);
}

void dialog_view(kui_ui *ui, struct art_ref *ref, struct kui_painter *painter)
{
    if (app.dialog == DIALOG_PROPERTIES)
        properties_view(ui, ref, painter);
    else if (app.dialog == DIALOG_FOLDERS)
        folders_view(ui);
    else
        lists_dialog_view(ui);
}
