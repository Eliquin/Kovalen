/*
 * commands.c - what a person (or an agent, through kui_act) can ask Music
 * to do, and the glue between the play queue and the engine.
 *
 * Every way in - a click, a key, a menu, the tray, an agent pressing a
 * button in the meaning tree - ends in one of these calls, so each rule
 * (what can't be played and why, what a queue edit does to the song
 * decoded ahead, where the selection goes) is written once. None of them
 * draws: they change `app`, and the view describes the window again.
 *
 * Errors are said in the message strip (app_message) in words, with the
 * reason the system gave; nothing here can stop the sound or the window.
 */
#include "music.h"
#include "wm/wm.h"

#define MESSAGE_MS       6000
#define NOTIFY_GAP_MS    15000      /* at most one notification this often */
#define PUMP_BUDGET_MS   6          /* decoding per timer tick             */
#define ROWS_SCAN_MS     700        /* scanning: rebuild the list this often */

uint64_t now_ms(void)
{
    return uptime_ms();
}

bool app_standalone(void)
{
    return !app.scene && wm_standalone();
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    /* the strip goes after MESSAGE_MS; a new message starts the time again */
    if (app.kui != NULL) {
        if (app.message_timer > 0)
            kui_timer_stop(app.kui, app.message_timer);
        int t = kui_timer_start(app.kui, MSG_MESSAGE_GONE, MESSAGE_MS, false);
        app.message_timer = t > 0 ? t : 0;
    }
}

void app_message_clear(void)
{
    app.message[0] = '\0';
    if (app.kui != NULL && app.message_timer > 0)
        kui_timer_stop(app.kui, app.message_timer);
    app.message_timer = 0;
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

const struct song *song_by_id(uint32_t id)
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

uint64_t current_length_ms(void)
{
    uint64_t length = app.player.state != PLAYER_STOPPED ? player_length_ms(&app.player) : 0;
    const struct song *s = current_song();
    if (length == 0 && s != NULL)
        length = s->duration_ms;
    return length;
}

uint64_t current_position_ms(void)
{
    if (app.player.state != PLAYER_STOPPED)
        return player_position_ms(&app.player);
    return app.ended ? 0 : app.resume_ms;
}

/* The rows are places, not songs: the queue's, or the open playlist's
 * (a song may be in it twice; the order is the list's, not a sort). */
bool ordered_view(void)
{
    return app.view == VIEW_QUEUE || (app.view == VIEW_PLAYLISTS && app.group_open >= 0);
}

struct playlist *open_playlist(void)
{
    if (app.view != VIEW_PLAYLISTS || app.group_open < 0 ||
        (size_t)app.group_open >= app.playlists.count)
        return NULL;
    return &app.playlists.lists[app.group_open];
}

long row_song_index(long row)
{
    if (row < 0 || (size_t)row >= app.row_count)
        return -1;
    if (app.view == VIEW_PLAYLISTS) {
        struct playlist *p = open_playlist();
        uint32_t at = app.rows[row];
        return p != NULL && at < p->count ? library_find_path(&app.lib, p->paths[at]) : -1;
    }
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

bool row_is_current(long row)
{
    const struct song *s = row_song(row);
    if (s == NULL)
        return false;
    if (app.view == VIEW_QUEUE)
        return (long)app.rows[row] == app.queue.current;
    const struct song *c = current_song();
    return c != NULL && c->id == s->id;
}

/* ---------------------------------------------------- the list shown -- */

bool showing_tiles(void)
{
    return ((app.view >= VIEW_ALBUMS && app.view <= VIEW_FOLDERS) || app.view == VIEW_PLAYLISTS) &&
           app.group_open < 0;
}

long item_count(void)
{
    return showing_tiles() ? (long)app.tile_count : (long)app.row_count;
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
        app.groups_view == app.view && app.groups_lists_version == app.playlists.version)
        return;
    library_groups_free(app.groups, app.group_count);
    app.groups = NULL;
    app.group_count = 0;
    free(app.tiles);
    app.tiles = NULL;
    app.tile_count = 0;
    if (app.view == VIEW_PLAYLISTS)
        app.group_count = playlist_groups(&app.groups);     /* in the lists' order */
    else if (app.view >= VIEW_ALBUMS && app.view <= VIEW_FOLDERS)
        app.group_count = library_groups(&app.lib, view_group_kind(app.view), &app.groups);
    else
        return;
    app.groups_lists_version = app.playlists.version;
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
/* The sidebar's totals (songs, minutes), counted again only when the
 * library changed - not for every view. */
void app_count_library(void)
{
    if (app.counted && app.counted_version == app.lib.version)
        return;
    size_t songs = 0;
    uint64_t total_ms = 0;
    for (size_t i = 0; i < app.lib.count; i++)
        if (!app.lib.songs[i].transient) {
            songs++;
            total_ms += app.lib.songs[i].duration_ms;
        }
    app.library_songs = songs;
    app.library_ms = total_ms;
    app.counted = true;
    app.counted_version = app.lib.version;
}

void app_refresh_rows(bool force)
{
    app_count_library();
    bool lib_changed = app.rows_version != app.lib.version;
    bool queue_changed = (app.view == VIEW_QUEUE && app.rows_queue_version != app.queue.version) ||
                         (app.view == VIEW_PLAYLISTS &&
                          app.rows_lists_version != app.playlists.version);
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
    } else if (ordered_view()) {
        selected_id = app.selected >= 0 && (size_t)app.selected < app.row_count
                    ? app.rows[app.selected] + 1 : 0;     /* a position, + 1 */
    } else {
        const struct song *s = row_song(app.selected);
        selected_id = s ? s->id : 0;
    }

    app.rows_stale = false;
    app.rows_version = app.lib.version;
    app.rows_queue_version = app.queue.version;
    app.rows_lists_version = app.playlists.version;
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
        if (app.group_count > 0 && app.tiles == NULL)
            app_message(true, "Not enough memory to show the %zu groups.", app.group_count);
    } else if (app.view == VIEW_PLAYLISTS) {
        /* an open playlist: its places whose song is in the library */
        struct playlist *p = open_playlist();
        if (p == NULL) {
            app.group_open = -1;            /* the list is gone */
        } else if (rows_reserve(p->count)) {
            for (size_t i = 0; i < p->count; i++) {
                long k = library_find_path(&app.lib, p->paths[i]);
                if (k < 0 || (app.search_length > 0 && !song_matches(&app.lib.songs[k], app.search)))
                    continue;
                if (selected_id == i + 1)
                    new_selected = (long)app.row_count;
                app.rows[app.row_count++] = (uint32_t)i;
            }
        } else {
            app_message(true, "Not enough memory to show the playlist.");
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
        } else {
            app_message(true, "Not enough memory to show the queue.");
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
    } else {
        app_message(true, "Not enough memory to show %zu songs.", app.lib.count);
    }
    /* The total length the header shows, once per rebuild (not per frame). */
    app.header_ms = 0;
    for (size_t r = 0; !showing_tiles() && r < app.row_count; r++) {
        const struct song *song = row_song((long)r);
        if (song)
            app.header_ms += song->duration_ms;
    }
    app.selected = new_selected;
    app.drag_row = -1;
    app.dragging = false;
}

void app_set_view(enum view v)
{
    if (v >= VIEW_COUNT)
        return;
    if (v != app.view || app.group_open >= 0) {
        app.view = v;
        app.group_open = -1;
        app.selected = -1;
        app.rows_stale = true;
        app.list_generation++;
        if (app.sort == SORT_TRACK && v == VIEW_SONGS)
            app.sort = SORT_TITLE;
    }
    menu_close();
    app_refresh_rows(true);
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

const struct player_next music_next_track = { NULL, next_track };

/* The title bar's text: the song while it plays (or is paused). */
void update_title(void)
{
    if (app.kui == NULL)
        return;
    const struct song *s = app.player.state != PLAYER_STOPPED ? current_song() : NULL;
    char title[KUI_TITLE_MAX];
    if (s != NULL && song_artist(s)[0] != '\0')
        snprintf(title, sizeof title, "%s - %s - Music", song_title(s), song_artist(s));
    else if (s != NULL)
        snprintf(title, sizeof title, "%s - Music", song_title(s));
    else
        strlcpy(title, "Music", sizeof title);
    /* a title cut in the middle of a character would be refused (not
     * UTF-8): step back to a character's start */
    size_t n = strlen(title);
    if (n == sizeof title - 1)
        while (n > 0 && ((unsigned char)title[n] & 0xC0) == 0x80)
            title[n--] = '\0';
    if (strcmp(title, app.title_shown) != 0 && kui_set_title(app.kui, title) == 0)
        strlcpy(app.title_shown, title, sizeof app.title_shown);
    update_tray();
    update_media();
}

/* Cut `text` (NUL-terminated, at most size - 1 bytes) so it doesn't end
 * in the middle of a UTF-8 character: a cut snprintf can leave a lead byte
 * without all its continuation bytes. */
void utf8_trim(char *text)
{
    size_t n = strlen(text);
    size_t at = n;
    while (at > 0 && ((unsigned char)text[at - 1] & 0xC0) == 0x80)
        at--;                               /* back to the last lead byte */
    if (at == 0)
        return;
    unsigned char lead = (unsigned char)text[at - 1];
    size_t want = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3
                : (lead & 0xF8) == 0xF0 ? 4 : 0;
    if (want == 0 || n - (at - 1) < want)
        text[at - 1] = '\0';               /* a lead byte cut short (or none) */
}

/* The tray icon's right-click menu (the desktop draws it). The first item
 * is what a left click does, in bold. */
enum tray_item { TRAY_PLAY_PAUSE, TRAY_NEXT, TRAY_PREVIOUS, TRAY_SEPARATOR, TRAY_SHOW,
                 TRAY_QUIT, TRAY_ITEMS };

static void update_tray_menu(bool playing, bool fresh)
{
    int want = playing ? 1 : 0;
    if (!fresh && app.tray_menu_playing == want)
        return;
    const struct kui_tray_item items[TRAY_ITEMS] = {
        [TRAY_PLAY_PAUSE] = { sizeof items[0], KUI_TRAY_ITEM_BOLD, playing ? "Pause" : "Play" },
        [TRAY_NEXT]       = { sizeof items[0], 0, "Next" },
        [TRAY_PREVIOUS]   = { sizeof items[0], 0, "Previous" },
        [TRAY_SEPARATOR]  = { sizeof items[0], KUI_TRAY_ITEM_SEPARATOR, NULL },
        [TRAY_SHOW]       = { sizeof items[0], 0, "Show Music" },
        [TRAY_QUIT]       = { sizeof items[0], 0, "Quit Music" },
    };
    if (kui_tray_menu(app.kui, 0, items, TRAY_ITEMS) == 0)
        app.tray_menu_playing = want;
    else
        app.tray_menu_playing = -1;         /* asked again next time */
}

void tray_menu_chosen(long index)
{
    switch (index) {
    case TRAY_PLAY_PAUSE: cmd_play_pause(); break;
    case TRAY_NEXT:       cmd_next(); break;
    case TRAY_PREVIOUS:   cmd_prev(); break;
    case TRAY_SHOW:
        if (app.kui != NULL && !app.scene) {
            (void)kui_app_show(app.kui, true);
            (void)kui_bring_to_front(app.kui);
        }
        break;
    case TRAY_QUIT:
        if (app.kui != NULL)
            kui_quit(app.kui, 0);
        break;
    default:
        break;                              /* a separator, or an old menu */
    }
}

/* The tray icon (the panel's chevron): what is playing; a left click plays
 * or pauses, a right click opens its menu. Asked only when something in
 * it changes. */
void update_tray(void)
{
    if (app.kui == NULL)
        return;
    const struct song *s = current_song();
    if (s == NULL) {
        if (app.tray_shown[0] != '\0') {
            kui_tray_remove(app.kui, 0);
            app.tray_shown[0] = '\0';
            app.tray_menu_playing = -1;
        }
        return;
    }
    bool playing = app.player.state == PLAYER_PLAYING;
    const char *state = playing ? "Playing"
                      : app.player.state == PLAYER_PAUSED ? "Paused" : "Stopped";
    char tip[KUI_TRAY_TIP_MAX];
    if (song_artist(s)[0] != '\0')
        snprintf(tip, sizeof tip, "%s: %s \xE2\x80\x94 %s", state, song_title(s), song_artist(s));
    else
        snprintf(tip, sizeof tip, "%s: %s", state, song_title(s));
    utf8_trim(tip);
    bool fresh = false;
    if (strcmp(tip, app.tray_shown) != 0) {
        fresh = app.tray_shown[0] == '\0';
        if (kui_tray_set(app.kui, 0, "music", tip, MSG_TRAY) != 0)
            return;                         /* tried again on the next change */
        strlcpy(app.tray_shown, tip, sizeof app.tray_shown);
    }
    update_tray_menu(playing, fresh);
}

/* ---------------------------------------------------- the media session -- */

/* What Music plays, told to the desktop's media island (K1310 step 3,
 * wm/protocol.h MEDIA SESSIONS): a SET when the song, the state, the
 * length or the controls change, or when the position is more than
 * MEDIA_DRIFT_MS from where the desktop's own clock puts it (a seek, a
 * stall) - never once a second; the cover once per song (when the
 * now-playing bar has loaded it; none for a song without one). Nothing
 * current: the session ends. A refused send (-EAGAIN, the desktop busy)
 * is tried again at the next update, as the tray's is. */
#define MEDIA_DRIFT_MS 1500u
#define MEDIA_CONTROLS (WM_MEDIA_CAN_PREVIOUS | WM_MEDIA_CAN_PLAY_PAUSE | WM_MEDIA_CAN_NEXT | \
                        WM_MEDIA_CAN_SEEK)

static void media_end(void)
{
    if (app.media_on) {
        int err = app.scene ? app.media_scene_err : wm_media_clear();
        if (err < 0) {
            /* the desktop didn't take it (busy): the session still
             * stands there, so it is ended again at the housekeeping,
             * never forgotten here while the island shows it playing */
            app.media_retry = true;
            return;
        }
    }
    app.media_retry = false;
    app.media_on = false;
    app.media_track = app.media_art_track = 0;
    app.media_art_none = false;
}

static void media_art(const struct song *s)
{
    if (app.media_art_track == s->id)
        return;
    const struct gfx_surface *cover = cover_loaded(s);
    if (cover == NULL && s->cover_size != 0)
        return;                         /* not loaded yet: at a later update */
    int err = 0;
    if (!app.scene) {
        if (cover != NULL) {
            int32_t w = cover->width < WM_MEDIA_ART_MAX ? cover->width : WM_MEDIA_ART_MAX;
            int32_t h = cover->height < WM_MEDIA_ART_MAX ? cover->height : WM_MEDIA_ART_MAX;
            err = wm_media_art(s->id, cover->pixels, w, h, cover->stride);
        } else {
            err = wm_media_art(s->id, NULL, 0, 0, 0);
        }
    }
    if (err == 0) {
        app.media_art_track = s->id;
        app.media_art_none = cover == NULL;
    }
}

void update_media(void)
{
    if (app.media_retry)
        return;                         /* only at the housekeeping (main.c): a
                                           refusal answered at once would be a
                                           loop with the desktop */
    const struct song *s = app.player.state != PLAYER_STOPPED ? current_song() : NULL;
    if (s == NULL) {
        media_end();
        return;
    }
    uint8_t state = app.player.state == PLAYER_PLAYING ? WM_MEDIA_PLAYING : WM_MEDIA_PAUSED;
    uint64_t length = current_length_ms();
    uint64_t position = current_position_ms();
    if (length > WM_MEDIA_TIME_MAX)
        length = 0;                     /* (nonsense from a file: unknown) */
    if (length != 0 && position > length)
        position = length;
    if (position > WM_MEDIA_TIME_MAX)
        position = 0;
    uint64_t now = now_ms();
    if (app.media_on && app.media_track == s->id && app.media_state == state &&
        app.media_length == length) {
        uint64_t expected = app.media_position;
        if (state == WM_MEDIA_PLAYING)
            expected += now - app.media_told_at;
        if (length != 0 && expected > length)
            expected = length;
        uint64_t drift = expected > position ? expected - position : position - expected;
        if (drift <= MEDIA_DRIFT_MS) {
            media_art(s);
            return;                     /* the desktop's clock is right */
        }
    }
    const char *artist = song_artist(s);
    struct wm_media m = {
        .state = state, .controls = MEDIA_CONTROLS, .track = s->id,
        .position_ms = (uint32_t)position, .length_ms = (uint32_t)length,
        .title = song_title(s), .artist = artist, .album = s->album, .icon = "music",
    };
    if ((m.title == NULL || m.title[0] == '\0'))
        m.title = "Unknown song";
    int err = 0;
    if (!app.scene)
        err = wm_media_set(&m);
    else {
        struct wm_media_set check;
        err = wm_media_build(&m, &check, NULL);  /* (the scene: checked as sent) */
        if (err == 0)
            err = app.media_scene_err;
    }
    if (err < 0) {
        if (err == -EAGAIN)
            app.media_retry = true;     /* the desktop busy: at the housekeeping */
        return;                         /* else tried again at the next update */
    }
    app.media_retry = false;
    if (app.media_track != s->id) {
        app.media_art_track = 0;        /* a new song: its own cover */
        app.media_art_none = false;
    }
    app.media_on = true;
    app.media_state = state;
    app.media_track = s->id;
    app.media_position = (uint32_t)position;
    app.media_told_at = now;
    app.media_length = length;
    media_art(s);
}

/* A control from the media island (the person's pointer: the desktop sends
 * nothing else) or a media key. The event names no song: it is about what
 * plays now. A refusal from the desktop (the session table full, a bad
 * message) is said once in the strip, and the session is not told again
 * until something changes. */
void media_control(const struct kui_msg *m)
{
    if (m == NULL || m->what != KUI_WHAT_MEDIA || m->raw == NULL)
        return;
    const struct wm_media_event *e = m->raw;
    switch (e->what) {
    case WM_MEDIA_EV_PLAY_PAUSE:
        cmd_play_pause();
        break;
    case WM_MEDIA_EV_NEXT:
        cmd_next();
        break;
    case WM_MEDIA_EV_PREVIOUS:
        cmd_prev();
        break;
    case WM_MEDIA_EV_SEEK:
        cmd_seek_ms(e->position_ms);
        break;
    case WM_MEDIA_EV_STOP:              /* (Music offers no stop: as a pause) */
        if (app.player.state != PLAYER_PLAYING)
            return;                     /* never a start */
        cmd_play_pause();
        break;
    case WM_MEDIA_EV_REFUSED:
        /* too many new sessions too fast (the desktop's limit, e.g. songs
         * stopped and started quickly): there is none, told again at the
         * housekeeping. Otherwise the session is not told again until
         * the song, the state or the place changes (update_media's own
         * test) */
        if (e->rule == WM_MEDIA_RULE_RATE) {
            app.media_on = false;
            app.media_retry = true;
        }
        printf("music: the desktop refused what is playing: %s (%s)\n",
               wm_media_rule_text(e->rule), error_name(-e->error));
        return;
    default:
        return;                         /* a newer desktop's: not ours */
    }
    app.media_controls_done++;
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
    /* A notification, when Music is not in front (throttled). */
    const struct song *s = current_song();
    uint64_t now = now_ms();
    if (app.notify && !app.in_front && !app.scene && s != NULL &&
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
bool play_queue_index(long j, uint64_t start_ms, bool skip)
{
    struct play_queue *q = &app.queue;
    char why[160];
    long first = j;
    for (size_t tries = 0; j >= 0 && (size_t)j < q->count && tries < q->count; tries++) {
        const struct song *s = song_by_id(q->items[j]);
        int err = -ENOENT;
        if (!app.have_player) {
            app_message(true, "Music could not start its player (not enough memory).");
            return false;
        }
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
        play_queue_index((long)app.rows[row], 0, false);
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
    queue_edited();
    play_queue_index(app.queue.current, 0, false);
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
        play_queue_index(app.queue.current, app.ended ? 0 : app.resume_ms, true);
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
}

void cmd_next(void)
{
    long j = queue_after(&app.queue, app.queue.current, true);
    if (j < 0) {
        app_message(false, "That was the last song in the queue.");
        return;
    }
    play_queue_index(j, 0, true);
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
    play_queue_index(j, 0, true);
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
        app.resume_ms = (uint32_t)(ms > UINT32_MAX ? UINT32_MAX : ms);
        app.ended = false;
    }
}

void cmd_seek_by(int64_t delta_ms)
{
    int64_t to = (int64_t)current_position_ms() + delta_ms;
    cmd_seek_ms(to < 0 ? 0 : (uint64_t)to);
}

/* Music's own volume (owner, 24 December 2026): the slider, M and the
 * volume keys change Music's program volume (AUDIO_PROGRAM_VOLUME for its
 * own pid) - the same number the panel's sound flyout and Settings > Sound
 * show on Music's row - never the master volume, which belongs to the
 * person's panel and Settings. The kernel knows a program only once it has
 * a sound stream (-ESRCH before Music first plays), so a change made
 * before then is kept (volume_pending) and handed over as soon as Music
 * is listed; after that the kernel's number is the truth, read back every
 * housekeeping round, so a change in the flyout shows here too. */
static void own_volume_error(int err, const char *what);

static int apply_own_volume(void)
{
    if (app.scene)
        return 0;                       /* a scene's device is made up */
    int err = audio_program_volume(getpid(), app.volume, app.muted);
    if (err == -ESRCH) {
        app.volume_pending = true;      /* no stream yet: when there is one */
        return 0;
    }
    if (err == 0)
        app.volume_pending = false;
    return err;
}

/* Music's row in the kernel's list of programs that play: true and *out
 * if it has one. */
static bool own_program(struct audio_program *out)
{
    struct audio_program all[AUDIO_PROGRAMS_MAX];
    long n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    int64_t me = getpid();
    for (long i = 0; i < n && i < (long)AUDIO_PROGRAMS_MAX; i++)
        if (all[i].pid == me) {
            *out = all[i];
            return true;
        }
    return false;
}

void check_audio(void)
{
    struct audio_info info;
    int err = app.scene ? -ENODEV : audio_info(&info);
    app.audio_checked_ms = now_ms();
    if (app.scene)
        return;                         /* a scene's device is made up */
    app.no_device = err == -ENODEV;
    if (err != 0)
        return;
    struct audio_program mine;
    if (!own_program(&mine))
        return;                         /* not playing yet: ours stands */
    if (app.volume_pending) {
        int r = apply_own_volume();     /* what the person set before */
        if (r == 0)
            return;
        app.volume_pending = false;     /* refused: the kernel's number stands */
        own_volume_error(r, "changed");
    }
    app.volume = mine.volume > 100 ? 100 : mine.volume;
    app.muted = (mine.flags & AUDIO_PROGRAM_MUTED) != 0;
}

void music_volume_pump(void)
{
    if (app.volume_pending && app.player.state == PLAYER_PLAYING)
        check_audio();                  /* the first stream is there now */
}

static void own_volume_error(int err, const char *what)
{
    if (err == -EPERM)
        app_message(true, "Only the person logged in may change Music's volume.");
    else if (err == -ENODEV)
        app.no_device = true;
    else if (err < 0)
        app_message(true, "Music's volume can't be %s: %s.", what, error_name(-err));
}

void cmd_set_volume(int volume)
{
    if (volume < 0)
        volume = 0;
    if (volume > 100)
        volume = 100;
    uint32_t was_volume = app.volume;
    bool was_muted = app.muted;
    app.volume = (uint32_t)volume;
    if (volume > 0)
        app.muted = false;              /* moving the slider up unmutes, as before */
    int err = apply_own_volume();
    if (err < 0) {
        app.volume = was_volume;        /* not changed: show what is */
        app.muted = was_muted;
    }
    own_volume_error(err, "changed");
}

void cmd_toggle_mute(void)
{
    app.muted = !app.muted;
    int err = apply_own_volume();
    if (err < 0)
        app.muted = !app.muted;
    own_volume_error(err, "muted");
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
    if (c >= COL_COUNT || ordered_view() || showing_tiles())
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

void cmd_open_group(long tile)
{
    if (tile < 0 || (size_t)tile >= app.tile_count)
        return;
    size_t g = app.tiles[tile];
    if (g >= app.group_count)
        return;
    app.saved_sort = app.sort;
    app.saved_descending = app.descending;
    app.group_open = (long)g;
    strlcpy(app.group_name, app.groups[g].name, sizeof app.group_name);
    app.sort = app.view == VIEW_ALBUMS ? SORT_TRACK
             : app.view == VIEW_ARTISTS ? SORT_ALBUM : SORT_TITLE;
    app.descending = false;
    app.selected = -1;
    app.search[0] = '\0';
    app.search_length = 0;
    app.rows_stale = true;
    app.list_generation++;
    app_refresh_rows(true);
}

void cmd_back(void)
{
    if (app.group_open < 0)
        return;
    app.group_open = -1;
    app.sort = app.saved_sort;
    app.descending = app.saved_descending;
    app.rows_stale = true;
    app.list_generation++;
    app_refresh_rows(true);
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
    if (app.view == VIEW_PLAYLISTS) {
        free(idx);
        return playlist_ids(g, count);
    }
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
    if (ids == NULL) {
        app_message(true, "Not enough memory to play this list.");
        return;
    }
    if (count == 0) {
        free(ids);
        app_message(false, "There is nothing here that Music can play.");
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
    queue_edited();
    play_queue_index(app.queue.current, 0, true);
}

/* Clear queue keeps what it cleared - the songs, the order (shuffled
 * and not), the song and the place in it - until the queue changes
 * again: Undo (Ctrl+Z, or the button where Clear queue was) puts it back
 * and plays on if it was playing. */
static void undo_forget(void)
{
    if (app.undo_kept) {
        queue_free(&app.undo_queue);
        app.undo_kept = false;
    }
}

bool can_undo_clear(void)
{
    return app.undo_kept && app.undo_version == app.queue.version && app.queue.count == 0;
}

void cmd_clear_queue(void)
{
    if (app.queue.count == 0)
        return;
    undo_forget();
    bool kept = queue_copy(&app.undo_queue, &app.queue) == 0;
    uint64_t position = current_position_ms();
    app.undo_playing = app.player.state == PLAYER_PLAYING;
    app.undo_position_ms = position > UINT32_MAX ? UINT32_MAX : (uint32_t)position;
    size_t songs = app.queue.count;
    player_stop(&app.player);
    queue_clear(&app.queue);
    app.resume_ms = 0;
    app.ended = false;
    queue_edited();
    update_title();
    app.undo_kept = kept;
    app.undo_version = app.queue.version;
    if (kept)
        app_message(false, "Cleared %zu song%s from the queue. Ctrl+Z puts them back.", songs,
                    songs == 1 ? "" : "s");
    else
        app_message(false, "Cleared the queue (not enough memory to keep it for Undo).");
}

void cmd_undo_clear(void)
{
    if (!can_undo_clear()) {
        undo_forget();
        app_message(false, "There is nothing to undo.");
        return;
    }
    queue_free(&app.queue);
    app.queue = app.undo_queue;
    app.undo_kept = false;
    app.queue.version = app.undo_version + 1;
    /* songs a rescan took away meanwhile are not put back */
    for (size_t i = app.queue.count; i > 0; i--)
        if (song_by_id(app.queue.items[i - 1]) == NULL)
            queue_forget(&app.queue, app.queue.items[i - 1]);
    app.resume_ms = app.undo_position_ms;
    app.ended = false;
    queue_edited();
    app_message_clear();
    if (app.undo_playing && app.queue.current >= 0)
        play_queue_index(app.queue.current, app.undo_position_ms, false);
    app.rows_stale = true;
    update_title();
}

/* Move a place in the queue or the open playlist. */
void cmd_row_move(long from, long to)
{
    struct playlist *p = open_playlist();
    if (p == NULL) {
        cmd_queue_move(from, to);
        return;
    }
    if (from < 0 || to < 0 || !playlist_move(p, (size_t)from, (size_t)to))
        return;
    app.playlists.version++;
    app.playlists_dirty = true;
    playlists_store();
    app_refresh_rows(true);
    for (size_t r = 0; r < app.row_count; r++)
        if ((long)app.rows[r] == to)
            app.selected = (long)r;
}

void cmd_remove_row(long row)
{
    struct playlist *p = open_playlist();
    if (p == NULL) {
        cmd_queue_remove_row(row);
        return;
    }
    if (row < 0 || (size_t)row >= app.row_count || !playlist_remove_at(p, app.rows[row]))
        return;
    app.playlists.version++;
    app.playlists_dirty = true;
    playlists_store();
    app_refresh_rows(true);
    if (app.selected >= (long)app.row_count)
        app.selected = (long)app.row_count - 1;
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

void cmd_queue_remove_row(long row)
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
            play_queue_index((long)at, 0, true);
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

void cmd_search(const char *text, size_t length)
{
    if (length >= sizeof app.search)
        length = sizeof app.search - 1;
    /* never cut a character in half */
    while (length > 0 && ((unsigned char)text[length] & 0xC0) == 0x80 &&
           length < strlen(text))
        length--;
    if (length == app.search_length && memcmp(app.search, text, length) == 0)
        return;
    memcpy(app.search, text, length);
    app.search[length] = '\0';
    app.search_length = length;
    app.selected = -1;
    app.rows_stale = true;
    app.list_generation++;
    app_refresh_rows(true);
}

/* The cover or title in the bar: the queue, at the song playing. */
void cmd_show_current(void)
{
    if (current_song() == NULL)
        return;
    if (app.search_length > 0)
        cmd_search("", 0);
    app_set_view(VIEW_QUEUE);
    for (size_t r = 0; r < app.row_count; r++)
        if ((long)app.rows[r] == app.queue.current)
            app.selected = (long)r;
    if (app.kui != NULL && app.selected >= 0)
        (void)kui_act_value(kui_app_ui(app.kui), ui_list_id(), app.selected,
                            KUI_SOURCE_PROGRAM, 0);
}

/* Programs we started (Files) are waited for, so they don't linger. */
void reap_children(void)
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
    if (app.scene) {
        app_message(false, "Opened %s in Files.", folder);   /* nothing started */
        return;
    }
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
    if (a == ACT_RENAME_PLAYLIST || a == ACT_DELETE_PLAYLIST) {
        long list = row >= 0 && (size_t)row < app.tile_count ? (long)app.tiles[row] : -1;
        if (a == ACT_RENAME_PLAYLIST)
            cmd_rename_playlist(list);
        else
            cmd_delete_playlist(list);
        return;
    }
    if (a >= ACT_PLAY_GROUP && a != ACT_ADD_TO_PLAYLIST && a != ACT_REMOVE_FROM_PLAYLIST) {
        if (row < 0 || (size_t)row >= app.tile_count)
            return;
        size_t count = 0;
        uint32_t *ids = group_ids(app.tiles[row], &count);
        if (ids == NULL || count == 0) {
            free(ids);
            app_message(false, ids == NULL && app.lib.count > 0
                                   ? "Not enough memory for this list."
                                   : "There is nothing here that Music can play.");
            return;
        }
        if (a == ACT_ADD_GROUP_TO_PLAYLIST) {
            cmd_add_to_playlist(ids, count);    /* it keeps them */
            return;
        }
        if (a == ACT_PLAY_GROUP || a == ACT_SHUFFLE_GROUP) {
            bool was = app.queue.shuffle;
            if (a == ACT_SHUFFLE_GROUP)
                app.queue.shuffle = true;
            size_t start = a == ACT_SHUFFLE_GROUP ? rng_next(&app.queue.seed) % count : 0;
            if (queue_set(&app.queue, ids, count, start) == 0) {
                queue_edited();
                play_queue_index(app.queue.current, 0, true);
            } else {
                app.queue.shuffle = was;
                app_message(true, "Not enough memory to play this list.");
            }
        } else {
            size_t added = 0;
            if (a == ACT_QUEUE_GROUP) {
                for (size_t i = 0; i < count; i++)
                    added += queue_append(&app.queue, ids[i]) == 0;
            } else {
                for (size_t i = count; i > 0; i--)
                    added += queue_play_next(&app.queue, ids[i - 1]) == 0;
            }
            queue_edited();
            if (added < count)
                app_message(true, "Not enough memory for a longer queue: %zu of %zu songs "
                            "were added.", added, count);
            else if (a == ACT_QUEUE_GROUP)
                app_message(false, "Added %zu song%s to the queue.", count,
                            count == 1 ? "" : "s");
            else
                app_message(false, "%zu song%s will play next.", count, count == 1 ? "" : "s");
        }
        free(ids);
        return;
    }
    if (a == ACT_CLEAR_QUEUE) {
        cmd_clear_queue();
        return;
    }
    const struct song *s = row_song(row);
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
        cmd_queue_remove_row(row);
        break;
    case ACT_REMOVE_FROM_PLAYLIST:
        cmd_remove_row(row);
        break;
    case ACT_ADD_TO_PLAYLIST: {
        uint32_t *one = malloc(sizeof *one);
        if (one == NULL) {
            app_message(true, "Not enough memory to add the song.");
            break;
        }
        *one = s->id;
        cmd_add_to_playlist(one, 1);
        break;
    }
    case ACT_MOVE_UP:
    case ACT_MOVE_DOWN:
        if (ordered_view() && app.search_length == 0) {
            long at = (long)app.rows[row];
            long to = a == ACT_MOVE_UP ? at - 1 : at + 1;
            size_t places = open_playlist() != NULL ? open_playlist()->count : app.queue.count;
            if (to >= 0 && (size_t)to < places)
                cmd_row_move(at, to);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- the menu -- */

static void add_item(const char *label, const char *shortcut, enum action a, bool enabled)
{
    if (app.menu_count < MENU_ITEMS_MAX)
        app.menu[app.menu_count++] = (struct menu_item){ label, shortcut, a, enabled };
}

static void add_separator(void)
{
    if (app.menu_count > 0 && app.menu_count < MENU_ITEMS_MAX)
        app.menu[app.menu_count++] = (struct menu_item){ NULL, NULL, ACT_COUNT, false };
}

static void menu_show(bool tile, long target, int32_t x, int32_t y)
{
    app.menu_tile = tile;
    app.menu_target = target;
    app.menu_x = x;
    app.menu_y = y;
    app.menu_open = true;
    app.menu_generation++;
}

void menu_open_for_row(long row, int32_t x, int32_t y)
{
    const struct song *s = row_song(row);
    if (s == NULL)
        return;
    bool ok = song_can_play(s, NULL, 0);
    app.menu_count = 0;
    add_item("Play", "Enter", ACT_PLAY, ok);
    add_item("Play next", NULL, ACT_PLAY_NEXT, ok);
    add_item("Add to queue", NULL, ACT_ADD_TO_QUEUE, ok);
    add_item("Add to playlist...", NULL, ACT_ADD_TO_PLAYLIST, true);
    if (ordered_view()) {
        bool can_move = app.search_length == 0;
        bool list = open_playlist() != NULL;
        size_t places = list ? open_playlist()->count : app.queue.count;
        add_separator();
        add_item("Move up", "Alt+Up", ACT_MOVE_UP, can_move && app.rows[row] > 0);
        add_item("Move down", "Alt+Down", ACT_MOVE_DOWN, can_move && app.rows[row] + 1 < places);
        if (list)
            add_item("Remove from playlist", "Del", ACT_REMOVE_FROM_PLAYLIST, true);
        else
            add_item("Remove from queue", "Del", ACT_REMOVE_FROM_QUEUE, true);
    }
    add_separator();
    add_item("Open file location", NULL, ACT_OPEN_LOCATION, !app_standalone());
    add_item("Properties", "Alt+Enter", ACT_PROPERTIES, true);
    menu_show(false, row, x, y);
}

void menu_open_for_tile(long tile, int32_t x, int32_t y)
{
    if (tile < 0 || (size_t)tile >= app.tile_count)
        return;
    app.menu_count = 0;
    add_item("Play", NULL, ACT_PLAY_GROUP, true);
    add_item("Shuffle", NULL, ACT_SHUFFLE_GROUP, true);
    add_separator();
    add_item("Play next", NULL, ACT_PLAY_GROUP_NEXT, true);
    add_item("Add to queue", NULL, ACT_QUEUE_GROUP, true);
    add_item("Add to playlist...", NULL, ACT_ADD_GROUP_TO_PLAYLIST, true);
    if (app.view == VIEW_PLAYLISTS) {
        add_separator();
        add_item("Rename...", "F2", ACT_RENAME_PLAYLIST, true);
        add_item("Delete...", "Del", ACT_DELETE_PLAYLIST, true);
    }
    menu_show(true, tile, x, y);
}

void menu_close(void)
{
    app.menu_open = false;
}

/* ------------------------------------------------------------ library -- */

void library_folders_changed(void)
{
    library_scan_cancel(&app.lib);
    library_scan_start(&app.lib);
    app.rows_stale = true;
    app_refresh_rows(true);
    dialog_refresh();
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

void scan_step(uint32_t budget_ms)
{
    if (!app.lib.scanning)
        return;
    if (library_scan_step(&app.lib, budget_ms))
        return;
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
    if (app.lib.dirty && !app.scene) {
        int err = library_save(&app.lib, LIBRARY_CACHE_PATH);
        if (err < 0)
            app_message(true, "The library could not be saved: %s (it is looked for "
                        "again next time).", error_name(-err));
    }
    dialog_refresh();
}

/* ----------------------------------------------------------- the engine -- */

void engine_pump(void)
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
    }
    if (ev & PLAYER_EV_POSITION)
        app.shown_position = player_position_ms(&app.player) / 1000;
}
