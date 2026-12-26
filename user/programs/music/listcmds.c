/*
 * listcmds.c - playlists in Music's window: the Playlists view's tiles,
 * making, renaming and deleting a list, adding songs to one, and the
 * queue kept between runs. The lists themselves (and their file) are
 * playlist.c; this is what the person - or an agent through kui_act -
 * does with them, and the three small dialogs that ask.
 *
 * SAVED AT ONCE. A playlist is the person's work: every change is written
 * (file_save_atomic) when it is made, not at exit, so a crash or a power
 * cut loses nothing done before it. The queue is written at exit only
 * (it changes all the time and is easy to make again).
 *
 * PEOPLE AND AGENTS (docs/AI.md 3.1). Every button and box is named in
 * the meaning tree; an agent can make, fill and rename lists like a
 * person. Deleting asks first, and the dialog's Delete is KUI_PERSON_ONLY:
 * an agent can open the question but only the person can answer it (kui
 * refuses the agent's press with -EACCES, naming the rule). A refusal
 * here (a name in use, too many lists, a full list) says which limit.
 */
#include "music.h"

/* ---------------------------------------------------------- the file -- */

void playlists_start(void)
{
    size_t skipped = 0;
    int err = playlists_load(&app.playlists, PLAYLISTS_PATH, &skipped);
    if (err < 0 && err != -ENOENT)
        app_message(true, "The playlists could not be read (%s); they are kept as they are "
                    "until one is changed.", error_name(-err));
    else if (skipped > 0)
        app_message(true, "%zu line%s of the playlists file %s damaged and left out.", skipped,
                    skipped == 1 ? "" : "s", skipped == 1 ? "was" : "were");
    /* A file that couldn't be read is not overwritten by an empty list
     * until the person changes one (then theirs is what counts): the
     * queue kept at exit alone doesn't save over it. */
    app.playlists_unreadable = err < 0 && err != -ENOENT;
    app.playlists_dirty = false;
}

void playlists_store(void)
{
    if (!app.playlists_dirty || app.scene)
        return;
    int err = playlists_save(&app.playlists, PLAYLISTS_PATH);
    if (err < 0) {
        app_message(true, "The playlists could not be saved: %s.", error_name(-err));
        return;                             /* dirty: tried again next change */
    }
    app.playlists_dirty = false;
    app.playlists_unreadable = false;       /* the file is the person's lists now */
}

/* The queue as paths, in its order, for next time. */
void playlists_keep_queue(void)
{
    struct playlist *q = &app.playlists.queue;
    while (q->count > 0)
        playlist_remove_at(q, q->count - 1);
    long current = -1;
    for (size_t i = 0; i < app.queue.count; i++) {
        const struct song *s = song_by_id(app.queue.items[i]);
        if (s == NULL || s->transient || playlist_add_path(q, s->path) < 0)
            continue;                       /* opened files and the full rest stay out */
        if ((long)i == app.queue.current)
            current = (long)q->count - 1;
    }
    bool had = app.playlists.has_queue;
    app.playlists.has_queue = q->count > 0;
    app.playlists.queue_current = current;
    if ((had || app.playlists.has_queue) && !app.playlists_unreadable)
        app.playlists_dirty = true;     /* never over a file not read */
}

/* At start: the saved queue, when its current song is the one to resume. */
bool playlists_restore_queue(const char *resume_path)
{
    struct playlists *pl = &app.playlists;
    if (!pl->has_queue || pl->queue_current < 0 ||
        (size_t)pl->queue_current >= pl->queue.count ||
        strcmp(pl->queue.paths[pl->queue_current], resume_path) != 0)
        return false;
    uint32_t *ids = malloc(pl->queue.count * sizeof *ids);
    if (ids == NULL)
        return false;
    size_t n = 0, start = 0;
    for (size_t i = 0; i < pl->queue.count; i++) {
        long k = library_find_path(&app.lib, pl->queue.paths[i]);
        if (k < 0 || !song_can_play(&app.lib.songs[k], NULL, 0))
            continue;                       /* gone, or not playable now */
        if (i == (size_t)pl->queue_current)
            start = n;
        ids[n++] = app.lib.songs[k].id;
    }
    bool ok = n > 0 && library_find_path(&app.lib, resume_path) >= 0;
    if (ok) {
        /* in the order it was in; shuffle stays on for what comes next */
        bool shuffle = app.queue.shuffle;
        app.queue.shuffle = false;
        ok = queue_set(&app.queue, ids, n, start) == 0;
        app.queue.shuffle = shuffle;
    }
    free(ids);
    return ok;
}

/* -------------------------------------------------- the view's helpers -- */

size_t playlist_groups(struct group **out)
{
    *out = NULL;
    size_t n = app.playlists.count;
    if (n == 0)
        return 0;
    struct group *g = calloc(n, sizeof *g);
    if (g == NULL) {
        app_message(true, "Not enough memory to show the playlists.");
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        const struct playlist *p = &app.playlists.lists[i];
        size_t len = strlen(p->name) + 1;
        g[i].name = malloc(len);
        if (g[i].name == NULL) {
            library_groups_free(g, i);
            app_message(true, "Not enough memory to show the playlists.");
            return 0;
        }
        memcpy(g[i].name, p->name, len);
        g[i].first_song = UINT32_MAX;
        uint64_t ms = 0;
        for (size_t k = 0; k < p->count; k++) {
            long s = library_find_path(&app.lib, p->paths[k]);
            if (s < 0)
                continue;
            if (g[i].first_song == UINT32_MAX)
                g[i].first_song = (uint32_t)s;      /* its cover is the list's */
            ms += app.lib.songs[s].duration_ms;
        }
        g[i].songs = (uint32_t)p->count;
        g[i].duration_ms = ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
    }
    *out = g;
    return n;
}

uint32_t *playlist_ids(size_t index, size_t *count)
{
    *count = 0;
    if (index >= app.playlists.count)
        return NULL;
    const struct playlist *p = &app.playlists.lists[index];
    uint32_t *ids = malloc((p->count ? p->count : 1) * sizeof *ids);
    if (ids == NULL)
        return NULL;
    for (size_t k = 0; k < p->count; k++) {
        long s = library_find_path(&app.lib, p->paths[k]);
        if (s >= 0 && song_can_play(&app.lib.songs[s], NULL, 0))
            ids[(*count)++] = app.lib.songs[s].id;
    }
    return ids;
}

/* ---------------------------------------------------------- commands -- */

static const char *refusal(long err)
{
    switch (err) {
    case -EEXIST:       return "a playlist has that name already";
    case -EINVAL:       return "the name is empty or holds a tab or another control character";
    case -ENAMETOOLONG: return "the name is longer than 63 bytes";
    case -ENOSPC:       return "Music keeps at most 100 playlists";
    case -ENOMEM:       return "there is not enough memory";
    default:            return error_name((int)-err);
    }
}

static void open_dialog(enum dialog_kind kind)
{
    menu_close();
    dialog_close();
    app.dialog = kind;
    app.problem[0] = '\0';
    dialog_refresh();
    kui_id d = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                            kui_key_n("dialog", app.dialog_generation));
    if (kind == DIALOG_NAME)
        focus_soon(kui_child_id(kui_child_id(d, kui_key("content")), kui_key("name")));
}

static void ask_name(enum name_for purpose, long target, const char *start)
{
    app.name_for = purpose;
    app.name_target = target;
    strlcpy(app.name_field, start, sizeof app.name_field);
    open_dialog(DIALOG_NAME);
}

/* A name not yet used: "Playlist 1", "Playlist 2"... */
static void fresh_name(const char *base, char *out, size_t size)
{
    for (int i = 1; i <= PLAYLISTS_MAX + 1; i++) {
        snprintf(out, size, "%s %d", base, i);
        if (playlist_find(&app.playlists, out) < 0)
            return;
    }
}

void cmd_new_playlist(void)
{
    char name[PLAYLIST_NAME_MAX];
    fresh_name("Playlist", name, sizeof name);
    if (app.dialog != DIALOG_ADD_TO)
        lists_dialog_closed();          /* from Add to: with its songs */
    ask_name(NAME_NEW, -1, name);
}

void cmd_save_queue_as(void)
{
    if (app.queue.count == 0) {
        app_message(false, "The queue is empty: there is nothing to save.");
        return;
    }
    char name[PLAYLIST_NAME_MAX];
    fresh_name("Queue", name, sizeof name);
    ask_name(NAME_SAVE_QUEUE, -1, name);
}

void cmd_rename_playlist(long index)
{
    if (index < 0 || (size_t)index >= app.playlists.count)
        return;
    ask_name(NAME_RENAME, index, app.playlists.lists[index].name);
}

void cmd_delete_playlist(long index)
{
    if (index < 0 || (size_t)index >= app.playlists.count)
        return;
    app.name_target = index;
    open_dialog(DIALOG_DELETE);
}

void cmd_add_to_playlist(uint32_t *ids, size_t count)
{
    free(app.pending_ids);
    app.pending_ids = ids;
    app.pending_count = count;
    if (count == 0) {
        app_message(false, "There is nothing here that Music can add.");
        free(app.pending_ids);
        app.pending_ids = NULL;
        return;
    }
    app.add_choice = app.playlists.count > 0 ? 0 : -1;
    open_dialog(DIALOG_ADD_TO);
}

void lists_dialog_closed(void)
{
    free(app.pending_ids);
    app.pending_ids = NULL;
    app.pending_count = 0;
}

static void changed(void)
{
    app.playlists.version++;
    app.playlists_dirty = true;
    playlists_store();
    app.rows_stale = true;
}

/* Put the pending songs (or the queue) at the end of list `index`;
 * says how many went in and, when not all, which limit stopped them. */
static void fill(size_t index, const uint32_t *ids, size_t count)
{
    struct playlist *p = &app.playlists.lists[index];
    size_t added = 0;
    int err = 0;
    for (size_t i = 0; i < count && err == 0; i++) {
        const struct song *s = song_by_id(ids[i]);
        if (s == NULL)
            continue;
        err = playlist_add_path(p, s->path);
        added += err == 0;
    }
    changed();
    if (err == -ENOSPC)
        app_message(true, "%s is full (a playlist holds at most %d songs): %zu of %zu added.",
                    p->name, PLAYLIST_SONGS_MAX, added, count);
    else if (err < 0)
        app_message(true, "Only %zu of %zu songs were added to %s: %s.", added, count, p->name,
                    error_name(-err));
    else
        app_message(false, "Added %zu song%s to %s.", added, added == 1 ? "" : "s", p->name);
}

void playlist_fill_open(const uint32_t *ids, size_t count)
{
    const struct playlist *p = open_playlist();
    if (p == NULL)
        return;
    fill((size_t)(p - app.playlists.lists), ids, count);
}

static void name_ok(void)
{
    long err;
    if (app.name_for == NAME_RENAME) {
        err = playlist_rename(&app.playlists, (size_t)app.name_target, app.name_field);
        if (err == 0) {
            if (app.view == VIEW_PLAYLISTS && app.group_open == app.name_target)
                strlcpy(app.group_name, app.playlists.lists[app.name_target].name,
                        sizeof app.group_name);
            changed();
            dialog_close();
        }
    } else {
        err = playlist_create(&app.playlists, app.name_field);
        if (err >= 0) {
            size_t index = (size_t)err;
            if (app.name_for == NAME_SAVE_QUEUE)
                fill(index, app.queue.items, app.queue.count);
            else if (app.pending_count > 0)
                fill(index, app.pending_ids, app.pending_count);
            else {
                changed();
                app_message(false, "Made the playlist %s. Right-click songs and choose Add to "
                            "playlist to fill it.", app.playlists.lists[index].name);
            }
            lists_dialog_closed();
            dialog_close();
            err = 0;
        }
    }
    if (err < 0)
        snprintf(app.problem, sizeof app.problem, "Not saved: %s.", refusal(err));
}

static void add_ok(void)
{
    if (app.add_choice < 0 || (size_t)app.add_choice >= app.playlists.count) {
        snprintf(app.problem, sizeof app.problem, "Choose a playlist first, or make a new one.");
        return;
    }
    fill((size_t)app.add_choice, app.pending_ids, app.pending_count);
    lists_dialog_closed();
    dialog_close();
}

static void delete_ok(void)
{
    long index = app.name_target;
    if (index < 0 || (size_t)index >= app.playlists.count) {
        dialog_close();
        return;
    }
    char name[PLAYLIST_NAME_MAX];
    strlcpy(name, app.playlists.lists[index].name, sizeof name);
    if (playlist_delete(&app.playlists, (size_t)index) == 0) {
        if (app.view == VIEW_PLAYLISTS && app.group_open >= 0)
            cmd_back();                     /* its page is gone */
        changed();
        app_message(false, "Deleted the playlist %s. Its songs are still in the library.", name);
    }
    dialog_close();
}

bool lists_dialog_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_DLG_NAME:
        if (m->text != NULL) {
            size_t n = m->text_len < sizeof app.name_field - 1 ? m->text_len
                                                              : sizeof app.name_field - 1;
            memcpy(app.name_field, m->text, n);
            app.name_field[n] = '\0';
            utf8_trim(app.name_field);
            app.problem[0] = '\0';
            if (m->value == KUI_EDIT_SUBMIT)
                name_ok();
        }
        return true;
    case MSG_DLG_LIST:
        if (m->value >= 0 && (size_t)m->value < app.playlists.count) {
            app.add_choice = m->value;
            app.problem[0] = '\0';
            if (m->what == KUI_WHAT_ACTIVATE)
                add_ok();
        }
        return true;
    case MSG_DLG_OK:
        if (app.dialog == DIALOG_NAME)
            name_ok();
        else if (app.dialog == DIALOG_ADD_TO)
            add_ok();
        return true;
    case MSG_DLG_DELETE:
        if (app.dialog == DIALOG_DELETE)
            delete_ok();
        return true;
    default:
        return false;
    }
}

/* ----------------------------------------------------------- dialogs -- */

static kui_ui *open_box(kui_ui *ui, const char *title, int32_t h)
{
    int32_t w = 440;
    if (w > app.window_w - 24)
        w = app.window_w - 24;
    if (h > app.window_h - 24)
        h = app.window_h - 24;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", app.dialog_generation),
                              .msg = MSG_DIALOG, .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = 22, .top = 18, .right = 22, .bottom = 22 },
                              .name = title),
                    title);
    return ui;
}

static void problem_line(kui_ui *ui)
{
    kui_text(ui, app.problem, KUI_KEY("problem"), .width = KUI_GROW, .height = KUI_FIXED(24),
             .pad = { .top = 4 }, .color = KUI_TOKEN(KUI_C_WARNING), .name = "Problem");
}

static void buttons(kui_ui *ui, const char *ok, uint32_t ok_msg, bool person_only)
{
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 12,
            .align_x = KUI_END) {
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .width = KUI_FIXED(96),
                   .height = KUI_FIXED(32), .msg = MSG_DLG_DONE);
        kui_button(ui, ok, KUI_KEY("ok"), .width = KUI_FIXED(96), .height = KUI_FIXED(32),
                   .variant = person_only ? KUI_BUTTON_DANGER : KUI_BUTTON_PRIMARY,
                   .msg = ok_msg, .flags = person_only ? KUI_PERSON_ONLY : 0);
    }
}

static void name_view(kui_ui *ui)
{
    static const char *const titles[] = { "New playlist", "Rename playlist", "Save the queue" };
    static const char *const oks[] = { "Create", "Rename", "Save" };
    open_box(ui, titles[app.name_for % 3], 200);
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_text(ui, app.name_for == NAME_SAVE_QUEUE ? "The queue's songs, as a playlist named:"
                                                     : "Name:",
                 KUI_KEY("label"), .width = KUI_GROW, .height = KUI_FIXED(24),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_field(ui, app.name_field, KUI_KEY("name"), .width = KUI_GROW,
                  .height = KUI_FIXED(32), .msg = MSG_DLG_NAME,
                  .max_length = PLAYLIST_NAME_MAX - 1, .name = "Playlist name");
        problem_line(ui);
    }
    buttons(ui, oks[app.name_for % 3], MSG_DLG_OK, false);
    kui_close(ui);
}

static void add_to_view(kui_ui *ui)
{
    size_t n = app.playlists.count;
    int32_t list_h = (int32_t)(n > 6 ? 6 : n) * 34 + 4;
    char title[64];
    snprintf(title, sizeof title, "Add %zu song%s to a playlist", app.pending_count,
             app.pending_count == 1 ? "" : "s");
    open_box(ui, title, 150 + (n > 0 ? list_h : 24));
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW, .gap = 6) {
        if (n == 0) {
            kui_text(ui, "There are no playlists yet: make one with New playlist.",
                     KUI_KEY("none"), .width = KUI_GROW, .height = KUI_FIXED(24),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
        } else {
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("lists"), .width = KUI_GROW, .height = KUI_FIXED(list_h),
                     .count = (uint32_t)n, .item_height = 34, .msg = MSG_DLG_LIST,
                     .value = (int32_t)app.add_choice, .background = KUI_TOKEN(KUI_C_EDITOR),
                     .name = "Playlists")
                for (uint32_t i = in.first; i < in.first + in.count && i < n; i++) {
                    char line[PLAYLIST_NAME_MAX + 32];
                    snprintf(line, sizeof line, "%s (%zu song%s)", app.playlists.lists[i].name,
                             app.playlists.lists[i].count,
                             app.playlists.lists[i].count == 1 ? "" : "s");
                    kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                             .checked = (long)i == app.add_choice, .name = line,
                             .pad = { .left = 8, .right = 8 })
                        kui_text(ui, line, .width = KUI_GROW, .height = KUI_GROW);
                }
        }
        problem_line(ui);
    }
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 12) {
        kui_button(ui, "New playlist...", KUI_KEY("new"), .width = KUI_FIXED(140),
                   .height = KUI_FIXED(32), .msg = MSG_NEW_PLAYLIST,
                   .tooltip = "Make a playlist with these songs");
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .width = KUI_FIXED(96),
                   .height = KUI_FIXED(32), .msg = MSG_DLG_DONE);
        kui_button(ui, "Add", KUI_KEY("ok"), .width = KUI_FIXED(96), .height = KUI_FIXED(32),
                   .variant = KUI_BUTTON_PRIMARY, .msg = MSG_DLG_OK,
                   .flags = n > 0 ? 0 : KUI_DISABLED);
    }
    kui_close(ui);
}

static void delete_view(kui_ui *ui)
{
    long i = app.name_target;
    const struct playlist *p = i >= 0 && (size_t)i < app.playlists.count
                             ? &app.playlists.lists[i] : NULL;
    open_box(ui, "Delete playlist", 180);
    char text[PLAYLIST_NAME_MAX + 160];
    snprintf(text, sizeof text, "Delete %s (%zu song%s)? The songs stay in the library; only "
             "the list goes.", p ? p->name : "", p ? p->count : 0,
             p && p->count == 1 ? "" : "s");
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_text(ui, text, KUI_KEY("question"), .width = KUI_GROW, .height = KUI_FIXED(48),
                 .flags = KUI_WRAP);
    }
    buttons(ui, "Delete", MSG_DLG_DELETE, true);
    kui_close(ui);
}

void lists_dialog_view(kui_ui *ui)
{
    if (app.dialog == DIALOG_NAME)
        name_view(ui);
    else if (app.dialog == DIALOG_ADD_TO)
        add_to_view(ui);
    else if (app.dialog == DIALOG_DELETE)
        delete_view(ui);
}
