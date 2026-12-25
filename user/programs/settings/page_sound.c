/*
 * page_sound.c - Sound: the output device, its volume, and a test.
 *
 * WHERE IT COMES FROM (SYS_AUDIO, abi/audio.h)
 *   AUDIO_INFO        the device (codec) name, where the sound goes
 *                     ("Speaker", "Headphones"), the volume and mute, the
 *                     format, the buffer, whether it is playing - or
 *                     -ENODEV: there is no sound device
 *   AUDIO_SET_VOLUME  the slider, 0-100
 *   AUDIO_SET_MUTE    the switch
 *   AUDIO_PLAY        the test sound
 *   AUDIO_PROGRAMS, AUDIO_PROGRAM_VOLUME
 *                     the programs making sound, each with its own
 *                     volume and mute (K116; the panel's sound popup has
 *                     the same). The kernel remembers a program's volume
 *                     by name until restart.
 * The volume lives in the KERNEL, not in a settings file: the panel's
 * volume menu (desktop/volume.c) reads and sets the same number, so the
 * two always agree - move one and the other follows within a second
 * (this page reads AUDIO_INFO once a second while shown and redraws only
 * when something changed).
 *
 * Who may change the volume is the kernel's rule (root and the person
 * logged in); anyone else gets -EPERM, which the page turns into words.
 *
 * PLAY TEST SOUND
 * The chime the desktop plays (audio_make_chime: "ding-dong", one
 * second) is made once into a buffer here and handed to AUDIO_PLAY in
 * pieces: AUDIO_PLAY never waits, it takes what fits in the driver's
 * buffer and says how much that was. work() gives it the rest every
 * FEED_MS until all is in, then waits for the device to finish playing -
 * the window keeps working all the while, the button turns into "Stop"
 * (AUDIO_STOP) and a spinner turns.
 *
 * The very first AUDIO call after boot may wait up to about 2 seconds
 * while the driver starts the hardware (abi/audio.h). The desktop's
 * panel makes that call at log-in, long before Settings can be opened.
 */
#include "settingsapp.h"
#include "app_catalog.h"

enum { ID_VOLUME = 1, ID_MUTE, ID_TEST, ID_PROGRAM, ID_PROGRAM_MUTE };

/* Rows in the Apps card: every program the kernel lists, as the panel's
 * sound flyout shows them (24 December 2026: it showed only the first 8). */
#define PROGRAMS_SHOWN ((size_t)AUDIO_PROGRAMS_MAX)

#define FEED_MS      50             /* between two AUDIO_PLAY while playing */
#define VOLUME_STEP  1              /* the sliders' step, per cent          */

static struct audio_info info;
static int info_error;              /* 0, or why AUDIO_INFO failed          */

/* The test sound: the chime, and how much of it the driver has taken. */
static int16_t chime[AUDIO_CHIME_FRAMES * AUDIO_CHANNELS];
static size_t chime_bytes;          /* 0 until made                         */
static size_t fed;                  /* bytes handed to AUDIO_PLAY so far    */
static bool playing;

static struct audio_program programs[PROGRAMS_SHOWN];
static size_t program_count;

/* The installed apps, for the programs' names and icons: the flyout's
 * (app_catalog_program_name; K681). */
static struct app_catalog catalog;
static bool catalog_ready;

/* The selftest's programs, or NULL (sound_test_programs). */
static const struct audio_program *test_list;
static size_t test_count;

void sound_test_programs(const struct audio_program *list, size_t count)
{
    test_list = list;
    test_count = list != NULL ? count : 0;
}

/* The programs with sound streams, but not the kernel's own tests (pid
 * 0): the same list as the panel's flyout. */
static void read_programs(void)
{
    if (!catalog_ready) {
        app_catalog_init(&catalog);
        catalog_ready = true;
    }
    app_catalog_refresh(&catalog);          /* cheap when nothing changed */
    static struct audio_program all[AUDIO_PROGRAMS_MAX];
    long n;
    if (test_list != NULL) {
        n = test_count < AUDIO_PROGRAMS_MAX ? (long)test_count : (long)AUDIO_PROGRAMS_MAX;
        memcpy(all, test_list, (size_t)n * sizeof all[0]);
    } else {
        n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    }
    program_count = 0;
    for (long i = 0; i < n && i < (long)AUDIO_PROGRAMS_MAX; i++) {
        if (all[i].pid == 0)
            continue;
        programs[program_count] = all[i];
        programs[program_count].name[sizeof programs[0].name - 1] = '\0';
        program_count++;
    }
}

static void read_info(void)
{
    read_programs();
    if (test_list != NULL) {                /* the selftest's own device */
        memset(&info, 0, sizeof info);
        strlcpy(info.name, "Test sound device", sizeof info.name);
        info.volume = 50;
        info_error = 0;
    } else {
        info_error = audio_info(&info);
    }
    if (info_error < 0)
        memset(&info, 0, sizeof info);
    info.name[sizeof info.name - 1] = '\0';
    info.output[sizeof info.output - 1] = '\0';
}

static bool have_device(void)
{
    return info_error == 0;
}

static void enter(void)
{
    read_info();
}

static bool tick(void)
{
    struct audio_info before = info;
    int before_error = info_error;
    struct audio_program before_programs[PROGRAMS_SHOWN];
    size_t before_count = program_count;
    memcpy(before_programs, programs, sizeof programs);
    read_info();
    if (before_count != program_count)
        return true;
    for (size_t i = 0; i < program_count; i++)
        if (before_programs[i].pid != programs[i].pid ||
            before_programs[i].volume != programs[i].volume ||
            before_programs[i].flags != programs[i].flags)
            return true;
    /* played_bytes grows while anything plays: it matters only while we
     * play, and then work() draws anyway. */
    return before_error != info_error || before.volume != info.volume ||
           before.flags != info.flags || strcmp(before.output, info.output) != 0 ||
           strcmp(before.name, info.name) != 0;
}

/* The kernel's answer to a change, as a toast when it is "no". */
static void complain(int err, const char *what)
{
    if (err == -EPERM)
        app_toast(true, "Only the person logged in (or root) may change the %s.", what);
    else if (err == -ENODEV)
        app_toast(true, "There is no sound device.");
    else
        app_toast(true, "The %s could not be changed: %s.", what, error_name(err));
}

static void set_volume(int32_t volume)
{
    if (volume < 0)
        volume = 0;
    if (volume > (int32_t)AUDIO_VOLUME_MAX)
        volume = AUDIO_VOLUME_MAX;
    if ((uint32_t)volume == info.volume)
        return;
    int err = audio_set_volume((unsigned)volume);
    if (err < 0) {
        complain(err, "volume");
        return;
    }
    read_info();
}

static void set_program_volume(size_t i, int32_t volume, bool muted)
{
    if (volume < 0)
        volume = 0;
    if (volume > (int32_t)AUDIO_VOLUME_MAX)
        volume = AUDIO_VOLUME_MAX;
    bool was_muted = (programs[i].flags & AUDIO_PROGRAM_MUTED) != 0;
    if ((uint32_t)volume == programs[i].volume && muted == was_muted)
        return;
    int err = audio_program_volume(programs[i].pid, (unsigned)volume, muted);
    const char *icon;
    if (err == -ESRCH)
        app_toast(true, "%s has stopped making sound.",
                  app_catalog_program_name(&catalog, programs[i].name, &icon));
    else if (err < 0)
        complain(err, "program's volume");
    read_info();
}

/* ---- the test sound ---- */

static void stop_test(void)
{
    if (playing) {
        int err = audio_stop();
        if (err < 0)
            app_toast(true, "The sound could not be stopped: %s.", error_name(err));
    }
    playing = false;
}

static void start_test(void)
{
    if (!have_device() || playing)
        return;
    if (chime_bytes == 0)
        chime_bytes = audio_make_chime(chime, AUDIO_CHIME_FRAMES) * AUDIO_FRAME_BYTES;
    if (chime_bytes == 0) {
        app_toast(true, "The test sound could not be made.");
        return;
    }
    fed = 0;
    playing = true;
    if (info.flags & AUDIO_FLAG_MUTED)
        app_toast(false, "Sound is muted: the test plays silently until you unmute.");
    app_work_soon();
}

/* One step: hand the driver what fits; when all is in, wait for it to be
 * played (the queue empties), checking every FEED_MS. */
static uint64_t work(uint64_t now)
{
    if (!playing)
        return UINT64_MAX;
    if (fed < chime_bytes) {
        long taken = audio_play((const uint8_t *)chime + fed, chime_bytes - fed);
        if (taken < 0) {
            playing = false;
            app_toast(true, "The test sound could not be played: %s.", error_name((int)taken));
            return UINT64_MAX;
        }
        fed += (size_t)taken;
    } else {
        struct audio_info now_info;
        if (audio_info(&now_info) < 0 || now_info.queued_bytes == 0) {
            playing = false;
            read_info();
            return UINT64_MAX;
        }
    }
    return now + FEED_MS;
}

/* ---- the view ---- */

static void view_no_device(kui_ui *ui)
{
    part_hero(ui, ICON_SOUND, "No sound device",
              info_error == -ENODEV ? "Kovalen found nothing it can play sound on"
                                    : "The sound device can't be asked", DOT_GREY);
    char text[320];
    if (info_error == -ENODEV)
        snprintf(text, sizeof text,
                 "Kovalen plays sound through Intel High Definition Audio (HDA): most "
                 "computers since 2004 have it. None was found, or it has no output Kovalen "
                 "can use. In a virtual machine, add a sound card of the 'Intel HDA' kind "
                 "(QEMU: -device intel-hda -device hda-duplex).");
    else
        snprintf(text, sizeof text, "SYS_AUDIO answered %s.", error_name(info_error));
    part_note(ui, text);
}

static void view(kui_ui *ui)
{
    if (!have_device()) {
        view_no_device(ui);
        return;
    }

    bool muted = (info.flags & AUDIO_FLAG_MUTED) != 0;
    char line[128];
    if (muted)
        snprintf(line, sizeof line, "%s, muted", info.output[0] ? info.output : "Output");
    else
        snprintf(line, sizeof line, "%s, volume %u %%",
                 info.output[0] ? info.output : "Output", info.volume);
    part_hero(ui, ICON_SOUND, info.name[0] ? info.name : "Sound device", line,
              muted ? DOT_WARNING : DOT_GOOD);

    /* Output: volume, mute and the test. */
    part_heading(ui, "Output");
    part_card_open(ui, "output");
    char value[16];
    snprintf(value, sizeof value, "%u %%", info.volume);
    part_slider(ui, "Volume", value, ID_VOLUME, (int32_t)info.volume, 0,
                (int32_t)AUDIO_VOLUME_MAX, VOLUME_STEP, true);
    part_line(ui);
    part_switch(ui, "Mute", "Silence everything; the volume is kept for later", ID_MUTE, muted,
                true);
    part_line(ui);
    part_row_open(ui, "Play Test Sound", playing ? "Playing the chime..."
                                                 : "The desktop's chime, about one second");
    if (playing)
        kui_spinner(ui, .key = kui_key("busy"), .name = "Playing");
    kui_button(ui, playing ? "Stop" : "Play", .key = kui_key("ctl"), .msg = PM(ID_TEST));
    part_close(ui);
    part_close(ui);
    part_note(ui, "The panel's speaker icon shows and sets the same volume. Sound from "
                  "several programs plays at once, mixed.");

    /* Apps: each one's own volume (the panel's flyout has the same list,
     * under "Apps"). */
    part_heading(ui, "Apps");
    if (program_count == 0) {
        part_note(ui, "No apps are making sound right now.");
    } else {
        part_card_open(ui, "programs");
        for (size_t i = 0; i < program_count; i++) {
            const struct audio_program *pr = &programs[i];
            bool pm = (pr->flags & AUDIO_PROGRAM_MUTED) != 0;
            if (i > 0)
                part_line(ui);
            char name[64], detail[48], slider_name[80];
            /* The flyout's name and icon ("Music", not "music"; K681). */
            const char *icon = NULL;
            snprintf(name, sizeof name, "%s",
                     pr->name[0] ? app_catalog_program_name(&catalog, pr->name, &icon)
                                 : "A program");
            const struct app_icon *picture = app_icon_get(&catalog, icon != NULL ? icon : "app");
            int32_t px = kui_px(ui, 16);
            const struct gfx_surface *shown = px <= 16 ? &picture->small
                                            : px <= 32 ? &picture->medium : &picture->large;
            bool on = (pr->flags & AUDIO_PROGRAM_PLAYING) != 0;
            snprintf(detail, sizeof detail, "%s", pm ? (on ? "Muted, playing" : "Muted, paused")
                                                     : (on ? "Playing" : "Paused"));
            snprintf(slider_name, sizeof slider_name, "%s volume", name);
            part_row_open_picture(ui, name, detail, shown, (uint64_t)(uintptr_t)shown);
            kui_slider(ui, .key = kui_key("ctl"), .name = slider_name,
                       .value = (int32_t)pr->volume,
                       .min = 0, .max = (int32_t)AUDIO_VOLUME_MAX, .step = VOLUME_STEP,
                       .msg = PMC(ID_PROGRAM, (int)i), .width = KUI_FIXED(180),
                       .flags = pm ? KUI_DISABLED : 0);
            kui_switch(ui, "", .key = kui_key("mute"), .name = "Sound on", .checked = !pm,
                       .msg = PMC(ID_PROGRAM_MUTE, (int)i));
            part_close(ui);
        }
        part_close(ui);
        part_note(ui, "The switch turns one program's sound off. A program's volume is "
                      "remembered by its name until the computer restarts.");
    }

    /* The device. */
    part_heading(ui, "Device");
    char format[48], volume_kind[48], played[48], buffer[24];
    snprintf(format, sizeof format, "%u Hz, %u-bit, %s", info.sample_rate, info.bits,
             info.channels == 2 ? "stereo" : info.channels == 1 ? "mono" : "several channels");
    if (info.flags & AUDIO_FLAG_HW_VOLUME)
        snprintf(volume_kind, sizeof volume_kind, "The amplifier's (%u steps)", info.volume_steps);
    else
        strlcpy(volume_kind, "Samples scaled by the kernel", sizeof volume_kind);
    uint64_t bytes_per_second = (uint64_t)AUDIO_SAMPLE_RATE * AUDIO_FRAME_BYTES;
    format_duration(info.played_bytes * 1000 / bytes_per_second, played, sizeof played);
    format_size(info.buffer_bytes, buffer, sizeof buffer);
    const char *const labels[] = { "Output device", "Plays through", "Format",
                                   "Volume control", "Buffer", "Played since start-up" };
    const char *const values[] = { info.name[0] ? info.name : "Unknown",
                                   info.output[0] ? info.output : "Unknown",
                                   format, volume_kind, buffer, played };
    part_table(ui, "device", labels, values, 6);
    part_note(ui, (info.flags & AUDIO_FLAG_HEADPHONES)
                      ? "Headphones are plugged in, so the speakers are off."
                      : "When headphones are plugged in (and the jack can tell), the "
                        "speakers go quiet by themselves.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_VOLUME:
        if (have_device())
            set_volume((int32_t)m->value);
        break;
    case ID_MUTE:
        if ((m->value != 0) != ((info.flags & AUDIO_FLAG_MUTED) != 0)) {
            int err = audio_set_mute(m->value != 0);
            if (err < 0)
                complain(err, "sound");
            read_info();
        }
        break;
    case ID_TEST:
        if (playing)
            stop_test();
        else
            start_test();
        break;
    case ID_PROGRAM:
        if (choice >= 0 && (size_t)choice < program_count)
            set_program_volume((size_t)choice, (int32_t)m->value,
                               (programs[choice].flags & AUDIO_PROGRAM_MUTED) != 0);
        break;
    case ID_PROGRAM_MUTE:
        if (choice >= 0 && (size_t)choice < program_count)
            set_program_volume((size_t)choice, (int32_t)programs[choice].volume,
                               m->value == 0);
        break;
    default:
        break;
    }
}

const struct page page_sound = {
    .name = "Sound",
    .key = "sound",
    .keywords = "Volume|Loudness=Volume|Mute|Silence=Mute|Play Test Sound|"
                "Test sound=Play Test Sound|Chime=Play Test Sound|Speaker=Output|"
                "Headphones=Device|Output device|Audio=Output|Plays through|Format|"
                "Apps|App volume=Apps|Program volume=Apps|Programs=Apps",
    .icon = ICON_SOUND,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,
};
