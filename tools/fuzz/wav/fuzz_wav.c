/*
 * fuzz_wav.c - the system's WAV reader (user/lib/wav.c: the Recorder's
 * whole-file reader and the format reader Music shares) with hostile
 * files. A file wav_parse takes must have its sound inside the file
 * (data_offset + data_bytes <= length, whole frames, a format it
 * promised: 1-2 channels, a container of 8/16/24/32 bits or 32/64-bit
 * float, a rate it plays at 1/1, 1/2 or 1/4), whether it was given the
 * whole file or only its head; converting every frame to 16 bits and
 * halving or quartering the rate must stay inside it too
 * (AddressSanitizer sees a read past the copy, which is exactly as long
 * as the input). The format reader alone, on the input's first bytes,
 * must promise only what it reads.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wav.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static void check_format(const struct wav_info *w)
{
    MUST(w->channels >= 1 && w->channels <= WAV_FORMAT_CHANNELS_MAX);
    MUST(w->rate >= WAV_FORMAT_RATE_MIN && w->rate <= WAV_FORMAT_RATE_MAX);
    MUST(w->is_float ? w->bits == 32 || w->bits == 64
                     : w->bits == 8 || w->bits == 16 || w->bits == 24 || w->bits == 32);
    MUST(w->valid_bits >= 1 && w->valid_bits <= w->bits);
    MUST(w->block_align == w->channels * w->bits / 8u);
}

static void check_file(const uint8_t *file, size_t size, const struct wav_info *w)
{
    check_format(w);
    MUST(w->channels == 1 || w->channels == 2);
    MUST(w->factor == 1 || w->factor == 2 || w->factor == 4);
    MUST(w->rate / w->factor >= WAV_RATE_MIN && w->rate / w->factor <= WAV_RATE_MAX);
    MUST(w->data_offset <= size && w->data_bytes <= size - w->data_offset);
    MUST(w->frames * w->block_align == w->data_bytes);
    static int16_t wide[2 * 256], out[2 * 256];
    for (uint64_t at = 0; at < w->frames; at += 256) {
        size_t n = w->frames - at < 256 ? (size_t)(w->frames - at) : 256;
        wav_to_s16(w, file + w->data_offset + at * w->block_align, n, wide);
        if (w->factor > 1)
            wav_decimate(wide, at, n, w->channels, w->factor, at / w->factor,
                         n / w->factor, out);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* An exact-size copy: a read one past the end is a crash. */
    uint8_t *file = malloc(size > 0 ? size : 1);
    MUST(file != NULL);
    memcpy(file, data, size);
    struct wav_info w;
    /* The whole file, its head as the Recorder reads it, and a shorter
     * head (a part of the file the input's length chooses). */
    size_t heads[3] = { size, size < WAV_HEAD_MAX ? size : WAV_HEAD_MAX, size / 3 };
    for (int i = 0; i < 3; i++) {
        uint8_t *head = malloc(heads[i] > 0 ? heads[i] : 1);
        MUST(head != NULL);
        memcpy(head, file, heads[i]);
        enum wav_error e = wav_parse(head, heads[i], size, &w);
        MUST((unsigned)e < WAV_ERROR_COUNT);
        MUST(wav_error_text(e) != NULL);
        if (e == WAV_OK) {
            MUST(w.data_offset <= size);
            check_file(file, size, &w);
        }
        free(head);
    }
    /* The format reader alone (Music's way in). */
    memset(&w, 0, sizeof w);
    enum wav_error e = wav_parse_format(file, size, &w);
    MUST((unsigned)e < WAV_ERROR_COUNT);
    if (e == WAV_OK) {
        check_format(&w);
        if (size >= w.block_align)
            for (unsigned c = 0; c < w.channels; c++)
                (void)wav_sample(&w, file + c * (w.bits / 8u));
    }
    free(file);
    return 0;
}
