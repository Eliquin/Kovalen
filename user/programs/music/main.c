/*
 * music - play MP3, FLAC and WAV files, and keep a library of them.
 *
 *   music                  open Music (the library: your home's Music
 *                          folder, and any folders you add)
 *   music FILE...          open Music and play these files, in order
 *   music --selftest [fast]
 *                          check the decoders, the resampler, tags, the
 *                          library, the queue and the engine without a
 *                          window or a sound card; exit code 0 when all
 *                          pass (the kernel tests run it)
 *
 * THE WINDOW
 *   Sidebar      search, the views (Songs, Albums, Artists, Folders,
 *                Queue), the library folders and the scan's progress
 *   Songs        a table: click a heading to sort by it (again: the other
 *                way). Double-click (or Enter) plays the list from there.
 *   Albums, Artists, Folders
 *                tiles with the cover (a BMP picture in the file's tags)
 *                or the initials; click one for its songs
 *   Queue        what plays next: drag a song to move it, Delete removes
 *                it, Alt+Up/Down moves it
 *   Now playing  at the bottom: cover, title and artist, shuffle,
 *                previous, play/pause, next, repeat (off, all, one), the
 *                seek bar (click or drag), the time, a small visualiser
 *                (click it to turn it off), mute and the volume
 *   Right-click a song: Play, Play next, Add to queue, Open file location
 *   (Files opens on its folder), Properties. Songs Music can't play (AAC,
 *   Ogg, damaged files...) are grey, and say why.
 *
 * KEYS
 *   Space play/pause      Ctrl+Left/Right previous/next song
 *   Left/Right seek 5 s   Up/Down volume        M mute
 *   Ctrl+F search         Esc clears it         Ctrl+1..5 the views
 *   S shuffle, R repeat   PgUp/PgDn/Home/End and Shift+Up/Down select
 *   Enter plays the selected song               Alt+Enter Properties
 *   Menu key or Shift+F10 the song's menu       Ctrl+Q quit
 *
 * SETTINGS (res/defaults/music.conf, yours in /config/music.conf): the
 * window's size, the view and its sorting, shuffle and repeat, the
 * visualiser, notifications, the last folder added, and the song that
 * was playing and where - it is there, ready, the next time.
 *
 * The library itself (what was found in the folders, with tags) is a
 * cache in /config/music-library.txt, so Music opens at once and only
 * looks at files that changed.
 */
#include "music.h"
#include "golden.h"

struct app app;

#define WINDOW_W_DEFAULT 1040
#define WINDOW_H_DEFAULT 680
#define MESSAGE_MS       6000
#define NOTIFY_GAP_MS    15000      /* at most one notification this often */
#define PUMP_BUDGET_MS   6          /* decoding per loop turn              */
#define SCAN_BUDGET_MS   8          /* library scanning per loop turn      */
#define SCAN_UI_INTERVAL_MS 100     /* progress is useful at 10 Hz          */
#define PLAY_WAKE_MS     15         /* playing: come back this often       */
#define AUDIO_CHECK_MS   2000       /* the volume, changed elsewhere?      */
#define ROWS_SCAN_MS     700        /* scanning: rebuild the list this often */

static const char *const view_keys[VIEW_COUNT] = { "songs", "albums", "artists", "folders",
                                                   "queue" };
static const char *const sort_keys[SORT_COUNT] = { "track", "title", "artist", "album", "year",
                                                   "time", "format" };
static const char *const repeat_keys[3] = { "off", "all", "one" };

uint64_t now_ms(void)
{
    return uptime_ms();
}

struct gfx_surface *app_surface(void)
{
    if (app.scene)
        return app.scene_surface;
    return app.window != NULL ? wm_window_surface(app.window) : NULL;
}

bool app_standalone(void)
{
    return !app.scene && wm_standalone();
}

void app_invalidate(unsigned what)
{
    app.dirty |= what;
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    app.message_until = now_ms() + MESSAGE_MS;
    app_invalidate(DIRTY_MAIN);
}

/* --------------------------------------------------------- the songs -- */

bool song_can_play(const struct song *s, char *why, size_t size)
{
    if (s == NULL) {
        if (why)
            strlcpy(why, "The song is no longer in the library", size);
        return false;
    }
    if (!format_playable((enum audio_format)s->format)) {
        if (why) {
            if (s->format == FMT_UNKNOWN)
                snprintf(why, size, "This is not a sound file Music knows");
            else
                snprintf(why, size, "%s files can't be played: Music plays MP3, FLAC and WAV",
                         format_name((enum audio_format)s->format));
        }
        return false;
    }
    if (s->error != 0) {
        if (why)
            snprintf(why, size, "The file can't be played: %s",
                     s->error <= DEC_ERR_FORMAT && s->error >= DEC_ERR_TOO_BIG
                         ? decoder_error_name(s->error) : error_name(-s->error));
        return false;
    }
    return true;
}

void playback_message_for(const struct song *s, int err, char *out, size_t size)
{
    const char *name = s != NULL ? song_title(s) : "The song";
    if (err == -ENODEV)
        snprintf(out, size, "This computer has no sound device, so nothing can be played.");
    else if (err == -ENOENT)
        snprintf(out, size, "%s can't be played: its file is gone.", name);
    else if (err <= DEC_ERR_FORMAT && err >= DEC_ERR_TOO_BIG)
        snprintf(out, size, "%s can't be played: %s.", name, decoder_error_name(err));
    else
        snprintf(out, size, "%s can't be played: %s.", name, error_name(-err));
}

static const struct song *song_by_id(uint32_t id)
{
    long i = library_find_id(&app.lib, id);
    return i < 0 ? NULL : &app.lib.songs[i];
}

const struct song *current_song(void)
{
    uint32_t id;
    if (app.player.state != PLAYER_STOPPED && player_heard_id(&app.player) != 0)
        return song_by_id(player_heard_id(&app.player));
    if (queue_current_id(&app.queue, &id))
        return song_by_id(id);
    return NULL;
}

long row_song_index(long row)
{
    if (row < 0 || (size_t)row >= app.row_count)
        return -1;
    if (app.view == VIEW_QUEUE) {
        uint32_t at = app.rows[row];
        if (at >= app.queue.count)
            return -1;
        return library_find_id(&app.lib, app.queue.items[at]);
    }
    uint32_t i = app.rows[row];
    return i < app.lib.count ? (long)i : -1;
}

const struct song *row_song(long row)
{
    long i = row_song_index(row);
    return i < 0 ? NULL : &app.lib.songs[i];
}

/* ---------------------------------------------------- the list shown -- */

static bool showing_tiles(void)
{
    return app.view >= VIEW_ALBUMS && app.view <= VIEW_FOLDERS && app.group_open < 0;
}

static enum group_kind view_group_kind(enum view v)
{
    return v == VIEW_ALBUMS ? GROUP_ALBUM : v == VIEW_ARTISTS ? GROUP_ARTIST : GROUP_FOLDER;
}

static bool rows_reserve(size_t n)
{
    if (n <= app.row_capacity)
        return true;
    size_t cap = app.row_capacity ? app.row_capacity : 256;
    while (cap < n)
        cap *= 2;
    uint32_t *r = realloc(app.rows, cap * sizeof *r);
    if (r == NULL)
        return false;
    app.rows = r;
    app.row_capacity = cap;
    return true;
}

static void make_groups(void)
{
    if (app.groups != NULL && app.groups_version == app.lib.version &&
        app.groups_view == app.view)
        return;
    library_groups_free(app.groups, app.group_count);
    app.groups = NULL;
    app.group_count = 0;
    free(app.tiles);
    app.tiles = NULL;
    app.tile_count = 0;
    if (app.view < VIEW_ALBUMS || app.view > VIEW_FOLDERS)
        return;
    app.group_count = library_groups(&app.lib, view_group_kind(app.view), &app.groups);
    app.groups_version = app.lib.version;
    app.groups_view = app.view;
    /* The open group, found again by name (indexes change). */
    if (app.group_open >= 0) {
        app.group_open = -1;
        for (size_t i = 0; i < app.group_count; i++)
            if (strcmp(app.groups[i].name, app.group_name) == 0) {
                app.group_open = (long)i;
                break;
            }
    }
}

/* Rebuild the rows (or tiles) when what they are made from changed. While
 * the library is being scanned it changes all the time: then at most every
 * ROWS_SCAN_MS (songs are only added during a scan, so the old rows stay
 * valid meanwhile; removals happen when it ends). */
void app_refresh_rows(bool force)
{
    bool lib_changed = app.rows_version != app.lib.version;
    bool queue_changed = app.view == VIEW_QUEUE && app.rows_queue_version != app.queue.version;
    uint64_t now = now_ms();
    if (!force && !app.rows_stale && !queue_changed &&
        !(lib_changed && (!app.lib.scanning || now - app.rows_made_ms >= ROWS_SCAN_MS)))
        return;

    /* Keep the selection on the same song (or group) across the rebuild. */
    uint32_t selected_id = 0;
    char selected_group[TAG_TEXT_MAX * 2] = "";
    if (showing_tiles()) {
        if (app.selected >= 0 && (size_t)app.selected < app.tile_count &&
            app.tiles[app.selected] < app.group_count)
            strlcpy(selected_group, app.groups[app.tiles[app.selected]].name,
                    sizeof selected_group);
    } else if (app.view == VIEW_QUEUE) {
        selected_id = app.selected >= 0 && (size_t)app.selected < app.row_count
                    ? app.rows[app.selected] + 1 : 0;     /* a position, + 1 */
    } else {
        const struct song *s = row_song(app.selected);
        selected_id = s ? s->id : 0;
    }

    app.rows_stale = false;
    app.rows_version = app.lib.version;
    app.rows_queue_version = app.queue.version;
    app.rows_made_ms = now;
    app.row_count = 0;
    make_groups();
    long new_selected = -1;

    if (showing_tiles()) {
        free(app.tiles);
        app.tiles = app.group_count ? malloc(app.group_count * sizeof *app.tiles) : NULL;
        app.tile_count = 0;
        for (size_t i = 0; app.tiles != NULL && i < app.group_count; i++) {
            const struct group *g = &app.groups[i];
            if (app.search_length == 0 || text_contains(g->name, app.search) ||
                (g->sub != NULL && text_contains(g->sub, app.search))) {
                if (selected_group[0] && strcmp(g->name, selected_group) == 0)
                    new_selected = (long)app.tile_count;
                app.tiles[app.tile_count++] = i;
            }
        }
    } else if (app.view == VIEW_QUEUE) {
        if (rows_reserve(app.queue.count)) {
            for (size_t i = 0; i < app.queue.count; i++) {
                if (app.search_length > 0) {
                    const struct song *s = song_by_id(app.queue.items[i]);
                    if (s == NULL || !song_matches(s, app.search))
                        continue;
                }
                if (selected_id == i + 1)
                    new_selected = (long)app.row_count;
                app.rows[app.row_count++] = (uint32_t)i;
            }
        }
    } else if (rows_reserve(app.lib.count)) {
        const struct group *g = app.group_open >= 0 && (size_t)app.group_open < app.group_count
                              ? &app.groups[app.group_open] : NULL;
        bool in_group = app.view != VIEW_SONGS;
        if (in_group && g == NULL) {
            app.group_open = -1;            /* the group is gone */
        } else {
            for (size_t i = 0; i < app.lib.count; i++) {
                const struct song *s = &app.lib.songs[i];
                if (in_group ? !song_in_group(s, view_group_kind(app.view), g) : s->transient)
                    continue;
                if (app.search_length > 0 && !song_matches(s, app.search))
                    continue;
                app.rows[app.row_count++] = (uint32_t)i;
            }
            if (app.view == VIEW_ARTISTS && app.sort == SORT_ALBUM) {
                library_sort(&app.lib, app.rows, app.row_count, SORT_TRACK, false);
                library_sort(&app.lib, app.rows, app.row_count, SORT_ALBUM, app.descending);
            } else {
                library_sort(&app.lib, app.rows, app.row_count, app.sort, app.descending);
            }
            for (size_t r = 0; selected_id != 0 && r < app.row_count; r++)
                if (app.lib.songs[app.rows[r]].id == selected_id) {
                    new_selected = (long)r;
                    break;
                }
        }
    }
    app.selected = new_selected;
    app.hover = -1;
    app.drag_row = -1;
    app.dragging = false;
    app_invalidate(DIRTY_MAIN | DIRTY_SIDE);
}

void app_set_view(enum view v)
{
    if (v >= VIEW_COUNT)
        return;
    if (v != app.view || app.group_open >= 0) {
        app.view = v;
        app.group_open = -1;
        app.scroll = 0;
        app.selected = -1;
        app.rows_stale = true;
        if (app.sort == SORT_TRACK && v == VIEW_SONGS)
            app.sort = SORT_TITLE;
    }
    menu_close();
    app_refresh_rows(true);
    app_invalidate(DIRTY_ALL);
}

/* ---------------------------------------------- the queue and engine -- */

/* The engine asks what follows the track it has just decoded. */
static bool next_track(void *context, char *path, size_t size, uint32_t *id)
{
    (void)context;
    long at = app.decode_index;
    for (size_t tries = 0; tries <= app.queue.count; tries++) {
        long j = queue_after(&app.queue, at, false);
        if (j < 0)
            return false;
        at = j;
        const struct song *s = song_by_id(app.queue.items[j]);
        if (!song_can_play(s, NULL, 0)) {
            if (app.queue.repeat == REPEAT_ONE)
                return false;
            continue;                   /* skip what can't be played */
        }
        app.decode_index = j;
        strlcpy(path, s->path, size);
        *id = s->id;
        return true;
    }
    return false;
}

static void update_tray(void);

static void update_title(void)
{
    if (app.window == NULL)
        return;
    const struct song *s = app.player.state != PLAYER_STOPPED ? current_song() : NULL;
    char title[160];
    if (s != NULL && song_artist(s)[0] != '\0')
        snprintf(title, sizeof title, "%s - %s - Music", song_title(s), song_artist(s));
    else if (s != NULL)
        snprintf(title, sizeof title, "%s - Music", song_title(s));
    else
        strlcpy(title, "Music", sizeof title);
    wm_window_set_title(app.window, title);
    update_tray();
}

/* The tray icon (the panel's chevron): what is playing, and two clicks -
 * left plays or pauses, right skips to the next song. Sent only when the
 * text changes. */
static void update_tray(void)
{
    static char shown[WM_TRAY_TIP_MAX];
    const struct song *s = current_song();
    char tip[WM_TRAY_TIP_MAX];
    if (s == NULL) {
        if (shown[0] != '\0') {
            wm_tray_remove(0);
            shown[0] = '\0';
        }
        return;
    }
    const char *state = app.player.state == PLAYER_PLAYING ? "Playing"
                      : app.player.state == PLAYER_PAUSED ? "Paused" : "Stopped";
    if (song_artist(s)[0] != '\0')
        snprintf(tip, sizeof tip, "%s: %s \xE2\x80\x94 %s", state, song_title(s), song_artist(s));
    else
        snprintf(tip, sizeof tip, "%s: %s", state, song_title(s));
    if (strcmp(tip, shown) == 0)
        return;
    if (wm_tray_set(0, "music", tip) == 0)
        strlcpy(shown, tip, sizeof shown);
}

static void track_changed(void)
{
    uint32_t heard = player_heard_id(&app.player);
    struct play_queue *q = &app.queue;
    long d = app.decode_index, c = q->current;
    if (d >= 0 && (size_t)d < q->count && q->items[d] == heard) {
        q->current = d;
    } else if (!(c >= 0 && (size_t)c < q->count && q->items[c] == heard)) {
        for (size_t k = 1; k <= q->count; k++) {
            size_t i = ((size_t)(c < 0 ? 0 : c) + k) % q->count;
            if (q->items[i] == heard) {
                q->current = (long)i;
                break;
            }
        }
    }
    update_title();
    app_invalidate(DIRTY_ALL);
    /* A notification, when Music is not in front (throttled). */
    const struct song *s = current_song();
    uint64_t now = now_ms();
    if (app.notify && !app.focused && s != NULL &&
        (app.notified_ms == 0 || now - app.notified_ms >= NOTIFY_GAP_MS)) {
        char body[TAG_TEXT_MAX * 2 + 8];
        if (song_artist(s)[0] != '\0')
            snprintf(body, sizeof body, "%s \xE2\x80\x94 %s", song_title(s), song_artist(s));
        else
            strlcpy(body, song_title(s), sizeof body);
        if (wm_notify("Now playing", body, "music") == 0)
            app.notified_ms = now;
    }
}

/* Play queue position j from start_ms. With `skip`, a song that can't be
 * played is passed over for the next one (as the engine does). */
static bool play_index(long j, uint64_t start_ms, bool skip)
{
    struct play_queue *q = &app.queue;
    char why[160];
    long first = j;
    for (size_t tries = 0; j >= 0 && (size_t)j < q->count && tries < q->count; tries++) {
        const struct song *s = song_by_id(q->items[j]);
        int err = -ENOENT;
        if (song_can_play(s, why, sizeof why)) {
            err = player_play(&app.player, s->path, s->id, start_ms);
            if (err == 0) {
                q->current = j;
                app.decode_index = j;
                app.ended = false;
                app.resume_ms = 0;
                track_changed();
                return true;
            }
            playback_message_for(s, err, why, sizeof why);
            if (err == -ENODEV) {
                app.no_device = true;
                app_message(true, "%s", why);
                return false;
            }
        } else if (s != NULL) {
            char text[MESSAGE_MAX];
            snprintf(text, sizeof text, "%s: %s.", song_title(s), why);
            strlcpy(why, text, sizeof why);
        }
        app_message(true, "%s", why);
        if (!skip)
            return false;
        j = queue_after(q, j, true);
        start_ms = 0;
        if (j == first)
            break;
    }
    return false;
}

/* The queue was edited: the engine may have decoded the old "next" ahead. */
static void queue_edited(void)
{
    struct player *p = &app.player;
    if (p->state != PLAYER_STOPPED) {
        if (player_requeue(p)) {
            app.decode_index = app.queue.current;
        } else if (p->seg_count > 0) {
            /* The next song already went to the driver: it stays next. */
            uint32_t id = p->seg[p->seg_count - 1].id;
            long found = app.queue.current;
            for (size_t k = 1; k <= app.queue.count; k++) {
                size_t i = ((size_t)(app.queue.current < 0 ? 0 : app.queue.current) + k) %
                           app.queue.count;
                if (app.queue.items[i] == id) {
                    found = (long)i;
                    break;
                }
            }
            app.decode_index = found;
        }
    } else {
        app.decode_index = app.queue.current;
    }
    if (app.view == VIEW_QUEUE)
        app.rows_stale = true;
    app_invalidate(DIRTY_ALL);
}

/* Song ids of the rows shown (the order they are in). */
static uint32_t *row_ids(size_t *count)
{
    uint32_t *ids = malloc((app.row_count ? app.row_count : 1) * sizeof *ids);
    *count = 0;
    if (ids == NULL)
        return NULL;
    for (size_t r = 0; r < app.row_count; r++) {
        const struct song *s = row_song((long)r);
        if (s != NULL && song_can_play(s, NULL, 0))
            ids[(*count)++] = s->id;    /* what can't be played stays out */
    }
    return ids;
}

void cmd_play_row(long row)
{
    const struct song *s = row_song(row);
    if (s == NULL)
        return;
    char why[160];
    if (!song_can_play(s, why, sizeof why)) {
        app_message(true, "%s: %s.", song_title(s), why);
        return;
    }
    if (app.view == VIEW_QUEUE) {
        play_index((long)app.rows[row], 0, false);
        return;
    }
    size_t count = 0, start = 0;
    uint32_t *ids = row_ids(&count);
    if (ids == NULL) {
        app_message(true, "Not enough memory to play this list.");
        return;
    }
    for (size_t i = 0; i < count; i++)
        if (ids[i] == s->id) {
            start = i;
            break;
        }
    int err = queue_set(&app.queue, ids, count, start);
    free(ids);
    if (err < 0) {
        app_message(true, "Not enough memory to play this list.");
        return;
    }
    play_index(app.queue.current, 0, false);
}

void cmd_play_pause(void)
{
    struct player *p = &app.player;
    if (!app.have_player) {
        app_message(true, "Music could not start its player (not enough memory).");
        return;
    }
    if (p->state == PLAYER_PLAYING) {
        player_pause(p);
    } else if (p->state == PLAYER_PAUSED) {
        player_resume(p);
    } else if (app.queue.current >= 0) {
        play_index(app.queue.current, app.ended ? 0 : app.resume_ms, true);
    } else if (app.row_count > 0 && !showing_tiles()) {
        cmd_play_row(app.selected >= 0 ? app.selected : 0);
    } else if (showing_tiles() && app.tile_count > 0) {
        app.selected = app.selected >= 0 ? app.selected : 0;
        do_action(ACT_PLAY_GROUP, app.selected);
    } else {
        app_message(false, "There is nothing to play yet. Add a folder with music to the "
                           "library, or open a file from Files.");
    }
    update_title();
    app_invalidate(DIRTY_BAR | DIRTY_MAIN);
}

void cmd_next(void)
{
    long j = queue_after(&app.queue, app.queue.current, true);
    if (j < 0) {
        app_message(false, "That was the last song in the queue.");
        return;
    }
    play_index(j, 0, true);
}

void cmd_prev(void)
{
    if (app.player.state != PLAYER_STOPPED && player_position_ms(&app.player) > 3000) {
        cmd_seek_ms(0);
        return;
    }
    long j = queue_before(&app.queue, app.queue.current);
    if (j < 0) {
        cmd_seek_ms(0);
        return;
    }
    play_index(j, 0, true);
}

static uint64_t current_length_ms(void)
{
    uint64_t length = app.player.state != PLAYER_STOPPED ? player_length_ms(&app.player) : 0;
    const struct song *s = current_song();
    if (length == 0 && s != NULL)
        length = s->duration_ms;
    return length;
}

void cmd_seek_ms(uint64_t ms)
{
    uint64_t length = current_length_ms();
    if (length > 0 && ms >= length)
        ms = length > 500 ? length - 500 : 0;
    if (app.player.state != PLAYER_STOPPED) {
        int err = player_seek(&app.player, ms);
        if (err < 0)
            app_message(true, "Can't move in this song: %s.",
                        err <= DEC_ERR_FORMAT ? decoder_error_name(err) : error_name(-err));
    } else if (app.queue.current >= 0) {
        app.resume_ms = (uint32_t)ms;
        app.ended = false;
    }
    app_invalidate(DIRTY_BAR);
}

void cmd_seek_by(int64_t delta_ms)
{
    int64_t now = app.player.state != PLAYER_STOPPED ? (int64_t)player_position_ms(&app.player)
                                                     : (int64_t)app.resume_ms;
    int64_t to = now + delta_ms;
    cmd_seek_ms(to < 0 ? 0 : (uint64_t)to);
}

static void check_audio(void)
{
    struct audio_info info;
    int err = audio_info(&info);
    app.audio_checked_ms = now_ms();
    bool none = err == -ENODEV;
    uint32_t volume = err == 0 ? info.volume : app.volume;
    bool muted = err == 0 ? (info.flags & AUDIO_FLAG_MUTED) != 0 : app.muted;
    if (none != app.no_device || volume != app.volume || muted != app.muted) {
        app.no_device = none;
        app.volume = volume;
        app.muted = muted;
        app_invalidate(DIRTY_BAR);
    }
}

void cmd_set_volume(int volume)
{
    if (volume < 0)
        volume = 0;
    if (volume > 100)
        volume = 100;
    int err = audio_set_volume((unsigned)volume);
    if (err == 0 && app.muted && volume > 0) {
        audio_set_mute(false);
        app.muted = false;
    }
    if (err == -EPERM)
        app_message(true, "Only the person logged in may change the volume.");
    else if (err == -ENODEV)
        app.no_device = true;
    else if (err == 0)
        app.volume = (uint32_t)volume;
    app_invalidate(DIRTY_BAR);
}

void cmd_toggle_mute(void)
{
    int err = audio_set_mute(!app.muted);
    if (err == 0)
        app.muted = !app.muted;
    else if (err == -EPERM)
        app_message(true, "Only the person logged in may mute the sound.");
    app_invalidate(DIRTY_BAR);
}

void cmd_toggle_shuffle(void)
{
    queue_set_shuffle(&app.queue, !app.queue.shuffle);
    queue_edited();
    app_message(false, app.queue.shuffle ? "Shuffle is on: the rest of the queue plays in a "
                                           "random order." : "Shuffle is off.");
}

void cmd_cycle_repeat(void)
{
    app.queue.repeat = (enum repeat_mode)((app.queue.repeat + 1) % 3);
    app.queue.version++;
    queue_edited();
    static const char *const words[3] = { "Repeat is off.", "Repeating the whole queue.",
                                          "Repeating this song." };
    app_message(false, "%s", words[app.queue.repeat]);
}

static const enum sort_column column_sort[COL_COUNT] = {
    SORT_TRACK, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_YEAR, SORT_TIME, SORT_FORMAT,
};

void cmd_sort(enum column c)
{
    if (c >= COL_COUNT || app.view == VIEW_QUEUE)
        return;
    enum sort_column s = column_sort[c];
    if (app.sort == s)
        app.descending = !app.descending;
    else {
        app.sort = s;
        app.descending = false;
    }
    app.rows_stale = true;
    app_refresh_rows(true);
}

static enum sort_column saved_sort = SORT_TITLE;
static bool saved_descending;

void cmd_open_group(long tile)
{
    if (tile < 0 || (size_t)tile >= app.tile_count)
        return;
    size_t g = app.tiles[tile];
    if (g >= app.group_count)
        return;
    saved_sort = app.sort;
    saved_descending = app.descending;
    app.group_open = (long)g;
    strlcpy(app.group_name, app.groups[g].name, sizeof app.group_name);
    app.sort = app.view == VIEW_ALBUMS ? SORT_TRACK
             : app.view == VIEW_ARTISTS ? SORT_ALBUM : SORT_TITLE;
    app.descending = false;
    app.scroll = 0;
    app.selected = -1;
    app.search[0] = '\0';
    app.search_length = 0;
    app.rows_stale = true;
    app_refresh_rows(true);
    app_invalidate(DIRTY_ALL);
}

void cmd_back(void)
{
    if (app.group_open < 0)
        return;
    app.group_open = -1;
    app.sort = saved_sort;
    app.descending = saved_descending;
    app.scroll = 0;
    app.rows_stale = true;
    app_refresh_rows(true);
    app_invalidate(DIRTY_ALL);
}

/* The songs of a group, in the order they belong (album: disc and track). */
static uint32_t *group_ids(size_t g, size_t *count)
{
    *count = 0;
    if (g >= app.group_count)
        return NULL;
    uint32_t *idx = malloc((app.lib.count ? app.lib.count : 1) * sizeof *idx);
    if (idx == NULL)
        return NULL;
    size_t n = 0;
    enum group_kind kind = view_group_kind(app.view);
    for (size_t i = 0; i < app.lib.count; i++)
        if (song_in_group(&app.lib.songs[i], kind, &app.groups[g]) &&
            song_can_play(&app.lib.songs[i], NULL, 0))
            idx[n++] = (uint32_t)i;
    library_sort(&app.lib, idx, n, kind == GROUP_FOLDER ? SORT_TITLE : SORT_TRACK, false);
    if (kind == GROUP_ARTIST)
        library_sort(&app.lib, idx, n, SORT_ALBUM, false);
    for (size_t i = 0; i < n; i++)
        idx[i] = app.lib.songs[idx[i]].id;
    *count = n;
    return idx;
}

void cmd_play_all(bool shuffle)
{
    size_t count = 0;
    uint32_t *ids;
    if (showing_tiles())
        return;
    ids = row_ids(&count);
    if (ids == NULL || count == 0) {
        free(ids);
        return;
    }
    bool was = app.queue.shuffle;
    if (shuffle)
        app.queue.shuffle = true;
    size_t start = shuffle ? (size_t)(rng_next(&app.queue.seed) % count) : 0;
    int err = queue_set(&app.queue, ids, count, start);
    free(ids);
    if (err < 0) {
        app.queue.shuffle = was;
        app_message(true, "Not enough memory to play this list.");
        return;
    }
    play_index(app.queue.current, 0, true);
}

void cmd_clear_queue(void)
{
    player_stop(&app.player);
    queue_clear(&app.queue);
    app.resume_ms = 0;
    app.ended = false;
    queue_edited();
    update_title();
}

void cmd_queue_move(long from, long to)
{
    if (from < 0 || to < 0 || from == to)
        return;
    if (queue_move(&app.queue, (size_t)from, (size_t)to)) {
        queue_edited();
        app_refresh_rows(true);
        for (size_t r = 0; r < app.row_count; r++)
            if ((long)app.rows[r] == to)
                app.selected = (long)r;
    }
}

static void queue_remove_row(long row)
{
    if (app.view != VIEW_QUEUE || row < 0 || (size_t)row >= app.row_count)
        return;
    size_t at = app.rows[row];
    bool playing_it = (long)at == app.queue.current && app.player.state != PLAYER_STOPPED;
    queue_remove(&app.queue, at);
    if (playing_it) {
        /* The song playing was removed: on to the one that followed it. */
        if (app.queue.current >= 0 && (size_t)app.queue.current == at &&
            at < app.queue.count) {
            play_index((long)at, 0, true);
        } else {
            player_stop(&app.player);
            update_title();
        }
    }
    queue_edited();
    app_refresh_rows(true);
    if (app.row_count > 0)
        app.selected = row < (long)app.row_count ? row : (long)app.row_count - 1;
}

/* Programs we started (Files) are waited for, so they don't linger. */
static void reap_children(void)
{
    for (size_t i = 0; i < app.child_count;) {
        int code = 0;
        if (wait_child_no_hang(app.children[i], &code) == -EAGAIN) {
            i++;
            continue;
        }
        app.children[i] = app.children[--app.child_count];
    }
}

static void open_location(const struct song *s)
{
    if (app_standalone()) {
        app_message(false, "Files can't be opened beside Music without the desktop.");
        return;
    }
    char folder[MUSIC_PATH_MAX];
    strlcpy(folder, s->path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash == NULL)
        return;
    if (slash == folder)
        slash[1] = '\0';
    else
        *slash = '\0';
    reap_children();
    if (app.child_count == sizeof app.children / sizeof app.children[0]) {
        app_message(true, "Too many windows opened from Music are still open.");
        return;
    }
    const char *argv[2] = { "files", folder };
    int64_t pid = spawn("files", argv, 2);
    if (pid < 0) {
        app_message(true, "Files could not be started: %s.", error_name((int)-pid));
        return;
    }
    app.children[app.child_count++] = pid;
    app_message(false, "Opened %s in Files.", folder);
}

void do_action(enum action a, long row)
{
    menu_close();
    if (a >= ACT_PLAY_GROUP) {
        if (row < 0 || (size_t)row >= app.tile_count)
            return;
        size_t count = 0;
        uint32_t *ids = group_ids(app.tiles[row], &count);
        if (ids == NULL || count == 0) {
            free(ids);
            app_message(false, "There is nothing here that Music can play.");
            return;
        }
        if (a == ACT_PLAY_GROUP || a == ACT_SHUFFLE_GROUP) {
            bool was = app.queue.shuffle;
            if (a == ACT_SHUFFLE_GROUP)
                app.queue.shuffle = true;
            size_t start = a == ACT_SHUFFLE_GROUP ? rng_next(&app.queue.seed) % count : 0;
            if (queue_set(&app.queue, ids, count, start) == 0)
                play_index(app.queue.current, 0, true);
            else
                app.queue.shuffle = was;
        } else if (a == ACT_QUEUE_GROUP) {
            for (size_t i = 0; i < count; i++)
                queue_append(&app.queue, ids[i]);
            queue_edited();
            app_message(false, "Added %zu song%s to the queue.", count, count == 1 ? "" : "s");
        } else {
            for (size_t i = count; i > 0; i--)
                queue_play_next(&app.queue, ids[i - 1]);
            queue_edited();
            app_message(false, "%zu song%s will play next.", count, count == 1 ? "" : "s");
        }
        free(ids);
        return;
    }
    const struct song *s = row_song(row);
    if (a == ACT_CLEAR_QUEUE) {
        cmd_clear_queue();
        return;
    }
    if (s == NULL)
        return;
    char why[160];
    switch (a) {
    case ACT_PLAY:
        cmd_play_row(row);
        break;
    case ACT_PLAY_NEXT:
    case ACT_ADD_TO_QUEUE:
        if (!song_can_play(s, why, sizeof why)) {
            app_message(true, "%s: %s.", song_title(s), why);
            break;
        }
        if ((a == ACT_PLAY_NEXT ? queue_play_next(&app.queue, s->id)
                                : queue_append(&app.queue, s->id)) < 0) {
            app_message(true, "Not enough memory for a longer queue.");
            break;
        }
        queue_edited();
        app_message(false, a == ACT_PLAY_NEXT ? "%s will play next." : "Added %s to the queue.",
                    song_title(s));
        break;
    case ACT_OPEN_LOCATION:
        open_location(s);
        break;
    case ACT_PROPERTIES:
        dialog_properties(row);
        break;
    case ACT_REMOVE_FROM_QUEUE:
        queue_remove_row(row);
        break;
    case ACT_MOVE_UP:
    case ACT_MOVE_DOWN:
        if (app.view == VIEW_QUEUE && app.search_length == 0) {
            long at = (long)app.rows[row];
            long to = a == ACT_MOVE_UP ? at - 1 : at + 1;
            if (to >= 0 && (size_t)to < app.queue.count)
                cmd_queue_move(at, to);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------ library -- */

void library_folders_changed(void)
{
    library_scan_cancel(&app.lib);
    library_scan_start(&app.lib);
    app.scan_ui_ms = 0;
    app.rows_stale = true;
    app_refresh_rows(true);
    dialog_refresh();
    app_invalidate(DIRTY_ALL);
}

int add_library_folder(const char *path)
{
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0)
        err = library_add_folder(&app.lib, path);
    if (err == 0) {
        strlcpy(app.last_folder, path, sizeof app.last_folder);
        library_folders_changed();
    }
    return err;
}

static void scan_step(void)
{
    if (!app.lib.scanning)
        return;
    uint64_t now = now_ms();
    bool more = library_scan_step(&app.lib, SCAN_BUDGET_MS);
    if (now >= app.scan_ui_ms) {
        app.scan_ui_ms = now + SCAN_UI_INTERVAL_MS;
        app_invalidate(DIRTY_SIDE);
    }
    if (!more) {
        app.scan_ui_ms = 0;
        app_invalidate(DIRTY_SIDE);
        /* Songs that went away are gone from the queue too. */
        for (size_t i = app.queue.count; i > 0; i--) {
            if (library_find_id(&app.lib, app.queue.items[i - 1]) < 0) {
                bool playing = (long)(i - 1) == app.queue.current &&
                               app.player.state != PLAYER_STOPPED;
                if (!playing)
                    queue_remove(&app.queue, i - 1);
            }
        }
        queue_edited();
        app.rows_stale = true;
        if (app.lib.dirty)
            library_save(&app.lib, LIBRARY_CACHE_PATH);
        dialog_refresh();
    }
}

/* ----------------------------------------------------------- keyboard -- */

static void search_changed(void)
{
    app.scroll = 0;
    app.selected = -1;
    app.rows_stale = true;
    app_refresh_rows(true);
    app_invalidate(DIRTY_ALL);
}

static bool search_key(const struct input_event *e)
{
    switch (e->key) {
    case KEY_BACKSPACE:
        if (app.search_length > 0) {
            /* Remove a whole UTF-8 character. */
            do
                app.search_length--;
            while (app.search_length > 0 &&
                   ((unsigned char)app.search[app.search_length] & 0xC0) == 0x80);
            app.search[app.search_length] = '\0';
            search_changed();
        }
        return true;
    case KEY_ESCAPE:
        if (app.search_length > 0) {
            app.search[0] = '\0';
            app.search_length = 0;
            search_changed();
        } else {
            app.search_focused = false;
            app_invalidate(DIRTY_SIDE);
        }
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_TAB:
        app.search_focused = false;
        if (app.row_count > 0 && app.selected < 0)
            app.selected = 0;
        app_invalidate(DIRTY_ALL);
        return true;
    default:
        break;
    }
    if (e->codepoint >= 0x20 && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        char bytes[4];
        size_t n = gfx_utf8_encode(e->codepoint, bytes);
        if (n > 0 && app.search_length + n < sizeof app.search) {
            memcpy(app.search + app.search_length, bytes, n);
            app.search_length += n;
            app.search[app.search_length] = '\0';
            search_changed();
        }
        return true;
    }
    return false;
}

static long item_count(void)
{
    return showing_tiles() ? (long)app.tile_count : (long)app.row_count;
}

static void select_item(long i)
{
    long n = item_count();
    if (n == 0)
        return;
    if (i < 0)
        i = 0;
    if (i >= n)
        i = n - 1;
    app.selected = i;
    view_scroll_to_row(i);
    app_invalidate(DIRTY_MAIN);
}

static void open_keyboard_menu(void)
{
    struct gfx_surface *s = app_surface();
    if (s == NULL || app.selected < 0)
        return;
    struct layout l;
    layout_compute(s, &l);
    int32_t x = l.list.x + 60, y = l.list.y + 40;
    if (showing_tiles())
        menu_open_for_tile(app.selected, x, y);
    else
        menu_open_for_row(app.selected, x, y);
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;

    if ((ctrl && e->key == KEY_Q) || (alt && e->key == KEY_F4)) {
        app.quit = true;
        return;
    }
    if (menu_is_open()) {
        menu_key(e);
        app_invalidate(DIRTY_ALL);
        return;
    }
    if (dialog_is_open()) {
        dialog_key(e);
        app_invalidate(DIRTY_ALL);
        return;
    }
    if (ctrl && e->key == KEY_F) {
        app.search_focused = true;
        app_invalidate(DIRTY_SIDE);
        return;
    }
    if (app.search_focused && search_key(e))
        return;
    if (ctrl && e->key >= KEY_1 && e->key <= KEY_5) {
        app_set_view((enum view)(e->key - KEY_1));
        return;
    }
    if (ctrl && e->key == KEY_LEFT) {
        cmd_prev();
        return;
    }
    if (ctrl && e->key == KEY_RIGHT) {
        cmd_next();
        return;
    }
    if (e->key == KEY_MENU || (shift && e->key == KEY_F10)) {
        open_keyboard_menu();
        return;
    }
    if (alt && (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)) {
        if (!showing_tiles() && app.selected >= 0)
            dialog_properties(app.selected);
        return;
    }
    if (alt && (e->key == KEY_UP || e->key == KEY_DOWN)) {
        if (app.view == VIEW_QUEUE && app.selected >= 0)
            do_action(e->key == KEY_UP ? ACT_MOVE_UP : ACT_MOVE_DOWN, app.selected);
        return;
    }
    long page = view_page_rows();
    switch (e->key) {
    case KEY_SPACE:
        cmd_play_pause();
        return;
    case KEY_LEFT:
        cmd_seek_by(-5000);
        return;
    case KEY_RIGHT:
        cmd_seek_by(5000);
        return;
    case KEY_UP:
        if (shift)
            select_item(app.selected - (showing_tiles() ? 1 : 1));
        else
            cmd_set_volume((int)app.volume + 5);
        return;
    case KEY_DOWN:
        if (shift)
            select_item(app.selected + 1);
        else
            cmd_set_volume((int)app.volume - 5);
        return;
    case KEY_PAGE_UP:   select_item(app.selected - page); return;
    case KEY_PAGE_DOWN: select_item(app.selected < 0 ? 0 : app.selected + page); return;
    case KEY_HOME:      select_item(0); return;
    case KEY_END:       select_item(item_count() - 1); return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (showing_tiles())
            cmd_open_group(app.selected);
        else if (app.selected >= 0)
            cmd_play_row(app.selected);
        return;
    case KEY_DELETE:
        if (app.view == VIEW_QUEUE && app.selected >= 0)
            queue_remove_row(app.selected);
        return;
    case KEY_BACKSPACE:
        cmd_back();
        return;
    case KEY_ESCAPE:
        if (app.search_length > 0) {
            app.search[0] = '\0';
            app.search_length = 0;
            search_changed();
        } else if (app.group_open >= 0) {
            cmd_back();
        } else if (wm_standalone()) {
            app.quit = true;
        }
        return;
    default:
        break;
    }
    if (ctrl || alt)
        return;
    if (e->key == KEY_M)
        cmd_toggle_mute();
    else if (e->key == KEY_S)
        cmd_toggle_shuffle();
    else if (e->key == KEY_R)
        cmd_cycle_repeat();
}

/* ----------------------------------------------------------- settings -- */

static int setting_choice(const char *section, const char *key, const char *const *words,
                          int count, int fallback)
{
    const char *word = settings_get_string(app.prefs, section, key, "");
    for (int i = 0; i < count; i++)
        if (strcmp(word, words[i]) == 0)
            return i;
    return fallback;
}

static void set_word(const char *section, const char *key, const char *const *words, int count,
                     int value)
{
    if (app.prefs != NULL && setting_choice(section, key, words, count, -1) != value)
        settings_set_string(app.prefs, section, key, words[value]);
}

static void set_bool(const char *section, const char *key, bool fallback, bool value)
{
    if (app.prefs != NULL && settings_get_bool(app.prefs, section, key, fallback) != value)
        settings_set_bool(app.prefs, section, key, value);
}

static void set_text(const char *section, const char *key, const char *value)
{
    if (app.prefs != NULL &&
        strcmp(settings_get_string(app.prefs, section, key, ""), value) != 0)
        settings_set_string(app.prefs, section, key, value);
}

static void set_int(const char *section, const char *key, int64_t fallback, int64_t value)
{
    if (app.prefs != NULL && settings_get_int(app.prefs, section, key, fallback) != value)
        settings_set_int(app.prefs, section, key, value);
}

static void load_settings(void)
{
    app.view = (enum view)setting_choice("view", "page", view_keys, VIEW_COUNT, VIEW_SONGS);
    app.sort = (enum sort_column)setting_choice("view", "sort", sort_keys, SORT_COUNT,
                                                SORT_TITLE);
    app.descending = settings_get_bool(app.prefs, "view", "descending", false);
    app.visualiser = settings_get_bool(app.prefs, "view", "visualiser", true);
    app.queue.shuffle = settings_get_bool(app.prefs, "playback", "shuffle", false);
    app.queue.repeat = (enum repeat_mode)setting_choice("playback", "repeat", repeat_keys, 3,
                                                        REPEAT_OFF);
    app.notify = settings_get_bool(app.prefs, "playback", "notify", true);
    strlcpy(app.last_folder, settings_get_string(app.prefs, "library", "last_folder", ""),
            sizeof app.last_folder);
}

static void save_settings(void)
{
    if (app.prefs == NULL)
        return;
    set_word("view", "page", view_keys, VIEW_COUNT, (int)app.view);
    enum sort_column sort = app.group_open >= 0 ? saved_sort : app.sort;
    bool descending = app.group_open >= 0 ? saved_descending : app.descending;
    set_word("view", "sort", sort_keys, SORT_COUNT, (int)sort);
    set_bool("view", "descending", false, descending);
    set_bool("view", "visualiser", true, app.visualiser);
    set_bool("playback", "shuffle", false, app.queue.shuffle);
    set_word("playback", "repeat", repeat_keys, 3, (int)app.queue.repeat);
    set_bool("playback", "notify", true, app.notify);
    set_text("library", "last_folder", app.last_folder);
    /* Where we were: the song and the position, ready next time. */
    const struct song *s = current_song();
    uint64_t at = app.player.state != PLAYER_STOPPED ? player_position_ms(&app.player)
                                                     : app.ended ? 0 : app.resume_ms;
    set_text("resume", "path", s != NULL ? s->path : "");
    set_int("resume", "position", 0, s != NULL ? (int64_t)at : 0);
    const struct gfx_surface *surface = app.window ? wm_window_surface(app.window) : NULL;
    if (surface != NULL && !wm_standalone()) {
        set_int("window", "width", WINDOW_W_DEFAULT, surface->width);
        set_int("window", "height", WINDOW_H_DEFAULT, surface->height);
    }
    if (settings_dirty(app.prefs))
        settings_save(app.prefs);
}

/* The song that was playing last time: queued, at its position, paused. */
static void restore_resume(void)
{
    const char *path = settings_get_string(app.prefs, "resume", "path", "");
    if (path[0] != '/')
        return;
    struct file_info info;
    if (file_stat(path, &info) < 0)
        return;
    long i = library_find_path(&app.lib, path);
    if (i < 0)
        i = library_add_file(&app.lib, path, !library_in_folders(&app.lib, path));
    if (i < 0 || !song_can_play(&app.lib.songs[i], NULL, 0))
        return;
    uint32_t id = app.lib.songs[i].id;
    if (queue_set(&app.queue, &id, 1, 0) < 0)
        return;
    int64_t at = settings_get_int_in(app.prefs, "resume", "position", 0, 0, 24 * 3600 * 1000);
    app.resume_ms = (uint32_t)at;
    app.decode_index = 0;
}

/* -------------------------------------------------------- command line -- */

/* An absolute, tidy path for what was typed (relative to `cwd`). */
static bool resolve_path(const char *cwd, const char *input, char *out, size_t size)
{
    char joined[MUSIC_PATH_MAX * 2];
    if (input[0] == '/')
        snprintf(joined, sizeof joined, "%s", input);
    else
        snprintf(joined, sizeof joined, "%s/%s", cwd, input);
    /* Split into parts, dropping "." and stepping back for "..". */
    char *parts[128];
    size_t n = 0;
    for (char *p = joined; *p != '\0';) {
        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        char *end = strchr(p, '/');
        char *following = end != NULL ? end + 1 : p + strlen(p);
        if (end != NULL)
            *end = '\0';
        char *part = p;
        p = following;
        if (strcmp(part, ".") == 0)
            continue;
        if (strcmp(part, "..") == 0) {
            if (n > 0)
                n--;
            continue;
        }
        if (n == sizeof parts / sizeof parts[0])
            return false;
        parts[n++] = part;
    }
    size_t at = 0;
    out[0] = '\0';
    if (n == 0)
        return strlcpy(out, "/", size) < size;
    for (size_t i = 0; i < n; i++) {
        int w = snprintf(out + at, size - at, "/%s", parts[i]);
        if (w < 0 || (size_t)w >= size - at)
            return false;
        at += (size_t)w;
    }
    return true;
}

/* `music FILE...`: those files become the queue, and play. */
static void open_files(int count, char **names)
{
    char cwd[MUSIC_PATH_MAX];
    if (getcwd(cwd, sizeof cwd) < 0)
        strlcpy(cwd, "/", sizeof cwd);
    uint32_t *ids = malloc((size_t)count * sizeof *ids);
    if (ids == NULL)
        return;
    size_t n = 0;
    char problem[MESSAGE_MAX] = "";
    for (int i = 0; i < count; i++) {
        char path[MUSIC_PATH_MAX];
        struct file_info info;
        if (!resolve_path(cwd, names[i], path, sizeof path)) {
            snprintf(problem, sizeof problem, "%s: the name is too long.", names[i]);
            continue;
        }
        int err = file_stat(path, &info);
        if (err == 0 && info.type == FILE_TYPE_DIR)
            err = -EISDIR;
        if (err < 0) {
            snprintf(problem, sizeof problem, "%s can't be opened: %s.", names[i],
                     error_name(-err));
            continue;
        }
        long s = library_add_file(&app.lib, path, !library_in_folders(&app.lib, path));
        if (s < 0) {
            snprintf(problem, sizeof problem, "%s can't be opened: %s.", names[i],
                     error_name((int)-s));
            continue;
        }
        char why[160];
        if (!song_can_play(&app.lib.songs[s], why, sizeof why)) {
            snprintf(problem, sizeof problem, "%s: %s.", song_title(&app.lib.songs[s]), why);
            continue;
        }
        ids[n++] = app.lib.songs[s].id;
    }
    if (n > 0 && queue_set(&app.queue, ids, n, 0) == 0) {
        bool shuffle = app.queue.shuffle;
        if (shuffle) {
            /* Files opened on purpose play in the order given. */
            queue_set_shuffle(&app.queue, false);
        }
        play_index(0, 0, true);
        app.queue.shuffle = shuffle;
        if (n > 1)
            app_set_view(VIEW_QUEUE);
    }
    free(ids);
    if (problem[0] != '\0')
        app_message(true, "%s", problem);
}

static int usage(void)
{
    printf("usage: music                 open Music\n"
           "       music FILE...         play these files (MP3, FLAC, WAV)\n"
           "       music --selftest [fast] [--golden-out DIR]\n"
           "                             check the decoders and the player (exit code\n"
           "                             0: all passed)\n");
    return 2;
}

/* ---------------------------------------------------------- the loop -- */

static void flush(void)
{
    if (app.dirty == 0 || !app.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    uint64_t start = now_ms();
    struct layout l;
    layout_compute(s, &l);
    if (menu_is_open() || dialog_is_open()) {
        /* Under a menu or dialog the whole window is redrawn (dimmed),
         * so the visualiser's ticks would repaint everything many times
         * a second; skip them until it closes. */
        if ((app.dirty & ~DIRTY_VIS) == 0) {
            app.dirty = 0;
            return;
        }
        app.dirty = DIRTY_ALL;
    }
    unsigned dirty = app.dirty;
    app.dirty = 0;
    app.cover_loads = 0;
    app.covers_pending = false;
    gfx_reset_clip(s);
    view_draw(s, &l, dirty);
    dialog_draw(s, &l);
    menu_draw(s);
    struct gfx_rect rects[4];
    size_t n = 0;
    if (dirty & DIRTY_SIDE)
        rects[n++] = l.side;
    if (dirty & DIRTY_MAIN)
        rects[n++] = l.main;
    if (dirty & DIRTY_BAR)
        rects[n++] = l.bar;
    if ((dirty & DIRTY_VIS) && !(dirty & DIRTY_BAR) &&
        !gfx_rect_empty(l.visualiser))
        rects[n++] = l.visualiser;

    int err = 0;
    if ((dirty & DIRTY_ALL) == DIRTY_ALL)
        err = wm_window_present(app.window, NULL, 0);
    else if (n > 0)
        err = wm_window_present(app.window, rects, n);
    app.draw_us = (now_ms() - start) * 1000;
    if (err == -EPIPE)
        app.quit = true;
}

static void pump(void)
{
    if (!app.have_player || app.player.state == PLAYER_STOPPED)
        return;
    unsigned ev = player_pump(&app.player, PUMP_BUDGET_MS);
    if (ev & PLAYER_EV_ERROR) {
        if (app.player.last_error == -ENODEV || app.player.last_error == -EIO) {
            app.no_device = app.player.last_error == -ENODEV;
            app_message(true, "The sound device stopped working: %s.",
                        error_name(-app.player.last_error));
        } else if (app.player.error_path[0] != '\0') {
            long i = library_find_path(&app.lib, app.player.error_path);
            char why[MESSAGE_MAX];
            playback_message_for(i >= 0 ? &app.lib.songs[i] : NULL, app.player.last_error, why,
                                 sizeof why);
            app_message(true, "Skipped: %s", why);
        }
    }
    if (ev & PLAYER_EV_TRACK_CHANGED)
        track_changed();
    if (ev & PLAYER_EV_ENDED) {
        app.ended = true;
        app.resume_ms = 0;
        update_title();
        app_invalidate(DIRTY_ALL);
    }
    if (ev & PLAYER_EV_POSITION) {
        uint64_t sec = player_position_ms(&app.player) / 1000;
        if (sec != app.shown_position) {
            app.shown_position = sec;
            app_invalidate(DIRTY_BAR);
        }
    }
}

static void open_window(void)
{
    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(app.prefs, "window", "width",
                                                 WINDOW_W_DEFAULT, WINDOW_W_MIN, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.prefs, "window", "height",
                                                  WINDOW_H_DEFAULT, WINDOW_H_MIN, 4096);
    app.window = wm_window_open("Music", width, height, WM_FLAG_RESIZABLE, "music", &err);
    if (app.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        app.window = wm_window_open("Music", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "music", &err);
    if (app.window == NULL)
        printf("music: can't open a window: %s\n", error_name(err));
}

/* Shut down (or a task manager's End): leave the loop as if the window
 * was closed, so the place is saved and the sound fades out. */
static void on_sigterm(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    app.quit = true;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return music_save_only(argv[3], argv[4]);
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        /* --selftest [fast] [--golden-out DIR] */
        int i = 2;
        if (i < argc && strcmp(argv[i], "fast") == 0)
            i++;
        if (i < argc && golden_option(argc, argv, &i))
            i++;
        if (i != argc)
            return usage();
        return music_selftest(argc, argv);
    }
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-')
            return usage();

    memset(&app, 0, sizeof app);
    app.selected = app.hover = app.group_open = app.drag_row = app.last_click_row = -1;
    signal_handle(SIGTERM, on_sigterm, 0);
    app.decode_index = -1;
    app.visible = app.focused = true;
    app.prefs = settings_open("music");     /* NULL: the defaults */
    queue_init(&app.queue, uptime_ms() * 2654435761u + (uint64_t)getpid());
    load_settings();
    library_init(&app.lib);

    struct account_entry me;
    if (identity(&me) == 0)
        snprintf(app.home, sizeof app.home, "/home/%s", me.name);
    else
        strlcpy(app.home, "/", sizeof app.home);
    int loaded = library_load(&app.lib, LIBRARY_CACHE_PATH);
    if (loaded < 0) {
        /* The first time: the home's Music folder (made if missing). */
        char music[MUSIC_PATH_MAX];
        snprintf(music, sizeof music, "%s/Music", app.home);
        struct file_info info;
        if (file_stat(music, &info) < 0 && file_stat(app.home, &info) == 0)
            dir_create(music);
        library_add_folder(&app.lib, music);
    }

    struct player_next next = { NULL, next_track };
    app.have_player = player_init(&app.player, &system_audio_out, &next) == 0;
    check_audio();

    open_window();
    if (app.window == NULL) {
        player_free(&app.player);
        library_free(&app.lib);
        queue_free(&app.queue);
        settings_close(app.prefs);
        return 1;
    }

    library_scan_start(&app.lib);
    if (argc > 1)
        open_files(argc - 1, argv + 1);
    else
        restore_resume();
    app.rows_stale = true;
    app_refresh_rows(true);
    update_title();
    app.dirty = DIRTY_ALL;

    int status = 0;
    while (!app.quit) {
        uint64_t now = now_ms();
        pump();
        scan_step();
        app_refresh_rows(false);
        if (app.message[0] != '\0' && now >= app.message_until) {
            app.message[0] = '\0';
            app_invalidate(DIRTY_MAIN);
        }
        if (now - app.audio_checked_ms >= AUDIO_CHECK_MS &&
            (app.player.state == PLAYER_PLAYING || app.focused))
            check_audio();
        if (app.visualiser && app.visible && app.player.state == PLAYER_PLAYING &&
            now >= app.vis_next_ms) {
            view_update_visualiser();
            app.vis_next_ms = now + 40;
        }
        if (app.child_count > 0)
            reap_children();
        flush();

        /* How long to wait: short while the driver needs feeding, the
         * library is scanned or covers wait to be loaded. */
        now = now_ms();
        uint64_t timeout = TIMEOUT_FOREVER;
        if (app.player.state == PLAYER_PLAYING)
            timeout = PLAY_WAKE_MS;
        else if (app.player.state == PLAYER_PAUSED)
            timeout = 250;              /* the fade to finish, the driver to drain */
        if (app.lib.scanning)
            timeout = 0;
        if (app.covers_pending && timeout > 30)
            timeout = 30;
        if (app.message[0] != '\0') {
            uint64_t left = app.message_until > now ? app.message_until - now : 0;
            if (left < timeout)
                timeout = left;
        }
        if (app.child_count > 0 && timeout > 2000)
            timeout = 2000;
        if (app.focused && timeout > AUDIO_CHECK_MS)
            timeout = AUDIO_CHECK_MS;
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r == -EINTR)
            continue;                   /* a signal (SIGTERM sets app.quit) */
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;
        app_refresh_rows(false);
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            view_pointer(&e.input);
            break;
        case WM_EVENT_FOCUS:
            app.focused = e.on;
            if (e.on)
                check_audio();
            break;
        case WM_EVENT_RESIZE:
            menu_close();
            app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_CLOSE:
            app.quit = true;
            break;
        case WM_EVENT_GONE:
            app.quit = true;
            break;
        case WM_EVENT_FRAME:        /* never asks for frames */
        case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
        case WM_EVENT_TRAY_MENU:     /* no tray menus */
        case WM_EVENT_SUMMON:        /* only Search is summoned */
        case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
        case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
        case WM_EVENT_DRAG_LEAVE:
        case WM_EVENT_DROP:
        case WM_EVENT_CHOSEN:        /* we ask for no files (wm_choose) */
        case WM_EVENT_SAVED:
        case WM_EVENT_SETTINGS:      /* not on kui yet (K483) */
        case WM_EVENT_DRAG_DONE:     /* and starts no drags */
        case WM_EVENT_ATTENTION:     /* only for the secure screen */
            break;
        case WM_EVENT_TRAY:
            if (e.button == BUTTON_RIGHT)
                cmd_next();
            else
                cmd_play_pause();
            break;
        }
    }

    save_settings();
    if (app.player.state == PLAYER_PLAYING)
        player_pause(&app.player);      /* a gentle fade, no click */
    player_free(&app.player);
    library_scan_cancel(&app.lib);
    if (app.lib.dirty)
        library_save(&app.lib, LIBRARY_CACHE_PATH);
    if (app.window != NULL)
        wm_window_close(app.window);
    covers_free();
    library_groups_free(app.groups, app.group_count);
    free(app.tiles);
    free(app.rows);
    library_free(&app.lib);
    queue_free(&app.queue);
    settings_close(app.prefs);
    return status < 0 && status != -EPIPE ? 1 : 0;
}
