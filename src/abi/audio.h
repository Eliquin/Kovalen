/*
 * abi/audio.h - sound, as programs see it: the system call SYS_AUDIO
 * (abi/syscall.h) and what it fills in. Behind it: the mixer
 * (drivers/audio/audio.c, mixer.c) and the driver (drivers/audio/hda.c,
 * Intel High Definition Audio).
 *
 * Shared by the kernel and the programs: only fixed-size types.
 *
 *   SYS_AUDIO(op, a, b, c, d)          (c, d: the 4th and 5th arguments)
 *
 *   op                   a                    b               c          returns
 *   AUDIO_INFO           struct audio_info *  0               0          0
 *   AUDIO_SET_VOLUME     volume 0..100        0               0          0
 *   AUDIO_SET_MUTE       0 sound on, 1 muted  0               0          0
 *   AUDIO_PLAY           const void *samples  size in bytes   0          bytes taken
 *   AUDIO_STOP           0                    0               0          0
 *   AUDIO_FADE_OUT       milliseconds 0..1000 0               0          bytes dropped
 *   -- streams (below) --
 *   AUDIO_STREAM_OPEN    const struct audio_stream_config *   0  0       a handle
 *   AUDIO_STREAM_WRITE   handle               const void *    bytes      bytes taken
 *                                                             (d: AUDIO_WRITE_*)
 *   AUDIO_STREAM_PAUSE   handle               1 pause, 0 go   0          0
 *   AUDIO_STREAM_FLUSH   handle               fade ms 0..1000 0          bytes dropped
 *   AUDIO_STREAM_DRAIN   handle               timeout ms      0          0
 *   AUDIO_STREAM_VOLUME  handle               volume 0..100   mute 0/1   0
 *   AUDIO_STREAM_STATUS  handle               struct audio_stream_status *  0
 *   -- programs --
 *   AUDIO_PROGRAMS       struct audio_program *out   max entries  0      programs in all
 *   AUDIO_PROGRAM_VOLUME pid                  volume 0..100   mute 0/1   0
 * An argument an op doesn't use must be 0 (d too, except for WRITE).
 *
 * Errors: -ENODEV  there is no sound device (or none that can play: no
 *                  controller, no codec, no usable output). The first six
 *                  ops say so, AUDIO_INFO included - that is how a program
 *                  tells "no sound". STREAMS DO NOT: they work without a
 *                  device (below).
 *         -EINVAL  unknown op, volume > 100, mute not 0/1, a size that is
 *                  not whole frames, an argument that should be 0 and
 *                  isn't, a bad stream configuration
 *         -EFAULT  a bad pointer
 *         -EBADF   not a handle, or not a sound stream
 *         -EPERM   SET_VOLUME / SET_MUTE / PROGRAM_VOLUME from a program
 *                  that may not (below)
 *         -EIO     the device stopped answering
 *
 * THE MIXER
 * Every program that plays gets mixed with every other: Music, a
 * notification's chime and `beep` are heard together. Each sound goes
 * through a STREAM: a buffer in the kernel, its own sample format and
 * rate, its own volume. The mixer converts each to the device's format
 * (48 kHz, 16-bit, stereo), adds them up (too loud is clipped flat, never
 * wrapped round) and keeps the device's buffer filled 15-60 ms ahead of
 * what it plays: the delay between a write and the sound is a stream's
 * own buffer plus that.
 *
 * AUDIO_PLAY, STOP and FADE_OUT (the first sound calls, kept unchanged)
 * use one stream per program made for it on its first AUDIO_PLAY: 48 kHz
 * 16-bit stereo, AUDIO_DEFAULT_BUFFER_BYTES (audio_info.buffer_bytes).
 *
 * The first call after boot may wait a moment (at most about 2 seconds)
 * while the driver is still starting the hardware; after that only
 * AUDIO_STREAM_DRAIN and AUDIO_STREAM_WRITE with AUDIO_WRITE_WAIT wait.
 *
 * PLAYING: samples are 48000 Hz, 16-bit signed little-endian, stereo,
 * interleaved (left, right, left, right, ...): 4 bytes per frame.
 * AUDIO_PLAY never waits: it takes as many whole frames as fit in the
 * program's buffer (audio_info.buffer_bytes, about 0.64 s) right now -
 * maybe 0 when it is full - and returns how many bytes that was. Call it
 * again with the rest a little later (sleep ~20-50 ms).
 * AUDIO_STOP throws away whatever is still waiting to be played (after a
 * fade of a few ms, so it doesn't click).
 * AUDIO_FADE_OUT is the gentle stop, for pausing and skipping without a
 * click: what the mixer has already handed to the device plays as it is,
 * the next `a` milliseconds fade down to silence, and everything after
 * that is thrown away. It returns how many bytes were thrown away - the
 * samples a player must give again to continue from where the sound
 * stopped (0 when nothing was queued beyond the fade).
 * audio_info.queued_bytes is what the CALLING program has given and not
 * heard yet; played_bytes what the device has played since boot.
 * Anyone may play and stop.
 *
 * STREAMS (AUDIO_STREAM_*)
 * A program may open up to AUDIO_STREAMS_PER_PROGRAM streams, each a
 * handle (kernel object type 10) closed with SYS_HANDLE_CLOSE. Its
 * configuration (struct audio_stream_config): 16-bit signed or 32-bit
 * float samples (AUDIO_FORMAT_*), 1 or 2 channels (interleaved, left
 * first), any rate from 8000 to 48000 frames a second, a buffer of
 * buffer_ms (0: AUDIO_STREAM_BUFFER_MS_DEFAULT; at most
 * AUDIO_STREAM_BUFFER_BYTES_MAX bytes, less if that is more), a volume and
 * flags. -EMFILE: the program has its streams or its handle table is
 * full; -ENFILE: AUDIO_STREAMS_MAX streams exist, or this account
 * (not root) has 16 (K153, proc/account_limits.h; its programs' AUDIO_PLAY
 * streams count too); -ENOMEM.
 *   WRITE takes whole frames, as many as fit, and returns the bytes taken
 *       (0: the buffer is full). With AUDIO_WRITE_WAIT it waits until all
 *       are in (-EINTR if the program is being ended or a signal came,
 *       when nothing was taken yet). SYS_HANDLE_WAIT says WRITABLE when
 *       a quarter of the buffer is free.
 *   PAUSE 1 fades out over 5 ms and holds; PAUSE 0 fades back in and goes
 *       on exactly where it stopped. A paused stream's clock stands still.
 *   FLUSH fades out over b ms (0: as short as doesn't click) and throws
 *       away the rest; returns the bytes thrown away. The next write plays
 *       at once.
 *   DRAIN waits (at most b ms; 0: only asks) until everything written has
 *       been HEARD: 0, -ETIMEDOUT, or -EINTR. Running dry while draining
 *       is the end of the sound, not an underrun.
 *   VOLUME sets the stream's volume and mute (gliding, no click). The
 *       sound is: stream volume x program volume x master volume.
 *   STATUS fills in struct audio_stream_status: THE PLAYBACK CLOCK.
 *       played_frames is how many of the stream's frames have been heard
 *       when the monotonic clock (SYS_CLOCK, CLOCK_ID_MONOTONIC) read
 *       time_ns - read from the sound card's DMA position (HD Audio's
 *       LPIB) at that moment, not estimated. A video player shows the
 *       frame for played_frames + (now - time_ns) * rate / 1e9. latency_ns
 *       is how long a frame written now waits until it is heard. Frames
 *       thrown away (FLUSH) and gaps (pauses, running dry) don't count.
 * Closing the handle, or the program ending, fades the stream out over
 * 5 ms and throws away what was not played; DRAIN first to hear it all.
 *
 * A/V SYNC: WHICH FRAME IS HEARD NOW
 * Every frame ever written has a place on the stream's own timeline:
 * frame k is the k-th frame WRITE took (counting from 0). At all times
 *     played_frames + dropped_frames + queued_frames == written_frames
 * (give or take the one frame being resampled; dropped ones were thrown
 * away by FLUSH, always from the end of what was queued; exact once
 * drained), so the timeline's position - the frames behind the
 * speaker - is played_frames + dropped_frames, read at time_ns. It is the
 * mixer's record of which device frames came from the stream, at the
 * device's DMA position (LPIB) read during the call: exact to the frame,
 * give or take the codec's few samples, with no estimate in it. Between
 * readings it moves at the stream's own rate while PLAYING is set and
 * stands still otherwise (paused, run dry, drained). user/lib's
 * audio_stream_position() does that sum and carries it forward to "now".
 * A video player:
 *   - shows the picture whose time is that of the frame heard when the
 *     picture reaches the screen (wm/protocol.h, WM_EV_FRAME: next_ns),
 *     i.e. position + (next_ns - time_ns) * rate / 1e9;
 *   - PAUSE 1 / PAUSE 0 for pause and play: the position holds and goes
 *     on exactly there;
 *   - for a seek, FLUSH (fade 0) and remember written_frames then (W):
 *     the new sound starts at W, so its position is position - W, at
 *     most 0 until the first new frame is heard (the old sound's few ms
 *     of fade and lead play out first);
 *   - latency_ns says how long a frame written now waits: how far ahead
 *     of the pictures to decode the sound.
 * Measured in QEMU (HD Audio emulated, no KVM): the position followed
 * the monotonic clock's line within about 2.5 ms over 1.5 s of 5 ms
 * readings (QEMU moves the DMA position in steps); on real HD Audio the
 * steps are a few samples.
 *
 * WITHOUT A SOUND DEVICE streams still work: the mixer runs against a
 * silent "null" output paced by the clock, so a program plays (into
 * nothing) and its clock advances at the real rate. AUDIO_INFO's -ENODEV
 * still says there is no sound; the stream status says it with
 * AUDIO_STREAM_FLAG_NO_DEVICE.
 *
 * PROGRAMS
 * AUDIO_PROGRAMS lists the programs that have sound streams (the one
 * AUDIO_PLAY makes counts), up to b entries, and returns how many there
 * are in all - for a volume panel. AUDIO_PROGRAM_VOLUME sets one
 * program's volume and mute (every stream of it): -ESRCH if it has no
 * streams. Anyone may list; changing it follows the volume rule below.
 * A program's volume starts at 100 - or at what was last set for a
 * program of the same name and account (K116: kept by the kernel until
 * the machine restarts, for up to AUDIO_PROGRAMS_MAX names; setting 100
 * and not muted forgets it).
 *
 * WHO MAY CHANGE THE VOLUME: root, and any program of the person logged in
 * (the uid of the session, session/session.h). While nobody is logged in
 * (the console before a login, the kernel tests) every program may. A
 * program of ANOTHER account - say a background job some other user left
 * running - gets -EPERM: it must not be able to blast or silence the
 * speakers of whoever sits at the computer now. The same rule covers a
 * program's volume (AUDIO_PROGRAM_VOLUME). Reading (AUDIO_INFO,
 * AUDIO_PROGRAMS) is open to all, and so is a stream's own volume: the
 * handle is the program's own.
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
#define AUDIO_STREAM_OPEN   6u
#define AUDIO_STREAM_WRITE  7u
#define AUDIO_STREAM_PAUSE  8u
#define AUDIO_STREAM_FLUSH  9u
#define AUDIO_STREAM_DRAIN  10u
#define AUDIO_STREAM_VOLUME 11u
#define AUDIO_STREAM_STATUS 12u
#define AUDIO_PROGRAMS      13u
#define AUDIO_PROGRAM_VOLUME 14u
#define AUDIO_OP_COUNT      15u         /* ops are 0 .. AUDIO_OP_COUNT - 1   */

#define AUDIO_FADE_MAX_MS   1000u       /* the longest AUDIO_FADE_OUT        */

/* The device's format, and AUDIO_PLAY's. */
#define AUDIO_SAMPLE_RATE   48000u
#define AUDIO_CHANNELS      2u
#define AUDIO_SAMPLE_BITS   16u
#define AUDIO_FRAME_BYTES   4u          /* one sample for each channel       */

#define AUDIO_VOLUME_MAX    100u

/* The buffer of the stream AUDIO_PLAY uses (0.64 s). */
#define AUDIO_DEFAULT_BUFFER_BYTES  (30720u * AUDIO_FRAME_BYTES)

/* Streams. */
#define AUDIO_FORMAT_S16    1u          /* 16-bit signed, little-endian      */
#define AUDIO_FORMAT_F32    2u          /* 32-bit float, -1.0 .. 1.0         */
#define AUDIO_STREAM_RATE_MIN           8000u
#define AUDIO_STREAM_RATE_MAX           48000u
#define AUDIO_STREAM_BUFFER_MS_DEFAULT  200u
#define AUDIO_STREAM_BUFFER_MS_MIN      10u
#define AUDIO_STREAM_BUFFER_MS_MAX      2000u
#define AUDIO_STREAM_BUFFER_BYTES_MAX   (256u * 1024)
#define AUDIO_STREAMS_PER_PROGRAM       8u
#define AUDIO_STREAMS_MAX               32u
#define AUDIO_DRAIN_MAX_MS              60000u
#define AUDIO_PROGRAMS_MAX              32u

/* audio_stream_config.flags */
#define AUDIO_STREAM_START_PAUSED  (1u << 0)
#define AUDIO_STREAM_START_MUTED   (1u << 1)
#define AUDIO_STREAM_CONFIG_FLAGS  (AUDIO_STREAM_START_PAUSED | AUDIO_STREAM_START_MUTED)

/* AUDIO_STREAM_WRITE's last argument */
#define AUDIO_WRITE_WAIT           (1u << 0)

struct audio_stream_config {
    uint32_t format;                /* AUDIO_FORMAT_*                         */
    uint32_t channels;              /* 1 or 2                                 */
    uint32_t rate;                  /* AUDIO_STREAM_RATE_MIN .. _MAX          */
    uint32_t buffer_ms;             /* 0 (default) or _BUFFER_MS_MIN .. _MAX  */
    uint32_t volume;                /* 0..100                                 */
    uint32_t flags;                 /* AUDIO_STREAM_START_*                   */
    uint32_t reserved[2];           /* 0                                      */
};

_Static_assert(sizeof(struct audio_stream_config) == 32, "ABI: audio_stream_config");

/* audio_stream_status.flags */
#define AUDIO_STREAM_FLAG_PLAYING   (1u << 0)   /* sound is coming out now     */
#define AUDIO_STREAM_FLAG_PAUSED    (1u << 1)
#define AUDIO_STREAM_FLAG_MUTED     (1u << 2)
#define AUDIO_STREAM_FLAG_DRAINED   (1u << 3)   /* all written has been heard  */
#define AUDIO_STREAM_FLAG_NO_DEVICE (1u << 4)   /* playing into the null output */

struct audio_stream_status {
    uint64_t played_frames;         /* frames heard so far...                 */
    uint64_t time_ns;               /* ...when CLOCK_ID_MONOTONIC was this    */
    uint64_t latency_ns;            /* a frame written now is heard after this */
    uint64_t written_frames;        /* frames ever taken by WRITE             */
    uint64_t dropped_frames;        /* thrown away by FLUSH                   */
    uint32_t queued_frames;         /* written, not heard yet                 */
    uint32_t buffer_frames;         /* the buffer's size                      */
    uint32_t room_frames;           /* free in the buffer now                 */
    uint32_t underruns;             /* times it ran dry while playing         */
    uint32_t flags;                 /* AUDIO_STREAM_FLAG_*                    */
    uint32_t rate;                  /* as configured                          */
    uint32_t volume;
    uint32_t reserved[7];           /* 0                                      */
};

_Static_assert(sizeof(struct audio_stream_status) == 96, "ABI: audio_stream_status");

/* audio_program.flags */
#define AUDIO_PROGRAM_MUTED    (1u << 0)
#define AUDIO_PROGRAM_PLAYING  (1u << 1)    /* one of its streams sounds now  */

struct audio_program {
    int64_t  pid;                   /* 0: the kernel itself (its tests)       */
    uint32_t volume;                /* 0..100                                 */
    uint32_t flags;                 /* AUDIO_PROGRAM_*                        */
    uint32_t streams;               /* how many (AUDIO_PLAY's counts as one)  */
    uint32_t reserved;              /* 0                                      */
    char     name[40];              /* the program's name                     */
};

_Static_assert(sizeof(struct audio_program) == 64, "ABI: audio_program");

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
