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
 * needs no lock of its own.
 */
#ifndef DRIVERS_AUDIO_AUDIO_DEVICE_H
#define DRIVERS_AUDIO_AUDIO_DEVICE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define AUDIO_POSITION_GONE   (-1)
#define AUDIO_POSITION_ERROR  (-2)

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
    /* Headphones plugged in? (Switches the speakers off while they are.) */
    bool    (*check_jacks)(struct audio_device *d);
    /* "Speaker + Headphones", or the outputs that sound right now. */
    void    (*output_name)(struct audio_device *d, bool headphones, char *out, size_t size);
    /* For tests: the volume amplifier's gain and mute, read back from the
     * hardware. False: there is none, or no answer. */
    bool    (*read_volume_amp)(struct audio_device *d, unsigned *gain, bool *muted);
};

/* hda.c: find the HD Audio controllers and codecs, and set up the best
 * output there is. NULL if there is none (nothing logged as a failure:
 * a computer without sound is fine). */
struct audio_device *hda_probe(void);

#endif
