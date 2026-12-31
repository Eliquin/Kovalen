/*
 * capture.h - recording: the microphone's streams, for the system call
 * (proc/syscall_audio.c) and the tests. capture.c says how; abi/audio.h
 * THE MICROPHONE is the contract; docs/AUDIO.md the whole picture.
 */
#ifndef DRIVERS_AUDIO_CAPTURE_H
#define DRIVERS_AUDIO_CAPTURE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/audio.h"

struct audio_device;

struct kobject;
struct process;

/* Who opens a stream: a program (capture_who_of) or, for the kernel's own
 * tests, made up - pid 0 and `kernel` skip the person's permission. */
struct capture_who {
    int64_t  pid;
    uint32_t uid;
    bool     kernel;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
    char     name[40];
    int      subject_error;         /* mic_subject_of's (0: subject is good) */
};
void capture_who_of(const struct process *p, struct capture_who *out);

/* AUDIO_CAPTURE_OPEN: 0 and a new kobject (KOBJECT_AUDIO_CAPTURE), or
 * -EINVAL (configuration), -EACCES (not allowed: mic_access says why),
 * -ENODEV (nothing to record from), -EIO (the input failed for good),
 * -EAGAIN (the driver is still starting), -EMFILE / -ENFILE (limits),
 * -ENOMEM. */
int     capture_open(const struct capture_who *who, const struct audio_capture_config *config,
                     struct kobject **out);
/* AUDIO_CAPTURE_READ into `buffer` (a program's address if from_user):
 * bytes, 0, or -EINVAL (not whole frames, unknown flags), -EFAULT,
 * -EINTR, -ECANCELED, -EIO (abi/audio.h). */
int64_t capture_read(struct kobject *stream, void *buffer, size_t bytes, uint32_t flags,
                     bool from_user);
int     capture_status(struct kobject *stream, struct audio_capture_status *out);
/* Every program recording now (one entry each), then those whose streams
 * all ended within AUDIO_CAPTURE_RECENT_MS (streams 0); returns how many. */
size_t  capture_list(struct audio_capture_entry *out, size_t max);
/* End every stream of program `pid`: how many, or -ESRCH. */
int     capture_stop_pid(int64_t pid);
/* End `uid`'s streams of `subject` (its permission was taken back). */
int     capture_stop_subject(uint32_t uid, const char *subject);
/* Does `uid`'s `subject` record now? (For AUDIO_MIC_APPS.) */
bool    capture_in_use(uint32_t uid, const char *subject);
/* The mic mute (abi/audio.h). */
int     capture_set_mute(bool muted);
/* AUDIO_MIC_INFO's device half: flags, streams open, the source. */
void    capture_mic_state(uint32_t *flags, uint32_t *streams, char *source, size_t size);
/* `audio report`: into a kmalloc'd text (*out, *length). 0 or -ENOMEM. */
int     capture_report(char **out, size_t *length);
/* AUDIO_MIC_INFO's indicator half: streams opened since boot, and when
 * one was last open (now while one is; 0: never). */
void    capture_mic_seen(uint32_t *opened, uint64_t *last_ns);

/* The audio thread (audio.c), with audio.lock held, on every pass: copy
 * what the hardware recorded to the streams, watch the input's health.
 * True while recording (the thread then keeps its 5 ms period). */
bool    capture_pass_locked(void);

/* The microphone jack, looked at by audio.c's jack thread (K1301): with
 * audio.lock, is the input recording (then look; `generation` notes its
 * starts); without it, the codec's answer (plugged in?); with it again,
 * the answer applied - the input restarted on the other source if it
 * changed - unless the input stopped or restarted meanwhile. */
bool    capture_jack_watch_locked(uint64_t *generation);
bool    capture_jack_sense(struct audio_device *d);
void    capture_jack_apply_locked(uint64_t generation, bool jack);

/* Tests: capture streams alive (not stopped); how often the input was restarted after a
 * failure since boot; the next `count` position reads report a failed
 * input; the input back after a test broke it on purpose; total frames
 * the pump copied since boot; is the input running. */
unsigned capture_test_streams(void);
uint64_t capture_test_recoveries(void);
void     capture_test_inject_errors(unsigned count);
bool     capture_test_inject_errors_disarm(void);  /* ktest_knobs.c */
void     capture_test_restore(void);
uint64_t capture_test_frames(void);
bool     capture_test_running(void);
/* Tests: hold the pump off (as if the audio thread never came), or let
 * it run again. */
void     capture_test_hold_pump(bool hold);
/* Tests: the microphone jack's answer takes `ms` (a slow codec); the
 * jack answers applied since boot. */
void     capture_test_slow_mic_jack(uint32_t ms);
bool     capture_test_slow_mic_jack_disarm(void);  /* ktest_knobs.c */
uint64_t capture_test_jack_looks(void);

#endif
