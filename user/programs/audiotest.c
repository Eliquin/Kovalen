/*
 * audiotest - checks SYS_AUDIO from a program (abi/audio.h): every bad
 * argument is refused the same way with or without a sound device, and -
 * when there is one - volume and mute round-trip and samples get played.
 * Run by the kernel tests (drivers/audio/hda_test.c). Exit code: the number
 * of failed checks (details are printed).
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
    EXPECT(syscall3(SYS_AUDIO, 6, 0, 0), -EINVAL);                 /* no such op */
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

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    test_arguments();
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
