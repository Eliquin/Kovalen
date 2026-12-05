/*
 * abi/audio.h - sound, as programs see it: the system call SYS_AUDIO
 * (abi/syscall.h) and what it fills in. The driver behind it is
 * drivers/audio/hda.c (Intel High Definition Audio); drivers/audio/audio.h
 * explains the kernel side.
 *
 * Shared by the kernel and the programs: only fixed-size types.
 *
 *   SYS_AUDIO(op, a, b)
 *
 *   op               a                        b              returns
 *   AUDIO_INFO       struct audio_info *out   0              0
 *   AUDIO_SET_VOLUME volume 0..100            0              0
 *   AUDIO_SET_MUTE   0 = sound on, 1 = muted  0              0
 *   AUDIO_PLAY       const void *samples      size in bytes  bytes taken
 *   AUDIO_STOP       0                        0              0
 *   AUDIO_FADE_OUT   milliseconds 0..1000     0              bytes dropped
 *
 * Errors: -ENODEV  there is no sound device (or none that can play: no
 *                  controller, no codec, no usable output). EVERY op says
 *                  so, AUDIO_INFO included - that is how a program tells
 *                  "no sound".
 *         -EINVAL  unknown op, volume > 100, mute not 0/1, a size that is
 *                  not whole frames (AUDIO_FRAME_BYTES), an argument that
 *                  should be 0 and isn't
 *         -EFAULT  a bad pointer
 *         -EPERM   SET_VOLUME / SET_MUTE from a program that may not (below)
 *         -EIO     the device stopped answering
 *
 * The first call after boot may wait a moment (at most about 2 seconds)
 * while the driver is still starting the hardware; after that no op ever
 * waits.
 *
 * PLAYING: samples are 48000 Hz, 16-bit signed little-endian, stereo,
 * interleaved (left, right, left, right, ...): 4 bytes per frame.
 * AUDIO_PLAY never waits: it takes as many whole frames as fit in the
 * driver's buffer (audio_info.buffer_bytes, about 0.7 s) right now - maybe
 * 0 when it is full - and returns how many bytes that was. Call it again
 * with the rest a little later (sleep ~20-50 ms). Sound from several
 * programs is not mixed: their samples simply follow one another.
 * AUDIO_STOP throws away whatever is still waiting to be played.
 * AUDIO_FADE_OUT is the gentle stop, for pausing and skipping without a
 * click: the little the hardware may already have read plays as it is,
 * the next `a` milliseconds fade down to silence, and everything after
 * that is thrown away. It returns how many bytes were thrown away - the
 * samples a player must give again to continue from where the sound
 * stopped (0 when nothing was queued beyond the fade).
 * Anyone may play and stop.
 *
 * WHO MAY CHANGE THE VOLUME: root, and any program of the person logged in
 * (the uid of the session, session/session.h). While nobody is logged in
 * (the console before a login, the kernel tests) every program may. A
 * program of ANOTHER account - say a background job some other user left
 * running - gets -EPERM: it must not be able to blast or silence the
 * speakers of whoever sits at the computer now. Reading (AUDIO_INFO) is
 * open to all.
 */
#ifndef ABI_AUDIO_H
#define ABI_AUDIO_H

#include <stdint.h>

/* Operations (SYS_AUDIO's first argument). */
#define AUDIO_INFO          0u
#define AUDIO_SET_VOLUME    1u
#define AUDIO_SET_MUTE      2u
#define AUDIO_PLAY          3u
#define AUDIO_STOP          4u
#define AUDIO_FADE_OUT      5u

#define AUDIO_FADE_MAX_MS   1000u       /* the longest AUDIO_FADE_OUT        */

/* The one format there is. */
#define AUDIO_SAMPLE_RATE   48000u
#define AUDIO_CHANNELS      2u
#define AUDIO_SAMPLE_BITS   16u
#define AUDIO_FRAME_BYTES   4u          /* one sample for each channel       */

#define AUDIO_VOLUME_MAX    100u

/* audio_info.flags */
#define AUDIO_FLAG_MUTED      (1u << 0) /* muted (volume is kept)            */
#define AUDIO_FLAG_PLAYING    (1u << 1) /* samples are being played now      */
#define AUDIO_FLAG_HW_VOLUME  (1u << 2) /* volume is the codec's amplifier;
                                         * without: samples are scaled       */
#define AUDIO_FLAG_HEADPHONES (1u << 3) /* headphones plugged in (if the
                                         * jack can tell); speakers are off  */

/* Filled in by AUDIO_INFO (all zeros along with -ENODEV). */
struct audio_info {
    uint32_t flags;                 /* AUDIO_FLAG_*                           */
    uint32_t volume;                /* 0..100                                 */
    uint32_t sample_rate;           /* AUDIO_SAMPLE_RATE                      */
    uint16_t channels;              /* AUDIO_CHANNELS                         */
    uint16_t bits;                  /* AUDIO_SAMPLE_BITS                      */
    uint32_t buffer_bytes;          /* how much AUDIO_PLAY can hold at once   */
    uint32_t queued_bytes;          /* waiting to be played right now         */
    uint64_t played_bytes;          /* played since boot: grows while playing */
    char     name[48];              /* "Realtek ALC257", "QEMU HDA codec"     */
    char     output[32];            /* "Speaker", "Headphones", "Line out",
                                     * or several: "Speaker + Headphones"     */
    uint32_t volume_steps;          /* the amplifier's steps (0: software)    */
    uint32_t reserved[3];           /* 0                                      */
};

_Static_assert(sizeof(struct audio_info) == 128, "ABI: audio_info");

#endif
