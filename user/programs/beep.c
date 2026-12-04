/*
 * beep - play a sound, to check the speakers (abi/audio.h).
 *
 *     beep            a two-note chime ("ding-dong")
 *     beep 440        a 440 Hz tone for half a second
 *     beep 440 2000   ...for 2000 ms
 *
 * Waits until the sound has been played. Exit code 0; 1 for a wrong
 * argument or an error; 2 if there is no sound device.
 */
#include "learnos.h"

int main(int argc, char **argv)
{
    unsigned frequency = 0, ms = 500;
    if (argc > 3) {
        printf("usage: beep [frequency-Hz [milliseconds]]\n");
        return 1;
    }
    if (argc >= 2) {
        int64_t v;
        if (!parse_int(argv[1], &v) || v < 20 || v > 20000) {
            printf("beep: the frequency must be 20 to 20000 Hz\n");
            return 1;
        }
        frequency = (unsigned)v;
    }
    if (argc == 3) {
        int64_t v;
        if (!parse_int(argv[2], &v) || v < 1 || v > 10000) {
            printf("beep: the length must be 1 to 10000 ms\n");
            return 1;
        }
        ms = (unsigned)v;
    }

    size_t frames = frequency ? (size_t)ms * AUDIO_SAMPLE_RATE / 1000 : AUDIO_CHIME_FRAMES;
    int16_t *samples = malloc(frames * AUDIO_FRAME_BYTES);
    if (samples == NULL) {
        printf("beep: out of memory\n");
        return 1;
    }
    if (frequency)
        frames = audio_make_tone(samples, frames, frequency, 12000);
    else
        frames = audio_make_chime(samples, frames);
    int err = audio_play_all(samples, frames * AUDIO_FRAME_BYTES, true);
    free(samples);
    if (err == -ENODEV) {
        printf("beep: no sound device\n");
        return 2;
    }
    if (err < 0) {
        printf("beep: %s\n", error_name(err));
        return 1;
    }
    return 0;
}
