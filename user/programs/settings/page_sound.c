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

enum { ID_VOLUME = 1, ID_MUTE, ID_TEST };

#define FEED_MS      50             /* between two AUDIO_PLAY while playing */
#define VOLUME_STEP  5              /* Left / Right on the slider           */

static struct audio_info info;
static int info_error;              /* 0, or why AUDIO_INFO failed          */

/* The test sound: the chime, and how much of it the driver has taken. */
static int16_t chime[AUDIO_CHIME_FRAMES * AUDIO_CHANNELS];
static size_t chime_bytes;          /* 0 until made                         */
static size_t fed;                  /* bytes handed to AUDIO_PLAY so far    */
static bool playing;

static void read_info(void)
{
    info_error = audio_info(&info);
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
    read_info();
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
    app_redraw();
}

static void slide(int id, uint32_t permille, bool done)
{
    (void)done;
    if (id == ID_VOLUME && have_device())
        set_volume((int32_t)((permille + 5) / 10));
}

static bool key(const struct input_event *e)
{
    if (!control_focused(ID_VOLUME, 0) || !have_device() || e->action == KEY_ACTION_RELEASE)
        return false;
    int32_t volume = (int32_t)info.volume;
    switch (e->key) {
    case KEY_LEFT:  volume -= VOLUME_STEP; break;
    case KEY_RIGHT: volume += VOLUME_STEP; break;
    case KEY_HOME:  volume = 0; break;
    case KEY_END:   volume = AUDIO_VOLUME_MAX; break;
    default:        return false;
    }
    set_volume(volume);
    return true;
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
    app_redraw();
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
            app_redraw();
            return UINT64_MAX;
        }
        fed += (size_t)taken;
    } else {
        struct audio_info now_info;
        if (audio_info(&now_info) < 0 || now_info.queued_bytes == 0) {
            playing = false;
            read_info();
            app_redraw();
            return UINT64_MAX;
        }
    }
    app_animate();
    return now + FEED_MS;
}

/* ---- drawing ---- */

static int32_t draw_no_device(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    int32_t top = y;
    y = draw_hero(s, x, y, w, ICON_SOUND, "No sound device",
                  info_error == -ENODEV ? "LearnOS found nothing it can play sound on"
                                        : "The sound device can't be asked",
                  COLOR_TEXT_3);
    /* A search for "volume" lands here, on the card that says why. */
    static const char *const names[] = { "Volume", "Mute", "Play Test Sound", "Output",
                                         "Device", "Output device", "Plays through", "Format" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        anchor_add(names[i], gfx_rect_make(x, top, w, y - GAP_AFTER_CARD - top));
    char text[320];
    if (info_error == -ENODEV)
        snprintf(text, sizeof text,
                 "LearnOS plays sound through Intel High Definition Audio (HDA) - most "
                 "computers since 2004 have it. None was found, or it has no output LearnOS "
                 "can use. In a virtual machine, add a sound card of the 'Intel HDA' kind "
                 "(QEMU: -device intel-hda -device hda-duplex).");
    else
        snprintf(text, sizeof text, "SYS_AUDIO answered %s.", error_name(info_error));
    return draw_note(s, x, y, w, text);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    if (!have_device())
        return draw_no_device(s, x, y, w) - area.y;

    bool muted = (info.flags & AUDIO_FLAG_MUTED) != 0;
    char line[128];
    if (muted)
        snprintf(line, sizeof line, "%s \xC2\xB7 muted", info.output[0] ? info.output : "Output");
    else
        snprintf(line, sizeof line, "%s \xC2\xB7 volume %u %%",
                 info.output[0] ? info.output : "Output", info.volume);
    y = draw_hero(s, x, y, w, ICON_SOUND, info.name[0] ? info.name : "Sound device", line,
                  muted ? COLOR_WARNING : COLOR_GOOD);
    y += GAP_SECTION - GAP_AFTER_CARD;

    /* Output: volume and mute. */
    y = draw_heading(s, x, y, w, "Output");
    struct gfx_rect card = gfx_rect_make(x, y, w, 64 + 56);
    draw_card(s, card);
    anchor_add("Volume", gfx_rect_make(x, y, w, 64));
    gfx_draw_text(s, fonts.normal, x + CARD_PAD, y + 10, "Volume", COLOR_TEXT);
    char value[16];
    snprintf(value, sizeof value, "%u %%", info.volume);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + w - CARD_PAD - 80, y + 10, 80, 18),
                     value, GFX_ALIGN_RIGHT, muted ? COLOR_TEXT_3 : COLOR_TEXT_2);
    ui_slider(s, gfx_rect_make(x + CARD_PAD, y + 30, w - 2 * CARD_PAD, 28), ID_VOLUME,
              info.volume * 10, true);
    y += 64;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    draw_row(s, gfx_rect_make(x, y, w - 60, 56), "Mute",
             "Silence everything; the volume is kept for later", NULL);
    anchor_add("Mute", gfx_rect_make(x, y, w, 56));
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_MUTE, muted, true);
    y += 56 + GAP_AFTER_CARD;

    /* The test. */
    const char *label = playing ? "Stop" : "Play Test Sound";
    int32_t bw = button_width("Play Test Sound");
    card = gfx_rect_make(x, y, w, 60);
    draw_card(s, card);
    anchor_add("Play Test Sound", card);
    struct gfx_rect button = gfx_rect_make(x + w - CARD_PAD - bw, y + 15, bw, LOOK_BUTTON_H);
    ui_button(s, button, ID_TEST, 0, label, BUTTON_NORMAL, true);
    int32_t tx = x + CARD_PAD;
    if (playing) {
        draw_spinner(s, (float)tx + 9.0f, (float)y + 30.0f, 8.0f);
        gfx_draw_text(s, fonts.normal, tx + 26, y + 21, "Playing the chime...", COLOR_TEXT);
    } else {
        gfx_draw_text(s, fonts.normal, tx, y + 12, "Test sound", COLOR_TEXT);
        gfx_draw_text(s, fonts.small, tx, y + 31, "The desktop's chime, about one second",
                      COLOR_TEXT_3);
    }
    y += 60 + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "The panel's speaker icon shows and sets the same volume. Sound from "
                  "several programs isn't mixed: it plays one after the other.") + GAP_SECTION;

    /* The device. */
    y = draw_heading(s, x, y, w, "Device");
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
    const char *labels[] = { "Output device", "Plays through", "Format", "Volume control",
                             "Buffer", "Played since start-up" };
    const char *values[] = { info.name[0] ? info.name : "unknown",
                             info.output[0] ? info.output : "unknown",
                             format, volume_kind, buffer, played };
    y = draw_table(s, x, y, w, labels, values, 6);
    y = draw_note(s, x, y, w,
                  (info.flags & AUDIO_FLAG_HEADPHONES)
                      ? "Headphones are plugged in, so the speakers are off."
                      : "When headphones are plugged in (and the jack can tell), the "
                        "speakers go quiet by themselves.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)value;
    switch (id) {
    case ID_MUTE: {
        int err = audio_set_mute(!(info.flags & AUDIO_FLAG_MUTED));
        if (err < 0)
            complain(err, "sound");
        read_info();
        break;
    }
    case ID_TEST:
        if (playing)
            stop_test();
        else
            start_test();
        break;
    default:
        break;
    }
    app_redraw();
}

const struct page page_sound = {
    .name = "Sound",
    .key = "sound",
    .keywords = "Volume|Loudness=Volume|Mute|Silence=Mute|Play Test Sound|"
                "Test sound=Play Test Sound|Chime=Play Test Sound|Speaker=Output|"
                "Headphones=Device|Output device|Audio=Output|Plays through|Format",
    .icon = ICON_SOUND,
    .group_end = true,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .tick = tick,
    .work = work,
    .slide = slide,
};
