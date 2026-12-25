/*
 * fuzz_notepad_encoding.c - Notepad's text encodings (user/programs/
 * notepad/encoding.c, K559) with hostile bytes, two ways:
 *
 *   as a FILE: whatever encoding_detect calls it, decoding stays inside
 *   the room encoding_decoded_max promised (an exact-size buffer:
 *   AddressSanitizer sees one byte past it), and encoding the text again
 *   - in pieces cut where the input's own bytes say - gives back exactly
 *   the bytes after the byte order mark. Nothing a file holds is lost.
 *
 *   as TEXT the person typed: encoding it into each encoding either
 *   works, and then decoding the result gives back the same text, or
 *   stops at a place inside the text (never silently dropping or
 *   replacing a character); encoding_size is what was written.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "encoding.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

/* Encode text[0..n) in pieces of 1 + (piece byte) bytes. */
static long encode(enum text_encoding e, const char *text, size_t n, const uint8_t *cuts,
                   size_t cut_count, uint8_t *out, uint64_t *bad)
{
    struct text_encoder enc;
    encoder_start(&enc, e);
    size_t w = 0, at = 0, k = 0;
    while (at < n) {
        size_t piece = cut_count > 0 ? 1 + (size_t)(cuts[k++ % cut_count] % 16) : n;
        size_t take = n - at < piece ? n - at : piece;
        long put = encoder_put(&enc, text + at, take, out + w, bad);
        if (put < 0) {
            MUST(*bad < n);
            return -1;
        }
        MUST((size_t)put <= 2 * take + 4);
        w += (size_t)put;
        at += take;
    }
    long end = encoder_finish(&enc, out + w, bad);
    if (end < 0) {
        MUST(*bad < n);
        return -1;
    }
    return (long)(w + (size_t)end);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint64_t bad;
    /* As a file. */
    size_t bom;
    enum text_encoding e = encoding_detect(data, size, &bom);
    MUST((unsigned)e < ENC_COUNT && bom <= size);
    size_t body = size - bom, room = encoding_decoded_max(e, body);
    char *text = malloc(room > 0 ? room : 1);
    MUST(text != NULL);
    long n = encoding_decode(e, data + bom, body, text);
    if (n >= 0) {
        MUST((size_t)n <= room);
        uint8_t *back = malloc(2 * (size_t)n + 8);
        MUST(back != NULL);
        long m = encode(e, text, (size_t)n, data, size, back, &bad);
        MUST(m == (long)body && memcmp(back, data + bom, body) == 0);
        MUST(encoding_size(e, text, (size_t)n) == body);
        free(back);
    } else {
        MUST(e == ENC_UTF16LE || e == ENC_UTF16BE);
        MUST(bom == 2 && body % 2 == 1);        /* only a BOM'd odd file */
    }
    free(text);
    /* As text typed in. */
    for (int t = ENC_UTF16LE; t < ENC_COUNT; t++) {
        enum text_encoding to = (enum text_encoding)t;
        uint8_t *bytes = malloc(2 * size + 8);
        MUST(bytes != NULL);
        long m = encode(to, (const char *)data, size, data, size, bytes, &bad);
        if (m >= 0) {
            MUST(encoding_size(to, (const char *)data, size) == (uint64_t)m);
            size_t again_room = encoding_decoded_max(to, (size_t)m);
            char *again = malloc(again_room > 0 ? again_room : 1);
            MUST(again != NULL);
            long k = encoding_decode(to, bytes, (size_t)m, again);
            MUST(k == (long)size && memcmp(again, data, size) == 0);
            free(again);
        }
        free(bytes);
    }
    return 0;
}
