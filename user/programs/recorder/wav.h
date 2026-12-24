/*
 * wav.h - WAV files for the Recorder: a strict reader and the writer
 * (docs/AUDIO.md "The Recorder"). Pure - no system calls, no memory of
 * its own - so the app, the host test (tests/host/wav_test.c) and the
 * fuzzer (tools/fuzz/wav) run the same code.
 *
 * WHAT IS READ. RIFF/WAVE with one "fmt " chunk before one "data" chunk;
 * other chunks (LIST, fact, cue, ...) are stepped over, each by its size
 * and pad byte. The format: PCM (tag 1), or WAVE_FORMAT_EXTENSIBLE (tag
 * 0xFFFE) whose sub-format is PCM; 1 or 2 channels; 8, 16 or 24 bits;
 * 8000-48000 Hz (the rates the sound streams play; abi/audio.h). A file
 * is hostile input: every size is checked against the file and the
 * limits below, the header's numbers must agree with each other
 * (block_align = channels * bits / 8, byte rate = rate * block_align),
 * and a file that breaks any rule is refused with the rule that decided
 * (wav_error_text) - never guessed at. One leniency, as most players: a
 * data chunk that ends in a partial frame plays its whole frames.
 *
 * WHAT IS WRITTEN. 16-bit PCM, the canonical 44-byte header: what any
 * program reads.
 */
#ifndef RECORDER_WAV_H
#define RECORDER_WAV_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WAV_HEADER_BYTES   44
#define WAV_RATE_MIN       8000u
#define WAV_RATE_MAX       48000u
/* The most sound the Recorder holds: an hour of 48 kHz 16-bit stereo
 * (~660 MiB) is more than memory allows, so files are limited to 512 MiB
 * of samples; the app's own limit (RECORDER_MAX_SECONDS) is lower. */
#define WAV_DATA_MAX       (512u * 1024 * 1024)

enum wav_error {
    WAV_OK = 0,
    WAV_TOO_SHORT,          /* not even a RIFF header                      */
    WAV_NOT_RIFF,           /* no "RIFF" ... "WAVE"                        */
    WAV_BAD_RIFF_SIZE,      /* the RIFF size and the file disagree         */
    WAV_BAD_CHUNK,          /* a chunk runs past the end of the RIFF       */
    WAV_NO_FORMAT,          /* no "fmt " before "data"                     */
    WAV_TWO_FORMATS,
    WAV_BAD_FORMAT_SIZE,    /* "fmt " not 16, 18 or 40 bytes               */
    WAV_NOT_PCM,            /* compressed, float, or another sub-format    */
    WAV_CHANNELS,           /* not 1 or 2                                  */
    WAV_BITS,               /* not 8, 16 or 24                             */
    WAV_RATE,               /* outside 8000-48000 Hz                       */
    WAV_INCONSISTENT,       /* block_align or the byte rate don't agree    */
    WAV_NO_DATA,            /* no "data" chunk                             */
    WAV_DATA_TOO_BIG,       /* past WAV_DATA_MAX                           */
    WAV_ERROR_COUNT
};

struct wav_info {
    uint16_t channels;
    uint16_t bits;
    uint32_t rate;
    uint32_t block_align;           /* bytes per frame                    */
    size_t   data_offset;           /* where the samples start            */
    size_t   data_bytes;            /* whole frames only                  */
    size_t   frames;
};

/* Read the header of the file in `file` (all `length` bytes of it). */
enum wav_error wav_parse(const uint8_t *file, size_t length, struct wav_info *out);
/* "the file says it is PCM but its block size doesn't match" ... */
const char *wav_error_text(enum wav_error e);

/* The samples of frames [first, first + count) as 16-bit, keeping the
 * channels: 8-bit (unsigned, centred on 128) is shifted up, 24-bit keeps
 * its top 16 bits. `out` holds count * info->channels samples. The
 * frames must be within info->frames (the caller's bound). */
void wav_to_s16(const struct wav_info *info, const uint8_t *file, size_t first, size_t count,
                int16_t *out);

/* The 44-byte header of 16-bit PCM with `channels`, `rate` and
 * `data_bytes` of samples (at most WAV_DATA_MAX). */
void wav_header(uint8_t out[WAV_HEADER_BYTES], uint16_t channels, uint32_t rate,
                uint32_t data_bytes);

#endif
