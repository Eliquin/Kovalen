/*
 * selftest.c - `recorder --selftest`: everything the Recorder does,
 * without a window and without a microphone.
 *
 * A fake microphone (fake_*) plays the kernel's part: it refuses until
 * "the person" allows, then hands out a 1 kHz tone in 100 ms reads, and
 * can end the stream the ways the kernel does (-ECANCELED: stopped from
 * the indicator; -EIO: the microphone failed). A fake speaker takes what
 * is played and says how much was heard. With them the self-test
 * records, pauses, stops, saves (a real file in TEST_DIR, read back with
 * the strict WAV reader), plays, seeks, renames and deletes, and checks
 * every refusal's words.
 *
 * Then the window (kui_app_*, headless): an agent can't press Record,
 * Rename or Delete (KUI_PERSON_ONLY) but can press Play; the person can.
 * And the golden pictures (golden.h): ready with a list at 100% and 150%,
 * light, high contrast, and recording. Exit code: the failed checks.
 */
#include "recorder.h"
#include "golden.h"
#include "gfx/system.h"

#define TEST_DIR "/tmp/recorder-selftest"

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)
#define CHECK_STR(got, want) do {                                               \
    checks++;                                                                   \
    if (strcmp((got), (want)) != 0) {                                           \
        failures++;                                                             \
        printf("FAIL %s:%d: \"%s\", expected \"%s\"\n", __FILE__, __LINE__,     \
               (got), (want));                                                  \
    }                                                                           \
} while (0)

/* ------------------------------------------------------------ the fakes -- */

static struct fake {
    unsigned access;            /* AUDIO_MIC_ACCESS_*                        */
    int  open_error;            /* capture_open's error when allowed (0: ok) */
    int  asks;
    int  open;                  /* capture handles open                      */
    int  reads_ready;           /* 100 ms reads the "hardware" has ready     */
    int  end_with;              /* the read's error once ready runs out      */
    uint64_t phase;
    /* the speaker */
    int  play_open;
    uint32_t play_channels, play_rate;
    uint64_t play_given;        /* frames given to the stream                */
    uint64_t play_heard;        /* frames "heard" (the test moves it)        */
    uint64_t play_room;         /* frames the stream holds unheard           */
} fake;

static int fake_capture_open(void *user)
{
    (void)user;
    if (fake.access != AUDIO_MIC_ACCESS_ALLOWED)
        return -EACCES;
    if (fake.open_error != 0)
        return fake.open_error;
    fake.open++;
    return 40;
}

static long fake_capture_read(void *user, int h, int16_t *out, size_t frames)
{
    (void)user;
    if (h != 40 || frames != RECORDER_READ_FRAMES)
        return -EBADF;
    if (fake.reads_ready == 0)
        return fake.end_with;
    fake.reads_ready--;
    /* a 1 kHz square wave at 48 kHz, +-8000 (only its length is checked) */
    for (size_t i = 0; i < frames; i++)
        out[i] = (int16_t)((fake.phase + i) % 48 < 24 ? 8000 : -8000);
    fake.phase += frames;
    return (long)frames;
}

static int fake_capture_peak(void *user, int h)
{
    (void)user;
    (void)h;
    return 8000;
}

static void fake_capture_close(void *user, int h)
{
    (void)user;
    if (h == 40)
        fake.open--;
}

static int fake_mic_info(void *user, struct audio_mic_info *out)
{
    (void)user;
    memset(out, 0, sizeof *out);
    out->access = fake.access;
    strlcpy(out->rule, fake.access == AUDIO_MIC_ACCESS_DENIED
                           ? "the person said no for app:recorder"
                           : "the person decides for app:recorder", sizeof out->rule);
    return 0;
}

static int fake_mic_ask(void *user)
{
    (void)user;
    fake.asks++;
    if (fake.access == AUDIO_MIC_ACCESS_NOT_ASKED)
        fake.access = AUDIO_MIC_ACCESS_ASKING;
    return 0;
}

static int fake_play_open(void *user, uint32_t channels, uint32_t rate)
{
    (void)user;
    fake.play_open++;
    fake.play_channels = channels;
    fake.play_rate = rate;
    fake.play_given = fake.play_heard = 0;
    return 50;
}

static long fake_play_write(void *user, int h, const int16_t *samples, size_t frames,
                            uint32_t channels)
{
    (void)user;
    (void)samples;
    if (h != 50 || channels != fake.play_channels)
        return -EBADF;
    uint64_t room = fake.play_room - (fake.play_given - fake.play_heard);
    size_t n = frames < room ? frames : (size_t)room;
    fake.play_given += n;
    return (long)n;
}

static int fake_play_position(void *user, int h, uint64_t *frames)
{
    (void)user;
    if (h != 50)
        return -EBADF;
    if (fake.play_heard > fake.play_given)
        fake.play_heard = fake.play_given;
    *frames = fake.play_heard;
    return 0;
}

static void fake_play_close(void *user, int h)
{
    (void)user;
    if (h == 50)
        fake.play_open--;
}

static const struct rec_io fake_io = {
    .capture_open = fake_capture_open,
    .capture_read = fake_capture_read,
    .capture_peak = fake_capture_peak,
    .capture_close = fake_capture_close,
    .mic_info = fake_mic_info,
    .mic_ask = fake_mic_ask,
    .play_open = fake_play_open,
    .play_write = fake_play_write,
    .play_position = fake_play_position,
    .play_close = fake_play_close,
};

static void fake_reset(void)
{
    memset(&fake, 0, sizeof fake);
    fake.access = AUDIO_MIC_ACCESS_ALLOWED;
    fake.end_with = 0;
    fake.play_room = RECORDER_RATE;
}

/* ------------------------------------------------------------- helpers -- */

static void clean_dir(void)
{
    int dir = file_open(TEST_DIR, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    char names[64][FILE_NAME_MAX];
    int n = 0;
    struct file_entry e;
    while (n < 64 && dir_read(dir, &e) == 1)
        if (e.type == FILE_TYPE_FILE)
            strlcpy(names[n++], e.name, sizeof names[0]);
    handle_close(dir);
    for (int i = 0; i < n; i++) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", TEST_DIR, names[i]);
        (void)file_delete(path);
    }
}

/* The file's frames per the strict reader, or -1 (and its channels). */
static long wav_frames_of(const char *path, unsigned *channels, unsigned *rate)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return -1;
    static uint8_t buffer[4 * 1024 * 1024];
    long got = file_read(h, buffer, sizeof buffer);
    handle_close(h);
    if (got <= 0)
        return -1;
    struct wav_info w;
    if (wav_parse(buffer, (size_t)got, &w) != WAV_OK)
        return -1;
    *channels = w.channels;
    *rate = w.rate;
    return (long)w.frames;
}

static bool has_text(const char *text, const char *part)
{
    return strstr(text, part) != NULL;
}

/* ------------------------------------------------------------ the model -- */

static void test_words(void)
{
    CHECK(rec_name_ok("Recording 1"));
    CHECK(rec_name_ok("Interview - part 2"));
    CHECK(!rec_name_ok(""));
    CHECK(!rec_name_ok(" lead"));
    CHECK(!rec_name_ok("trail "));
    CHECK(!rec_name_ok("a/b"));
    CHECK(!rec_name_ok("a\\b"));
    CHECK(!rec_name_ok(".."));
    CHECK(!rec_name_ok("."));
    CHECK(!rec_name_ok("tab\there"));
    char long_name[80];
    memset(long_name, 'x', 64);
    long_name[64] = '\0';
    CHECK(!rec_name_ok(long_name));
    long_name[63] = '\0';
    CHECK(rec_name_ok(long_name));
    char t[24];
    rec_time_text(0, 48000, true, t, sizeof t);
    CHECK_STR(t, "00:00.0");
    rec_time_text(48000 * 75 + 24000, 48000, true, t, sizeof t);
    CHECK_STR(t, "01:15.5");
    rec_time_text(48000 * 75 + 24000, 48000, false, t, sizeof t);
    CHECK_STR(t, "01:15");
    rec_time_text(48000ull * 3725, 48000, true, t, sizeof t);
    CHECK_STR(t, "1:02:05");
    rec_time_text(100, 0, true, t, sizeof t);
    CHECK_STR(t, "00:00.0");
}

/* Ticks of the model: each gives the fake `reads` 100 ms reads. */
static void run_ticks(struct recorder *r, int ticks, int reads, uint64_t *now)
{
    for (int i = 0; i < ticks; i++) {
        fake.reads_ready += reads;
        *now += RECORDER_TICK_MS;
        rec_tick(r, *now);
    }
}

static void test_record_save_play(void)
{
    static struct recorder r;
    fake_reset();
    fake.access = AUDIO_MIC_ACCESS_NOT_ASKED;
    int made = dir_create(TEST_DIR);
    CHECK(made == 0 || made == -EEXIST);
    clean_dir();
    rec_init(&r, &fake_io, TEST_DIR);
    CHECK(r.count == 0 && r.folder[0] != '\0');
    uint64_t now = 1000;

    /* Not asked yet: the app asks, and waits for the answer. */
    CHECK(rec_record(&r, now) == 0);
    CHECK(r.state == REC_ASKING && fake.asks == 1 && fake.open == 0);
    run_ticks(&r, 10, 0, &now);                     /* 0.5 s: no answer yet */
    CHECK(r.state == REC_ASKING);
    fake.access = AUDIO_MIC_ACCESS_ALLOWED;         /* the person said yes */
    run_ticks(&r, 20, 0, &now);
    CHECK(r.state == REC_RECORDING && fake.open == 1);

    /* 2 s recorded, the meter moving */
    run_ticks(&r, 10, 2, &now);
    CHECK(r.take.frames == 2u * RECORDER_RATE);
    CHECK(r.peak == 8000);
    /* Paused: the stream stays open, what comes is dropped */
    rec_pause(&r);
    run_ticks(&r, 5, 2, &now);
    CHECK(r.state == REC_PAUSED && r.take.frames == 2u * RECORDER_RATE && fake.open == 1);
    CHECK(r.peak == 0);
    CHECK(rec_record(&r, now) == 0 && r.state == REC_RECORDING);
    run_ticks(&r, 5, 1, &now);
    CHECK(r.take.frames == 25u * RECORDER_RATE / 10);

    /* Stop: saved as Recording 1, chosen, the stream closed */
    CHECK(rec_stop(&r) == 0);
    CHECK(r.state == REC_IDLE && fake.open == 0 && r.capture == -1);
    CHECK(r.count == 1 && r.chosen == 0);
    CHECK_STR(r.items[0].name, "Recording 1");
    CHECK_STR(r.sound.name, "Recording 1");
    CHECK(r.sound.frames == 25u * RECORDER_RATE / 10 && r.sound.channels == 1);
    unsigned ch = 0, rate = 0;
    CHECK(wav_frames_of(TEST_DIR "/Recording 1.wav", &ch, &rate) == 25 * RECORDER_RATE / 10);
    CHECK(ch == 1 && rate == RECORDER_RATE);
    CHECK(r.items[0].seconds == 2);
    CHECK(r.notice[0] == '\0');

    /* A second take is Recording 2; both listed */
    CHECK(rec_record(&r, now) == 0 && r.state == REC_RECORDING);
    run_ticks(&r, 3, 1, &now);
    CHECK(rec_stop(&r) == 0);
    CHECK(r.count == 2);
    CHECK_STR(r.sound.name, "Recording 2");
    CHECK(r.sound.frames == 3u * RECORDER_READ_FRAMES);

    /* Play Recording 1 from the list: the speaker is fed ahead, the
     * position follows what was heard, and the end stops it. */
    int one = strcmp(r.items[0].name, "Recording 1") == 0 ? 0 : 1;
    CHECK(rec_choose(&r, one) == 0 && r.chosen == one);
    CHECK(r.sound.frames == 25u * RECORDER_RATE / 10);
    CHECK(rec_play(&r) == 0 && r.playing && fake.play_open == 1);
    CHECK(fake.play_channels == 1 && fake.play_rate == RECORDER_RATE);
    CHECK(fake.play_given > 0 && fake.play_given <= RECORDER_RATE);
    uint64_t ahead = fake.play_given;
    CHECK(ahead >= RECORDER_RATE / 4 && ahead < RECORDER_RATE / 2);  /* 250 ms queued */
    fake.play_heard = 4800;                         /* 100 ms heard */
    rec_tick(&r, now += 50);
    CHECK(r.position == 4800);
    CHECK(fake.play_given == ahead + 4800);         /* topped up to 250 ms ahead */
    /* Pause keeps the place; Play goes on from it */
    CHECK(rec_play(&r) == 0 && !r.playing && fake.play_open == 0);
    CHECK(r.position == 4800);
    CHECK(rec_play(&r) == 0 && r.playing);
    CHECK(r.play_from == 4800);
    /* Seeking while playing starts again from there */
    rec_seek(&r, 2 * RECORDER_RATE);
    CHECK(r.playing && r.play_from == 2u * RECORDER_RATE && fake.play_open == 1);
    /* To the end: it has finished */
    rec_seek(&r, 99u * RECORDER_RATE);
    CHECK(!r.playing && r.position == 0 && fake.play_open == 0);
    rec_seek(&r, 2 * RECORDER_RATE);               /* not playing: only moves */
    CHECK(!r.playing && r.position == 2u * RECORDER_RATE);
    CHECK(rec_play(&r) == 0 && r.playing && r.play_from == 2u * RECORDER_RATE);
    for (int i = 0; i < 40 && r.playing; i++) {
        fake.play_heard += RECORDER_RATE / 10;
        rec_tick(&r, now += 50);
    }
    CHECK(!r.playing && r.position == 0 && fake.play_open == 0);
    /* Nothing plays while recording */
    CHECK(rec_record(&r, now) == 0);
    CHECK(rec_play(&r) == -EINVAL);
    run_ticks(&r, 1, 1, &now);
    CHECK(rec_stop(&r) == 0 && r.count == 3);

    /* Rename: the file moves; bad names and taken names are refused */
    int i1 = -1;
    for (int i = 0; i < r.count; i++)
        if (strcmp(r.items[i].name, "Recording 1") == 0)
            i1 = i;
    CHECK(i1 >= 0);
    CHECK(rec_rename(&r, i1, "a/b") == -EINVAL);
    CHECK(has_text(r.notice, "can't be a recording's name"));
    CHECK(rec_rename(&r, i1, "Recording 2") == -EEXIST);
    CHECK(has_text(r.notice, "already"));
    CHECK(rec_rename(&r, i1, "Interview") == 0);
    struct file_info info;
    CHECK(file_stat(TEST_DIR "/Interview.wav", &info) == 0);
    CHECK(file_stat(TEST_DIR "/Recording 1.wav", &info) == -ENOENT);
    CHECK(r.chosen >= 0 && strcmp(r.items[r.chosen].name, "Interview") == 0);
    CHECK(rec_rename(&r, 99, "x") == -EINVAL);

    /* Delete: the file goes, and the list with it */
    CHECK(rec_choose(&r, r.chosen) == 0);
    CHECK(rec_delete(&r, r.chosen) == 0);
    CHECK(file_stat(TEST_DIR "/Interview.wav", &info) == -ENOENT);
    CHECK(r.count == 2 && r.chosen == -1 && r.sound.frames == 0);
    CHECK(rec_delete(&r, -1) == -EINVAL);

    /* A next take is one past the highest number: Recording 4 */
    CHECK(rec_record(&r, now) == 0);
    run_ticks(&r, 1, 1, &now);
    CHECK(rec_stop(&r) == 0);
    CHECK_STR(r.sound.name, "Recording 4");

    /* Stop with nothing recorded: nothing saved */
    int before = r.count;
    CHECK(rec_record(&r, now) == 0);
    CHECK(rec_stop(&r) == 0 && r.count == before);
    rec_free(&r);
    clean_dir();
}

static void test_refusals_and_failures(void)
{
    static struct recorder r;
    fake_reset();
    rec_init(&r, &fake_io, "");
    uint64_t now = 5000;

    /* Denied: the kernel's rule, word for word, and where to change it */
    fake.access = AUDIO_MIC_ACCESS_DENIED;
    CHECK(rec_record(&r, now) == -EACCES);
    CHECK(r.state == REC_IDLE && fake.asks == 0);
    CHECK(r.notice_error && has_text(r.notice, "the person said no for app:recorder"));
    CHECK(has_text(r.notice, "Settings > Privacy & Security > Microphone"));
    /* Asked, then the person says no in the system's window */
    fake.access = AUDIO_MIC_ACCESS_NOT_ASKED;
    CHECK(rec_record(&r, now) == 0 && r.state == REC_ASKING);
    fake.access = AUDIO_MIC_ACCESS_DENIED;
    run_ticks(&r, 30, 0, &now);
    CHECK(r.state == REC_IDLE && has_text(r.notice, "may not use the microphone"));
    /* Stop while waiting for the answer: back to ready, nothing saved */
    fake.access = AUDIO_MIC_ACCESS_NOT_ASKED;
    CHECK(rec_record(&r, now) == 0 && r.state == REC_ASKING);
    CHECK(rec_stop(&r) == 0 && r.state == REC_IDLE && r.sound.frames == 0);

    /* No microphone; a broken one */
    fake.access = AUDIO_MIC_ACCESS_ALLOWED;
    fake.open_error = -ENODEV;
    CHECK(rec_record(&r, now) == -ENODEV);
    CHECK(has_text(r.notice, "no microphone"));
    fake.open_error = -EIO;
    CHECK(rec_record(&r, now) == -EIO);
    CHECK(has_text(r.notice, "failed"));
    fake.open_error = 0;

    /* Stopped from the indicator mid-recording: what came is kept */
    CHECK(rec_record(&r, now) == 0 && r.state == REC_RECORDING);
    fake.end_with = -ECANCELED;
    run_ticks(&r, 1, 3, &now);
    CHECK(r.state == REC_IDLE && fake.open == 0);
    CHECK(r.sound.frames == 3u * RECORDER_READ_FRAMES);
    CHECK(!r.notice_error && has_text(r.notice, "indicator"));
    /* The microphone failed mid-recording */
    fake.end_with = 0;
    CHECK(rec_record(&r, now) == 0);
    run_ticks(&r, 1, 2, &now);
    fake.end_with = -EIO;
    run_ticks(&r, 1, 0, &now);
    CHECK(r.state == REC_IDLE && r.notice_error && has_text(r.notice, "stopped"));
    CHECK(r.sound.frames == 2u * RECORDER_READ_FRAMES);
    fake.end_with = 0;
    /* Without a folder the take waits for Save as */
    CHECK(r.sound.path[0] == '\0' && r.count == 0);

    /* A file that is no WAV: refused with the reader's words */
    int made = dir_create(TEST_DIR);
    CHECK(made == 0 || made == -EEXIST);
    int h = file_open(TEST_DIR "/bad.wav", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    if (h >= 0) {
        CHECK(file_write(h, "RIFF\x04\0\0\0WAVEjunk", 16) == 16);
        handle_close(h);
    }
    h = file_open(TEST_DIR "/bad.wav", FILE_READ);
    CHECK(h >= 0);
    if (h >= 0) {
        uint64_t had = r.sound.frames;
        CHECK(rec_load_file(&r, h, TEST_DIR "/bad.wav") == -EINVAL);
        handle_close(h);
        CHECK(has_text(r.notice, "bad.wav can't be played"));
        CHECK(r.sound.frames == had);               /* the old sound stays */
    }
    /* Save as writes a WAV the reader takes back whole */
    h = file_open(TEST_DIR "/copy.wav", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    if (h >= 0) {
        CHECK(rec_write_wav(&r.sound, h) == 0);
        handle_close(h);
        unsigned ch = 0, rate = 0;
        CHECK(wav_frames_of(TEST_DIR "/copy.wav", &ch, &rate) == 2 * RECORDER_READ_FRAMES);
        CHECK(ch == 1 && rate == RECORDER_RATE);
        h = file_open(TEST_DIR "/copy.wav", FILE_READ);
        CHECK(h >= 0 && rec_load_file(&r, h, TEST_DIR "/copy.wav") == 0);
        if (h >= 0)
            handle_close(h);
        CHECK_STR(r.sound.name, "copy");
        CHECK(r.sound.frames == 2u * RECORDER_READ_FRAMES);
    }
    rec_free(&r);
    clean_dir();
}

/* ------------------------------------------------------------ the window -- */

static kui_id id_of(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));    /* kui's own root */
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

static const char *const REC_BUTTON[] = { "rec", "main", "record", "controls", "rec" };
static const char *const PLAY_BUTTON[] = { "rec", "main", "player", "buttons", "play" };
static const char *const DELETE_BUTTON[] = { "rec", "main", "player", "buttons", "delete" };
static const char *const RENAME_BUTTON[] = { "rec", "main", "player", "buttons", "rename" };

static void step(kui_app *a, uint64_t now)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, now);
    kui_app_event(a, &none);
    kui_app_frame(a, 820, 520);
}

static void test_window(void)
{
    static struct recorder r;
    fake_reset();
    rec_init(&r, &fake_io, "");
    /* a sound to play, as if opened */
    r.sound.samples = calloc(RECORDER_RATE, sizeof(int16_t));
    CHECK(r.sound.samples != NULL);
    if (r.sound.samples == NULL)
        return;
    r.sound.frames = r.sound.capacity = RECORDER_RATE;
    r.sound.channels = 1;
    r.sound.rate = RECORDER_RATE;
    strlcpy(r.sound.name, "Opened", sizeof r.sound.name);
    /* a listed recording chosen, so Rename and Delete are enabled */
    r.count = 1;
    r.chosen = 0;
    strlcpy(r.items[0].name, "Opened", sizeof r.items[0].name);
    struct kui_app_def def = { .size = sizeof def, .state = &r, .user = &r, .view = rec_view,
                               .update = rec_update, .keys_msg = MSG_KEYS };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL) {
        rec_free(&r);
        return;
    }
    CHECK(kui_app_frame(a, 820, 520) == 0);
    kui_ui *ui = kui_app_ui(a);
    /* An agent: no recording, renaming or deleting; playing yes */
    CHECK(kui_act(ui, id_of(REC_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    CHECK(kui_act(ui, id_of(RENAME_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    CHECK(kui_act(ui, id_of(DELETE_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    CHECK(kui_act(ui, id_of(PLAY_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0);
    step(a, 100);
    CHECK(r.playing && r.state == REC_IDLE);
    /* The meaning tree says it is playing, and which */
    char meaning[16384];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(has_text(meaning, "Playing Opened"));
    CHECK(has_text(meaning, "for=person"));
    /* The person: Record works (playing stops first) */
    CHECK(kui_act(ui, id_of(REC_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a, 200);
    CHECK(r.state == REC_RECORDING && !r.playing && fake.open == 1);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(has_text(meaning, "Recording"));
    /* Ctrl+S stops (the Stop button's key) */
    struct kui_event key = { .size = sizeof key, .kind = KUI_EV_KEY_DOWN, .key = 's',
                             .modifiers = KUI_MOD_CTRL };
    kui_app_event(a, &key);
    step(a, 300);
    CHECK(r.state == REC_IDLE && fake.open == 0);
    /* Delete asks first; Cancel keeps it */
    r.count = 1;
    r.chosen = 0;
    step(a, 400);
    CHECK(kui_act(ui, id_of(DELETE_BUTTON, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a, 500);
    CHECK(r.deleting);
    static const char *const cancel[] = { "delete-dialog", "buttons", "cancel" };
    CHECK(kui_act(ui, id_of(cancel, 3), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a, 600);
    CHECK(!r.deleting && r.count == 1);
    kui_app_destroy(a);
    rec_free(&r);
}

/* --------------------------------------------------------- the pictures -- */

#define GOLDEN_READY          0xe48ae735b7625c2dull
#define GOLDEN_READY_LIGHT    0x1c15ea53a07d849eull
#define GOLDEN_READY_150      0x39b5d42539385cc5ull
#define GOLDEN_READY_CONTRAST 0x8d30601feccba63eull
#define GOLDEN_RECORDING      0x03125487c680c95aull

static void picture(const char *name, struct recorder *r, const struct kui_choices *c,
                    uint64_t expected)
{
    checks++;
    uint32_t scale = c != NULL ? c->scale : 100;
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, (int32_t)(820 * scale / 100), (int32_t)(520 * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = r, .user = r, .view = rec_view,
                               .update = rec_update };
    kui_app *a = NULL;
    int err = kui_app_create(&def, &a);
    if (err == 0 && c != NULL && kui_app_follow(a, c, kui_system_theme(c->dark)) < 0)
        err = -EINVAL;
    if (err == 0)
        err = kui_app_frame(a, s.width, s.height);
    if (err == 0)
        kui_paint(kui_app_ui(a), &s, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (err != 0) {
        printf("FAIL picture %s: not drawn (%s)\n", name, error_name(err));
        failures++;
    } else if (golden_check("recorder", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

static void test_pictures(void)
{
    static struct recorder r;
    fake_reset();
    rec_init(&r, &fake_io, "");
    strlcpy(r.folder, "/home/user/Recordings", sizeof r.folder);   /* shown only */
    static const struct { const char *name; uint64_t seconds; } list[] = {
        { "Recording 3", 12 }, { "Recording 2", 100 }, { "Interview", 723 },
    };
    for (int i = 0; i < 3; i++) {
        strlcpy(r.items[i].name, list[i].name, sizeof r.items[i].name);
        r.items[i].seconds = list[i].seconds;
    }
    r.count = 3;
    r.chosen = 1;
    r.sound.frames = 100u * RECORDER_RATE;
    r.sound.channels = 1;
    r.sound.rate = RECORDER_RATE;
    strlcpy(r.sound.name, "Recording 2", sizeof r.sound.name);
    r.position = 37u * RECORDER_RATE;
    picture("ready", &r, NULL, GOLDEN_READY);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    picture("ready-light", &r, &light, GOLDEN_READY_LIGHT);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    picture("ready-150", &r, &big, GOLDEN_READY_150);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    picture("ready-contrast", &r, &contrast, GOLDEN_READY_CONTRAST);
    /* Recording: 12.4 s in, the meter at a quarter */
    r.state = REC_RECORDING;
    r.take.frames = 124u * RECORDER_RATE / 10;
    r.peak = 8000;
    picture("recording", &r, NULL, GOLDEN_RECORDING);
    r.state = REC_IDLE;
    r.take.frames = 0;
    r.sound.frames = 0;                 /* no samples were given: free nothing */
    rec_free(&r);
}

int rec_selftest(void)
{
    test_words();
    test_record_save_play();
    test_refusals_and_failures();
    test_window();
    test_pictures();
    /* Nothing stays in /tmp (RAM, for every later program; the kernel's
     * test run fails a test that leaves names there, K654). */
    clean_dir();
    struct file_info info;
    int gone = dir_delete(TEST_DIR);
    CHECK(gone == 0 || gone == -ENOENT);
    CHECK(file_stat(TEST_DIR, &info) == -ENOENT);
    printf("recorder selftest: %d checks, %d failed\n", checks, failures);
    return failures > 255 ? 255 : failures;
}
