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
static char *scene_cache(size_t *length)
{
    size_t cap = 8192, n = 0;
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
    *length = n;
    return text;
}

/* A made-up app: the library, the queue and the settings a scene has. */
static int scene_begin(struct gfx_surface *out)
{
    memset(&app, 0, sizeof app);
    app.selected = app.hover = app.group_open = app.drag_row = app.last_click_row = -1;
    app.decode_index = -1;
    app.visible = app.focused = true;
    app.scene = true;
    app.scene_surface = out;
    app.visualiser = true;
    app.volume = 70;
    app.sort = SORT_TITLE;
    strlcpy(app.home, "/home/ana", sizeof app.home);
    queue_init(&app.queue, 12345);
    library_init(&app.lib);
    size_t length = 0;
    char *text = scene_cache(&length);
    if (text == NULL)
        return -ENOMEM;
    int err = file_save_atomic(SCENE_CACHE, text, length);
    free(text);
    if (err == 0)
        err = library_load(&app.lib, SCENE_CACHE);
    file_delete(SCENE_CACHE);
    if (err == 0 && app.lib.count != SCENE_SONGS)
        err = -EIO;
    return err;
}

static void scene_end(void)
{
    menu_close();
    dialog_close();
    covers_free();
    library_groups_free(app.groups, app.group_count);
    free(app.tiles);
    free(app.rows);
    library_free(&app.lib);
    queue_free(&app.queue);
    memset(&app, 0, sizeof app);
}

static long row_titled(const char *title)
{
    for (size_t r = 0; r < app.row_count; r++) {
        const struct song *s = row_song((long)r);
        if (s != NULL && strcmp(song_title(s), title) == 0)
            return (long)r;
    }
    return -1;
}

static uint32_t id_titled(const char *title)
{
    for (size_t i = 0; i < app.lib.count; i++)
        if (strcmp(song_title(&app.lib.songs[i]), title) == 0)
            return app.lib.songs[i].id;
    return 0;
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

static void key(uint16_t code)
{
    struct input_event e = { .type = INPUT_EVENT_KEY, .key = code, .action = KEY_ACTION_PRESS };
    menu_key(&e);
}

int music_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    uint32_t *pixels = calloc((size_t)MUSIC_SCENE_W * MUSIC_SCENE_H, sizeof *pixels);
    if (pixels == NULL)
        return -ENOMEM;
    gfx_surface_init(out, pixels, MUSIC_SCENE_W, MUSIC_SCENE_H, MUSIC_SCENE_W);
    int err = scene_begin(out);
    if (err < 0) {
        scene_end();
        free(pixels);
        memset(out, 0, sizeof *out);
        return err;
    }
    scene_queue();
    switch (which) {
    case MUSIC_SCENE_SONGS:
        app_set_view(VIEW_SONGS);
        app.selected = row_titled("Ferry at Dawn");
        app.hover = row_titled("Low Tide Signals");
        app.hot = HIT_ROW;
        app.hot_index = (int)app.hover;
        break;
    case MUSIC_SCENE_ALBUMS:
        app_set_view(VIEW_ALBUMS);
        app.selected = 1;
        app_message(false, "Added 3 songs to the queue.");
        break;
    case MUSIC_SCENE_QUEUE_MENU:
        app_set_view(VIEW_QUEUE);
        app.selected = 3;
        menu_open_for_row(3, 420, 260);
        key(KEY_DOWN);
        key(KEY_DOWN);
        break;
    case MUSIC_SCENE_PROPERTIES:
        app_set_view(VIEW_SONGS);
        app.selected = row_titled("Harbour Lights");
        dialog_properties(app.selected);
        break;
    default:
        app_set_view(VIEW_SONGS);
        dialog_folders();
        break;
    }
    struct layout l;
    layout_compute(out, &l);
    gfx_reset_clip(out);
    view_draw(out, &l, DIRTY_ALL);
    dialog_draw(out, &l);
    menu_draw(out);
    scene_end();
    return 0;
}
