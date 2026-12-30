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
 *   -- the microphone (below, THE MICROPHONE) --
 *   AUDIO_CAPTURE_OPEN   const struct audio_capture_config *  0  0       a handle
 *   AUDIO_CAPTURE_READ   handle               void *          bytes      bytes read
 *                                                             (d: AUDIO_READ_WAIT)
 *   AUDIO_CAPTURE_STATUS handle               struct audio_capture_status *  0
 *   AUDIO_CAPTURE_LIST   struct audio_capture_entry *out      max  0     entries in all
 *   AUDIO_CAPTURE_STOP   pid                  0               0          streams stopped
 *   AUDIO_MIC_INFO       struct audio_mic_info *              0  0       0
 *   AUDIO_MIC_MUTE       0 on, 1 muted        0               0          0
 *   AUDIO_MIC_ASK        0                    0               0          0
 *   AUDIO_MIC_QUESTIONS  struct audio_mic_question *out       max  0     questions in all
 *   AUDIO_MIC_ANSWER     question id          AUDIO_MIC_ALLOW.. 0          0
 *   AUDIO_MIC_APPS       struct audio_mic_app *out            max  0     entries in all
 *   AUDIO_MIC_SET        const char *subject  0 forget, 1 deny  uid      0
 *   AUDIO_REPORT         char *out            size            0          length
 *   AUDIO_MIC_SHOW       question id          portalk's pid   0          0
 * An argument an op doesn't use must be 0 (d too, except for WRITE and
 * CAPTURE_READ).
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
 * (before a login, after a logout, a text console before its login) only
 * root and the session's login screen may (K976). A
 * program of ANOTHER account - say a background job some other user left
 * running - gets -EPERM: it must not be able to blast or silence the
 * speakers of whoever sits at the computer now. The same rule covers a
 * program's volume (AUDIO_PROGRAM_VOLUME). Reading (AUDIO_INFO,
 * AUDIO_PROGRAMS) is open to all, and so is a stream's own volume: the
 * handle is the program's own.
 *
 * THE MICROPHONE (docs/AUDIO.md; drivers/audio/capture.c, mic_access.c)
 * Recording is the person's to allow, app by app, and always visible:
 *   - A program records through a CAPTURE STREAM (AUDIO_CAPTURE_OPEN, a
 *     handle of kernel object type 13, RIGHT_READ only: it can't be sent
 *     to another program). Samples are 16-bit signed little-endian, at
 *     the rate asked (rate: 0 for AUDIO_SAMPLE_RATE, else any from
 *     AUDIO_CAPTURE_RATE_MIN to AUDIO_CAPTURE_RATE_MAX frames a second;
 *     the microphone records at 48000 and the kernel resamples through a
 *     low-pass filter, so nothing above the new rate's half folds back:
 *     docs/AUDIO.md 4), 1 or 2 channels as asked (mono is the average of
 *     a stereo source; stereo repeats a mono one). The stream buffers
 *     buffer_ms (0: AUDIO_CAPTURE_BUFFER_MS_DEFAULT); what doesn't fit
 *     because the program didn't read is LOST (counted: lost_frames),
 *     never stalling anyone else.
 *   - READ takes whole frames that were captured, at most `bytes`
 *     (a multiple of the frame), and returns how many bytes (0: none yet).
 *     With AUDIO_READ_WAIT it waits until at least one frame is there
 *     (-EINTR when a signal comes or the program is being ended). After
 *     the person stopped the stream (AUDIO_CAPTURE_STOP, the panel's
 *     microphone), or took the program's permission back: what was
 *     captured before is still read, then -ECANCELED. After the hardware
 *     failed for good: the same, then -EIO. SYS_HANDLE_WAIT says READABLE
 *     when a frame is there, or when the stream ended.
 *   - OPEN is refused (-EACCES) unless the PERSON allowed the program -
 *     its installed app ("app:NAME", the identity the kernel checked at
 *     start: security/apps.h), or for a program of the boot image
 *     "bin:NAME", or else "path:/its/path". AUDIO_MIC_INFO says, for the
 *     caller: its subject, the access (AUDIO_MIC_ACCESS_*) and the rule
 *     that decides in words. A program not asked about yet asks with
 *     AUDIO_MIC_ASK: the desktop then shows the person a system window
 *     (`portalk mic ID`), and the person's answer is remembered for that
 *     subject and account (the security store's `microphone` file, which
 *     no program - root's included - can write). Asking again after an
 *     unanswered question (closed, or nobody there for
 *     AUDIO_MIC_ASK_WAIT_MS) waits AUDIO_MIC_ASK_QUIET_MS, doubling up to
 *     32 minutes (-EAGAIN meanwhile; AUDIO_MIC_INFO's quiet_ms says how
 *     long). An account also has a budget: after AUDIO_MIC_ASK_BUDGET
 *     unanswered questions in a row (any programs: a copy of a program
 *     under a new path is a new subject, not a new budget) none of its
 *     programs may ask for the same quiet time, doubling too; an answer
 *     (allow or deny) starts the budget over. At most
 *     AUDIO_MIC_QUESTIONS_PER_ACCOUNT questions of one account wait at
 *     once (-EBUSY), so one account can't keep another's from being
 *     asked. A program of a service account (uid 1-999) has no person to
 *     ask: refused. NOBODY TO SEE THE QUESTION (K663): only the
 *     session's desktop shows it, to the person logged in there; with
 *     nobody logged in, in a text console session (no desktop), or for
 *     another account than the person's, AUDIO_MIC_ASK is -EHOSTDOWN at
 *     once (no question, no quiet time), and AUDIO_MIC_INFO's rule says
 *     "not asked, and can't be: " and why. ROOT'S PROGRAMS (uid 0)
 *     RECORD WITHOUT A QUESTION (root can read every recording on the
 *     disk anyway); only the indicator shows them. An AGENT (abi/agent.h) never records:
 *     SYS_AUDIO is not in its lot at all (-EACCES for every op).
 *   - AUDIO_MIC_ANSWER is taken only from the system's question window:
 *     /bin/portalk from the boot image, started by the session's desktop,
 *     running as the person the question is for, not an agent - and only
 *     the one portalk the desktop named for that question (AUDIO_MIC_SHOW,
 *     which only the session's desktop may call) (-EPERM for anyone else -
 *     so no program allows itself). Answers: AUDIO_MIC_ALLOW or
 *     AUDIO_MIC_DENY, both remembered, or AUDIO_MIC_NOT_NOW (the window
 *     was closed): nothing remembered, the quiet time starts.
 *   - AUDIO_MIC_APPS lists the remembered answers the caller may see
 *     (its own account's; root: all); AUDIO_MIC_SET with b = 0 forgets
 *     one (it is asked again), b = 1 makes it "denied" - and either ends
 *     that subject's open streams of that account at once (-ECANCELED
 *     to their reads). c is the account. FORGETTING, and denying a
 *     subject other than the caller's own, are THE PERSON'S ONLY: taken
 *     from Settings or portalk of the boot image, started by the
 *     session's desktop, as the person logged in, not an agent (-EPERM
 *     for anyone else). Denying itself (its own subject, its own
 *     account) any program may. Denying needs the subject to be
 *     remembered or asked about already (-ENOENT: one never asked about
 *     is refused anyway). One account keeps at
 *     most AUDIO_MIC_APPS_PER_ACCOUNT answers (-ENOSPC). Allowing is
 *     never done here: only the question window allows.
 *   - The MIC MUTE (AUDIO_MIC_MUTE) zeroes every sample in the kernel
 *     before any program sees it, and mutes the codec's input amplifier
 *     where it has one; streams stay open and flag
 *     AUDIO_CAPTURE_FLAG_MUTED. Muting is open to every program (not
 *     agents); UN-MUTING is the person's only, as forgetting above
 *     (-EPERM), and every un-mute is in the security log.
 *   - AUDIO_CAPTURE_LIST shows who records now (open to all, like
 *     AUDIO_PROGRAMS): the panel's microphone indicator reads it every
 *     second. A program whose streams all ended (closed, or stopped)
 *     within the last AUDIO_CAPTURE_RECENT_MS is listed too, with
 *     streams = 0, so a recording shorter than the indicator's look is
 *     still seen. AUDIO_CAPTURE_STOP ends every capture stream of program
 *     `pid` (the volume rule decides who; -ESRCH if it has none). A
 *     stopped stream no longer counts toward the limits (its handle only
 *     reads what it had).
 *   - AUDIO_MIC_SHOW: the session's desktop (only it: -EPERM) names the
 *     portalk it started for question `a` (b: its pid; it must be the
 *     desktop's own /bin/portalk as the person: else -EINVAL). Only that
 *     portalk's AUDIO_MIC_ANSWER counts for the question.
 *   - AUDIO_REPORT: the microphone report (`audio report`): what the
 *     driver found for recording, in words. Root only (-EPERM), as the
 *     other diagnostics; -ERANGE when it didn't fit in `size` (cut, still
 *     ended).
 * -ENODEV from CAPTURE_OPEN and MIC_ASK: nothing to record from.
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
#define AUDIO_CAPTURE_OPEN  15u
#define AUDIO_CAPTURE_READ  16u
#define AUDIO_CAPTURE_STATUS 17u
#define AUDIO_CAPTURE_LIST  18u
#define AUDIO_CAPTURE_STOP  19u
#define AUDIO_MIC_INFO      20u
#define AUDIO_MIC_MUTE      21u
#define AUDIO_MIC_ASK       22u
#define AUDIO_MIC_QUESTIONS 23u
#define AUDIO_MIC_ANSWER    24u
#define AUDIO_MIC_APPS      25u
#define AUDIO_MIC_SET       26u
#define AUDIO_REPORT        27u
#define AUDIO_MIC_SHOW      28u
/* AUDIO_OP_COUNT is frozen in app interface v1 (src/abi/interface): the
 * ops 0-14 that version had. The ops that exist now are 0 ..
 * AUDIO_OP_END - 1; AUDIO_OP_END itself is refused with -EINVAL. */
#define AUDIO_OP_COUNT      15u         /* the ops of app interface v1       */
#define AUDIO_OP_END        29u         /* ops are 0 .. AUDIO_OP_END - 1     */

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

/* ---- the microphone (THE MICROPHONE above) ---------------------------- */

#define AUDIO_CAPTURE_BUFFER_MS_DEFAULT 1000u
#define AUDIO_CAPTURE_BUFFER_MS_MIN     100u
#define AUDIO_CAPTURE_BUFFER_MS_MAX     2000u
#define AUDIO_CAPTURE_STREAMS_MAX       8u      /* in all                    */
#define AUDIO_CAPTURE_PER_PROGRAM       2u
#define AUDIO_CAPTURE_RECENT_MS         3000u   /* ended, still listed       */
#define AUDIO_CAPTURE_LIST_MAX          (2u * AUDIO_CAPTURE_STREAMS_MAX)
#define AUDIO_REPORT_MAX                (64u * 1024)
#define AUDIO_MIC_SUBJECT_MAX           48      /* with its 0                */
#define AUDIO_MIC_APPS_MAX              64      /* remembered answers        */
#define AUDIO_MIC_QUESTIONS_MAX         8
#define AUDIO_MIC_APPS_PER_ACCOUNT      16      /* answers one account keeps */
#define AUDIO_MIC_QUESTIONS_PER_ACCOUNT 2       /* waiting at once           */
#define AUDIO_MIC_ASK_BUDGET            3       /* unanswered, then all wait */
#define AUDIO_MIC_ASK_WAIT_MS           120000u /* a question runs out       */
#define AUDIO_MIC_ASK_QUIET_MS          30000u  /* then: wait before asking  */

/* AUDIO_MIC_ANSWER's answers */
#define AUDIO_MIC_DENY                  0u
#define AUDIO_MIC_ALLOW                 1u
#define AUDIO_MIC_NOT_NOW               2u

/* AUDIO_CAPTURE_READ's last argument */
#define AUDIO_READ_WAIT             (1u << 0)

/* audio_capture_config.rate (0: AUDIO_SAMPLE_RATE) */
#define AUDIO_CAPTURE_RATE_MIN      8000u
#define AUDIO_CAPTURE_RATE_MAX      48000u

struct audio_capture_config {
    uint32_t channels;              /* 1 or 2                                 */
    uint32_t buffer_ms;             /* 0 or _BUFFER_MS_MIN .. _MAX            */
    uint32_t flags;                 /* 0                                      */
    uint32_t rate;                  /* 0 (48000) or _RATE_MIN .. _RATE_MAX    */
    uint32_t reserved[4];           /* 0                                      */
};

_Static_assert(sizeof(struct audio_capture_config) == 32, "ABI: audio_capture_config");

/* audio_capture_status.flags */
#define AUDIO_CAPTURE_FLAG_RUNNING  (1u << 0)   /* samples are coming in       */
#define AUDIO_CAPTURE_FLAG_MUTED    (1u << 1)   /* the mic mute: they are zero */
#define AUDIO_CAPTURE_FLAG_STOPPED  (1u << 2)   /* the person stopped it, or took
                                                   the permission back         */
#define AUDIO_CAPTURE_FLAG_BROKEN   (1u << 3)   /* the hardware failed for good */
#define AUDIO_CAPTURE_FLAG_JACK     (1u << 4)   /* a microphone jack has a plug */

struct audio_capture_status {
    uint64_t captured_frames;       /* frames put in the buffer since OPEN    */
    uint64_t read_frames;           /* ... and read by the program            */
    uint64_t lost_frames;           /* not kept: the buffer was full          */
    uint64_t time_ns;               /* CLOCK_ID_MONOTONIC when the last one
                                       captured was taken from the hardware   */
    uint32_t queued_frames;         /* captured, not read yet                 */
    uint32_t buffer_frames;
    uint32_t flags;                 /* AUDIO_CAPTURE_FLAG_*                   */
    uint32_t channels;
    uint32_t rate;                  /* the stream's (as asked at OPEN)        */
    uint32_t peak;                  /* loudest sample of the last ~50 ms,
                                       0..32767 (the level meter)             */
    char     source[32];            /* "Microphone jack", "Built-in microphone",
                                       "Line in"                              */
    uint32_t reserved[6];           /* 0                                      */
};

_Static_assert(sizeof(struct audio_capture_status) == 112, "ABI: audio_capture_status");

struct audio_capture_entry {
    int64_t  pid;                   /* 0: the kernel itself (its tests)       */
    uint32_t uid;
    uint32_t streams;               /* 0: ended in the last RECENT_MS         */
    uint64_t since_ns;              /* CLOCK_ID_MONOTONIC: its first stream   */
    char     name[40];              /* the program's name                     */
    char     subject[AUDIO_MIC_SUBJECT_MAX];  /* "app:NAME", "bin:NAME" ...   */
};

_Static_assert(sizeof(struct audio_capture_entry) == 112, "ABI: audio_capture_entry");

/* audio_mic_info.flags */
#define AUDIO_MIC_PRESENT     (1u << 0) /* there is something to record from  */
#define AUDIO_MIC_MUTED       (1u << 1)
#define AUDIO_MIC_JACK        (1u << 2) /* a microphone jack has a plug in it */
#define AUDIO_MIC_IN_USE      (1u << 3) /* a capture stream is open now       */
#define AUDIO_MIC_BROKEN      (1u << 4) /* the input failed for good          */

/* audio_mic_info.access: may the CALLER record? */
enum audio_mic_access {
    AUDIO_MIC_ACCESS_ALLOWED = 1,   /* the person allowed it (or root, kernel) */
    AUDIO_MIC_ACCESS_DENIED,        /* the person said no (Settings undoes it) */
    AUDIO_MIC_ACCESS_NOT_ASKED,     /* AUDIO_MIC_ASK asks the person           */
    AUDIO_MIC_ACCESS_ASKING,        /* a question is waiting for the person    */
    AUDIO_MIC_ACCESS_QUIET,         /* asked lately, unanswered: quiet_ms      */
    AUDIO_MIC_ACCESS_REFUSED,       /* no one can allow it (a service account,
                                       a subject too long): `rule` says why    */
};

struct audio_mic_info {
    uint32_t flags;                 /* AUDIO_MIC_*                            */
    uint32_t access;                /* enum audio_mic_access                  */
    uint32_t streams;               /* capture streams open now (everyone's)  */
    uint32_t quiet_ms;              /* ACCESS_QUIET: until it may ask again   */
    char     source[32];            /* what records (or would): "Line in"     */
    char     subject[AUDIO_MIC_SUBJECT_MAX];  /* who the caller counts as     */
    char     rule[96];              /* in words: what decides                 */
    uint32_t opened;                /* capture streams opened since boot      */
    uint32_t reserved;
    uint64_t last_ns;               /* CLOCK_ID_MONOTONIC: when a stream was
                                     * last open (0: never)                   */
};

_Static_assert(sizeof(struct audio_mic_info) == 208, "ABI: audio_mic_info");

#define AUDIO_MIC_QUESTION_WAITING  1u

struct audio_mic_question {
    uint32_t id;
    uint32_t uid;                   /* the account asked for                  */
    int64_t  pid;                   /* the program that asked                 */
    uint64_t asked_ns;              /* CLOCK_ID_MONOTONIC                     */
    uint32_t state;                 /* AUDIO_MIC_QUESTION_WAITING             */
    uint32_t reserved;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
    char     program[40];           /* its name                               */
};

_Static_assert(sizeof(struct audio_mic_question) == 120, "ABI: audio_mic_question");

/* audio_mic_app.flags */
#define AUDIO_MIC_APP_ALLOWED  (1u << 0)        /* else: denied                */
#define AUDIO_MIC_APP_IN_USE   (1u << 1)        /* records now                 */

struct audio_mic_app {
    uint32_t uid;
    uint32_t flags;                 /* AUDIO_MIC_APP_*                        */
    uint64_t reserved;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
};

_Static_assert(sizeof(struct audio_mic_app) == 64, "ABI: audio_mic_app");

#endif
