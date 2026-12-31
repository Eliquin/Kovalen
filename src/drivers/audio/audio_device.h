/*
 * audio_device.h - what a sound driver hands the audio layer (audio.c).
 *
 * The driver owns the hardware; the audio layer owns the samples. Between
 * them sits ONE buffer: a ring of `ring_bytes` in DMA memory that the
 * hardware plays round and round, as long as it runs. The audio layer
 * writes samples ahead of where the hardware is, and puts silence back
 * behind it; the driver only starts, stops and reports the position.
 *
 * Every function is called with the audio layer's lock held, so a driver
 * needs no lock of its own - but one: sense_jacks is called WITHOUT it
 * (K1193: a slow codec must not hold up the mixer), so the driver keeps
 * what that touches (its codec commands) under a lock of its own.
 */
#ifndef DRIVERS_AUDIO_AUDIO_DEVICE_H
#define DRIVERS_AUDIO_AUDIO_DEVICE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct audio_device;

#define AUDIO_POSITION_GONE   (-1)
#define AUDIO_POSITION_ERROR  (-2)

/*
 * THE INPUT (the microphone; docs/AUDIO.md, capture.c). A device that can
 * record fills in `input`: a second ring the hardware writes round and
 * round while it records, always 48 kHz 16-bit, `channels` (1 or 2) per
 * frame. The audio layer copies what was written out to each program's
 * capture stream and never writes the ring itself.
 */
struct audio_input {
    uint8_t *ring;
    size_t   ring_bytes;            /* a multiple of 128 and of the frame    */
    unsigned channels;              /* of the source recording now (1 or 2)  */
    char     source[32];            /* "Microphone jack", "Built-in microphone" */
    /* Record into the ring from its start, from the best source there is
     * now (a microphone jack with a plug in it first); `channels` and
     * `source` say which. False: the hardware didn't start. */
    bool    (*start)(struct audio_device *d);
    void    (*stop)(struct audio_device *d);
    /* How far into the ring the hardware has WRITTEN to memory (bytes,
     * whole frames); AUDIO_POSITION_GONE / _ERROR as for output (`fault`
     * says why). */
    int64_t (*position)(struct audio_device *d);
    const char *fault;
    /* Is something plugged into a microphone jack? (Only for a jack that
     * can tell; false otherwise.) */
    bool    (*jack_plugged)(struct audio_device *d);
    /* The person's mic mute, on the hardware too where it can (the
     * samples are zeroed by the audio layer whatever this does). */
    void    (*set_mute)(struct audio_device *d, bool muted);
};

struct audio_device {
    char     name[48];              /* "Realtek ALC257"                       */
    uint8_t *ring;                  /* 48 kHz 16-bit stereo, played in a loop */
    size_t   ring_bytes;            /* a multiple of 128                      */
    size_t   margin;                /* how far ahead of position() the hardware
                                     * may already have read (its FIFO)       */
    bool     hw_volume;             /* set_volume changes the loudness...     */
    bool     hw_mute;               /* ...and can mute; else: scale samples   */
    unsigned volume_steps;          /* of the volume amplifier (info only)    */
    void    *driver;

    /* Play the ring from its start (position 0). False: the hardware
     * didn't start. */
    bool    (*start)(struct audio_device *d);
    void    (*stop)(struct audio_device *d);
    /* The byte in the ring being played now; AUDIO_POSITION_GONE if the
     * device is gone, AUDIO_POSITION_ERROR if its stream failed (a DMA
     * error, or no progress while it should run: `fault` says which) -
     * the audio layer then stops and starts it once (audio.c, WHEN THE
     * STREAM FAILS). */
    int64_t (*position)(struct audio_device *d);
    const char *fault;
    void    (*set_volume)(struct audio_device *d, unsigned volume, bool muted);
    /* Headphones plugged in (*headphones)? False: no jack can tell.
     * Changes nothing; called WITHOUT the audio layer's lock, from its
     * jack thread (audio.c, THE JACK THREAD). */
    bool    (*sense_jacks)(struct audio_device *d, bool *headphones);
    /* Switch the outputs for that answer (the speakers off while
     * headphones are plugged in). With the lock, as everything else. */
    void    (*apply_jacks)(struct audio_device *d, bool headphones);
    /* "Speaker + Headphones", or the outputs that sound right now. */
    void    (*output_name)(struct audio_device *d, bool headphones, char *out, size_t size);
    /* For tests: the volume amplifier's gain and mute, read back from the
     * hardware. False: there is none, or no answer. */
    bool    (*read_volume_amp)(struct audio_device *d, unsigned *gain, bool *muted);
    /* Recording (above); NULL: this device can't. */
    struct audio_input *input;
    /* The microphone report, appended to out (`audio report`; always
     * ended): what the driver saw at boot and what it sees now. */
    void    (*report)(struct audio_device *d, char *out, size_t size);
};

/* The report of what was found at boot when no device came of it (no
 * controller, or none usable): appended to out. Never NULL work. */
void hda_report_boot(char *out, size_t size);

/* hda.c: find the HD Audio controllers and codecs, and set up the best
 * output there is. NULL if there is none (nothing logged as a failure:
 * a computer without sound is fine). */
struct audio_device *hda_probe(void);

#endif
