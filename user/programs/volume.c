/*
 * volume - show or change the sound volume (abi/audio.h).
 *
 *     volume              the device, the volume and what is playing
 *     volume 70           set the volume to 70 % (0..100)
 *     volume +10 / -10    louder / quieter by 10 points
 *     volume mute         silence (the volume is kept)
 *     volume unmute       sound again
 *
 * Exit code 0; 1 for a wrong argument or an error; 2 if there is no
 * sound device.
 */
#include "kovalen.h"

static int show(void)
{
    struct audio_info info;
    int err = audio_info(&info);
    if (err == -ENODEV) {
        printf("volume: no sound device\n");
        return 2;
    }
    if (err < 0) {
        printf("volume: %s\n", error_name(err));
        return 1;
    }
    printf("%s: %s\n", info.name, info.output[0] ? info.output : "(no output)");
    printf("Volume %u%%%s", info.volume, info.flags & AUDIO_FLAG_MUTED ? " (muted)" : "");
    if (info.flags & AUDIO_FLAG_HW_VOLUME)
        printf(", amplifier with %u steps", info.volume_steps);
    else
        printf(", in software");
    printf("\n%u Hz, %u-bit, %u channels; %s\n", info.sample_rate, info.bits, info.channels,
           info.flags & AUDIO_FLAG_PLAYING ? "playing" : "silent");
    return 0;
}

static int fail(int err)
{
    if (err == -ENODEV) {
        printf("volume: no sound device\n");
        return 2;
    }
    if (err == -EPERM)
        printf("volume: only the person logged in may change the volume\n");
    else
        printf("volume: %s\n", error_name(err));
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show();
    if (argc != 2) {
        printf("usage: volume [0-100 | +N | -N | mute | unmute]\n");
        return 1;
    }
    const char *arg = argv[1];
    int err;
    if (strcmp(arg, "mute") == 0) {
        err = audio_set_mute(true);
    } else if (strcmp(arg, "unmute") == 0) {
        err = audio_set_mute(false);
    } else {
        int64_t value;
        bool relative = arg[0] == '+' || arg[0] == '-';
        if (!parse_int(arg[0] == '+' ? arg + 1 : arg, &value)) {
            printf("volume: '%s' is not a number (0-100), +N, -N, mute or unmute\n", arg);
            return 1;
        }
        if (relative) {
            struct audio_info info;
            if ((err = audio_info(&info)) < 0)
                return fail(err);
            value += info.volume;
            value = value < 0 ? 0 : value > 100 ? 100 : value;
        } else if (value < 0 || value > 100) {
            printf("volume: %ld is not between 0 and 100\n", (long)value);
            return 1;
        }
        err = audio_set_volume((unsigned)value);
        /* Choosing a volume unmutes, as on a phone. */
        if (err == 0)
            err = audio_set_mute(false);
    }
    if (err < 0)
        return fail(err);
    return show();
}
