/*
 * resample.h - the capture resampler: 48 kHz 16-bit frames in, the same
 * at a lower rate (8000..48000 frames a second) out, through a proper
 * low-pass filter so nothing above the new rate's Nyquist frequency
 * folds back into the sound (K662). resample.c says how; capture.c runs
 * one per capture stream whose rate isn't 48 kHz.
 *
 * Whole numbers only (the kernel never uses the FPU), no allocation: the
 * state is this struct, kept inside the stream.
 */
#ifndef DRIVERS_AUDIO_RESAMPLE_H
#define DRIVERS_AUDIO_RESAMPLE_H

#include <stdint.h>
#include <stdbool.h>

#define RESAMPLE_IN_RATE    48000u
#define RESAMPLE_RATE_MIN   8000u
#define RESAMPLE_RATE_MAX   48000u
/* Input frames kept: the widest filter (at 8000) spans 2 * 108 + 1. */
#define RESAMPLE_HISTORY    256u

struct resampler {
    uint32_t rate;                      /* frames a second out              */
    uint32_t channels;                  /* 1 or 2                           */
    uint32_t half;                      /* taps each side of the centre     */
    uint32_t num;                       /* next output at base + num / rate */
    uint64_t base;                      /*   (in input frames)              */
    uint64_t in_total;                  /* input frames pushed so far       */
    int16_t  history[RESAMPLE_HISTORY * 2];
};

/* Ready `r` for `rate` (RESAMPLE_RATE_MIN..MAX) and `channels` (1, 2):
 * false (and nothing set up) for anything else. */
bool resampler_init(struct resampler *r, uint32_t rate, uint32_t channels);

/* Give it the next input frame (`channels` samples). When that completes
 * an output frame, it is written to `out` (`channels` samples) and true
 * is returned; at most one output frame per input frame, since the rate
 * only goes down. An output frame is ready `half` input frames after its
 * own time (the filter looks ahead: 0.4 ms at 44.1 kHz, 2.3 ms at 8 kHz). */
bool resampler_push(struct resampler *r, const int16_t *frame, int16_t *out);

/* Taps (input frames) the filter reads per output frame: the cost
 * (2 * half + 1). */
uint32_t resampler_taps(const struct resampler *r);

#endif
