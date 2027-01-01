/*
 * mediascene.c - the media island in `desktop --selftest shell` (K1310
 * step 3; media.c, wm/protocol.h "MEDIA SESSIONS", docs/NOTIFICATIONS.md
 * section 10).
 *
 * On the shell scene's made-up 1280 x 720 session, with islandscene.c's
 * desktop.conf (the top panel, islands following it):
 *
 *   PICTURES (golden.h)
 *     shell-media[-light|-contrast]  compact while playing, with a cover,
 *                       in the three themes
 *     shell-media-open[-light|-contrast]  opened under the pointer: the
 *                       big cover, the title, artist and album, the line
 *                       with its times, previous / pause / next and the
 *                       program's volume slider at 60 % (K1371)
 *     shell-media-paused   compact and paused (the play mark)
 *     shell-media-long     a title longer than the island (cut with "…")
 *     shell-media-noart    no cover: the session's icon in its place
 *     shell-media-agent    an agent's program: its sender and "Agent Scout"
 *     shell-media-stack    with the privacy island and two notifications:
 *                       three up, the media island second, one waiting
 *   WHAT IT DOES (checked by notify_islands_describe and the events)
 *     every refusal of a program's message comes back with its rule
 *     (size, state, controls, time, title, reserved, the art's numbers,
 *     art without a session, the session limit); SETs drawn at most 4 a
 *     second, the newest; the position moving on by itself while playing,
 *     not while paused; the pointer resting on it opens it, leaving it
 *     shrinks it (at once with reduce motion); previous, play/pause, next
 *     and a seek on the line come back to the program from the island,
 *     only those it offers; X hides it until the next track or a new
 *     start; paused it stays 2 minutes, stopped it goes; the media keys go
 *     to the session (shown or not), Stop as a pause for a player without
 *     a stop; the one that last started playing is shown; "Show what is
 *     playing" off hides it, Do Not Disturb doesn't; a double-click opens
 *     the sender's window; the program gone, its island goes; the volume
 *     slider (K1371) reads and sets the program's own volume as the sound
 *     flyout's row, clamped, a move unmuting, greyed and inert without a
 *     sound stream.
 *   THE LIMITS (review 3, K1377; limits()) the rate across a CLEAR, a
 *     CLEAR/SET loop and starts counted against the program's budget
 *     (neither the island nor the keys taken past it), the X kept with
 *     the program, an agent's session named and never over the person's
 *     nor given the keys, the per-app switch, no redraw for a session not
 *     shown, covers in too much memory, in a port, in memory without READ,
 *     the covers' rate and a waiting one closed with its program, a press
 *     across a new track, a double-click across two sessions, full screen.
 */
#include "desktop.h"
#include "golden.h"
#include "islands.h"
#include "notify_rules.h"

#define MCHECK(condition, ...) do {                                             \
        if (!(condition)) {                                                     \
            printf("desktop shell scene: media: " __VA_ARGS__);                 \
            printf("\n");                                                       \
            failures++;                                                         \
        }                                                                       \
    } while (0)

static char said[4096];

static const char *describe(void)
{
    notify_islands_describe(said, sizeof said);
    return said;
}

/* The description's line that starts with `head` and holds `part` ("" none). */
static const char *line_with(const char *head, const char *part)
{
    static char line[640];
    describe();
    line[0] = '\0';
    size_t len = strlen(head);
    for (const char *at = said; *at != '\0';) {
        const char *end = strchr(at, '\n');
        size_t n = end != NULL ? (size_t)(end - at) : strlen(at);
        if (strncmp(at, head, len) == 0) {
            char one[640];
            size_t k = n < sizeof one - 1 ? n : sizeof one - 1;
            memcpy(one, at, k);
            one[k] = '\0';
            if (strstr(one, part) != NULL) {
                memcpy(line, one, k + 1);
                return line;
            }
        }
        if (end == NULL)
            break;
        at = end + 1;
    }
    return line;
}

static bool media_shown(void)
{
    return line_with("island slot=", "kind=media")[0] != '\0';
}

static void pointer(int32_t x, int32_t y, uint32_t buttons, uint32_t changed)
{
    struct input_event e = { .type = INPUT_EVENT_POINTER, .x = x, .y = y, .buttons = buttons,
                             .changed = changed };
    if (!micpill_pointer(&e))
        (void)notify_pointer(&e);
    desktop.pointer_x = x;
    desktop.pointer_y = y;
}

static void click(int32_t x, int32_t y)
{
    pointer(x, y, BUTTON_LEFT, BUTTON_LEFT);
    pointer(x, y, 0, BUTTON_LEFT);
}

static void click_rect(struct gfx_rect r)
{
    click(r.x + r.w / 2, r.y + r.h / 2);
}

static void pass(uint64_t ms)
{
    uint64_t end = desktop.now + ms;
    while (desktop.now < end) {
        uint64_t next = notify_tick();
        uint64_t step = next < end - desktop.now ? next : end - desktop.now;
        desktop.now += step > 0 ? step : 1;
    }
    (void)notify_tick();
}

static void key(uint16_t code, uint16_t action)
{
    struct input_event e = { .type = INPUT_EVENT_KEY, .key = code, .action = action };
    if (!media_key(&e))
        (void)volume_media_key(&e);
}

static int shot(struct gfx_surface *screen, const char *name, uint64_t expected)
{
    gfx_reset_clip(screen);
    compose_scene(screen);
    return golden_check("desktop", name, screen, expected) < 0 ? 1 : 0;
}

/* ------------------------------------------------------- what comes back -- */

static struct { struct client *c; struct wm_ev_media e; } heard[32];
static int heard_count;

static void hear(struct client *c, const struct wm_ev_media *e)
{
    if (heard_count < (int)(sizeof heard / sizeof heard[0])) {
        heard[heard_count].c = c;
        heard[heard_count].e = *e;
        heard_count++;
    }
}

/* Was `what` heard for c (origin and rule as given, or any with -1)? */
static bool heard_one(struct client *c, uint32_t what, int64_t origin, int64_t rule)
{
    for (int k = 0; k < heard_count; k++)
        if (heard[k].c == c && heard[k].e.what == what &&
            (origin < 0 || heard[k].e.origin == (uint32_t)origin) &&
            (rule < 0 || heard[k].e.rule == (uint32_t)rule))
            return true;
    return false;
}

static uint32_t heard_seek(struct client *c)
{
    for (int k = heard_count - 1; k >= 0; k--)
        if (heard[k].c == c && heard[k].e.what == WM_MEDIA_EV_SEEK)
            return heard[k].e.position_ms;
    return UINT32_MAX;
}

/* ------------------------------------------------------------ the sends -- */

static struct client music = { .used = true, .pid = 401, .program = "bin:music" };
static struct client other = { .used = true, .pid = 402, .program = "bin:player" };
static struct client radio = { .used = true, .pid = 404, .program = "path:/tmp/radio" };
static struct client helper = { .used = true, .pid = 405, .program = "bin:helper" };

/* The sound flyout's programs while the scene runs (volume_use_fixed):
 * Music's stream at 60 %; the others have none (K1371). */
static struct audio_info sound;
static const struct audio_program sound_music = {
    .pid = 401, .volume = 60, .flags = AUDIO_PROGRAM_PLAYING, .streams = 1, .name = "music",
};

static void sound_use(const struct audio_program *list, int count)
{
    volume_use_fixed(&sound, list, count);
}

#define ALL_CONTROLS (WM_MEDIA_CAN_PREVIOUS | WM_MEDIA_CAN_PLAY_PAUSE | WM_MEDIA_CAN_NEXT | \
                      WM_MEDIA_CAN_SEEK)

static struct wm_media_set fill(uint8_t state, uint32_t track, uint32_t position,
                                uint32_t length, const char *title, const char *artist)
{
    struct wm_media_set m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_MEDIA_SET;
    m.state = state;
    m.controls = ALL_CONTROLS;
    m.track = track;
    m.position_ms = position;
    m.length_ms = length;
    strlcpy(m.title, title, sizeof m.title);
    strlcpy(m.artist, artist, sizeof m.artist);
    strlcpy(m.album, "Night Roads", sizeof m.album);
    strlcpy(m.icon, "music", sizeof m.icon);
    return m;
}

static void send_set(struct client *c, const struct wm_media_set *m, size_t size)
{
    media_scene_message(c, c->program, NULL, m, size, -1);
}

static void play(struct client *c, uint8_t state, uint32_t track, uint32_t position,
                 uint32_t length, const char *title, const char *artist)
{
    struct wm_media_set m = fill(state, track, position, length, title, artist);
    send_set(c, &m, sizeof m);
}

/* A cover (a made-up one: a dusk gradient with a sun) for `track`. */
static int send_art(struct client *c, uint32_t track, int32_t side)
{
    size_t bytes = (size_t)side * (size_t)side * sizeof(uint32_t);
    int handle = shm_create(bytes);
    if (handle < 0)
        return handle;
    int err;
    uint32_t *p = shm_map(handle, MAP_READ | MAP_WRITE, &err);
    if (p == NULL) {
        handle_close(handle);
        return err;
    }
    for (int32_t y = 0; y < side; y++)
        for (int32_t x = 0; x < side; x++) {
            uint32_t r = (uint32_t)(40 + 150 * y / side), g = (uint32_t)(30 + 60 * y / side);
            uint32_t b = (uint32_t)(110 - 70 * y / side);
            int32_t dx = x - side * 2 / 3, dy = y - side * 3 / 5;
            if (dx * dx + dy * dy < side * side / 25) {
                r = 250;
                g = 200;
                b = 120;
            }
            p[y * side + x] = r << 16 | g << 8 | b;     /* alpha 0: drawn opaque */
        }
    memory_unmap(p);
    struct wm_media_art a = { .header = { WM_MEDIA_ART, 0 }, .track = track,
                              .width = (uint16_t)side, .height = (uint16_t)side,
                              .stride = (uint32_t)side };
    media_scene_message(c, c->program, NULL, &a, sizeof a, handle);
    return handle;
}

/* A program's lasting media state (its X, its rate, its budget of new
 * sessions) forgotten: each part of the scene stands alone. */
static void forget(struct client *c)
{
    c->media_applied_at = 0;
    c->media_x_hidden = false;
    c->media_x_track = 0;
    c->media_window_at = 0;
    c->media_new = 0;
}

static void fresh(void)
{
    media_scene_reset();
    forget(&music);
    forget(&other);
    forget(&radio);
    forget(&helper);
    heard_count = 0;
    pointer(-100, -100, 0, 0);
    pass(10);
}

/* The playing island of most pictures. */
static void playing(void)
{
    fresh();
    play(&music, WM_MEDIA_PLAYING, 7, 83000, 214000, "Northern Lights", "The Quiet Hours");
    send_art(&music, 7, 128);
    pass(300);
}

/* The pointer onto the island and resting there till it is open. */
static void open_it(void)
{
    struct gfx_rect r = media_scene_part(0);
    pointer(r.x + 20, r.y + r.h / 2, 0, 0);
    pass(300 + look.motion_long + 50);
}

/* ------------------------------------------------------------- pictures -- */

static int pictures(struct gfx_surface *screen)
{
    int failures = 0;
    static const char *const compact[3] = { "shell-media", "shell-media-light",
                                            "shell-media-contrast" };
    static const char *const opened[3] = { "shell-media-open", "shell-media-open-light",
                                           "shell-media-open-contrast" };
    static const uint64_t compact_hash[3] = { 0xdc7c9a07dc1622f4ull, 0x7f1bfc0491bea328ull,
                                              0x7634fd5d820c5b72ull };
    static const uint64_t open_hash[3] = { 0x2e82f4b674b7d32aull, 0x966a6f5ce6eebeb7ull,
                                           0xa348ac31f162f178ull };
    for (int theme = 0; theme <= 2; theme++) {
        desktop.choices.dark = theme != 1;
        desktop.choices.high_contrast = theme == 2;
        shell_look_refresh();
        playing();
        failures += shot(screen, compact[theme], compact_hash[theme]);
        open_it();
        failures += shot(screen, opened[theme], open_hash[theme]);
    }
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();

    fresh();
    play(&music, WM_MEDIA_PAUSED, 7, 83000, 214000, "Northern Lights", "The Quiet Hours");
    send_art(&music, 7, 128);
    pass(300);
    failures += shot(screen, "shell-media-paused", 0x590a50511418a46dull);

    fresh();
    play(&music, WM_MEDIA_PLAYING, 8, 0, 3723000,
         "A Very Long Title That Will Never Fit The Compact Island",
         "An Artist With A Long Name Too");
    send_art(&music, 8, 128);
    pass(300);
    failures += shot(screen, "shell-media-long", 0xb2b77fca65837030ull);

    fresh();
    play(&music, WM_MEDIA_PLAYING, 9, 7000, 0, "Field Recording", "");
    pass(300);
    failures += shot(screen, "shell-media-noart", 0xa80865922b1c8ddeull);

    /* an agent's program: compact, it says whose and "Agent" */
    fresh();
    struct wm_media_set by_agent = fill(WM_MEDIA_PLAYING, 4, 1000, 60000, "Summary read aloud", "");
    media_scene_message(&helper, helper.program, "Scout", &by_agent, sizeof by_agent, -1);
    pass(300);
    failures += shot(screen, "shell-media-agent", 0xcba29b78aebf88fcull);

    /* with the privacy island and notifications: three up in all */
    playing();
    static const struct audio_capture_entry mic[1] = {
        { .pid = 201, .streams = 1, .name = "recorder", .subject = "bin:recorder" },
    };
    micpill_scene(mic, 1, NULL, 0);
    notify_open("Backup finished", "412 files saved", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Battery at 20 %", "Plug in soon", "info", NOTIFY_OPEN_NONE, NULL);
    pass(1000);
    MCHECK(strstr(line_with("island slot=1 ", ""), "kind=privacy") != NULL &&
           strstr(line_with("island slot=2 ", ""), "kind=media") != NULL &&
           line_with("island slot=3 ", "")[0] != '\0' && line_with("island slot=4 ", "")[0] == 0 &&
           line_with("waiting", "")[0] != '\0',
           "privacy, media and one notification: %s", said);
    failures += shot(screen, "shell-media-stack", 0xfd85a05e1189f4c2ull);
    micpill_scene(NULL, 0, NULL, 0);
    notify_scene_reset();
    return failures;
}

/* ------------------------------------------------------------ behaviour -- */

static int refusals(void)
{
    int failures = 0;
    fresh();
    struct wm_media_set m = fill(WM_MEDIA_PLAYING, 1, 0, 1000, "Song", "");
    struct wm_media_set bad = m;
    send_set(&music, &bad, sizeof bad - 1);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_SIZE), "a short SET");
    bad = m;
    bad.state = 9;
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_STATE), "a bad state");
    bad = m;
    bad.controls = 0x80;
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_CONTROLS), "a bad control");
    bad = m;
    bad.position_ms = 2000;             /* past its length */
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_TIME), "a time past");
    bad = m;
    memset(bad.title, 0, sizeof bad.title);
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_TITLE), "no title");
    bad = m;
    bad.title[0] = '\n';
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_TITLE), "a control char");
    bad = m;
    bad.reserved = 1;
    send_set(&music, &bad, sizeof bad);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_RESERVED), "reserved");
    MCHECK(!media_shown() && line_with("media", "")[0] == '\0',
           "a refused SET made a session: %s", said);

    /* art: none without a session; numbers checked; memory with "none" */
    struct wm_media_art a = { .header = { WM_MEDIA_ART, 0 }, .track = 1 };
    media_scene_message(&music, music.program, NULL, &a, sizeof a, -1);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_NO_SESSION),
           "art without a session");
    send_set(&music, &m, sizeof m);
    pass(10);
    MCHECK(media_shown(), "the good SET: %s", describe());
    heard_count = 0;
    a.width = 200;
    a.height = 10;
    a.stride = 200;
    media_scene_message(&music, music.program, NULL, &a, sizeof a, -1);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART), "a 200 wide cover");
    heard_count = 0;
    a.width = 16;
    a.height = 16;
    a.stride = 16;
    media_scene_message(&music, music.program, NULL, &a, sizeof a, -1);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART), "a cover, no memory");
    heard_count = 0;
    int small = shm_create(64);         /* a page: smaller than 128 x 128 x 4 */
    a.width = a.height = 128;
    a.stride = 128;
    if (small >= 0)
        media_scene_message(&music, music.program, NULL, &a, sizeof a, small);
    pass(300);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART),
           "a cover bigger than its memory");
    MCHECK(strstr(line_with("island slot=", "kind=media"), "artwork=no") != NULL,
           "a refused cover drawn: %s", said);
    heard_count = 0;
    send_art(&music, 1, 64);
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "artwork=yes") != NULL &&
           heard_count == 0, "a good cover: %s", said);

    /* the limit: 16 sessions, the 17th refused */
    fresh();
    static struct client many[WM_MEDIA_SESSIONS_MAX + 1];
    for (int k = 0; k <= WM_MEDIA_SESSIONS_MAX; k++) {
        many[k] = (struct client){ .used = true, .pid = 500 + k, .program = "bin:player" };
        send_set(&many[k], &m, sizeof m);
    }
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        MCHECK(!heard_one(&many[k], WM_MEDIA_EV_REFUSED, -1, -1), "session %d refused", k);
    MCHECK(heard_one(&many[WM_MEDIA_SESSIONS_MAX], WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_LIMIT),
           "the 17th session kept");
    for (int k = 0; k <= WM_MEDIA_SESSIONS_MAX; k++)
        media_client_gone(&many[k]);
    pass(10);
    MCHECK(!media_shown(), "the sessions outlived their programs: %s", said);
    return failures;
}

static int behaviour(void)
{
    int failures = 0;
    /* drawn at most 4 a second, the newest: a second SET within 250 ms
     * waits, a third replaces it */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "First", "");
    pass(10);
    play(&music, WM_MEDIA_PLAYING, 2, 0, 200000, "Second", "");
    play(&music, WM_MEDIA_PLAYING, 3, 0, 200000, "Third", "");
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"First\"") != NULL,
           "a SET drawn within 250 ms: %s", said);
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"Third\"") != NULL,
           "the newest not drawn: %s", said);

    /* the position moves on by itself while playing, not while paused */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 1000, 200000, "Clock", "");
    pass(5000);
    const char *l = line_with("island slot=", "kind=media");
    MCHECK(strstr(l, "position=6000ms") != NULL || strstr(l, "position=6001ms") != NULL ||
           strstr(l, "position=5999ms") != NULL, "the clock: %s", l);
    play(&music, WM_MEDIA_PAUSED, 1, 6000, 200000, "Clock", "");
    pass(5000);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "position=6000ms") != NULL,
           "paused, the clock moved: %s", said);
    /* and never past the length */
    play(&music, WM_MEDIA_PLAYING, 1, 199000, 200000, "Clock", "");
    pass(5000);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "position=200000ms") != NULL,
           "past the end: %s", said);

    /* hover: opens after resting, shrinks after leaving */
    playing();
    struct gfx_rect compact = media_scene_part(0);
    MCHECK(compact.h == 52 && strstr(line_with("island slot=", "kind=media"), "form=compact"),
           "compact: %dx%d %s", compact.w, compact.h, said);
    pointer(compact.x + 20, compact.y + compact.h / 2, 0, 0);
    pass(100);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "form=compact") != NULL,
           "opened before resting: %s", said);
    pass(250 + look.motion_long);
    struct gfx_rect open = media_scene_part(0);
    MCHECK(open.w == 440 && open.h == 148 &&
           strstr(line_with("island slot=", "kind=media"), "form=open") != NULL,
           "open: %dx%d %s", open.w, open.h, said);
    pointer(-100, -100, 0, 0);
    pass(450 + look.motion_long);
    struct gfx_rect back = media_scene_part(0);
    MCHECK(back.h == 52 && strstr(line_with("island slot=", "kind=media"), "form=compact"),
           "not compact again: %dx%d %s", back.w, back.h, said);
    /* reduce motion: open at once once it has rested */
    desktop.choices.reduce_motion = 1;
    shell_look_refresh();
    pointer(back.x + 20, back.y + back.h / 2, 0, 0);
    pass(310);
    open = media_scene_part(0);
    MCHECK(open.w == 440 && open.h == 148, "reduce motion: %dx%d", open.w, open.h);
    pointer(-100, -100, 0, 0);
    pass(500);
    desktop.choices.reduce_motion = 0;
    shell_look_refresh();

    /* the controls come back, from the island; the compact play/pause */
    playing();
    click_rect(media_scene_part(2));
    MCHECK(heard_one(&music, WM_MEDIA_EV_PLAY_PAUSE, WM_MEDIA_FROM_ISLAND, -1),
           "the compact play/pause");
    open_it();
    heard_count = 0;
    struct gfx_rect next = media_scene_part(4), prev = media_scene_part(3);
    click_rect(next);
    MCHECK(heard_one(&music, WM_MEDIA_EV_NEXT, WM_MEDIA_FROM_ISLAND, -1), "next");
    click_rect(prev);
    MCHECK(heard_one(&music, WM_MEDIA_EV_PREVIOUS, WM_MEDIA_FROM_ISLAND, -1), "previous");
    click_rect(media_scene_part(2));
    MCHECK(heard_one(&music, WM_MEDIA_EV_PLAY_PAUSE, WM_MEDIA_FROM_ISLAND, -1), "pause");
    MCHECK(heard_count == 3, "%d events for three presses", heard_count);
    /* a press that leaves the button sends nothing */
    heard_count = 0;
    pointer(next.x + 4, next.y + 4, BUTTON_LEFT, BUTTON_LEFT);
    pointer(next.x - 60, next.y + 4, BUTTON_LEFT, 0);
    pointer(next.x - 60, next.y + 4, 0, BUTTON_LEFT);
    MCHECK(heard_count == 0, "a press dragged off next still pressed it");
    /* a seek: pressed at a quarter, let go at the middle */
    struct gfx_rect line = media_scene_part(5);
    pointer(line.x + line.w / 4, line.y + line.h / 2, BUTTON_LEFT, BUTTON_LEFT);
    MCHECK(heard_count == 0, "a seek sent before the release");
    pointer(line.x + line.w / 2, line.y + line.h / 2, BUTTON_LEFT, 0);
    pointer(line.x + line.w / 2, line.y + line.h / 2, 0, BUTTON_LEFT);
    uint32_t to = heard_seek(&music);
    MCHECK(to != UINT32_MAX && to > 214000 / 2 - 1500 && to < 214000 / 2 + 1500,
           "the seek: %u ms of 214000", to);

    /* K1371: the volume slider is the program's own volume (the flyout's
     * row for pid 401): read; a press at a quarter sets 25 %; a drag past
     * the end 100 %, let go in the middle 50 %; no media event for it */
    unsigned level = 0;
    bool silent = false;
    MCHECK(strstr(line_with("island slot=", "kind=media"), " volume=60 ") != NULL &&
           strstr(line_with("island slot=", "kind=media"), ", Volume\"") != NULL,
           "the volume and its action: %s", said);
    heard_count = 0;
    struct gfx_rect vt = media_scene_part(7);
    int32_t vy = vt.y + vt.h / 2;
    MCHECK(vt.w > 60 && vt.x > prev.x + prev.w && vt.x + vt.w <= media_scene_part(0).x + 440,
           "the volume track: %d,%d %dx%d", vt.x, vt.y, vt.w, vt.h);
    pointer(vt.x + vt.w / 4, vy, BUTTON_LEFT, BUTTON_LEFT);
    MCHECK(volume_program_get(401, &level, &silent) && level == 25 && !silent,
           "a press at a quarter: %u", level);
    pointer(vt.x + vt.w + 80, vy + 30, BUTTON_LEFT, 0);
    MCHECK(volume_program_get(401, &level, &silent) && level == 100,
           "a drag past the end: %u", level);
    pointer(vt.x + vt.w / 2, vy, BUTTON_LEFT, 0);
    pointer(vt.x + vt.w / 2, vy, 0, BUTTON_LEFT);
    MCHECK(volume_program_get(401, &level, &silent) && level == 50 &&
           strstr(line_with("island slot=", "kind=media"), " volume=50 ") != NULL,
           "let go in the middle: %u %s", level, said);
    MCHECK(heard_count == 0, "the volume sent %d media events", heard_count);
    pointer(vt.x + 4, vy, BUTTON_LEFT, BUTTON_LEFT);    /* to the start: 0 */
    pointer(vt.x - 40, vy, 0, BUTTON_LEFT);
    MCHECK(volume_program_get(401, &level, &silent) && level == 0, "to the start: %u", level);
    /* muted: said, and a move unmutes at the place pressed */
    struct audio_program muted_music = sound_music;
    muted_music.volume = 40;
    muted_music.flags |= AUDIO_PROGRAM_MUTED;
    sound_use(&muted_music, 1);
    open_it();
    MCHECK(strstr(line_with("island slot=", "kind=media"), " volume=40 muted=yes") != NULL,
           "muted: %s", said);
    vt = media_scene_part(7);
    click(vt.x + vt.w * 3 / 4, vt.y + vt.h / 2);
    MCHECK(volume_program_get(401, &level, &silent) && level == 75 && !silent,
           "a press on a muted slider: %u %d", level, silent);
    /* no sound stream of the program: greyed, no action, a press does nothing */
    sound_use(&sound_music, 0);       /* none */
    open_it();
    MCHECK(strstr(line_with("island slot=", "kind=media"), " volume=none") != NULL &&
           strstr(line_with("island slot=", "kind=media"), "Volume\"") == NULL,
           "no stream: %s", said);
    heard_count = 0;
    vt = media_scene_part(7);
    click(vt.x + vt.w / 2, vt.y + vt.h / 2);
    MCHECK(!volume_program_get(401, &level, &silent) && heard_count == 0,
           "a press on a slider without a stream did something");
    sound_use(&sound_music, 1);

    /* only the controls it offers: play/pause alone (a program with no
     * app: the presses on the other places are the body's, and a
     * double-click there opens nothing) */
    fresh();
    struct wm_media_set only = fill(WM_MEDIA_PLAYING, 5, 0, 60000, "Radio", "Live");
    only.controls = WM_MEDIA_CAN_PLAY_PAUSE;
    send_set(&radio, &only, sizeof only);
    pass(300);
    open_it();
    click_rect(media_scene_part(4));
    click_rect(media_scene_part(3));
    struct gfx_rect ln = media_scene_part(5);
    click(ln.x + ln.w / 2, ln.y + ln.h / 2);
    MCHECK(heard_count == 0, "a control it doesn't offer was pressed (%d)", heard_count);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "actions=\"Close, Pause\"") != NULL,
           "its actions: %s", said);
    MCHECK(media_shown(), "presses on the body closed it: %s", said);
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_count == 0, "the next key pressed what it doesn't offer");
    media_client_gone(&radio);
    playing();
    MCHECK(strstr(line_with("island slot=", "kind=media"),
                  "actions=\"Close, Open Music, Previous, Pause, Next, Seek\"") != NULL,
           "Music's actions: %s", said);

    /* X: hidden until the next track or a new start */
    playing();
    click_rect(media_scene_part(1));
    pass(10);
    MCHECK(!media_shown() && strstr(line_with("media ", ""), "hidden=closed") != NULL,
           "X: %s", said);
    play(&music, WM_MEDIA_PLAYING, 7, 90000, 214000, "Northern Lights", "The Quiet Hours");
    pass(300);
    MCHECK(!media_shown(), "back for the same track: %s", said);
    play(&music, WM_MEDIA_PLAYING, 8, 0, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    MCHECK(media_shown(), "not back for the next track: %s", said);
    click_rect(media_scene_part(1));
    pass(10);
    play(&music, WM_MEDIA_PAUSED, 8, 1000, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    MCHECK(!media_shown(), "back at a pause: %s", said);
    play(&music, WM_MEDIA_PLAYING, 8, 1000, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    MCHECK(!media_shown(), "back when the program played again by itself: %s", said);
    /* the person's own play (the key) brings it back */
    play(&music, WM_MEDIA_PAUSED, 8, 1000, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    heard_count = 0;
    key(KEY_MEDIA_PLAY_PAUSE, KEY_ACTION_PRESS);
    MCHECK(heard_one(&music, WM_MEDIA_EV_PLAY_PAUSE, WM_MEDIA_FROM_KEY, -1), "play key, closed");
    play(&music, WM_MEDIA_PLAYING, 8, 1000, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    MCHECK(media_shown(), "not back after the person's play: %s", said);
    /* the X is the program's: a CLEAR and a new SET don't undo it */
    click_rect(media_scene_part(1));
    pass(10);
    struct wm_media_clear clear = { .header = { WM_MEDIA_CLEAR, 0 } };
    media_scene_message(&music, music.program, NULL, &clear, sizeof clear, -1);
    pass(300);
    play(&music, WM_MEDIA_PLAYING, 8, 2000, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    MCHECK(!media_shown() && strstr(line_with("media ", ""), "hidden=closed") != NULL,
           "a CLEAR and a SET undid the X: %s", said);
    /* the keys still reach a closed island's session */
    heard_count = 0;
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_one(&music, WM_MEDIA_EV_NEXT, WM_MEDIA_FROM_KEY, -1), "next key, closed");

    /* paused: 2 minutes, then gone; stopped: gone */
    fresh();
    play(&music, WM_MEDIA_PAUSED, 3, 1000, 200000, "Paused Song", "");
    pass(300);
    MCHECK(media_shown(), "paused, not shown: %s", said);
    pass(WM_MEDIA_PAUSED_KEEP_MS - 1000);
    MCHECK(media_shown(), "gone before 2 minutes: %s", said);
    pass(2000);
    MCHECK(!media_shown() && strstr(line_with("media ", ""), "hidden=paused") != NULL,
           "paused 2 minutes, still shown: %s", said);
    play(&music, WM_MEDIA_STOPPED, 3, 0, 200000, "Paused Song", "");
    pass(300);
    MCHECK(!media_shown(), "stopped, shown: %s", said);

    /* the keys: to the session, a held key once; Stop as a pause */
    playing();
    heard_count = 0;
    key(KEY_MEDIA_PLAY_PAUSE, KEY_ACTION_PRESS);
    key(KEY_MEDIA_PLAY_PAUSE, KEY_ACTION_REPEAT);
    key(KEY_MEDIA_PREVIOUS, KEY_ACTION_PRESS);
    key(KEY_MEDIA_STOP, KEY_ACTION_PRESS);
    MCHECK(heard_one(&music, WM_MEDIA_EV_PLAY_PAUSE, WM_MEDIA_FROM_KEY, -1) &&
           heard_one(&music, WM_MEDIA_EV_PREVIOUS, WM_MEDIA_FROM_KEY, -1) && heard_count == 3,
           "the keys: %d heard", heard_count);
    play(&music, WM_MEDIA_PAUSED, 7, 83000, 214000, "Northern Lights", "The Quiet Hours");
    pass(300);
    heard_count = 0;
    key(KEY_MEDIA_STOP, KEY_ACTION_PRESS);
    MCHECK(heard_count == 0, "Stop started a paused player");
    struct wm_media_set stoppable = fill(WM_MEDIA_PLAYING, 7, 0, 214000, "Northern Lights", "");
    stoppable.controls |= WM_MEDIA_CAN_STOP;
    send_set(&music, &stoppable, sizeof stoppable);
    pass(300);
    key(KEY_MEDIA_STOP, KEY_ACTION_PRESS);
    MCHECK(heard_one(&music, WM_MEDIA_EV_STOP, WM_MEDIA_FROM_KEY, -1), "a player's own stop");
    fresh();
    heard_count = 0;
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_count == 0, "a key with no session went somewhere");

    /* two sessions: the one that last started playing is shown */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "From Music", "");
    pass(300);
    play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "From Player", "");
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"From Player\"") != NULL &&
           strstr(line_with("media ", "From Music"), "hidden=another-shown") != NULL,
           "the newest player: %s", said);
    heard_count = 0;
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_one(&other, WM_MEDIA_EV_NEXT, -1, -1) && !heard_one(&music, WM_MEDIA_EV_NEXT, -1, -1),
           "the key went to the wrong player");
    media_client_gone(&other);
    pass(10);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"From Music\"") != NULL,
           "the other gone, Music not shown: %s", said);
    media_client_gone(&music);
    pass(10);
    MCHECK(!media_shown() && line_with("media", "")[0] == '\0', "gone with its program: %s",
           said);

    /* its own switch: off hides it (the keys still work); Do Not Disturb
     * leaves it */
    playing();
    settings_set_bool(desktop.settings, "notifications", "media_island", false);
    notify_settings_changed();
    pass(10);
    MCHECK(!media_shown() && strstr(line_with("media ", ""), "hidden=switched-off") != NULL,
           "switched off: %s", said);
    heard_count = 0;
    key(KEY_MEDIA_PLAY_PAUSE, KEY_ACTION_PRESS);
    MCHECK(heard_count == 1, "switched off, the key did nothing");
    settings_set_bool(desktop.settings, "notifications", "media_island", true);
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
    notify_settings_changed();
    pass(10);
    MCHECK(media_shown(), "Do Not Disturb hid it: %s", said);
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", false);
    notify_settings_changed();

    /* a double-click on it opens the sender's window (Notes here, the
     * scene's window of an app); one click doesn't; the island stays */
    struct window *notes = NULL, *front = NULL;
    int notepad = app_index_of("notepad");
    for (int k = 0; k < stack_count; k++)
        if (strcmp(stack[k]->title, "Notes") == 0)
            notes = stack[k];
    for (int k = 0; k < stack_count && front == NULL; k++)
        if (stack[k] != notes && !stack[k]->minimized)
            front = stack[k];
    MCHECK(notes != NULL && front != NULL && notepad >= 0, "the scene's windows");
    if (notes != NULL && front != NULL && notepad >= 0) {
        int was_app = notes->app;
        notes->app = notepad;
        window_activate(front);
        struct client notepad_client = { .used = true, .pid = 403, .program = "bin:notepad" };
        media_scene_reset();
        play(&notepad_client, WM_MEDIA_PLAYING, 1, 0, 60000, "Dictation", "");
        pass(300);
        struct gfx_rect r = media_scene_part(0);
        int32_t bx = r.x + 60, by = r.y + r.h / 2;  /* the words: not a control */
        click(bx, by);
        pass(10);
        MCHECK(stack[stack_count - 1] == front, "one click opened it");
        desktop.now += 100;
        click(bx, by);
        pass(10);
        MCHECK(stack[stack_count - 1] == notes && media_shown(),
               "a double-click didn't bring Notes forward (or closed it): %s", said);
        notes->app = was_app;
        media_client_gone(&notepad_client);
    }
    pointer(-100, -100, 0, 0);
    return failures;
}


/* ------------------------------------------------------ the limits (review 3) -- */

static void island_hook(const struct wm_ev_island *e)
{
    (void)e;                            /* (the media scene sends none) */
}

static void clear(struct client *c)
{
    struct wm_media_clear m = { .header = { WM_MEDIA_CLEAR, 0 } };
    media_scene_message(c, c->program, NULL, &m, sizeof m, -1);
}

static int limits(struct gfx_surface *screen, struct settings *switches)
{
    int failures = 0;

    /* M1: the rate is the program's - a CLEAR and a SET at once wait for
     * the 250 ms like any SET */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "First", "");
    pass(10);
    clear(&music);
    play(&music, WM_MEDIA_PLAYING, 2, 0, 200000, "Again", "");
    MCHECK(!media_shown(), "a CLEAR and a SET drawn within 250 ms: %s", said);
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"Again\"") != NULL,
           "the SET after a CLEAR never drawn: %s", said);

    /* M1: a program's new sessions are counted: CLEAR and SET in a loop
     * neither takes the island from another program's playing session
     * past WM_MEDIA_NEW_MAX nor gets its keys */
    fresh();
    play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "From Player", "");
    pass(300);
    for (int k = 0; k < 2 * WM_MEDIA_NEW_MAX; k++) {
        clear(&music);
        play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "Grabber", "");
        pass(300);
    }
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_RATE),
           "no new session refused for its rate");
    MCHECK(strstr(line_with("island slot=", "kind=media"), "title=\"From Player\"") != NULL,
           "a CLEAR/SET loop took the island: %s", said);
    heard_count = 0;
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_one(&other, WM_MEDIA_EV_NEXT, -1, -1) && !heard_one(&music, WM_MEDIA_EV_NEXT, -1, -1),
           "a CLEAR/SET loop took the keys");
    /* the window over, a new session is made again */
    pass(WM_MEDIA_NEW_WINDOW_MS);
    heard_count = 0;
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "Later", "");
    pass(300);
    MCHECK(!heard_one(&music, WM_MEDIA_EV_REFUSED, -1, -1) &&
           strstr(line_with("island slot=", "kind=media"), "title=\"Later\"") != NULL,
           "a session after the window: %s", said);

    /* M1: a start that takes the island from another program's is
     * counted too: past the budget it plays on behind */
    fresh();
    play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "From Player", "");
    play(&music, WM_MEDIA_PAUSED, 1, 0, 200000, "Toggler", "");    /* (1 of 4) */
    pass(300);
    int took = 0;
    for (int k = 0; k < 2 * WM_MEDIA_NEW_MAX; k++) {
        play(&other, WM_MEDIA_PAUSED, 1, 0, 200000, "From Player", "");
        pass(300);
        play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "From Player", "");
        pass(300);
        forget(&other);                 /* (the player's own budget aside) */
        play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "Toggler", "");
        pass(300);
        took += strstr(line_with("island slot=", "kind=media"), "Toggler") != NULL;
        play(&music, WM_MEDIA_PAUSED, 1, 0, 200000, "Toggler", "");
        pass(300);
    }
    MCHECK(took == WM_MEDIA_NEW_MAX - 1, "the toggling program took the island %d times", took);

    /* M2: an agent's program publishes, is named, never shown over the
     * person's program, never gets the keys */
    fresh();
    struct wm_media_set by_agent = fill(WM_MEDIA_PLAYING, 4, 1000, 60000, "Summary", "");
    media_scene_message(&helper, helper.program, "Scout", &by_agent, sizeof by_agent, -1);
    pass(300);
    const char *l = line_with("island slot=", "kind=media");
    MCHECK(strstr(l, "agent=\"Scout\"") != NULL && strstr(l, "sender=\"bin:helper\"") != NULL,
           "the agent's session: %s", said);
    heard_count = 0;
    key(KEY_MEDIA_PLAY_PAUSE, KEY_ACTION_PRESS);
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_count == 0, "the person's keys went to an agent's program (%d)", heard_count);
    /* its island's own buttons are the person's to press */
    click_rect(media_scene_part(2));
    MCHECK(heard_one(&helper, WM_MEDIA_EV_PLAY_PAUSE, WM_MEDIA_FROM_ISLAND, -1),
           "the agent's island's play/pause");
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "From Music", "");
    pass(300);
    by_agent.track = 5;                 /* the agent starts again, later */
    by_agent.state = WM_MEDIA_PAUSED;
    media_scene_message(&helper, helper.program, "Scout", &by_agent, sizeof by_agent, -1);
    pass(300);
    by_agent.state = WM_MEDIA_PLAYING;
    media_scene_message(&helper, helper.program, "Scout", &by_agent, sizeof by_agent, -1);
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "From Music") != NULL &&
           strstr(line_with("media ", "Summary"), "hidden=another-shown") != NULL,
           "an agent's session shown over the person's: %s", said);
    heard_count = 0;
    key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
    MCHECK(heard_one(&music, WM_MEDIA_EV_NEXT, -1, -1) && !heard_one(&helper, WM_MEDIA_EV_NEXT, -1, -1),
           "the key went to the agent's program");

    /* M2: the per-app switch - refused at the start, ended within 2 s
     * when switched off while it plays */
    char key_player[NOTIFY_KEY_SIZE], key_music[NOTIFY_KEY_SIZE];
    MCHECK(notify_key(other.program, key_player) == 0 && notify_key(music.program, key_music) == 0,
           "the switches' keys");
    fresh();
    settings_set_bool(switches, NOTIFY_SECTION_APPS, key_player, false);
    MCHECK(settings_save(switches) == 0, "the switch saved");
    play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "Muted Player", "");
    pass(300);
    MCHECK(heard_one(&other, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_SWITCHED_OFF) && !media_shown(),
           "a switched-off app's session: %s", said);
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "From Music", "");
    pass(300);
    MCHECK(media_shown(), "another app's session refused: %s", said);
    settings_set_bool(switches, NOTIFY_SECTION_APPS, key_music, false);
    MCHECK(settings_save(switches) == 0, "the switch saved");
    pass(2100);
    MCHECK(!media_shown() && line_with("media", "")[0] == '\0' &&
           heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_SWITCHED_OFF),
           "switched off while playing, still there: %s", said);
    settings_remove(switches, NOTIFY_SECTION_APPS, key_player);
    settings_remove(switches, NOTIFY_SECTION_APPS, key_music);
    (void)settings_save(switches);

    /* L3: a session not shown draws nothing (no damage) */
    fresh();
    play(&music, WM_MEDIA_PAUSED, 1, 0, 200000, "Behind", "");
    pass(300);
    play(&other, WM_MEDIA_PLAYING, 1, 0, 200000, "In Front", "");
    pass(300);
    struct gfx_damage saved = desktop.display.damage;
    gfx_damage_init(&desktop.display.damage, gfx_surface_rect(screen));
    play(&music, WM_MEDIA_PAUSED, 1, 5000, 200000, "Behind, moved", "");
    send_art(&music, 1, 32);
    MCHECK(desktop.display.damage.count == 0, "a session not shown damaged %u rects",
           desktop.display.damage.count);
    desktop.display.damage = saved;

    /* L4: shared memory far past the picture is refused */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "Song", "");
    pass(300);
    heard_count = 0;
    int big = shm_create(64u * 1024u * 1024u);
    struct wm_media_art a = { .header = { WM_MEDIA_ART, 0 }, .track = 1, .width = 16,
                              .height = 16, .stride = 16 };
    if (big >= 0)
        media_scene_message(&music, music.program, NULL, &a, sizeof a, big);
    pass(300);
    MCHECK(big >= 0 && heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART),
           "64 MiB of memory for a 16 x 16 cover");

    /* L8: a handle that isn't shared memory, and memory without READ */
    heard_count = 0;
    int port = port_create();
    if (port >= 0)
        media_scene_message(&music, music.program, NULL, &a, sizeof a, port);
    pass(300);
    MCHECK(port >= 0 && heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART),
           "a port as a cover");
    heard_count = 0;
    int mine = port_create(), mem = shm_create(4096);
    int blind = -1;
    if (mine >= 0 && mem >= 0) {
        char byte = 0;
        struct port_message_info info;
        if (port_send(mine, &byte, 1, mem, RIGHT_WRITE | RIGHT_TRANSFER) == 0 &&
            port_receive(mine, &byte, 1, &info, 0) == 1)
            blind = info.handle;
    }
    MCHECK(blind >= 0, "no write-only memory to send");
    if (blind >= 0)
        media_scene_message(&music, music.program, NULL, &a, sizeof a, blind);
    pass(300);
    MCHECK(heard_one(&music, WM_MEDIA_EV_REFUSED, -1, WM_MEDIA_RULE_ART), "memory without READ");
    if (mine >= 0)
        handle_close(mine);
    if (mem >= 0)
        handle_close(mem);

    /* L8: covers copied at most 4 a second, the newest; one waiting is
     * closed when its program goes */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 3, 0, 200000, "Covers", "");
    pass(300);
    (void)send_art(&music, 1, 16);      /* copied at once (for track 1) */
    (void)send_art(&music, 2, 16);      /* waits ... */
    (void)send_art(&music, 3, 16);      /* ... and is replaced */
    MCHECK(strstr(line_with("island slot=", "kind=media"), "artwork=no") != NULL,
           "a cover copied within 250 ms: %s", said);
    pass(300);
    MCHECK(strstr(line_with("island slot=", "kind=media"), "artwork=yes") != NULL,
           "the newest cover not copied: %s", said);
    pass(300);
    (void)send_art(&music, 3, 16);
    int waiting = send_art(&music, 3, 16);
    media_client_gone(&music);
    MCHECK(waiting >= 0 && shm_size(waiting) < 0, "a waiting cover's memory outlived its program");

    /* L5: a press is for the track it began on */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 7, 83000, 214000, "Northern Lights", "The Quiet Hours");
    pass(300);
    open_it();
    heard_count = 0;
    struct gfx_rect next = media_scene_part(4);
    pointer(next.x + 4, next.y + 4, BUTTON_LEFT, BUTTON_LEFT);
    play(&music, WM_MEDIA_PLAYING, 8, 0, 200000, "Second Song", "The Quiet Hours");
    pass(300);
    pointer(next.x + 4, next.y + 4, 0, BUTTON_LEFT);
    MCHECK(heard_count == 0, "a press begun on one track pressed the next");
    struct gfx_rect line = media_scene_part(5);
    pointer(line.x + line.w / 4, line.y + line.h / 2, BUTTON_LEFT, BUTTON_LEFT);
    play(&music, WM_MEDIA_PLAYING, 9, 0, 200000, "Third Song", "The Quiet Hours");
    pass(300);
    pointer(line.x + line.w / 2, line.y + line.h / 2, 0, BUTTON_LEFT);
    MCHECK(heard_seek(&music) == UINT32_MAX, "a seek begun on one track moved the next");

    /* L6: a double-click spans one session, not two: a click on Music's
     * island, then Notes's shown, a click on it - Notes stays behind */
    struct window *notes = NULL, *front = NULL;
    int notepad = app_index_of("notepad");
    for (int k = 0; k < stack_count; k++)
        if (strcmp(stack[k]->title, "Notes") == 0)
            notes = stack[k];
    for (int k = 0; k < stack_count && front == NULL; k++)
        if (stack[k] != notes && !stack[k]->minimized)
            front = stack[k];
    MCHECK(notes != NULL && front != NULL && notepad >= 0, "the scene's windows");
    if (notes != NULL && front != NULL && notepad >= 0) {
        struct window *was_top = stack[stack_count - 1];
        int was_app = notes->app;
        notes->app = notepad;
        window_activate(front);
        struct client notepad_client = { .used = true, .pid = 403, .program = "bin:notepad" };
        fresh();
        play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "From Music", "");
        pass(300);
        struct gfx_rect r = media_scene_part(0);
        click(r.x + 60, r.y + r.h / 2);
        play(&notepad_client, WM_MEDIA_PLAYING, 1, 0, 60000, "Dictation", "");
        pass(10);
        MCHECK(strstr(line_with("island slot=", "kind=media"), "Dictation") != NULL,
               "Notes's session not shown: %s", said);
        r = media_scene_part(0);
        click(r.x + 60, r.y + r.h / 2);
        pass(10);
        MCHECK(stack[stack_count - 1] == front,
               "a click on each of two sessions was a double-click");
        notes->app = was_app;
        media_client_gone(&notepad_client);
        window_activate(was_top);       /* (the later scenes' windows as they were) */
    }
    pointer(-100, -100, 0, 0);

    /* L8: a window full screen keeps it away; a media key shows it for
     * 3 s */
    fresh();
    play(&music, WM_MEDIA_PLAYING, 1, 0, 200000, "From Music", "");
    pass(300);
    struct window *top = stack_count > 0 ? stack[stack_count - 1] : NULL;
    MCHECK(top != NULL, "no window for full screen");
    if (top != NULL) {
        bool was = top->fullscreen;
        top->fullscreen = true;
        notify_islands_changed();
        pass(10);
        MCHECK(!media_shown() && strstr(line_with("media ", ""), "hidden=full-screen") != NULL,
               "shown over a full-screen window: %s", said);
        key(KEY_MEDIA_NEXT, KEY_ACTION_PRESS);
        pass(10);
        MCHECK(media_shown(), "a key didn't show it over full screen: %s", said);
        pass(3100);
        MCHECK(!media_shown(), "still over full screen after 3 s: %s", said);
        top->fullscreen = was;
        notify_islands_changed();
    }
    return failures;
}

int media_scene(struct gfx_surface *screen, const char *folder)
{
    int failures = 0;
    /* the per-app switches: the scene's own file, none switched off */
    struct settings *switches = settings_open_in(folder, NOTIFY_DOMAIN);
    MCHECK(switches != NULL, "the switches in %s", folder);
    if (switches == NULL)
        return failures;
    notify_scene_events(island_hook, switches);
    media_scene_events(hear);
    notify_scene_reset();
    micpill_scene(NULL, 0, NULL, 0);
    /* the sound flyout's programs: the scene's own, the ones before put
     * back after it (K1371) */
    static struct audio_program before[AUDIO_PROGRAMS_MAX];
    int before_count = 0;
    volume_fixed_get(&sound, before, &before_count);
    struct audio_info before_info = sound;
    sound_use(&sound_music, 1);
    failures += pictures(screen);
    failures += refusals();
    failures += behaviour();
    failures += limits(screen, switches);
    volume_use_fixed(&before_info, before, before_count);
    media_scene_reset();
    media_scene_events(NULL);
    notify_scene_events(NULL, NULL);
    settings_close(switches);
    notify_scene_reset();
    pass(10);
    return failures;
}
