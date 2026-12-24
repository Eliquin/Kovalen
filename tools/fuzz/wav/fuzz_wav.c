/*
 * fuzz_wav.c - the Recorder's WAV reader (user/programs/recorder/wav.c)
 * with hostile files. A file it takes must have its sound inside the
 * file (data_offset + data_bytes <= length, whole frames, a format it
 * promised: 1-2 channels, 8/16/24 bits, 8000-48000 Hz), and converting
 * every frame to 16 bits must stay inside it too (AddressSanitizer sees
 * a read past the copy, which is exactly as long as the input).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wav.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* An exact-size copy: a read one past the end is a crash. */
    uint8_t *file = malloc(size > 0 ? size : 1);
    MUST(file != NULL);
    memcpy(file, data, size);
    struct wav_info w;
    enum wav_error e = wav_parse(file, size, &w);
    MUST((unsigned)e < WAV_ERROR_COUNT);
    MUST(wav_error_text(e) != NULL);
    if (e == WAV_OK) {
        MUST(w.channels == 1 || w.channels == 2);
        MUST(w.bits == 8 || w.bits == 16 || w.bits == 24);
        MUST(w.rate >= WAV_RATE_MIN && w.rate <= WAV_RATE_MAX);
        MUST(w.block_align == w.channels * w.bits / 8u);
        MUST(w.data_offset <= size && w.data_bytes <= size - w.data_offset);
        MUST(w.frames * w.block_align == w.data_bytes);
        MUST(w.data_bytes <= WAV_DATA_MAX);
        int16_t out[512];
        for (size_t at = 0; at < w.frames; at += 256) {
            size_t n = w.frames - at < 256 ? w.frames - at : 256;
            wav_to_s16(&w, file, at, n, out);
        }
    }
    free(file);
    return 0;
}
