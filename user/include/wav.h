/*
 * wav.h - WAV files, one reader for the whole system (user/lib/wav.c):
 * the Recorder (user/programs/recorder) and Music's WAV decoder
 * (user/programs/music/wav.c) read the format description and the
 * samples with the same code (K666). Pure - no system calls, no memory
 * of its own - so the apps, the host test (tests/host/wav_test.c) and the
 * fuzzer (tools/fuzz/wav) run the same code.
 *
 * THE FORMAT DESCRIPTION ("fmt ", wav_parse_format). Read by both apps:
 *   tag 1      PCM: 8-bit unsigned, 16-, 24- and 32-bit signed
 *   tag 3      IEEE float: 32- and 64-bit
 *   tag 0xFFFE WAVE_FORMAT_EXTENSIBLE: the real format is its sub-format
 *              GUID, KSDATAFORMAT_SUBTYPE_PCM or _IEEE_FLOAT (the whole
 *              GUID is compared: another GUID is another format)
 * 1 to 8 channels, 4000 to 192000 Hz. The container (bits per sample in
 * the file) is block_align / channels and must be one of the sizes
 * above; the meaningful bits (wBitsPerSample, or the extensible "valid
 * bits") may be fewer (20 bits in 24, 24 in 32), never more. Anything
 * else - ADPCM, A-law, mu-law, MP3 inside a WAV - is refused with the
 * rule that decided (wav_error_text).
 *
 * THE WHOLE FILE (wav_parse, the Recorder's strict reader). RIFF/WAVE
 * with one "fmt " chunk before one "data" chunk; other chunks (LIST,
 * fact, cue, ...) are stepped over, each by its size and pad byte. Every
 * size is checked against the file, the byte rate must agree with the
 * rate and block size, and the file must be one the Recorder can play:
 * mono or stereo, 8000-48000 Hz (the sound streams' rates, abi/audio.h),
 * or a rate the Recorder halves or quarters into that range (88.2, 96,
 * 176.4 and 192 kHz files: `factor`, wav_decimate). Only the file's
 * first bytes are needed: the chunks before the sound must lie within
 * WAV_HEAD_MAX bytes (the caller reads at most that much, then the
 * samples as it plays). One leniency, as most players: a data chunk
 * that ends in a partial frame plays its whole frames. Music keeps its
 * own lenient chunk walk (it plays files whose sizes a crashed recorder
 * left as 0 or 0xFFFFFFFF) but reads the format with wav_parse_format.
 *
 * WHAT IS WRITTEN. 16-bit PCM, the canonical 44-byte header: what any
 * program reads.
 */
#ifndef KOVALEN_WAV_H
#define KOVALEN_WAV_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WAV_HEADER_BYTES   44
/* How far into a file wav_parse looks for the sound (the chunks before
 * "data", with their LIST tags, fit easily: 64 KiB). */
#define WAV_HEAD_MAX       65536u
/* What the sound streams play (abi/audio.h AUDIO_STREAM_RATE_*). */
#define WAV_RATE_MIN       8000u
#define WAV_RATE_MAX       48000u
/* What a format description may say. */
#define WAV_FORMAT_CHANNELS_MAX  8u
#define WAV_FORMAT_RATE_MIN      4000u
#define WAV_FORMAT_RATE_MAX      192000u
/* The most samples a 16-bit file this library writes can hold: the RIFF
 * size (36 + data) must fit in 32 bits. */
#define WAV_WRITE_DATA_MAX (0xFFFFFFFFu - 36u)
/* wav_decimate's filter reaches this many input frames to each side of
 * the one an output frame stands on (the 4x filter's half length). */
#define WAV_DECIMATE_REACH 63u

enum wav_error {
    WAV_OK = 0,
    WAV_TOO_SHORT,          /* not even a RIFF header                      */
    WAV_NOT_RIFF,           /* no "RIFF" ... "WAVE"                        */
    WAV_BAD_RIFF_SIZE,      /* the RIFF size and the file disagree         */
    WAV_BAD_CHUNK,          /* a chunk runs past the end of the RIFF       */
    WAV_NO_FORMAT,          /* no "fmt " before "data"                     */
    WAV_TWO_FORMATS,
    WAV_BAD_FORMAT_SIZE,    /* "fmt " too short for what its tag says      */
    WAV_NOT_PCM,            /* compressed, or another sub-format           */
    WAV_CHANNELS,           /* the Recorder: not 1 or 2                    */
    WAV_BITS,               /* no container size we read                   */
    WAV_RATE,               /* the Recorder: a rate it can't play          */
    WAV_INCONSISTENT,       /* block_align or the byte rate don't agree    */
    WAV_NO_DATA,            /* no "data" chunk                             */
    WAV_HEAD_TOO_LONG,      /* the sound starts past WAV_HEAD_MAX          */
    WAV_FORMAT_CHANNELS,    /* the description says 0 or more than 8       */
    WAV_FORMAT_RATE,        /* the description says < 4000 or > 192000 Hz  */
    WAV_ERROR_COUNT
};

struct wav_info {
    uint16_t channels;
    uint16_t bits;                  /* the container: 8, 16, 24, 32 or 64 */
    uint16_t valid_bits;            /* meaningful bits, <= bits           */
    bool     is_float;              /* IEEE float (32 or 64 bits)         */
    uint32_t rate;                  /* the file's, Hz                     */
    uint32_t block_align;           /* bytes per frame                    */
    uint32_t byte_rate;             /* as the file says                   */
    /* wav_parse only: */
    uint32_t factor;                /* 1, 2 or 4: played at rate / factor */
    uint64_t data_offset;           /* where the samples start            */
    uint64_t data_bytes;            /* whole frames only                  */
    uint64_t frames;
};

/* Read a "fmt " chunk's `size` bytes at `fmt`: the channels, rate,
 * container, valid bits and whether it is float. Fills only those. */
enum wav_error wav_parse_format(const uint8_t *fmt, size_t size, struct wav_info *out);

/* Read the file whose first `head_length` bytes are at `head` and which
 * is `file_length` bytes long in all (head_length <= file_length; pass
 * min(file_length, WAV_HEAD_MAX) bytes). Checks the file as the
 * Recorder plays it (see above). */
enum wav_error wav_parse(const uint8_t *head, size_t head_length, uint64_t file_length,
                         struct wav_info *out);
/* "the file says it is PCM but its block size doesn't match" ... */
const char *wav_error_text(enum wav_error e);

/* One sample at `p` (bits / 8 bytes of a frame), full scale at 2^23:
 * 8-bit is centred on 128 and shifted up, 16-bit is shifted up 8, 24-bit
 * is as it is, 32-bit keeps its top 24 bits. Float is scaled by 2^23 and
 * clipped at four times full scale (a float file may go past 1.0; NaN
 * is silence). */
int32_t wav_sample(const struct wav_info *info, const uint8_t *p);

/* `count` frames starting at `frames` (block_align bytes each) as 16-bit,
 * keeping the channels: wav_sample's value without its low 8 bits,
 * clipped to 16 bits. `out` holds count * info->channels samples. */
void wav_to_s16(const struct wav_info *info, const uint8_t *frames, size_t count,
                int16_t *out);

/*
 * Lower the rate by `factor` (2 or 4) for playing: output frame n is the
 * input around frame n * factor through a low-pass filter (a Kaiser-
 * windowed sinc, flat to 0.001 dB up to 20 kHz of a 48 kHz output, 80 dB
 * down from 28 kHz, so nothing audible folds back). `in` holds input
 * frames [in_first, in_first + in_count); a frame outside them counts
 * as silence (it is never read). So the caller gives every frame of the
 * sound within WAV_DECIMATE_REACH of n * factor, for each n in
 * [out_first, out_first + out_count), and the frames before the sound's
 * start and past its end are the silence they should be. Writes
 * out_count * channels samples to `out`.
 */
void wav_decimate(const int16_t *in, uint64_t in_first, size_t in_count, unsigned channels,
                  unsigned factor, uint64_t out_first, size_t out_count, int16_t *out);

/* The 44-byte header of 16-bit PCM with `channels`, `rate` and
 * `data_bytes` of samples (at most WAV_WRITE_DATA_MAX). */
void wav_header(uint8_t out[WAV_HEADER_BYTES], uint16_t channels, uint32_t rate,
                uint32_t data_bytes);

#endif
