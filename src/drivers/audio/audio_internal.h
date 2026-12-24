/*
 * audio_internal.h - what audio.c shares with capture.c, the
 * microphone's half of the audio layer: its lock, the sound device, and
 * "has the driver started". Nothing outside drivers/audio uses these.
 *
 * Every call into the driver (struct audio_device, struct audio_input)
 * is made with audio_lock() held (audio_device.h: the driver has no lock
 * of its own), and so are capture.c's lists.
 */
#ifndef DRIVERS_AUDIO_AUDIO_INTERNAL_H
#define DRIVERS_AUDIO_AUDIO_INTERNAL_H

struct audio_device;

void audio_lock(void);
void audio_unlock(void);
/* The sound device found at boot (NULL: none, or still starting). With
 * audio_lock() held. Not the null output: recording needs hardware. */
struct audio_device *audio_hardware_locked(void);
/* 0 once the driver has started (waiting up to ~2.5 s for it), else
 * -EAGAIN. */
int audio_started(void);

#endif
