/*
 * music - play MP3, FLAC and WAV files, and keep a library of them.
 *
 *   music                  open Music (the library: your home's Music
 *                          folder, and any folders you add)
 *   music FILE...          open Music and play these files, in order
 *   music --selftest [fast] [--golden-out DIR]
 *                          check the decoders, the resampler, tags, the
 *                          library, the queue, the engine and the window
 *                          (headless) without a sound card; exit code 0
 *                          when all pass (the kernel tests run it)
 *
 * THE WINDOW (on Kovalen UI: ui.c is the view, this file the update)
 *   Sidebar      search, the views (Songs, Albums, Artists, Folders,
 *                Queue), the library folders and the scan's progress
 *   Songs        a table: click a heading to sort by it (again: the other
 *                way). Double-click (or Enter) plays the list from there.
 *   Albums, Artists, Folders
 *                tiles with the cover (a picture in the file's tags) or
 *                the initials; a click selects one, a double click (or
 *                Enter) opens its songs (owner, 24 December 2026; also
 *                Playlists). The wheel, the scroll bar (drag it, click its
 *                track) and PgUp/PgDn/Home/End scroll every view
 *   Queue        what plays next: drag a song to move it, Delete removes
 *                it, Alt+Up/Down moves it
 *   Now playing  at the bottom: cover, title and artist (click: the
 *                queue), shuffle, previous, play/pause, next, repeat (off,
 *                all, one), the seek bar, the time, a small visualiser
 *                (click it to turn it off), mute and the volume: Music's
 *                own (AUDIO_PROGRAM_VOLUME, the row the panel's sound
 *                flyout and Settings > Sound show for Music), never the
 *                master: the other sound plays on
 *   Right-click a song: Play, Play next, Add to queue, Open file location
 *   (Files opens on its folder), Properties. Songs Music can't play (AAC,
 *   Ogg, damaged files...) are grey, and say why.
 *   The tray icon: left click plays or pauses; its right-click menu holds
 *   Play/Pause, Next, Previous, Show Music and Quit Music.
 *   Files dropped on the window (from Files or the desktop; K542, the
 *   owner's choice of 25 December 2026) play at once, as `music FILE...`;
 *   on the Queue page they go to the queue's end, in an open playlist to
 *   its end. MP3, FLAC and WAV only, at most 1000 a drop, no folders.
 *
 * KEYS
 *   Space play/pause      Ctrl+Left/Right previous/next song
 *   Left/Right seek 5 s   Up/Down volume        M mute
 *   Ctrl+F search         Esc clears it         Ctrl+1..6 the views
 *   S shuffle, R repeat   PgUp/PgDn/Home/End and Shift+Up/Down select
 *   Enter plays the selected song               Alt+Enter Properties
 *   Menu key or Shift+F10 the song's menu       Ctrl+Q quit
 *   Ctrl+Z puts back the queue Clear queue took away
 *
 * SETTINGS (res/defaults/music.conf, yours in /config/music.conf): the
 * window's size, the view and its sorting, shuffle and repeat, the
 * visualiser, notifications, the last folder added, and the song that
 * was playing and where - it is there, ready, the next time.
 *
 * The library itself (what was found in the folders, with tags) is a
 * cache in /config/music-library.txt, so Music opens at once and only
 * looks at files that changed.
 *
 * PLAYLISTS (the Playlists page, Ctrl+6) and the queue as it was at exit
 * are kept in /config/music-playlists.txt (playlist.c): saved as each
 * list changes, the queue at exit; the queue comes back when its song is
 * the one to resume.
 *
 * ONE THREAD, TIMERS FOR THE REST. The sound engine, the library scan and
 * the window share one thread (music.h). A tick timer feeds the engine
 * (TICK_PLAYING_MS while playing, with the visualiser), scans a slice of
 * the library while a scan runs, and stops when there is nothing to do;
 * a slower one looks after Music's volume changed elsewhere (the panel's
 * flyout, Settings > Sound, `volume app music N`), programs Music
 * started, and a shutdown asked by SIGTERM.
 */
#include "music.h"
#include "golden.h"
#include "wm/wm.h"

struct app app;

#define TICK_PLAYING_MS  40         /* feed the driver, move the visualiser   */
#define TICK_PAUSED_MS   250        /* the fade to finish, the driver to drain */
#define TICK_SCAN_MS     50         /* a slice of the scan this often         */
#define HOUSE_MS         2000       /* the volume set elsewhere, children     */
#define SEEK_SETTLE_MS   200        /* the seek bar let go (or keys done)     */

static const char *const view_keys[VIEW_COUNT] = { "songs", "albums", "artists", "folders",
                                                   "queue", "playlists" };
static const char *const sort_keys[SORT_COUNT] = { "track", "title", "artist", "album", "year",
                                                   "time", "format" };
static const char *const repeat_keys[3] = { "off", "all", "one" };

static volatile int terminate_asked;     /* set by the SIGTERM handler */
static int start_argc;
static char **start_argv;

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
    app.width = (int32_t)settings_get_int_in(app.prefs, "window", "width", WINDOW_W_DEFAULT,
                                             WINDOW_W_MIN, 4096);
    app.height = (int32_t)settings_get_int_in(app.prefs, "window", "height", WINDOW_H_DEFAULT,
                                              WINDOW_H_MIN, 4096);
}

static void save_settings(void)
{
    if (app.prefs == NULL)
        return;
    set_word("view", "page", view_keys, VIEW_COUNT, (int)app.view);
    enum sort_column sort = app.group_open >= 0 ? app.saved_sort : app.sort;
    bool descending = app.group_open >= 0 ? app.saved_descending : app.descending;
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
    /* the window's size, as the person left it (points; not standalone,
     * where the window is the screen) */
    if (!app_standalone() && app.window_w >= WINDOW_W_MIN && app.window_h >= WINDOW_H_MIN) {
        set_int("window", "width", WINDOW_W_DEFAULT, app.window_w);
        set_int("window", "height", WINDOW_H_DEFAULT, app.window_h);
    }
    if (settings_dirty(app.prefs)) {
        int err = settings_save(app.prefs);
        if (err < 0)
            printf("music: the settings could not be saved: %s\n", error_name(-err));
    }
}

/* The song that was playing last time: queued, at its position, paused. */
static void restore_resume(void)
{
    const char *path = settings_get_string(app.prefs, "resume", "path", "");
    if (path[0] != '/')
        return;
    /* the whole queue, kept with the playlists, when its song is this one */
    if (playlists_restore_queue(path)) {
        int64_t at = settings_get_int_in(app.prefs, "resume", "position", 0, 0, 24 * 3600 * 1000);
        app.resume_ms = (uint32_t)at;
        app.decode_index = app.queue.current;
        return;
    }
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
    int w = input[0] == '/' ? snprintf(joined, sizeof joined, "%s", input)
                            : snprintf(joined, sizeof joined, "%s/%s", cwd, input);
    if (w < 0 || (size_t)w >= sizeof joined)
        return false;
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
        int k = snprintf(out + at, size - at, "/%s", parts[i]);
        if (k < 0 || (size_t)k >= size - at)
            return false;
        at += (size_t)k;
    }
    return true;
}

/* One file opened from outside the library (`music FILE...`, a drop):
 * into the library (kept out of the scanned folders' list when it isn't
 * in one), and its id to *id when Music can play it. False with why in
 * `problem` (named by `shown`) otherwise. */
static bool take_file(const char *path, const char *shown, uint32_t *id, char *problem,
                      size_t size)
{
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR) {
        /* K542 (owner, 25 December 2026): no folder is opened whole yet */
        snprintf(problem, size, "%s is a folder: Music opens the music files in it, not "
                 "the folder.", shown);
        return false;
    }
    if (err < 0) {
        snprintf(problem, size, "%s can't be opened: %s.", shown, error_name(-err));
        return false;
    }
    long s = library_add_file(&app.lib, path, !library_in_folders(&app.lib, path));
    if (s < 0) {
        snprintf(problem, size, "%s can't be opened: %s.", shown, error_name((int)-s));
        return false;
    }
    char why[160];
    if (!song_can_play(&app.lib.songs[s], why, sizeof why)) {
        snprintf(problem, size, "%s: %s.", song_title(&app.lib.songs[s]), why);
        return false;
    }
    *id = app.lib.songs[s].id;
    return true;
}

/* Songs opened on purpose become the queue, and play in their order. */
static void play_opened(const uint32_t *ids, size_t n)
{
    if (n == 0 || queue_set(&app.queue, ids, n, 0) != 0)
        return;
    bool shuffle = app.queue.shuffle;
    if (shuffle)
        queue_set_shuffle(&app.queue, false);   /* files opened on purpose: in order */
    play_queue_index(0, 0, true);
    app.queue.shuffle = shuffle;
    if (n > 1)
        app_set_view(VIEW_QUEUE);
}

/* `music FILE...`: those files become the queue, and play. */
static void open_files(int count, char **names)
{
    char cwd[MUSIC_PATH_MAX];
    if (getcwd(cwd, sizeof cwd) < 0)
        strlcpy(cwd, "/", sizeof cwd);
    uint32_t *ids = malloc((size_t)count * sizeof *ids);
    if (ids == NULL) {
        app_message(true, "Not enough memory to open %d files.", count);
        return;
    }
    size_t n = 0;
    char problem[MESSAGE_MAX] = "";
    for (int i = 0; i < count; i++) {
        char path[MUSIC_PATH_MAX];
        if (!resolve_path(cwd, names[i], path, sizeof path)) {
            snprintf(problem, sizeof problem, "%s: the name is too long.", names[i]);
            continue;
        }
        if (take_file(path, names[i], &ids[n], problem, sizeof problem))
            n++;
    }
    play_opened(ids, n);
    free(ids);
    if (problem[0] != '\0')
        app_message(true, "%s", problem);
}

/* ------------------------------------------------------ drops (files) -- */

/* K542 (owner, 25 December 2026, option A): files dragged from Files or the
 * desktop onto the window. A drop plays them now, as `music FILE...` does;
 * on the Queue page it adds them at the queue's end, and in an open
 * playlist at that playlist's end. At most MUSIC_DROP_MAX files a drag;
 * only MP3, FLAC and WAV (by the name, then by what the file is:
 * song_can_play); a folder is refused (not opened whole: a later step);
 * only a drag whose source allows a copy (Music never moves a file).
 * Paint's way of showing it: the answer to the desktop and a line in the
 * message strip, no look of its own. */

/* By the name: .mp3, .flac or .wav, in any case. */
static bool drop_name_ok(const char *path)
{
    static const char *const kinds[] = { ".mp3", ".flac", ".wav" };
    size_t length = strlen(path);
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        size_t e = strlen(kinds[k]);
        if (length <= e || path[length - e - 1] == '/')
            continue;
        bool same = true;
        for (size_t i = 0; i < e && same; i++) {
            char c = path[length - e + i];
            same = (c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c) == kinds[k][i];
        }
        if (same)
            return true;
    }
    return false;
}

static bool is_folder(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0 && info.type == FILE_TYPE_DIR;
}

/* The last part of a path, for a message. */
static const char *drop_shown(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL && slash[1] != '\0' ? slash + 1 : path;
}

/* Where a drop goes now: the queue's end, an open playlist's end, or it
 * plays. */
enum drop_place { DROP_PLAY, DROP_QUEUE, DROP_PLAYLIST };
static enum drop_place drop_place(void)
{
    if (app.view == VIEW_QUEUE)
        return DROP_QUEUE;
    if (app.view == VIEW_PLAYLISTS && open_playlist() != NULL)
        return DROP_PLAYLIST;
    return DROP_PLAY;
}

/* Why this drag can't be dropped at all (into why), or false. */
static bool drop_refused(const struct wm_drag_info *d, char *why, size_t size)
{
    if (d == NULL || d->paths == NULL || d->count == 0)
        snprintf(why, size, "There is nothing in this drag that Music can open.");
    else if (d->count > MUSIC_DROP_MAX)
        snprintf(why, size, "Music takes at most %d files at a time; this drag has %zu.",
                 MUSIC_DROP_MAX, d->count);
    else if (!(d->actions & WM_DRAG_COPY))
        snprintf(why, size, "Music only opens files where they are, and this drag can't "
                 "be opened that way.");
    else if (app.dialog != DIALOG_NONE)
        snprintf(why, size, "Close the dialog first, then drop the files.");
    else
        return false;
    return true;
}

static void drop_files(const struct wm_drag_info *d)
{
    uint32_t *ids = malloc(d->count * sizeof *ids);
    if (ids == NULL) {
        app_message(true, "Not enough memory to open %zu files.", d->count);
        return;
    }
    size_t n = 0, refused = 0;
    char problem[MESSAGE_MAX] = "";
    for (size_t i = 0; i < d->count; i++) {
        const char *path = d->paths[i];
        char one[MESSAGE_MAX];
        bool ok = false;
        if (path == NULL || path[0] != '/' || strnlen(path, MUSIC_PATH_MAX) >= MUSIC_PATH_MAX)
            snprintf(one, sizeof one, "A dropped file's name is not one Music can open.");
        else if (is_folder(path))       /* said as a folder, not as a wrong kind */
            snprintf(one, sizeof one, "%s is a folder: Music opens the music files in it, "
                     "not the folder.", drop_shown(path));
        else if (!drop_name_ok(path))
            snprintf(one, sizeof one, "%s: Music plays MP3, FLAC and WAV files.",
                     drop_shown(path));
        else
            ok = take_file(path, drop_shown(path), &ids[n], one, sizeof one);
        if (ok) {
            n++;
        } else {
            if (refused++ == 0)
                strlcpy(problem, one, sizeof problem);   /* the first one is named */
        }
    }
    char queue_problem[MESSAGE_MAX] = "";
    enum drop_place place = drop_place();
    if (place == DROP_PLAY) {
        play_opened(ids, n);
    } else if (place == DROP_QUEUE && n > 0) {
        size_t added = 0;
        int err = 0;
        for (size_t i = 0; i < n && err == 0; i++) {
            err = queue_append(&app.queue, ids[i]);
            added += err == 0;
        }
        app.rows_stale = true;
        if (err < 0)
            snprintf(queue_problem, sizeof queue_problem,
                     "Only %zu of %zu songs went into the queue: %s.", added, n,
                     error_name(-err));
        else
            app_message(false, "Added %zu song%s to the queue.", added, added == 1 ? "" : "s");
    } else if (place == DROP_PLAYLIST && n > 0) {
        playlist_fill_open(ids, n);     /* says how many went in, or which limit */
    }
    free(ids);
    /* a problem is said last, so it is the one left in the strip */
    if (queue_problem[0] != '\0')
        app_message(true, "%s", queue_problem);
    else if (refused > 1)
        app_message(true, "%s %zu files were left out in all.", problem, refused);
    else if (refused == 1)
        app_message(true, "%s", problem);
}

static void on_drop(const struct kui_msg *m)
{
    const struct wm_drag_info *d = m->raw_size >= sizeof *d ? m->raw : NULL;
    char why[MESSAGE_MAX];
    bool refused = drop_refused(d, why, sizeof why);
    switch (m->last) {
    case KUI_DROP_ENTER:
    case KUI_DROP_OVER:
        if (app.kui != NULL && !app.scene)
            kui_drag_answer(app.kui, (uint32_t)m->value, refused ? 0 : WM_DRAG_COPY);
        if (m->last != KUI_DROP_ENTER)
            break;
        if (refused) {
            app_message(true, "%s", why);
        } else {
            enum drop_place place = drop_place();
            const struct playlist *p = open_playlist();
            app_message(false, "Drop to %s %zu file%s%s%s.",
                        place == DROP_PLAY ? "play" : "add", d->count,
                        d->count == 1 ? "" : "s",
                        place == DROP_QUEUE ? " to the queue" : place == DROP_PLAYLIST ? " to " : "",
                        place == DROP_PLAYLIST && p != NULL ? p->name : "");
        }
        app.drop_hint = true;
        break;
    case KUI_DROP_LEAVE:
        if (app.drop_hint)
            app_message_clear();
        app.drop_hint = false;
        break;
    case KUI_DROP_DROP:
        if (app.drop_hint)
            app_message_clear();
        app.drop_hint = false;
        if (refused)
            app_message(true, "%s", why);
        else if (d->action == WM_DRAG_COPY)
            drop_files(d);
        break;
    default:
        break;
    }
}

static int usage(void)
{
    printf("usage: music                 open Music\n"
           "       music FILE...         play these files (MP3, FLAC, WAV)\n"
           "       music --selftest [fast] [--golden-out DIR]\n"
           "                             check the decoders, the player and the window\n"
           "                             (exit code 0: all passed)\n");
    return 2;
}

/* ------------------------------------------------------------- timers -- */

static void stop_timer(int *id)
{
    if (*id > 0 && app.kui != NULL)
        kui_timer_stop(app.kui, *id);
    *id = 0;
}

/* The tick's period for what is going on (0: none is needed). */
static uint32_t tick_wanted(void)
{
    uint32_t ms = 0;
    if (app.player.state == PLAYER_PLAYING)
        ms = TICK_PLAYING_MS;
    else if (app.player.state == PLAYER_PAUSED)
        ms = TICK_PAUSED_MS;
    if (app.lib.scanning && (ms == 0 || ms > TICK_SCAN_MS))
        ms = TICK_SCAN_MS;
    return ms;
}

/* Start, change or stop the tick so it matches what is going on. Called
 * after every message (cheap: a comparison when nothing changed). */
void arm_timers(void)
{
    if (app.kui == NULL)
        return;
    uint32_t want = tick_wanted();
    if (want == app.tick_ms && (want == 0) == (app.tick_timer <= 0))
        return;
    stop_timer(&app.tick_timer);
    app.tick_ms = 0;
    if (want == 0)
        return;
    int t = kui_timer_start(app.kui, MSG_TICK, want, true);
    if (t > 0) {
        app.tick_timer = t;
        app.tick_ms = want;
    } else {
        app_message(true, "Music can't keep the sound going: no timer is free (%s).",
                    error_name(-t));
    }
}

static void tick(void)
{
    engine_pump();
    music_volume_pump();
    if (app.lib.scanning) {
        /* more of the scan when nothing plays: the sound comes first */
        scan_step(app.player.state == PLAYER_PLAYING ? SCAN_SLICE_PLAYING_MS : SCAN_SLICE_MS);
        app_refresh_rows(false);
        app_count_library();
    }
    if (app.visualiser && app.player.state == PLAYER_PLAYING)
        visualiser_update();
}

static void housekeeping(void)
{
    if (terminate_asked) {
        kui_quit(app.kui, 0);
        return;
    }
    if (app.player.state == PLAYER_PLAYING || app.in_front)
        check_audio();
    if (app.child_count > 0)
        reap_children();
    if (app.media_retry) {
        app.media_retry = false;
        update_media();                 /* (sets it again if still refused) */
    }
}

/* ------------------------------------------------------------- the keys -- */

/* Choose item i of the list (or tile) as the keys would: kui brings it
 * into sight and sends MSG_PICK. */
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
    if (app.kui != NULL)
        (void)kui_act_value(kui_app_ui(app.kui), ui_list_id(), i, KUI_SOURCE_PROGRAM, 0);
}

/* Tiles across the list, as kui lays them out (its inside: the list less
 * its padding, ui.c's 16 at the left and the scroll bar's room at the
 * right; one tile and its gap per step). 1 for the song rows. Shift+Up
 * and Shift+Down move by this many, as kui's own Down does in a tiles
 * list. (Before 24 December 2026 the padding was counted in, so PgDn
 * could land in another column, and Shift+Up/Down moved by one tile.) */
static long tiles_across(void)
{
    struct gfx_rect r;
    if (!showing_tiles() || app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), ui_list_id(), &r))
        return 1;
    uint32_t scale = kui_scale(kui_app_ui(app.kui));
    int32_t inside = r.w - kui_scaled(16 + LIST_BAR_ROOM, scale);
    int32_t step = kui_scaled(TILE_W + TILE_GAP, scale);
    long per = step > 0 ? (inside + kui_scaled(TILE_GAP, scale)) / step : 1;
    return per > 1 ? per : 1;
}

/* The items a page moves (PgUp and PgDn), from the list's laid-out size:
 * a screenful of rows less one, or of whole tile rows (the chosen tile
 * keeps its column). */
static long page_rows(void)
{
    struct gfx_rect r;
    if (app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), ui_list_id(), &r))
        return 10;
    uint32_t scale = kui_scale(kui_app_ui(app.kui));
    if (showing_tiles()) {
        int32_t step = kui_scaled(TILE_H + TILE_GAP, scale);
        long rows = step > 0 ? (r.h - kui_scaled(8, scale)) / step : 1;
        return tiles_across() * (rows > 1 ? rows : 1);
    }
    int32_t step = kui_scaled(ROW_H, scale);
    long rows = step > 0 ? r.h / step : 1;
    return rows > 1 ? rows - 1 : 1;
}

static void open_keyboard_menu(void)
{
    struct gfx_rect r;
    if (app.selected < 0 || app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), ui_list_id(), &r))
        return;
    uint32_t scale = kui_scale(kui_app_ui(app.kui));
    int32_t x = r.x + kui_scaled(60, scale), y = r.y + kui_scaled(40, scale);
    if (showing_tiles())
        menu_open_for_tile(app.selected, x, y);
    else
        menu_open_for_row(app.selected, x, y);
}

/* An element takes the keys after the next frame, when it exists (a new
 * list, a dialog's box); 0: the list. */
void focus_soon(kui_id id)
{
    app.focus_id = id;
    if (app.kui != NULL && app.focus_timer <= 0) {
        int t = kui_timer_start(app.kui, MSG_FOCUS, 1, false);
        app.focus_timer = t > 0 ? t : 0;
    }
}

void focus_list_soon(void)
{
    focus_soon(0);
}

static void on_key(uint32_t key, uint32_t mods)
{
    bool ctrl = (mods & KUI_MOD_CTRL) != 0;
    bool alt = (mods & KUI_MOD_ALT) != 0;
    bool shift = (mods & KUI_MOD_SHIFT) != 0;
    if ((ctrl && key == 'q') || (alt && key == KUI_KEY_F4)) {
        kui_quit(app.kui, 0);
        return;
    }
    if (ctrl && key == 'z') {
        cmd_undo_clear();
        return;
    }
    if (ctrl && key == 'f') {
        (void)kui_act(kui_app_ui(app.kui), ui_search_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
        return;
    }
    if (ctrl && key >= '1' && key < '1' + VIEW_COUNT) {
        app_set_view((enum view)(key - '1'));
        focus_list_soon();
        return;
    }
    if (ctrl && key == KUI_KEY_LEFT) {
        cmd_prev();
        return;
    }
    if (ctrl && key == KUI_KEY_RIGHT) {
        cmd_next();
        return;
    }
    if (key == KUI_KEY_MENU || (shift && key == KUI_KEY_F10)) {
        open_keyboard_menu();
        return;
    }
    if (alt && key == KUI_KEY_ENTER) {
        if (!showing_tiles() && app.selected >= 0)
            dialog_properties(app.selected);
        return;
    }
    if (alt && (key == KUI_KEY_UP || key == KUI_KEY_DOWN)) {
        if (ordered_view() && app.selected >= 0)
            do_action(key == KUI_KEY_UP ? ACT_MOVE_UP : ACT_MOVE_DOWN, app.selected);
        return;
    }
    if (ctrl || alt)
        return;
    switch (key) {
    case KUI_KEY_SPACE:
        cmd_play_pause();
        return;
    case KUI_KEY_LEFT:
        if (shift && showing_tiles())
            select_item(app.selected - 1);  /* tiles: the one before */
        else
            cmd_seek_by(-5000);
        return;
    case KUI_KEY_RIGHT:
        if (shift && showing_tiles())
            select_item(app.selected < 0 ? 0 : app.selected + 1);
        else
            cmd_seek_by(5000);
        return;
    case KUI_KEY_UP:
        if (shift)
            select_item(app.selected - tiles_across());
        else
            cmd_set_volume((int)app.volume + 5);
        return;
    case KUI_KEY_DOWN:
        if (shift)
            select_item(app.selected < 0 ? 0 : app.selected + tiles_across());
        else
            cmd_set_volume((int)app.volume - 5);
        return;
    case KUI_KEY_PAGE_UP:   select_item(app.selected - page_rows()); return;
    case KUI_KEY_PAGE_DOWN: select_item(app.selected < 0 ? 0 : app.selected + page_rows()); return;
    case KUI_KEY_HOME:      select_item(0); return;
    case KUI_KEY_END:       select_item(item_count() - 1); return;
    case KUI_KEY_ENTER:
        if (showing_tiles())
            cmd_open_group(app.selected);
        else if (app.selected >= 0)
            cmd_play_row(app.selected);
        return;
    case KUI_KEY_DELETE:
        if (ordered_view() && app.selected >= 0)
            cmd_remove_row(app.selected);
        else if (app.view == VIEW_PLAYLISTS && showing_tiles() && app.selected >= 0)
            do_action(ACT_DELETE_PLAYLIST, app.selected);     /* asks first */
        return;
    case KUI_KEY_F2:
        if (app.view == VIEW_PLAYLISTS && showing_tiles() && app.selected >= 0)
            do_action(ACT_RENAME_PLAYLIST, app.selected);
        return;
    case KUI_KEY_BACKSPACE:
        cmd_back();
        return;
    case KUI_KEY_ESCAPE:
        if (app.search_length > 0)
            cmd_search("", 0);
        else if (app.group_open >= 0)
            cmd_back();
        else if (app_standalone())
            kui_quit(app.kui, 0);
        return;
    default:
        return;
    }
}

/* Typing no element took: the one-letter keys. */
static void on_text(const char *text, size_t length)
{
    if (length != 1)
        return;
    switch (text[0]) {
    case 'm': case 'M': cmd_toggle_mute(); break;
    case 's': case 'S': cmd_toggle_shuffle(); break;
    case 'r': case 'R': cmd_cycle_repeat(); break;
    default: break;
    }
}

/* ---------------------------------------------------------- the update -- */

static int32_t points(int64_t pixels)
{
    uint32_t scale = app.kui != NULL ? kui_scale(kui_app_ui(app.kui)) : 100;
    if (scale == 0)
        scale = 100;
    int64_t p = pixels * 100 / scale;
    return p < 0 ? 0 : p > 100000 ? 100000 : (int32_t)p;
}

static void on_pick(const struct kui_msg *m)
{
    long n = item_count();
    if (m->what == KUI_WHAT_MENU) {
        if (m->value < 0 || m->value >= n)
            return;
        app.selected = (long)m->value;
        if (showing_tiles())
            menu_open_for_tile(app.selected, m->x, m->y);
        else
            menu_open_for_row(app.selected, m->x, m->y);
        return;
    }
    if (m->value < 0 || m->value >= n)
        return;
    app.selected = (long)m->value;
    /* A click only chooses - a song, an album, an artist, a folder, a
     * playlist - and a double-click or Enter opens it (the owner, 24
     * December 2026: a single click used to open a tile, unlike Files,
     * Photos and the song rows). An agent opens one by name with
     * kui_act_choose(list, KUI_WHAT_ACTIVATE, index). */
    if (m->what == KUI_WHAT_ACTIVATE) {
        if (showing_tiles()) {
            cmd_open_group(app.selected);
            if (m->source == KUI_SOURCE_PERSON)
                focus_list_soon();          /* the opened list takes the keys */
        } else {
            cmd_play_row(app.selected);
        }
    }
}

/* A queue row's grip: a press chooses it (two play it), a drag moves the
 * song to where it is let go. */
static void on_grip(const struct kui_msg *m, long row)
{
    if (row < 0 || (size_t)row >= app.row_count || !ordered_view())
        return;
    uint32_t scale = kui_scale(kui_app_ui(app.kui));
    int32_t row_px = kui_scaled(ROW_H, scale);
    switch (m->what) {
    case KUI_WHAT_DOWN:
        app.selected = row;
        app.dragging = false;
        app.drop_row = -1;
        app.drag_row = row;
        app.drag_y = m->y;
        (void)kui_act(kui_app_ui(app.kui), ui_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
        if (m->last == 2) {
            app.drag_row = -1;
            cmd_play_row(row);
        }
        break;
    case KUI_WHAT_DRAG: {
        if (app.drag_row != row)
            break;
        int32_t dy = m->y - app.drag_y;
        if (!app.dragging && (dy > kui_scaled(5, scale) || dy < -kui_scaled(5, scale)))
            app.dragging = true;
        if (app.dragging && row_px > 0) {
            int64_t y = m->y;
            long to = row + (long)(y >= 0 ? y / row_px : -((-y + row_px - 1) / row_px));
            app.drop_row = to < 0 ? 0 : to >= (long)app.row_count ? (long)app.row_count - 1 : to;
        }
        break;
    }
    case KUI_WHAT_UP:
        if (app.dragging && app.drag_row == row && app.drop_row >= 0 && app.drop_row != row &&
            (size_t)app.drop_row < app.row_count)
            cmd_row_move((long)app.rows[row], (long)app.rows[app.drop_row]);
        app.drag_row = -1;
        app.dragging = false;
        app.drop_row = -1;
        break;
    case KUI_WHAT_MENU:
        app.selected = row;
        menu_open_for_row(row, m->x, m->y);
        break;
    default:
        break;
    }
}

/* The tray icon: a left click plays or pauses; its menu (right click)
 * holds Play/Pause, Next, Previous, Show Music and Quit Music. */
static void tray_click(const struct kui_msg *m)
{
    if (m->what == KUI_WHAT_TRAY && m->x == 1)
        cmd_play_pause();
    else if (m->what == KUI_WHAT_TRAY_MENU && m->value == 0)
        tray_menu_chosen((long)m->last);
}

void music_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.kui = a;
    uint32_t msg = m->msg;
    bool person = m->source != KUI_SOURCE_PROGRAM;

    if (msg >= MSG_ROW_BASE && msg < MSG_ROW_BASE + MSG_INDEX_LIMIT) {
        on_grip(m, (long)(msg - MSG_ROW_BASE));
    } else if (msg >= MSG_VIEW && msg < MSG_VIEW + VIEW_COUNT) {
        app_set_view((enum view)(msg - MSG_VIEW));
        if (person)
            focus_list_soon();      /* Space and the arrows are the player's again */
    } else if (msg >= MSG_SORT && msg < MSG_SORT + COL_COUNT) {
        cmd_sort((enum column)(msg - MSG_SORT));
        if (person)
            focus_list_soon();
    } else if (!dialog_update(m)) {
        switch (msg) {
        case MSG_KEYS:
            if (m->what == KUI_WHAT_KEY)
                on_key((uint32_t)m->value, (uint32_t)m->last);
            else if (m->what == KUI_WHAT_TEXT && m->text != NULL)
                on_text(m->text, m->text_len);
            break;
        case MSG_CLOSE:
            kui_quit(a, 0);
            break;
        case MSG_SHOWN:
            app.in_front = m->value != 0;
            if (app.in_front)
                check_audio();
            break;
        case MSG_TICK:
            tick();
            break;
        case MSG_HOUSE:
            housekeeping();
            break;
        case MSG_FOCUS:
            app.focus_timer = 0;
            (void)kui_act(kui_app_ui(a), app.focus_id != 0 ? app.focus_id : ui_list_id(),
                          KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
            app.focus_id = 0;
            break;
        case MSG_COVERS:
            app.cover_timer = 0;            /* the view loads the next ones */
            break;
        case MSG_MESSAGE_GONE:
            if (m->value == app.message_timer) {
                app.message_timer = 0;
                app.message[0] = '\0';
            }
            break;
        case MSG_MESSAGE_CLOSE:
            app_message_clear();
            break;
        case MSG_SEEK:
            if (m->what == KUI_WHAT_PRESS) {
                app.seek_dragging = true;
                app.seek_permille = (uint32_t)(m->value < 0 ? 0 : m->value > 1000 ? 1000
                                                                                  : m->value);
                stop_timer(&app.seek_timer);
                int t = kui_timer_start(a, MSG_SEEK_DONE, SEEK_SETTLE_MS, false);
                app.seek_timer = t > 0 ? t : 0;
                if (t <= 0) {               /* no timer: seek now */
                    app.seek_dragging = false;
                    cmd_seek_ms(current_length_ms() * app.seek_permille / 1000);
                }
            }
            break;
        case MSG_SEEK_DONE:
            if (m->value == app.seek_timer) {
                app.seek_timer = 0;
                app.seek_dragging = false;
                cmd_seek_ms(current_length_ms() * app.seek_permille / 1000);
            }
            break;
        case MSG_VOLUME:
            if (m->value != (int64_t)app.volume || app.muted)
                cmd_set_volume((int)m->value);
            break;
        case MSG_MUTE:
            if (m->what == KUI_WHAT_WHEEL)
                cmd_set_volume((int)app.volume - (int)m->value * 5);
            else if (m->what == KUI_WHAT_PRESS || (m->what == KUI_WHAT_UP && m->value == 1))
                cmd_toggle_mute();
            break;
        case MSG_WIDTH:
            if (m->what == KUI_WHAT_SIZE) {
                app.main_w = points(m->value);
                app.window_w = app.main_w + (app.side_w > 0 ? app.side_w : SIDE_W);
            }
            break;
        case MSG_HEIGHT:
            if (m->what == KUI_WHAT_SIZE)
                app.window_h = points(m->last);
            break;
        case MSG_SEARCH:
            if (m->text != NULL)
                cmd_search(m->text, m->text_len);
            if (m->value == KUI_EDIT_SUBMIT) {
                if (item_count() > 0 && app.selected < 0)
                    app.selected = 0;
                focus_list_soon();
            }
            break;
        case MSG_FOLDERS_BUTTON:
            dialog_folders();
            break;
        case MSG_PLAY_ALL:
        case MSG_SHUFFLE_ALL:
            cmd_play_all(msg == MSG_SHUFFLE_ALL);
            if (person)
                focus_list_soon();
            break;
        case MSG_BACK:
            cmd_back();
            if (person)
                focus_list_soon();
            break;
        case MSG_UNDO:
            cmd_undo_clear();
            break;
        case MSG_NEW_PLAYLIST:
            cmd_new_playlist();
            break;
        case MSG_SAVE_QUEUE:
            cmd_save_queue_as();
            break;
        case MSG_CLEAR_QUEUE:
            cmd_clear_queue();
            if (person)
                focus_list_soon();
            break;
        case MSG_PICK:
            on_pick(m);
            break;
        case MSG_NOW:
            cmd_show_current();
            break;
        case MSG_SHUFFLE: cmd_toggle_shuffle(); break;
        case MSG_PREV:    cmd_prev(); break;
        case MSG_PLAY:    cmd_play_pause(); break;
        case MSG_NEXT:    cmd_next(); break;
        case MSG_REPEAT:  cmd_cycle_repeat(); break;
        case MSG_VISUALISER:
            app.visualiser = !app.visualiser;
            memset(app.vis_level, 0, sizeof app.vis_level);
            break;
        case MSG_MENU:
            if (m->what == KUI_WHAT_CLOSE)
                menu_close();
            break;
        case MSG_ACTION:
            if (app.menu_open && m->value >= 0 && m->value < ACT_COUNT)
                do_action((enum action)m->value, app.menu_target);
            break;
        case MSG_TRAY:
            tray_click(m);
            break;
        case MSG_DROP:
            if (m->what == KUI_WHAT_DROP)
                on_drop(m);
            break;
        case MSG_MEDIA:
            media_control(m);           /* the media island, a media key */
            break;
        default:
            break;
        }
    }
    app_refresh_rows(false);    /* the library or the queue changed */
    update_title();
    arm_timers();
}

/* --------------------------------------------------------- the program -- */

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    int err = ui_setup(kui_app_ui(a));
    if (err < 0)
        return err;
    /* what plays goes to the desktop's media island; its controls and the
     * media keys come back here (K1310 step 3) */
    (void)kui_media_listener(a, MSG_MEDIA);   /* (only -EINVAL, for msg 0) */
    if (!app.scene) {           /* (a scene has its library and queue made up) */
        library_scan_start(&app.lib);
        if (start_argc > 1)
            open_files(start_argc - 1, start_argv + 1);
        else
            restore_resume();
        int t = kui_timer_start(a, MSG_HOUSE, HOUSE_MS, true);
        app.house_timer = t > 0 ? t : 0;
        int e = kui_accept_drops(a, MSG_DROP);      /* K542 */
        if (e < 0 && e != -ENOSYS)
            printf("music: files can't be dropped on the window: %s\n", error_name(-e));
    }
    app.rows_stale = true;
    app_refresh_rows(true);
    update_title();
    arm_timers();
    return 0;
}

struct kui_app_def music_app_def(void)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Music", .icon = "music",
        .width = app.width > 0 ? app.width : WINDOW_W_DEFAULT,
        .height = app.height > 0 ? app.height : WINDOW_H_DEFAULT,
        .resizable = true, .state = &app, .view = music_view, .update = music_update,
        .close_msg = MSG_CLOSE, .keys_msg = MSG_KEYS, .shown_msg = MSG_SHOWN,
        .setup = setup,
    };
}

/* Everything Music holds, freed (the program's end, and each scene's). */
void app_free(void)
{
    player_free(&app.player);
    library_scan_cancel(&app.lib);
    covers_free();
    icons_free();
    library_groups_free(app.groups, app.group_count);
    free(app.tiles);
    free(app.rows);
    library_free(&app.lib);
    queue_free(&app.queue);
    if (app.undo_kept)
        queue_free(&app.undo_queue);
    playlists_free(&app.playlists);
    free(app.pending_ids);
    settings_close(app.prefs);
    memset(&app, 0, sizeof app);
}

/* The state before anything is loaded: nothing chosen or playing. */
void app_reset(void)
{
    memset(&app, 0, sizeof app);
    app.selected = app.group_open = app.drag_row = app.drop_row = app.menu_target = -1;
    app.decode_index = -1;
    app.tray_menu_playing = -1;
    app.playlists.queue_current = -1;
    app.name_target = app.add_choice = -1;
    app.volume = 70;
    app.window_w = WINDOW_W_DEFAULT;
    app.window_h = WINDOW_H_DEFAULT;
    app.main_w = WINDOW_W_DEFAULT - SIDE_W;
}

/* Shut down (or a task manager's End): leave as if the window was closed,
 * so the place is saved and the sound fades out. The wait kui_run is in
 * is interrupted, and it returns; the housekeeping timer is the backstop
 * if the signal came while it was busy. */
static void on_sigterm(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    terminate_asked = 1;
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
    start_argc = argc;
    start_argv = argv;

    app_reset();
    app.volume = 100;                   /* a program's volume starts at 100 (abi/audio.h) */
    signal_handle(SIGTERM, on_sigterm, 0);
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
    playlists_start();
    if (loaded < 0) {
        /* The first time: the home's Music folder (made if missing). */
        char music[MUSIC_PATH_MAX];
        snprintf(music, sizeof music, "%s/Music", app.home);
        struct file_info info;
        if (file_stat(music, &info) < 0 && file_stat(app.home, &info) == 0)
            (void)dir_create(music);
        (void)library_add_folder(&app.lib, music);
    }
    app.have_player = player_init(&app.player, &system_audio_out, &music_next_track) == 0;
    check_audio();

    struct kui_app_def def = music_app_def();
    int r = kui_run_app(&def);
    if (r < 0)
        printf("music: can't open the window: %s\n", error_name(-r));

    save_settings();
    playlists_keep_queue();
    playlists_store();
    if (app.player.state == PLAYER_PLAYING)
        player_pause(&app.player);      /* a gentle fade, no click */
    library_scan_cancel(&app.lib);
    if (app.lib.dirty) {
        int err = library_save(&app.lib, LIBRARY_CACHE_PATH);
        if (err < 0)
            printf("music: the library could not be saved: %s\n", error_name(-err));
    }
    app_free();
    return r < 0 ? 1 : 0;
}
