/*
 * scenes.c - Music's window drawn headless in fixed states: the reference
 * pictures (golden images, user/include/golden.h) that selftest.c hashes.
 *
 * Why: before Music moves to Kovalen UI (TK7), its look is recorded from
 * the code as it is, so the moved app can be compared with it picture by
 * picture, and any later change of the look shows up as a changed hash.
 *
 * Everything shown comes from a made-up library (original names, written
 * as the library cache and read back with library_load - the real
 * reader), with no sound device, no desktop and no clock in the
 * picture: the position is a fixed "resume" point, nothing plays, so the
 * same scene is the same pixels in every run.
 *
 * The same headless app (scene_open, scene_step...) is what the window
 * self-test in selftest.c drives with keys, clicks and kui_act.
 */
#include "music.h"

#define SCENE_CACHE "/tmp/music-scene-library.txt"

static const struct scene_song {
    const char *file, *title, *artist, *album;
    uint16_t track, year;
    uint32_t ms;
    uint8_t format;
} scene_songs[] = {
    { "Northern Lanterns/Harbour Lights/01.flac", "Harbour Lights", "Northern Lanterns",
      "Harbour Lights", 1, 2019, 247000, FMT_FLAC },
    { "Northern Lanterns/Harbour Lights/02.flac", "Salt and Cedar", "Northern Lanterns",
      "Harbour Lights", 2, 2019, 198000, FMT_FLAC },
    { "Northern Lanterns/Harbour Lights/03.flac", "A Map of Small Hours", "Northern Lanterns",
      "Harbour Lights", 3, 2019, 312000, FMT_FLAC },
    { "Northern Lanterns/Harbour Lights/04.flac", "Ferry at Dawn", "Northern Lanterns",
      "Harbour Lights", 4, 2019, 221000, FMT_FLAC },
    { "Mira Sol/Glass Orchard/01.mp3", "Glass Orchard", "Mira Sol", "Glass Orchard", 1, 2022,
      187000, FMT_MP3 },
    { "Mira Sol/Glass Orchard/02.mp3", "Paper Kites", "Mira Sol", "Glass Orchard", 2, 2022,
      205000, FMT_MP3 },
    { "Mira Sol/Glass Orchard/03.mp3", "Velvet Static", "Mira Sol", "Glass Orchard", 3, 2022,
      233000, FMT_MP3 },
    { "The Quiet Engines/Low Tide Signals/01.wav", "Low Tide Signals", "The Quiet Engines",
      "Low Tide Signals", 1, 2016, 276000, FMT_WAV },
    { "The Quiet Engines/Low Tide Signals/02.wav", "Copper Wires", "The Quiet Engines",
      "Low Tide Signals", 2, 2016, 301000, FMT_WAV },
    { "The Quiet Engines/Low Tide Signals/03.ogg", "Northbound", "The Quiet Engines",
      "Low Tide Signals", 3, 2016, 254000, FMT_OGG },
    { "Tavi Oro/Singles/Lemon Tree Radio.mp3", "Lemon Tree Radio", "Tavi Oro", "", 0, 2024,
      176000, FMT_MP3 },
    { "Tavi Oro/Singles/Night Bus.mp3", "Night Bus", "Tavi Oro", "", 0, 2025, 194000,
      FMT_MP3 },
};
#define SCENE_SONGS (sizeof scene_songs / sizeof scene_songs[0])

/* The cache text of the made-up library: library.c's format 2 (a line per
 * folder and per song, tab-separated; none of these names has a tab). */
static char *scene_cache(size_t *length, unsigned extra)
{
    size_t cap = 8192 + (size_t)extra * 320, n = 0;
    char *text = malloc(cap);
    if (text == NULL)
        return NULL;
    int w = snprintf(text, cap, "kovalen-music-library 2\nfolder\t/home/ana/Music\n"
                                "folder\t/disk0/Music\n");
    n = (size_t)w;
    for (size_t i = 0; i < SCENE_SONGS; i++) {
        const struct scene_song *s = &scene_songs[i];
        uint32_t rate = s->format == FMT_FLAC ? 96000 : 44100;
        w = snprintf(text + n, cap - n,
                     "song\t/home/ana/Music/%s\t%u\t%lld\t%u\t%u\t2\t%u\t%u\t%u\t0\t%u\t0\t%u"
                     "\t0\t0\t%s\t%s\t%s\t\t%s\n",
                     s->file, 3000000u + (unsigned)i * 41000u,
                     (long long)1796000000 + (long long)i * 3600, s->format, rate,
                     s->format == FMT_FLAC ? 24u : 16u,
                     s->format == FMT_MP3 ? 256000u : 0u, s->ms, s->track, s->year, s->title,
                     s->artist, s->album, i < 4 ? "Folk" : "");
        if (w < 0 || (size_t)w >= cap - n) {
            free(text);
            return NULL;
        }
        n += (size_t)w;
    }
    /* A big library for the scrolling checks (scene_open_big): `extra`
     * made-up songs, two to an album, each album its own folder, thirty
     * artists - enough albums, artists and folders that every tiles view
     * scrolls several screens. */
    for (unsigned i = 0; i < extra; i++) {
        unsigned artist = i % 30, album = i / 2;
        w = snprintf(text + n, cap - n,
                     "song\t/disk0/Music/Made Up %02u/Record %03u/%02u.wav\t%u\t%lld\t%u\t"
                     "48000\t2\t16\t0\t%u\t0\t%u\t0\t%u\t0\t0\tTune %03u\tMade Up %02u\t"
                     "Record %03u\t\t\n",
                     artist, album, i % 2 + 1, 5000000u + i * 1000u,
                     (long long)1797000000 + (long long)i * 60, (unsigned)FMT_WAV,
                     120000u + i * 1000u, i % 2 + 1, 2000u + album % 25, i, artist, album);
        if (w < 0 || (size_t)w >= cap - n) {
            free(text);
            return NULL;
        }
        n += (size_t)w;
    }
    *length = n;
    return text;
}

/* A made-up app: the library, the queue and the settings a scene has. */
static int scene_library(unsigned extra)
{
    app_reset();
    app.scene = true;
    app.visualiser = true;
    app.sort = SORT_TITLE;
    app.window_w = MUSIC_SCENE_W;
    app.window_h = MUSIC_SCENE_H;
    strlcpy(app.home, "/home/ana", sizeof app.home);
    queue_init(&app.queue, 12345);
    library_init(&app.lib);
    size_t length = 0;
    char *text = scene_cache(&length, extra);
    if (text == NULL)
        return -ENOMEM;
    int err = file_save_atomic(SCENE_CACHE, text, length);
    free(text);
    if (err == 0)
        err = library_load(&app.lib, SCENE_CACHE);
    file_delete(SCENE_CACHE);
    if (err == 0 && app.lib.count != SCENE_SONGS + extra)
        err = -EIO;
    return err;
}

static uint32_t id_titled(const char *title)
{
    for (size_t i = 0; i < app.lib.count; i++)
        if (strcmp(song_title(&app.lib.songs[i]), title) == 0)
            return app.lib.songs[i].id;
    return 0;
}

long scene_row_titled(const char *title)
{
    for (size_t r = 0; r < app.row_count; r++) {
        const struct song *s = row_song((long)r);
        if (s != NULL && strcmp(song_title(s), title) == 0)
            return (long)r;
    }
    return -1;
}

/* The queue: these songs, the second one current and stopped 1:23 in. */
static void scene_queue(void)
{
    static const char *const titles[] = { "Glass Orchard", "Paper Kites", "Velvet Static",
                                          "Harbour Lights", "Salt and Cedar", "Night Bus" };
    uint32_t ids[6];
    for (size_t i = 0; i < 6; i++)
        ids[i] = id_titled(titles[i]);
    if (queue_set(&app.queue, ids, 6, 1) == 0) {
        app.resume_ms = 83000;
        app.decode_index = 1;
    }
}

/* K682: `lists` made-up playlists, "Mix 01" on, for the scrolling and
 * clicking checks: the first holds every song of the library (an open
 * playlist that scrolls), each other three songs, so the Playlists page
 * has tiles enough to scroll and each opens to a short list. Through
 * playlist.c's own calls, so its limits apply. 0, or the first error. */
int scene_playlists(unsigned lists)
{
    for (unsigned k = 0; k < lists; k++) {
        char name[PLAYLIST_NAME_MAX];
        snprintf(name, sizeof name, "Mix %02u", k + 1);
        long at = playlist_create(&app.playlists, name);
        if (at < 0)
            return (int)at;
        size_t first = k == 0 ? 0 : k % app.lib.count;
        size_t count = k == 0 ? app.lib.count : 3;
        for (size_t i = 0; i < count && i < app.lib.count; i++) {
            int err = playlist_add_path(&app.playlists.lists[at],
                                        app.lib.songs[(first + i) % app.lib.count].path);
            if (err < 0)
                return err;
        }
    }
    app.rows_stale = true;
    return 0;
}

int scene_open(kui_app **out)
{
    return scene_open_big(out, 0);
}

int scene_open_big(kui_app **out, unsigned extra)
{
    *out = NULL;
    int err = scene_library(extra);
    if (err < 0) {
        app_free();
        return err;
    }
    scene_queue();
    struct kui_app_def def = music_app_def();
    def.width = MUSIC_SCENE_W;
    def.height = MUSIC_SCENE_H;
    err = kui_app_create(&def, out);
    if (err < 0) {
        app_free();
        return err;
    }
    app.kui = *out;
    app_set_view(VIEW_SONGS);
    return kui_app_frame(*out, MUSIC_SCENE_W, MUSIC_SCENE_H);
}

/* Time passes (timers, posts), the messages reach update, the frame is
 * described and painted - what kui_run does with a window. */
void scene_step(kui_app *a, uint64_t *clock, struct gfx_surface *s)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, *clock);
    kui_app_event(a, &none);
    kui_app_frame(a, MUSIC_SCENE_W, MUSIC_SCENE_H);
    if (s != NULL)
        kui_paint(kui_app_ui(a), s, true);
}

void scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    app.kui = NULL;
    app_free();
}

uint32_t scene_event(kui_app *a, uint32_t kind, uint32_t key, uint32_t mods, int32_t x,
                     int32_t y, uint64_t *clock)
{
    *clock += 20;
    struct kui_event e = { .size = sizeof e, .kind = kind, .key = key, .modifiers = mods,
                           .x = x, .y = y, .button = 1, .time_ms = *clock };
    return kui_app_event(a, &e);
}

/* The middle of an element, in pixels (false: not laid out). */
bool scene_center(kui_app *a, kui_id id, int32_t *x, int32_t *y)
{
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(a), id, &r) || r.w <= 0 || r.h <= 0)
        return false;
    *x = r.x + r.w / 2;
    *y = r.y + r.h / 2;
    return true;
}

/* The state was changed by hand (a scene, a test): the next frame
 * describes it again, as after any message. */
void scene_changed(kui_app *a)
{
    struct kui_msg m = { .size = sizeof m, .msg = MSG_NONE, .source = KUI_SOURCE_PROGRAM };
    kui_app_deliver(a, &m);
}

int music_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    uint32_t *pixels = calloc((size_t)MUSIC_SCENE_W * MUSIC_SCENE_H, sizeof *pixels);
    if (pixels == NULL)
        return -ENOMEM;
    gfx_surface_init(out, pixels, MUSIC_SCENE_W, MUSIC_SCENE_H, MUSIC_SCENE_W);
    kui_app *a = NULL;
    int err = scene_open(&a);
    if (err < 0) {
        scene_close(a);
        free(pixels);
        memset(out, 0, sizeof *out);
        return err;
    }
    uint64_t clock = 1000;
    scene_step(a, &clock, NULL);
    switch (which) {
    case MUSIC_SCENE_SONGS: {
        app.selected = scene_row_titled("Ferry at Dawn");
        scene_changed(a);
        scene_step(a, &clock, NULL);
        /* the pointer on "Low Tide Signals" */
        long hover = scene_row_titled("Low Tide Signals");
        struct gfx_rect list;
        if (hover >= 0 && kui_rect_of(kui_app_ui(a), ui_list_id(), &list))
            scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, list.x + list.w / 2,
                        list.y + (int32_t)hover * ROW_H + ROW_H / 2, &clock);
        break;
    }
    case MUSIC_SCENE_ALBUMS:
        app_set_view(VIEW_ALBUMS);
        app.selected = 1;
        app_message(false, "Added 3 songs to the queue.");
        break;
    case MUSIC_SCENE_QUEUE_MENU:
        app_set_view(VIEW_QUEUE);
        app.selected = 3;
        scene_changed(a);
        scene_step(a, &clock, NULL);
        menu_open_for_row(3, 420, 260);
        scene_changed(a);
        scene_step(a, &clock, NULL);
        /* kui's menu opens on its first item: one Down is Play next */
        scene_event(a, KUI_EV_KEY_DOWN, KUI_KEY_DOWN, 0, 0, 0, &clock);
        break;
    case MUSIC_SCENE_PROPERTIES:
        app.selected = scene_row_titled("Harbour Lights");
        dialog_properties(app.selected);
        break;
    case MUSIC_SCENE_SONGS_TEXT_150: {
        /* what the runner does when the person's text size is 150% */
        struct kui_choices k = *kui_get_choices(kui_app_ui(a));
        k.text_size = 150;
        int f = kui_app_follow(a, &k, kui_system_theme(k.dark));
        if (f < 0) {
            scene_close(a);
            free(pixels);
            memset(out, 0, sizeof *out);
            return f;
        }
        app.selected = scene_row_titled("Ferry at Dawn");
        break;
    }
    default:
        dialog_folders();
        break;
    }
    scene_changed(a);
    scene_step(a, &clock, NULL);
    clock += 5;                         /* a focus asked for after the frame */
    scene_step(a, &clock, NULL);
    scene_step(a, &clock, out);
    scene_close(a);
    return 0;
}
