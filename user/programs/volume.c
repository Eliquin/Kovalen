/*
 * volume - show or change the sound volume (abi/audio.h).
 *
 *     volume              the device, the volume and what is playing
 *     volume 70           set the volume to 70 % (0..100)
 *     volume +10 / -10    louder / quieter by 10 points
 *     volume mute         silence (the volume is kept)
 *     volume unmute       sound again
 *     volume apps         the programs playing, each with its own volume
 *     volume app PID|NAME 0-100 | +N | -N | mute | unmute
 *                         one program's volume (as Settings > Sound)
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

#define APPS_MAX 32

static long load_apps(struct audio_program *apps)
{
    long n = audio_programs(apps, APPS_MAX);
    if (n > APPS_MAX)
        n = APPS_MAX;
    return n;
}

static int show_apps(void)
{
    static struct audio_program apps[APPS_MAX];
    long n = load_apps(apps);
    if (n == -ENODEV) {
        printf("volume: no sound device\n");
        return 2;
    }
    if (n < 0)
        return fail((int)n);
    if (n == 0) {
        printf("No program is playing sound.\n");
        return 0;
    }
    printf("  PID  VOLUME  STREAMS  PROGRAM\n");
    for (long i = 0; i < n; i++)
        printf("%5ld  %3u%%%-3s  %7u  %s\n", (long)apps[i].pid, apps[i].volume,
               apps[i].flags & AUDIO_PROGRAM_MUTED ? " m" : "", apps[i].streams,
               apps[i].pid == 0 ? "(the kernel)" : apps[i].name);
    return 0;
}

/* `volume app PID|NAME SETTING`: every program of that name, or one. */
static int set_app(const char *who, const char *setting)
{
    static struct audio_program apps[APPS_MAX];
    long n = load_apps(apps);
    if (n < 0)
        return fail((int)n);
    int64_t pid = -1;
    if (!parse_int(who, &pid))
        pid = -1;
    int changed = 0;
    for (long i = 0; i < n; i++) {
        struct audio_program *a = &apps[i];
        if (pid >= 0 ? a->pid != pid : strcmp(a->name, who) != 0)
            continue;
        unsigned volume = a->volume;
        bool muted = (a->flags & AUDIO_PROGRAM_MUTED) != 0;
        if (strcmp(setting, "mute") == 0) {
            muted = true;
        } else if (strcmp(setting, "unmute") == 0) {
            muted = false;
        } else {
            int64_t value;
            bool relative = setting[0] == '+' || setting[0] == '-';
            if (!parse_int(setting[0] == '+' ? setting + 1 : setting, &value)) {
                printf("volume: '%s' is not a number (0-100), +N, -N, mute or unmute\n",
                       setting);
                return 1;
            }
            if (relative)
                value += volume;
            else if (value < 0 || value > 100) {
                printf("volume: %ld is not between 0 and 100\n", (long)value);
                return 1;
            }
            volume = (unsigned)(value < 0 ? 0 : value > 100 ? 100 : value);
            muted = false;
        }
        int err = audio_program_volume(a->pid, volume, muted);
        if (err < 0) {
            if (err == -EPERM)
                printf("volume: %s (process %ld) is another account's: only root may change it\n",
                       a->name, (long)a->pid);
            else
                printf("volume: %s (process %ld): %s\n", a->name, (long)a->pid,
                       error_name(err));
            return 1;
        }
        printf("%s (process %ld): %u%%%s\n", a->name, (long)a->pid, volume,
               muted ? " (muted)" : "");
        changed++;
    }
    if (changed == 0) {
        printf("volume: no program '%s' is playing sound ('volume apps' lists them)\n", who);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show();
    if (argc == 2 && strcmp(argv[1], "apps") == 0)
        return show_apps();
    if (argc == 4 && strcmp(argv[1], "app") == 0)
        return set_app(argv[2], argv[3]);
    if (argc != 2) {
        printf("usage: volume [0-100 | +N | -N | mute | unmute | apps |\n"
               "               app PID|NAME 0-100|+N|-N|mute|unmute]\n");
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
