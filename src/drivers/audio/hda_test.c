/*
 * hda_test.c - tests for sound: choosing outputs on made-up codecs (a
 * laptop's Realtek, an HDMI-only graphics codec), the volume curve, the
 * volume rule, and - when the machine has an HD Audio device, as `make
 * test`'s QEMU does (intel-hda + hda-duplex) - the real driver: the codec
 * and its output are found, the volume reaches the codec's amplifier, and
 * samples get played. Without a device those tests check that everything
 * says -ENODEV, and the programs' tests (audiotest, volume, beep, play)
 * still run.
 */
#include "test/ktest.h"
#include "drivers/audio/hda.h"
#include "drivers/audio/audio.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/syscall_audio.h"
#include "session/session.h"
#include "sched/thread.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

/* ------------------------------------------------ made-up codecs -- */

static struct hda_codec *new_codec(void)
{
    struct hda_codec *c = kzalloc(sizeof *c);
    if (c == NULL)
        return NULL;
    for (unsigned n = 0; n < HDA_MAX_NODES; n++)
        c->widgets[n].type = 0xFF;
    c->first_nid = 0x02;
    c->last_nid = 0x24;
    return c;
}

static struct hda_widget *widget(struct hda_codec *c, unsigned nid, unsigned type, uint32_t caps)
{
    struct hda_widget *w = &c->widgets[nid];
    memset(w, 0, sizeof *w);
    w->type = (uint8_t)type;
    w->caps = (uint32_t)type << 20 | caps;
    return w;
}

static void connect(struct hda_widget *w, const uint8_t *from, unsigned count)
{
    w->caps |= HDA_WCAP_CONN_LIST;
    w->connection_count = (uint8_t)count;
    memcpy(w->connections, from, count);
}

/* A pin: config from its connectivity, device and (unused) location. */
static struct hda_widget *pin(struct hda_codec *c, unsigned nid, unsigned port, unsigned device,
                              uint32_t pin_caps)
{
    struct hda_widget *w = widget(c, nid, HDA_WIDGET_PIN, HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP);
    w->pin_caps = pin_caps;
    w->config = (uint32_t)port << 30 | (uint32_t)device << 20 | 0x10;
    w->out_amp_caps = HDA_AMP_MUTE;                 /* mute only, like Realtek pins */
    return w;
}

/* The amp of a Realtek DAC: 0x57 steps of 0.75 dB, 0 dB at the top. */
#define REALTEK_DAC_AMP  (0x57u | 0x57u << 8 | 2u << 16)

/* Like an ALC257/ALC287 in a laptop: DACs 0x02, 0x03; mixers 0x0c, 0x0d
 * (each: its DAC, or the loop-back mixer 0x0b); speaker 0x14 and headphone
 * jack 0x21 (each can take mixer 0x0c or 0x0d); a mic jack 0x19; an unused
 * pin 0x1b ("not connected"); an S/PDIF pin 0x1e on a digital DAC 0x06. */
static struct hda_codec *realtek_like(void)
{
    struct hda_codec *c = new_codec();
    if (c == NULL)
        return NULL;
    struct hda_widget *w;
    w = widget(c, 0x02, HDA_WIDGET_OUTPUT, HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP);
    w->out_amp_caps = REALTEK_DAC_AMP;
    w = widget(c, 0x03, HDA_WIDGET_OUTPUT, HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP);
    w->out_amp_caps = REALTEK_DAC_AMP;
    widget(c, 0x06, HDA_WIDGET_OUTPUT, HDA_WCAP_STEREO | HDA_WCAP_DIGITAL);
    w = widget(c, 0x0b, HDA_WIDGET_MIXER, HDA_WCAP_STEREO | HDA_WCAP_IN_AMP);
    connect(w, (const uint8_t[]){ 0x18, 0x19, 0x1a }, 3);
    w = widget(c, 0x0c, HDA_WIDGET_MIXER, HDA_WCAP_STEREO | HDA_WCAP_IN_AMP);
    w->in_amp_caps = HDA_AMP_MUTE;
    connect(w, (const uint8_t[]){ 0x02, 0x0b }, 2);
    w = widget(c, 0x0d, HDA_WIDGET_MIXER, HDA_WCAP_STEREO | HDA_WCAP_IN_AMP);
    w->in_amp_caps = HDA_AMP_MUTE;
    connect(w, (const uint8_t[]){ 0x03, 0x0b }, 2);
    w = pin(c, 0x14, HDA_PORT_FIXED, HDA_DEVICE_SPEAKER, HDA_PINCAP_OUT | HDA_PINCAP_EAPD);
    connect(w, (const uint8_t[]){ 0x0c, 0x0d }, 2);
    w = pin(c, 0x21, HDA_PORT_JACK, HDA_DEVICE_HP_OUT,
            HDA_PINCAP_OUT | HDA_PINCAP_HP_DRIVE | HDA_PINCAP_PRESENCE);
    connect(w, (const uint8_t[]){ 0x0c, 0x0d }, 2);
    w = pin(c, 0x19, HDA_PORT_JACK, 0xA /* mic in */, HDA_PINCAP_IN | HDA_PINCAP_OUT);
    connect(w, (const uint8_t[]){ 0x0c, 0x0d }, 2);
    w = pin(c, 0x1b, HDA_PORT_NONE, HDA_DEVICE_LINE_OUT, HDA_PINCAP_OUT);
    connect(w, (const uint8_t[]){ 0x0c, 0x0d }, 2);
    w = pin(c, 0x1e, HDA_PORT_JACK, HDA_DEVICE_SPDIF_OUT, HDA_PINCAP_OUT);
    w->caps |= HDA_WCAP_DIGITAL;
    connect(w, (const uint8_t[]){ 0x06 }, 1);
    widget(c, 0x18, HDA_WIDGET_PIN, 0);
    widget(c, 0x1a, HDA_WIDGET_PIN, 0);
    return c;
}

KTEST(hda_paths_prefer_the_speaker_then_the_headphones)
{
    struct hda_codec *c = realtek_like();
    KCHECK(c != NULL);
    size_t n = hda_find_paths(c);
    struct hda_path p0 = c->paths[0], p1 = c->paths[1];
    kfree(c);
    KCHECK_EQ(n, 2);                        /* not the mic, the unused pin, S/PDIF */
    KCHECK_EQ(p0.device, HDA_DEVICE_SPEAKER);
    KCHECK_EQ(p0.length, 3);
    KCHECK(p0.nodes[0] == 0x14 && p0.nodes[1] == 0x0c && p0.nodes[2] == 0x02);
    KCHECK(p0.select[0] == 0 && p0.select[1] == 0);
    KCHECK_EQ(p0.volume.nid, 0x02);         /* the DAC's amp, the one with steps */
    KCHECK(!p0.volume.input);
    KCHECK(!p0.can_sense);                  /* built in */
    KCHECK_EQ(p1.device, HDA_DEVICE_HP_OUT);
    KCHECK_EQ(p1.nodes[0], 0x21);
    KCHECK(p1.can_sense);
}

KTEST(hda_paths_prefer_a_route_with_a_volume_control)
{
    /* A second speaker pin 0x17 whose first choice is a DAC without an
     * amplifier (0x04 via selector 0x0f): the route through 0x0d / 0x03
     * (which has one) must win, so the volume works on all speakers. */
    struct hda_codec *c = realtek_like();
    KCHECK(c != NULL);
    widget(c, 0x04, HDA_WIDGET_OUTPUT, HDA_WCAP_STEREO);
    struct hda_widget *w = widget(c, 0x0f, HDA_WIDGET_SELECTOR, HDA_WCAP_STEREO);
    connect(w, (const uint8_t[]){ 0x04 }, 1);
    w = pin(c, 0x17, HDA_PORT_FIXED, HDA_DEVICE_SPEAKER, HDA_PINCAP_OUT);
    connect(w, (const uint8_t[]){ 0x0f, 0x0d }, 2);
    size_t n = hda_find_paths(c);
    struct hda_path second = c->paths[1];
    kfree(c);
    KCHECK_EQ(n, 3);
    KCHECK_EQ(second.nodes[0], 0x17);       /* both speakers before the jack */
    KCHECK_EQ(second.select[0], 1);
    KCHECK_EQ(second.nodes[2], 0x03);
    KCHECK_EQ(second.volume.nid, 0x03);
}

KTEST(hda_paths_skip_codecs_with_only_hdmi)
{
    /* Like NVIDIA's or Intel's HDMI codec: digital converters and pins. */
    struct hda_codec *c = new_codec();
    KCHECK(c != NULL);
    widget(c, 0x02, HDA_WIDGET_OUTPUT, HDA_WCAP_STEREO | HDA_WCAP_DIGITAL);
    struct hda_widget *w = pin(c, 0x04, HDA_PORT_JACK, HDA_DEVICE_DIGITAL_OUT,
                               HDA_PINCAP_OUT | HDA_PINCAP_HDMI | HDA_PINCAP_DP);
    w->caps |= HDA_WCAP_DIGITAL;
    connect(w, (const uint8_t[]){ 0x02 }, 1);
    /* Even a pin that calls itself a line out finds no analog DAC. */
    w = pin(c, 0x05, HDA_PORT_JACK, HDA_DEVICE_LINE_OUT, HDA_PINCAP_OUT);
    connect(w, (const uint8_t[]){ 0x02, 0x7F, 0x00 }, 3);   /* and bad entries */
    size_t n = hda_find_paths(c);
    kfree(c);
    KCHECK_EQ(n, 0);
}

KTEST(hda_paths_survive_loops_and_dangling_connections)
{
    struct hda_codec *c = new_codec();
    KCHECK(c != NULL);
    struct hda_widget *a = widget(c, 0x0c, HDA_WIDGET_MIXER, 0);
    struct hda_widget *b = widget(c, 0x0d, HDA_WIDGET_SELECTOR, 0);
    connect(a, (const uint8_t[]){ 0x0d, 0x30 }, 2);         /* 0x30: past the end */
    connect(b, (const uint8_t[]){ 0x0c, 0x0d }, 2);         /* a loop, and itself */
    struct hda_widget *w = pin(c, 0x14, HDA_PORT_JACK, HDA_DEVICE_LINE_OUT, HDA_PINCAP_OUT);
    connect(w, (const uint8_t[]){ 0x0c, 0x14 }, 2);
    size_t n = hda_find_paths(c);
    kfree(c);
    KCHECK_EQ(n, 0);
}

KTEST(hda_volume_maps_onto_the_amplifier_steps)
{
    KCHECK_EQ(hda_volume_to_gain(REALTEK_DAC_AMP, 100), 0x57);
    KCHECK_EQ(hda_volume_to_gain(REALTEK_DAC_AMP, 0), 0);
    /* 0.75 dB steps: 48 dB is 64 steps, so 1 % is about -47.5 dB. */
    KCHECK_EQ(hda_volume_to_gain(REALTEK_DAC_AMP, 1), 0x57 - 63);
    KCHECK_EQ(hda_volume_to_gain(REALTEK_DAC_AMP, 50), 0x57 - 32);
    unsigned last = 0;
    for (unsigned v = 0; v <= 100; v++) {
        unsigned g = hda_volume_to_gain(REALTEK_DAC_AMP, v);
        KCHECK(g >= last && g <= 0x57);
        last = g;
    }
    /* Gain above 0 dB (offset below the top) is not used: it would clip. */
    KCHECK_EQ(hda_volume_to_gain(0x40u | 0x7Fu << 8, 100), 0x40);
    /* A fixed amp, and one that only boosts. */
    KCHECK_EQ(hda_volume_to_gain(0, 70), 0);
    KCHECK_EQ(hda_volume_to_gain(3u << 8 | 39u << 16, 100), 3);
}

KTEST(hda_codec_names)
{
    char name[48];
    hda_codec_name(0x10EC0257, name, sizeof name);
    KCHECK(strcmp(name, "Realtek ALC257") == 0);
    hda_codec_name(0x10EC0287, name, sizeof name);
    KCHECK(strcmp(name, "Realtek ALC287") == 0);
    hda_codec_name(0x1AF40022, name, sizeof name);
    KCHECK(strcmp(name, "QEMU HDA codec") == 0);
    hda_codec_name(0x10DE009F, name, sizeof name);
    KCHECK(strncmp(name, "NVIDIA HDMI", 11) == 0);
}

KTEST(audio_volume_belongs_to_the_person_logged_in)
{
    struct cred root = CRED_ROOT, user = CRED_USER;
    KCHECK(audio_may_change_volume(&root));
    if (session_user(NULL, 0, NULL)) {
        /* Skipped: someone is logged in. */
        return;
    }
    KCHECK(audio_may_change_volume(&user));         /* nobody to protect */
}

/* ------------------------------------------------ the real driver -- */

static bool have_hda(void)
{
    return pci_find_class(0x04, 0x03, 0xFF, 0) != NULL;
}

KTEST(audio_finds_the_codec_and_an_output)
{
    bool ready = audio_wait_ready(5000);
    struct audio_info info;
    int err = audio_get_info(&info);
    if (!have_hda() || !ready) {
        /* No controller - or one without a codec that can play, as QEMU's
         * intel-hda without an hda-output/-duplex/-micro. */
        KCHECK(!ready);
        KCHECK_EQ(err, -ENODEV);
        KCHECK_EQ(audio_set_volume(50), -ENODEV);
        KCHECK_EQ(audio_play("abcd", 4, false), -ENODEV);
        /* Skipped: no HD Audio device (QEMU: -device intel-hda -device hda-duplex). */
        return;
    }
    KCHECK(ready);
    KCHECK_EQ(err, 0);
    KCHECK(info.name[0] != '\0');
    KCHECK(info.output[0] != '\0');
    KCHECK_EQ(info.sample_rate, 48000);
    KCHECK(info.buffer_bytes >= 65536);
}

KTEST(audio_volume_reaches_the_codec)
{
    if (!audio_wait_ready(5000)) {
        /* Skipped: no sound device. */
        return;
    }
    struct audio_info before;
    KCHECK_EQ(audio_get_info(&before), 0);
    unsigned gain_full, gain_half, gain, steps;
    bool muted;
    KCHECK_EQ(audio_set_mute(false), 0);
    KCHECK_EQ(audio_set_volume(100), 0);
    int err = audio_read_hw_volume(&gain_full, &muted, &steps);
    if (err == -ENOSYS) {
        /* Skipped: this codec has no volume amplifier (software volume). */
        return;
    }
    KCHECK_EQ(err, 0);
    KCHECK(!muted);
    KCHECK(gain_full > 0 && gain_full <= steps);
    KCHECK_EQ(audio_set_volume(50), 0);
    KCHECK_EQ(audio_read_hw_volume(&gain_half, &muted, &steps), 0);
    KCHECK(gain_half < gain_full && !muted);
    KCHECK_EQ(audio_set_mute(true), 0);
    KCHECK_EQ(audio_read_hw_volume(&gain, &muted, &steps), 0);
    KCHECK(muted && gain == gain_half);             /* muting keeps the volume */
    struct audio_info info;
    KCHECK_EQ(audio_get_info(&info), 0);
    KCHECK_EQ(info.volume, 50);
    KCHECK(info.flags & AUDIO_FLAG_MUTED);
    KCHECK_EQ(audio_set_mute(false), 0);
    KCHECK_EQ(audio_set_volume(0), 0);
    KCHECK_EQ(audio_read_hw_volume(&gain, &muted, &steps), 0);
    KCHECK(muted);                                  /* 0 % is silence */
    KCHECK_EQ(audio_set_volume(101), -EINVAL);
    KCHECK_EQ(audio_set_volume(before.volume), 0);
    KCHECK_EQ(audio_set_mute(before.flags & AUDIO_FLAG_MUTED), 0);
}

KTEST(audio_plays_a_short_buffer_to_the_end)
{
    if (!audio_wait_ready(5000)) {
        /* Skipped: no sound device. */
        return;
    }
    size_t bytes = 48000 / 5 * AUDIO_FRAME_BYTES;          /* 200 ms */
    int16_t *tone = kzalloc(bytes);
    KCHECK(tone != NULL);
    for (size_t i = 0; i < bytes / 2; i++)                 /* a quiet square wave */
        tone[i] = (i / 2) % 96 < 48 ? 2000 : -2000;
    KCHECK_EQ(audio_stop(), 0);
    struct audio_info info;
    KCHECK_EQ(audio_get_info(&info), 0);
    uint64_t played = info.played_bytes;
    int64_t taken = audio_play(tone, bytes, false);
    kfree(tone);
    KCHECK_EQ(taken, (int64_t)bytes);
    KCHECK_EQ(audio_get_info(&info), 0);
    KCHECK(info.flags & AUDIO_FLAG_PLAYING);

    /* 200 ms of sound: give it two seconds (a slow emulator). */
    uint64_t deadline = timer_deadline_ms(2000);
    while (info.queued_bytes > 0 && timer_ticks() < deadline) {
        thread_sleep_ms(10);
        KCHECK_EQ(audio_get_info(&info), 0);
    }
    KCHECK_EQ(info.queued_bytes, 0);
    KCHECK(info.played_bytes >= played + bytes);
    KCHECK(!(info.flags & AUDIO_FLAG_PLAYING));

    /* Odd sizes are refused; nothing comes back from a stopped device. */
    KCHECK_EQ(audio_play("abc", 3, false), -EINVAL);
    KCHECK_EQ(audio_play(NULL, 0, false), 0);
}

KTEST(audio_fade_out_gives_back_what_it_drops)
{
    if (!audio_wait_ready(5000)) {
        /* Skipped: no sound device. */
        return;
    }
    KCHECK_EQ(audio_fade_out(AUDIO_FADE_MAX_MS + 1), -EINVAL);
    KCHECK_EQ(audio_stop(), 0);
    KCHECK_EQ(audio_fade_out(10), 0);               /* nothing is queued */
    size_t bytes = 48000 / 2 * AUDIO_FRAME_BYTES;          /* 500 ms */
    int16_t *tone = kzalloc(bytes);
    KCHECK(tone != NULL);
    for (size_t i = 0; i < bytes / 2; i++)
        tone[i] = (i / 2) % 96 < 48 ? 3000 : -3000;
    int64_t taken = audio_play(tone, bytes, false);
    kfree(tone);
    KCHECK(taken > 0);
    struct audio_info before, after;
    KCHECK_EQ(audio_get_info(&before), 0);
    int64_t dropped = audio_fade_out(10);
    KCHECK_EQ(audio_get_info(&after), 0);
    /* All but the hardware's margin and 10 ms of fade come back, and what
     * is still queued is exactly what was not dropped (or less: it plays). */
    KCHECK(dropped > 0 && dropped % AUDIO_FRAME_BYTES == 0);
    KCHECK(dropped <= taken);
    KCHECK(after.queued_bytes + (uint64_t)dropped <= before.queued_bytes);
    /* (What the mixer already gave the device: its lead and FIFO.) */
    KCHECK(after.queued_bytes <= (AUDIO_LEAD_MAX_MS * 48 + 2048 + 10 * 48) * AUDIO_FRAME_BYTES);
    /* It plays out by itself, and new sound queues behind it normally. */
    uint64_t deadline = timer_deadline_ms(2000);
    while (after.queued_bytes > 0 && timer_ticks() < deadline) {
        thread_sleep_ms(10);
        KCHECK_EQ(audio_get_info(&after), 0);
    }
    KCHECK_EQ(after.queued_bytes, 0);
    KCHECK_EQ(audio_stop(), 0);
}

/* ------------------------------------------------ the programs -- */

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, timer_deadline_ms(30000));
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

KTEST(audio_system_call_checks_every_argument)
{
    audio_wait_ready(5000);
    audio_forget_volumes();
    KCHECK_EQ(RUN("audiotest"), 0);
}

static int run_as_user(const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    struct process *p;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, timer_deadline_ms(30000));
    process_release(p);
    return code;
}

/* K116: a program's volume outlives it - the next program of the same
 * name and account starts with it - but not another account's; setting
 * 100 (not muted) forgets it. */
KTEST(audio_remembers_a_program_volume_by_name_and_account)
{
    audio_wait_ready(5000);
    audio_forget_volumes();
    KCHECK_EQ(RUN("audiotest", "volume-is", "100"), 0);
    KCHECK_EQ(RUN("audiotest", "set-volume", "40"), 0);
    KCHECK_EQ(RUN("audiotest", "volume-is", "40"), 0);
    const char *other[] = { "audiotest", "volume-is", "100" };
    KCHECK_EQ(run_as_user(other, 3), 0);
    KCHECK_EQ(RUN("audiotest", "set-volume", "100"), 0);
    KCHECK_EQ(RUN("audiotest", "volume-is", "100"), 0);
    audio_forget_volumes();
}

/* A WAV file: 8-bit mono at 22050 Hz, 0.15 s - the player has to convert
 * both the sample size and the rate. */
static bool write_test_wav(const char *path)
{
    enum { RATE = 22050, FRAMES = RATE * 15 / 100 };
    static uint8_t file[44 + FRAMES];
    uint8_t *h = file;
    memcpy(h, "RIFF", 4);
    *(uint32_t *)(h + 4) = 36 + FRAMES;
    memcpy(h + 8, "WAVEfmt ", 8);
    *(uint32_t *)(h + 16) = 16;
    *(uint16_t *)(h + 20) = 1;                      /* PCM */
    *(uint16_t *)(h + 22) = 1;                      /* mono */
    *(uint32_t *)(h + 24) = RATE;
    *(uint32_t *)(h + 28) = RATE;
    *(uint16_t *)(h + 32) = 1;
    *(uint16_t *)(h + 34) = 8;
    memcpy(h + 36, "data", 4);
    *(uint32_t *)(h + 40) = FRAMES;
    for (unsigned i = 0; i < FRAMES; i++)
        file[44 + i] = (i / 25) % 2 ? 160 : 96;     /* 441 Hz, quiet */
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    bool ok = vfs_write(f, file, sizeof file) == (long)sizeof file;
    vfs_close(f);
    return ok;
}

KTEST(audio_programs_volume_beep_and_play)
{
    bool device = audio_wait_ready(5000);
    int expected = device ? 0 : 2;                  /* 2: "no sound device" */
    KCHECK_EQ(RUN("volume"), expected);
    KCHECK_EQ(RUN("volume", "abc"), 1);
    KCHECK_EQ(RUN("volume", "101"), 1);
    KCHECK_EQ(RUN("beep", "5"), 1);                 /* below 20 Hz */
    KCHECK(write_test_wav("/tmp/audio-test.wav"));
    struct vfs_file *f;
    KCHECK(vfs_open("/tmp/not-a-wav.wav", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0);
    vfs_write(f, "RIFF....AVI LIST", 16);
    vfs_close(f);
    if (device) {
        struct audio_info before, info;
        KCHECK_EQ(audio_get_info(&before), 0);
        KCHECK_EQ(RUN("volume", "35"), 0);
        KCHECK_EQ(audio_get_info(&info), 0);
        KCHECK_EQ(info.volume, 35);
        KCHECK_EQ(RUN("volume", "+10"), 0);
        KCHECK_EQ(audio_get_info(&info), 0);
        KCHECK_EQ(info.volume, 45);
        KCHECK_EQ(RUN("volume", "mute"), 0);
        KCHECK_EQ(audio_get_info(&info), 0);
        KCHECK(info.flags & AUDIO_FLAG_MUTED);
        KCHECK_EQ(RUN("volume", "unmute"), 0);
        KCHECK_EQ(audio_set_volume(before.volume), 0);

        KCHECK_EQ(audio_get_info(&info), 0);
        uint64_t played = info.played_bytes;
        KCHECK_EQ(RUN("beep", "660", "100"), 0);
        KCHECK_EQ(RUN("beep"), 0);                  /* the chime, a second */
        KCHECK_EQ(audio_get_info(&info), 0);
        KCHECK(info.played_bytes >= played + 4800 * 4);
        played = info.played_bytes;
        KCHECK_EQ(RUN("play", "/tmp/audio-test.wav"), 0);
        KCHECK_EQ(audio_get_info(&info), 0);
        /* 0.15 s at 48 kHz stereo = 28800 bytes (less one frame or so). */
        KCHECK(info.played_bytes >= played + 28000);
        KCHECK_EQ(info.queued_bytes, 0);
    } else {
        KCHECK_EQ(RUN("beep"), 2);
        KCHECK_EQ(RUN("play", "/tmp/audio-test.wav"), 2);
    }
    KCHECK_EQ(RUN("play", "/tmp/not-a-wav.wav"), device ? 1 : 2);
    KCHECK_EQ(RUN("play", "/tmp/no-such-file.wav"), device ? 1 : 2);
    vfs_unlink("/tmp/audio-test.wav");
    vfs_unlink("/tmp/not-a-wav.wav");
}

/* ------------------------------------------- answers matched to verbs -- */

/*
 * A verb that times out, then its answer arrives late: it must never be
 * taken for the answer to the next verb - to another codec (the address
 * in the RIRB entry tells them apart) or to the same one (it still owes
 * an answer to the verb that timed out). Answers from a codec nobody
 * asked, and unsolicited ones, are ignored.
 */
KTEST(hda_late_answer_after_a_verb_timeout_is_not_the_next_answer)
{
    struct hda_controller *c = hda_test_controller_new();
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    uint32_t response = 0;
    /* Codec 0 doesn't answer in time. */
    uint64_t start = timer_uptime_ms();
    KCHECK(!hda_test_ring_command(c, 0x0F0000u, &response));
    KCHECK(timer_uptime_ms() - start < 500);
    /* ... its answer comes late; then a verb to codec 2 and its answer. */
    hda_test_rirb_push(c, 0x10EC0257, 0);
    hda_test_rirb_push(c, 0x11112222, 2);
    KCHECK(hda_test_ring_command(c, 2u << 28 | 0x0F0000u, &response));
    KCHECK_EQ(response, 0x11112222u);

    /* The same codec: verb A times out, then A's late answer and B's. */
    KCHECK(!hda_test_ring_command(c, 0x1F0000u, &response));
    hda_test_rirb_push(c, 0xAAAAAAAA, 0);
    hda_test_rirb_push(c, 0xBBBBBBBB, 0);
    KCHECK(hda_test_ring_command(c, 0x2F0000u, &response));
    KCHECK_EQ(response, 0xBBBBBBBBu);

    /* Nobody asked codec 5; an unsolicited answer; then the real one. */
    uint64_t stray = hda_test_stray_answers(c);
    hda_test_rirb_push(c, 0x55555555, 5);
    hda_test_rirb_push(c, 0x66666666, 1u << 4);     /* unsolicited */
    hda_test_rirb_push(c, 0x77777777, 0);
    KCHECK(hda_test_ring_command(c, 0x0F0004u, &response));
    KCHECK_EQ(response, 0x77777777u);
    KCHECK_EQ(hda_test_stray_answers(c), stray + 1);

    /* No answer at all, twice: each times out, nothing is invented. */
    KCHECK(!hda_test_ring_command(c, 0x0F0000u, &response));
    KCHECK(!hda_test_ring_command(c, 0x0F0000u, &response));
    hda_test_controller_free(c);
}

/* The stream's health (hda.h): errors in its status, LPIB standing still
 * for 50 ms while it runs - but not a look so late that standing still
 * can't be told from a lap. */
KTEST(hda_stream_errors_and_stalls_are_seen)
{
    struct hda_stream_watch w;
    const uint64_t ms = 1000000;
    uint64_t t = 1000 * ms;
    hda_stream_watch_start(&w, t);
    KCHECK_EQ(hda_stream_check(&w, 0, 0, t + 1 * ms), HDA_STREAM_OK);
    KCHECK_EQ(hda_stream_check(&w, 0, 4096, t + 6 * ms), HDA_STREAM_OK);
    KCHECK_EQ(hda_stream_check(&w, 0, 4096, t + 11 * ms), HDA_STREAM_OK);
    KCHECK_EQ(hda_stream_check(&w, 0, 4096, t + 50 * ms), HDA_STREAM_OK);   /* 44 ms */
    KCHECK_EQ(hda_stream_check(&w, 0, 4096, t + 56 * ms), HDA_STREAM_STALLED);
    KCHECK_EQ(hda_stream_check(&w, 0, 8192, t + 60 * ms), HDA_STREAM_OK);   /* moving */
    /* Not looked at for 600 ms: can't tell; the clock starts again. */
    KCHECK_EQ(hda_stream_check(&w, 0, 8192, t + 660 * ms), HDA_STREAM_OK);
    KCHECK_EQ(hda_stream_check(&w, 0, 8192, t + 700 * ms), HDA_STREAM_OK);
    KCHECK_EQ(hda_stream_check(&w, 0, 8192, t + 710 * ms), HDA_STREAM_STALLED);
    /* Errors win at once, whatever the position does. */
    hda_stream_watch_start(&w, t);
    KCHECK_EQ(hda_stream_check(&w, HDA_SD_STS_FIFOE, 64, t + ms), HDA_STREAM_FIFO_ERROR);
    KCHECK_EQ(hda_stream_check(&w, HDA_SD_STS_DESE | HDA_SD_STS_FIFOE, 128, t + 2 * ms),
              HDA_STREAM_DESCRIPTOR_ERROR);
    KCHECK_EQ(hda_stream_check(&w, 0x04, 256, t + 3 * ms), HDA_STREAM_OK);   /* BCIS only */
}
