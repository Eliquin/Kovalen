/*
 * audiotest - checks SYS_AUDIO from a program (abi/audio.h): every bad
 * argument is refused the same way with or without a sound device, and -
 * when there is one - volume and mute round-trip and samples get played.
 * Streams are checked either way (they work without a device): writing,
 * the limits, pause, flush, drain, the clock, SYS_HANDLE_WAIT, the list
 * of programs and a program's volume. Its streams play at volume 0.
 * Run by the kernel tests (drivers/audio/hda_test.c). Exit code: the number
 * of failed checks (details are printed).
 *
 *   audiotest exit-playing   opens streams, starts them, plays through
 *                            AUDIO_PLAY too, and ends without closing
 *                            anything (audio_test.c checks that every
 *                            byte comes back)
 *   audiotest legacy         AUDIO_STOP, AUDIO_FADE_OUT and AUDIO_PLAY:
 *                            exit 0 if all three were refused (-EPERM;
 *                            another account's program while a person is
 *                            logged in, audit 7 K969), 1 if all three
 *                            were not, 2 mixed
 *   audiotest person-only    every call the volume's rule decides (K976):
 *                            SET_VOLUME and SET_MUTE (to what they are),
 *                            AUDIO_STOP, AUDIO_FADE_OUT, AUDIO_PLAY,
 *                            AUDIO_PROGRAM_VOLUME, AUDIO_CAPTURE_STOP,
 *                            CAMERA_STOP and SYS_POWER_POLICY's
 *                            BUTTON_CANCEL: exit 0 if all were refused
 *                            (-EPERM), 1 if none was, 2 mixed (each named)
 *   audiotest person-only-wait  the same, once it is allowed (it looks
 *                            every 10 ms for up to 10 s; 3 if it never
 *                            is): for the login screen, whose pid the
 *                            test names after the start
 *
 * It leaves the volume and mute as it found them.
 */
#include "kovalen.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("audiotest: FAILED line %d: %s = %ld, expected %ld\n",      \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define END_OF_USER     0x0000800000000000ull

static int16_t tone[4800 * 2];          /* 100 ms */

/* Checks whose answer doesn't depend on a device being there. */
static void test_arguments(void)
{
    struct audio_info info;
    EXPECT(syscall3(SYS_AUDIO, AUDIO_OP_END, 0, 0), -EINVAL);    /* no such op */
    EXPECT(syscall3(SYS_AUDIO, 1ull << 32, 0, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, UINT64_MAX, &info, 0), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_INFO, (uint64_t)&info, 0, 1, 0), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_STOP, 0, 0, 0, 1), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_INFO, &info, 1), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_INFO, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_INFO, 0, 0), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_INFO, END_OF_USER - 8, 0), -EFAULT);
    EXPECT(audio_set_volume(101), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_SET_VOLUME, 1ull << 32 | 50, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_SET_VOLUME, 50, 1), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_SET_MUTE, 2, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_SET_MUTE, UINT64_MAX, 0), -EINVAL);
    EXPECT(audio_play(tone, 3), -EINVAL);                           /* not whole frames */
    EXPECT(audio_play(tone, 6), -EINVAL);
    EXPECT(audio_play((void *)KERNEL_ADDRESS, 4096), -EFAULT);
    EXPECT(audio_play((void *)(END_OF_USER - 8), 16), -EFAULT);    /* runs off the end */
    EXPECT(audio_play(tone, UINT64_MAX & ~3ull), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STOP, 1, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STOP, 0, 4), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_FADE_OUT, AUDIO_FADE_MAX_MS + 1, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_FADE_OUT, 1ull << 32, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_FADE_OUT, 10, 1), -EINVAL);
}

/* audio_play_all against a device that stops taking samples (audit 14
 * L20: it slept 20 ms at a time for ever). */
static long stalled_play(const void *samples, size_t bytes)
{
    (void)samples;
    (void)bytes;
    return 0;
}

static int stalled_info(struct audio_info *info)
{
    memset(info, 0, sizeof *info);
    info->queued_bytes = 19200;             /* 100 ms that never play */
    return 0;
}

static long eager_play(const void *samples, size_t bytes)
{
    (void)samples;
    return (long)bytes;
}

static void test_stalled_device(void)
{
    static const int16_t frames[64];
    uint64_t start = uptime_ms();
    EXPECT(audio_play_all_with(stalled_play, stalled_info, frames, sizeof frames, false),
           -ETIMEDOUT);
    uint64_t took = uptime_ms() - start;
    EXPECT(took >= 1000 && took < 5000, 1);  /* the queue's 100 ms and a second */
    EXPECT(audio_play_all_with(eager_play, stalled_info, frames, sizeof frames, false), 0);
}

static void test_without_device(void)
{
    EXPECT(audio_set_volume(50), -ENODEV);
    EXPECT(audio_set_mute(true), -ENODEV);
    EXPECT(audio_play(tone, sizeof tone), -ENODEV);
    EXPECT(audio_play(tone, 0), -ENODEV);
    EXPECT(audio_stop(), -ENODEV);
    EXPECT(audio_fade_out(10), -ENODEV);
}

static void test_with_device(const struct audio_info *before)
{
    EXPECT(before->sample_rate, AUDIO_SAMPLE_RATE);
    EXPECT(before->channels, AUDIO_CHANNELS);
    EXPECT(before->bits, AUDIO_SAMPLE_BITS);
    EXPECT(before->volume <= 100, 1);
    EXPECT(before->buffer_bytes >= 16384, 1);
    EXPECT(before->name[0] != '\0', 1);
    EXPECT(before->output[0] != '\0', 1);
    EXPECT(before->reserved[0] | before->reserved[1] | before->reserved[2], 0);

    struct audio_info info;
    EXPECT(audio_set_volume(37), 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.volume, 37);
    EXPECT(audio_set_mute(true), 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.flags & AUDIO_FLAG_MUTED, AUDIO_FLAG_MUTED);
    EXPECT(info.volume, 37);
    EXPECT(audio_set_mute(false), 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.flags & AUDIO_FLAG_MUTED, 0);
    EXPECT(audio_set_volume(0), 0);
    EXPECT(audio_set_volume(100), 0);
    EXPECT(audio_play(tone, 0), 0);

    /* In the program's half, but not there: the copy itself faults (and
     * the driver's buffer must stay silent: nothing gets queued). */
    EXPECT(audio_play((void *)UNMAPPED, 128), -EFAULT);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.queued_bytes, 0);

    /* Play 100 ms; it must be taken whole, played, and counted. */
    EXPECT(audio_stop(), 0);
    EXPECT(audio_info(&info), 0);
    uint64_t played = info.played_bytes;
    audio_make_tone(tone, 4800, 880, 8000);
    EXPECT(audio_play(tone, sizeof tone), (long)sizeof tone);
    EXPECT(audio_play_all(NULL, 0, true), 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.queued_bytes, 0);
    EXPECT(info.played_bytes >= played + sizeof tone, 1);

    /* More than fits: only part is taken, never more than the buffer. */
    static int16_t lots[48000 * 2];
    long taken = audio_play(lots, sizeof lots);
    EXPECT(taken > 0 && (uint64_t)taken <= info.buffer_bytes, 1);
    EXPECT(taken % AUDIO_FRAME_BYTES, 0);
    /* The gentle stop: most of it comes back, a little fades out. */
    long dropped = audio_fade_out(10);
    EXPECT(dropped > 0 && dropped < taken, 1);
    EXPECT(dropped % AUDIO_FRAME_BYTES, 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.queued_bytes <= (uint64_t)(taken - dropped), 1);
    EXPECT(audio_play_all(NULL, 0, true), 0);
    EXPECT(audio_fade_out(10), 0);                  /* nothing left to drop */
    EXPECT(audio_stop(), 0);
    EXPECT(audio_info(&info), 0);
    EXPECT(info.queued_bytes, 0);

    EXPECT(audio_set_volume(before->volume), 0);
    EXPECT(audio_set_mute(before->flags & AUDIO_FLAG_MUTED), 0);
}

/* A stream at volume 0 (nobody hears the tests). */
static int open_quiet(uint32_t format, uint32_t channels, uint32_t rate, uint32_t buffer_ms)
{
    struct audio_stream_config c = {
        .format = format, .channels = channels, .rate = rate, .buffer_ms = buffer_ms,
    };
    return audio_stream_open(&c);
}

static bool listed(int64_t pid, struct audio_program *out)
{
    struct audio_program all[AUDIO_PROGRAMS_MAX];
    long n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    for (long i = 0; i < n && i < (long)AUDIO_PROGRAMS_MAX; i++) {
        if (all[i].pid == pid) {
            if (out != NULL)
                *out = all[i];
            return true;
        }
    }
    return false;
}

/* Streams: the same with or without a device. */
static void test_streams(void)
{
    static int16_t silence[22050];                  /* 0.5 s of 22050 Hz mono */
    int s = open_quiet(AUDIO_FORMAT_S16, 1, 22050, 500);
    EXPECT(s >= 0, 1);
    if (s < 0)
        return;
    struct audio_stream_status st;
    EXPECT(audio_stream_status(s, &st), 0);
    EXPECT(st.buffer_frames, 11025);
    EXPECT(st.rate, 22050);
    EXPECT(st.flags & AUDIO_STREAM_FLAG_DRAINED, AUDIO_STREAM_FLAG_DRAINED);

    /* Writable while there is room; a write takes what fits, never more. */
    struct handle_wait w = { s, HANDLE_WRITABLE, 0, 0 };
    EXPECT(handle_wait(&w, 1, 0), 1);
    EXPECT(w.ready, HANDLE_WRITABLE);
    long taken = audio_stream_write(s, silence, sizeof silence, 0);
    EXPECT(taken > 0 && taken <= 11025 * 2, 1);
    EXPECT(taken % 2, 0);
    EXPECT(audio_stream_status(s, &st), 0);
    EXPECT(st.written_frames, (uint64_t)taken / 2);
    EXPECT(st.queued_frames >= st.buffer_frames - st.room_frames, 1);

    /* Waiting for room: all of it goes in. */
    EXPECT(audio_stream_write(s, silence, 4410 * 2, AUDIO_WRITE_WAIT), 4410 * 2);

    /* The program is listed, with its streams; its volume can change. */
    struct audio_program me;
    EXPECT(listed(getpid(), &me), 1);
    EXPECT(me.streams >= 1, 1);
    EXPECT(me.volume, 100);
    EXPECT(strcmp(me.name, "audiotest"), 0);
    EXPECT(audio_program_volume(getpid(), 40, false), 0);
    EXPECT(listed(getpid(), &me), 1);
    EXPECT(me.volume, 40);
    EXPECT(audio_program_volume(getpid(), 100, false), 0);
    EXPECT(audio_program_volume(999999999, 50, false), -ESRCH);

    /* Pause holds the clock; flush gives back; drain hears the end. */
    EXPECT(audio_stream_pause(s, true), 0);
    sleep_ms(150);
    struct audio_stream_status a, b;
    EXPECT(audio_stream_status(s, &a), 0);
    sleep_ms(100);
    EXPECT(audio_stream_status(s, &b), 0);
    EXPECT(b.played_frames, a.played_frames);
    EXPECT(b.flags & AUDIO_STREAM_FLAG_PAUSED, AUDIO_STREAM_FLAG_PAUSED);
    EXPECT(audio_stream_pause(s, false), 0);
    long dropped = audio_stream_flush(s, 0);
    EXPECT(dropped >= 0 && dropped % 2 == 0, 1);
    EXPECT(audio_stream_drain(s, 3000), 0);
    EXPECT(audio_stream_status(s, &st), 0);
    EXPECT(st.queued_frames, 0);
    EXPECT(st.played_frames + st.dropped_frames, st.written_frames);
    EXPECT(st.time_ns > 0, 1);
    EXPECT(audio_stream_volume(s, 0, true), 0);
    EXPECT(audio_stream_status(s, &st), 0);
    EXPECT(st.flags & AUDIO_STREAM_FLAG_MUTED, AUDIO_STREAM_FLAG_MUTED);

    /* A float stereo stream at 8 kHz plays to the end too. */
    static float floats[800 * 2];
    int f = open_quiet(AUDIO_FORMAT_F32, 2, 8000, 0);
    EXPECT(f >= 0, 1);
    EXPECT(audio_stream_write(f, floats, sizeof floats, 0), (long)sizeof floats);
    EXPECT(audio_stream_drain(f, 3000), 0);
    EXPECT(audio_stream_status(f, &st), 0);
    EXPECT(st.played_frames, 800);
    EXPECT(handle_close(f), 0);

    /* At most AUDIO_STREAMS_PER_PROGRAM each. */
    int more[AUDIO_STREAMS_PER_PROGRAM];
    int opened = 0;
    for (unsigned i = 0; i + 1 < AUDIO_STREAMS_PER_PROGRAM; i++)
        if ((more[i] = open_quiet(AUDIO_FORMAT_S16, 2, 48000, 10)) >= 0)
            opened++;
    EXPECT(opened, AUDIO_STREAMS_PER_PROGRAM - 1);
    EXPECT(open_quiet(AUDIO_FORMAT_S16, 2, 48000, 10), -EMFILE);
    for (int i = 0; i < opened; i++)
        handle_close(more[i]);
    EXPECT(handle_close(s), 0);
    int again = open_quiet(AUDIO_FORMAT_S16, 2, 48000, 10);
    EXPECT(again >= 0, 1);
    handle_close(again);
}

/* Start sounds and end without tidying up (see the top). */
static int exit_playing(void)
{
    static int16_t silence[48000];
    for (int i = 0; i < 3; i++) {
        int s = open_quiet(AUDIO_FORMAT_S16, 2, 44100 - i * 11025, 500);
        if (s < 0)
            return 1;
        audio_stream_write(s, silence, sizeof silence, 0);
    }
    int paused = open_quiet(AUDIO_FORMAT_F32, 1, 16000, 200);
    if (paused < 0)
        return 1;
    audio_stream_write(paused, silence, 3200 * 4, 0);
    audio_stream_pause(paused, true);
    struct audio_info info;
    if (audio_info(&info) == 0) {
        /* The program's AUDIO_PLAY stream: quiet (the program at volume 0). */
        audio_program_volume(getpid(), 0, false);
        audio_play(silence, sizeof silence);
    }
    sleep_ms(30);
    return 0;
}

/* K116: `set-volume N` sets its own volume and ends; `volume-is N` says
 * (exit 0) whether it started with volume N. */
static int own_volume(bool set, unsigned volume)
{
    int s = open_quiet(AUDIO_FORMAT_S16, 2, 48000, 100);
    if (s < 0)
        return 2;
    if (set)
        return audio_program_volume(getpid(), volume, false) == 0 ? 0 : 3;
    struct audio_program me;
    if (!listed(getpid(), &me))
        return 4;
    if (me.volume != volume) {
        printf("audiotest: started at volume %u, expected %u\n", me.volume, volume);
        return 5;
    }
    return 0;
}

static int legacy_refused(void)
{
    static const uint8_t silence[AUDIO_FRAME_BYTES];
    int refused = (syscall1(SYS_AUDIO, AUDIO_STOP) == -EPERM) +
                  (syscall2(SYS_AUDIO, AUDIO_FADE_OUT, 0) == -EPERM) +
                  (syscall3(SYS_AUDIO, AUDIO_PLAY, silence, sizeof silence) == -EPERM);
    return refused == 3 ? 0 : refused == 0 ? 1 : 2;
}

/* The calls the volume's rule decides, each harmless when allowed (it
 * sets what is there, stops nothing of anyone else's that matters to the
 * tests, and BUTTON_CANCEL without a question is -EALREADY or -ENODEV).
 * How many of `count` were refused (-EPERM). */
static int person_calls_refused(int *count, bool quiet)
{
    static const uint8_t silence[AUDIO_FRAME_BYTES];
    struct audio_info info;
    bool have = audio_info(&info) == 0;
    long got[9] = {
        audio_set_volume(have ? info.volume : 50),
        audio_set_mute(have && (info.flags & AUDIO_FLAG_MUTED)),
        syscall1(SYS_AUDIO, AUDIO_STOP),
        syscall2(SYS_AUDIO, AUDIO_FADE_OUT, 0),
        syscall3(SYS_AUDIO, AUDIO_PLAY, silence, sizeof silence),
        syscall4(SYS_AUDIO, AUDIO_PROGRAM_VOLUME, getpid(), 100, 0),
        audio_capture_stop(getpid()),
        camera_stop(getpid()),
        power_policy(POWER_POLICY_BUTTON_CANCEL, 0),
    };
    static const char *const names[9] = {
        "SET_VOLUME", "SET_MUTE", "STOP", "FADE_OUT", "PLAY", "PROGRAM_VOLUME",
        "CAPTURE_STOP", "CAMERA_STOP", "POWER_POLICY",
    };
    int refused = 0;
    for (int i = 0; i < 9; i++) {
        refused += got[i] == -EPERM;
        if (!quiet)
            printf("audiotest: %s = %ld\n", names[i], got[i]);
    }
    *count = 9;
    return refused;
}

static int person_only(bool wait)
{
    if (wait) {
        uint64_t until = uptime_ms() + 10000;
        while (syscall2(SYS_AUDIO, AUDIO_FADE_OUT, 0) == -EPERM) {
            if (uptime_ms() > until)
                return 3;
            sleep_ms(10);
        }
    }
    int count;
    int refused = person_calls_refused(&count, false);
    return refused == count ? 0 : refused == 0 ? 1 : 2;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "exit-playing") == 0)
        return exit_playing();
    if (argc > 1 && strcmp(argv[1], "legacy") == 0)
        return legacy_refused();
    if (argc > 1 && strcmp(argv[1], "person-only") == 0)
        return person_only(false);
    if (argc > 1 && strcmp(argv[1], "person-only-wait") == 0)
        return person_only(true);
    int64_t n;
    if (argc > 2 && parse_int(argv[2], &n) && n >= 0 && n <= AUDIO_VOLUME_MAX) {
        if (strcmp(argv[1], "set-volume") == 0)
            return own_volume(true, (unsigned)n);
        if (strcmp(argv[1], "volume-is") == 0)
            return own_volume(false, (unsigned)n);
    }
    test_arguments();
    test_stalled_device();
    test_streams();
    struct audio_info info;
    int err = audio_info(&info);
    if (err == -ENODEV) {
        printf("audiotest: no sound device\n");
        test_without_device();
    } else {
        EXPECT(err, 0);
        if (err == 0)
            test_with_device(&info);
    }
    if (failures == 0)
        printf("audiotest: all checks passed\n");
    return failures;
}
