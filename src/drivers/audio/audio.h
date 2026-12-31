/*
 * audio.h - sound for the rest of the kernel: one output, a volume, a
 * mute switch, and the mixer that lets every program play on it at once.
 * See audio.c (the device, the timing, the programs), mixer.c (the
 * samples) and hda.c (the hardware). Programs reach it through SYS_AUDIO
 * (abi/audio.h, proc/syscall_audio.c).
 */
#ifndef DRIVERS_AUDIO_AUDIO_H
#define DRIVERS_AUDIO_AUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/audio.h"

struct kobject;

/* How far ahead of what the device plays the mixer fills its buffer:
 * AUDIO_LEAD_MIN_MS normally, growing up to AUDIO_LEAD_MAX_MS after an
 * underrun (audio.c, TIMING). */
#define AUDIO_LEAD_MIN_MS    15
#define AUDIO_LEAD_MAX_MS    60
#define AUDIO_PERIOD_MS      5          /* the mixer runs this often      */

/* Start the driver in a thread of its own: the boot does not wait for the
 * hardware. Called once at boot, after pci_init(). */
void audio_init(void);

/* Wait (at most timeout_ms) until the driver has finished starting.
 * True if there is a sound device. */
bool audio_wait_ready(uint64_t timeout_ms);

/*
 * The refill trigger: "the device has played a period, mix more now".
 * The mixer thread wakes itself every AUDIO_PERIOD_MS with a precise
 * timer; a driver interrupt (HD Audio's buffer-complete, by MSI) may call
 * this to wake it at once. Safe from an interrupt handler and with any
 * lock held: it only wakes a thread.
 */
void audio_refill_now(void);

/* The first SYS_AUDIO operations (AUDIO_INFO .. AUDIO_FADE_OUT), without
 * the permission checks (those are in proc/syscall_audio.c), for the
 * CALLING program (its own AUDIO_PLAY stream; the kernel's when called
 * from a kernel thread). Each returns -ENODEV without a sound device,
 * -EAGAIN while it is still starting (after ~2 s), -EIO if it broke. */
int     audio_get_info(struct audio_info *out);
int     audio_set_volume(unsigned volume);              /* 0..100 */
int     audio_set_mute(bool muted);
/* Queue whole frames (48 kHz 16-bit stereo); never waits. Returns the
 * bytes taken (0: the buffer is full). `from_user`: `samples` is a
 * program's address (copied with copy_from_user: -EFAULT if bad). */
int64_t audio_play(const void *samples, size_t bytes, bool from_user);
int     audio_stop(void);
/* Fade what is queued out over `ms`, drop the rest; returns the bytes
 * dropped (abi/audio.h). */
int64_t audio_fade_out(unsigned ms);

/* Streams (abi/audio.h, STREAMS). They work without a sound device. The
 * kobject is of type KOBJECT_AUDIO_STREAM; the stream belongs to the
 * calling program. */
int     audio_stream_open(const struct audio_stream_config *config, struct kobject **out);
int64_t audio_stream_write(struct kobject *stream, const void *data, size_t bytes,
                           uint32_t flags, bool from_user);
int     audio_stream_pause(struct kobject *stream, bool pause);
int64_t audio_stream_flush(struct kobject *stream, unsigned fade_ms);
int     audio_stream_drain(struct kobject *stream, uint64_t timeout_ms);
int     audio_stream_set_volume(struct kobject *stream, unsigned volume, bool muted);
int     audio_stream_status(struct kobject *stream, struct audio_stream_status *out);

/* Programs (abi/audio.h, PROGRAMS). audio_list_programs fills up to
 * `max` and returns how many there are. */
size_t  audio_list_programs(struct audio_program *out, size_t max);
int     audio_set_program_volume(int64_t pid, unsigned volume, bool muted);
/* K116: forget every remembered program volume (the kernel tests: a test
 * that sets one must not leave it to the next). */
void    audio_forget_volumes(void);

/* For tests: the volume amplifier's state, read back from the codec.
 * -ENODEV, -ENOSYS (software volume), or 0. */
int     audio_read_hw_volume(unsigned *gain, bool *muted, unsigned *steps);

/* For tests: device underruns since boot and the output frames they
 * skipped; streams that exist; is it the null output; play into the null
 * output even though there is a device (false: back to the device);
 * does the device's buffer hold only silence outside what is queued for
 * it (never old sound); hold the mixer up for `ms` (to make it late on
 * purpose). */
uint64_t audio_device_underruns(uint64_t *skipped_frames);
unsigned audio_stream_count(void);
bool     audio_uses_null_output(void);
void     audio_force_null_output(bool on);
bool     audio_buffer_is_clean(void);
void     audio_hold_mixer_ms(unsigned ms);
/* Tests (audio.c, WHEN THE STREAM FAILS): the next `count` looks at the
 * device's position report a failed stream; how many times the stream
 * was restarted since boot; and the hardware back after the test broke
 * it on purpose (false: there is no hardware). */
void     audio_test_inject_stream_errors(unsigned count);
bool     audio_test_inject_stream_errors_disarm(void);  /* ktest_knobs.c */
uint64_t audio_stream_recoveries(void);
bool     audio_test_restore_hardware(void);
/* Tests (leakcheck.c): ended programs' streams closed now, and wait (up
 * to timeout_ms) until every closing stream has faded out and is freed,
 * and every ended program's record is gone - a program's sound plays out
 * after it ends, which a test measuring the whole system's memory (K510)
 * or counting the streams and programs (K1020) must not see half done. */
void     audio_test_settle(uint32_t timeout_ms);
/* K1193: the headphone jack's answer takes `ms` longer (a slow codec; 0:
 * as it is), and how many answers the jack thread applied so far. */
void     audio_test_slow_jack_sense(uint32_t ms);
bool     audio_test_slow_jack_sense_disarm(void);       /* ktest_knobs.c */
uint64_t audio_test_jack_checks(void);
uint64_t audio_test_passes(void);                       /* the mixer's passes */
struct audio_device;
struct audio_device *audio_test_hardware(void);           /* the sound card, or NULL */

/* For benchmarks (netaudio_bench.c): record how late each timed pass of
 * the mixer thread woke past its 5 ms deadline (ns), while the device
 * runs, up to AUDIO_BENCH_SAMPLES of them; take stops and copies them. */
#define AUDIO_BENCH_SAMPLES 2048
void     audio_bench_lateness_start(void);
size_t   audio_bench_lateness_take(uint64_t *out, size_t max);

#endif
