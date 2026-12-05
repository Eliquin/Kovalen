/*
 * audio.h - sound for the rest of the kernel: one output, a volume, a
 * mute switch. See audio.c (the samples) and hda.c (the hardware).
 * Programs reach it through SYS_AUDIO (abi/audio.h, proc/syscall_audio.c).
 */
#ifndef DRIVERS_AUDIO_AUDIO_H
#define DRIVERS_AUDIO_AUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/audio.h"

/* Start the driver in a thread of its own: the boot does not wait for the
 * hardware. Called once at boot, after pci_init(). */
void audio_init(void);

/* Wait (at most timeout_ms) until the driver has finished starting.
 * True if there is a sound device. */
bool audio_wait_ready(uint64_t timeout_ms);

/* The SYS_AUDIO operations, without the permission checks (those are in
 * proc/syscall_audio.c). Each returns -ENODEV without a sound device,
 * -EAGAIN while it is still starting (after ~2 s), -EIO if it broke. */
int     audio_get_info(struct audio_info *out);
int     audio_set_volume(unsigned volume);              /* 0..100 */
int     audio_set_mute(bool muted);
/* Queue whole frames (48 kHz 16-bit stereo); never waits. Returns the
 * bytes taken (0: the buffer is full). `from_user`: `samples` is a
 * program's address (copied with copy_from_user: -EFAULT if bad). */
int64_t audio_play(const void *samples, size_t bytes, bool from_user);
int     audio_stop(void);
/* Fade what is queued out over `ms` (after what the hardware may already
 * have read), drop the rest; returns the bytes dropped (abi/audio.h). */
int64_t audio_fade_out(unsigned ms);

/* For tests: the volume amplifier's state, read back from the codec.
 * -ENODEV, -ENOSYS (software volume), or 0. */
int     audio_read_hw_volume(unsigned *gain, bool *muted, unsigned *steps);

#endif
