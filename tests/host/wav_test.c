/*
 * wav_test.c - the Recorder's WAV reader and writer (user/programs/
 * recorder/wav.c) on the build machine, with the sanitizers: a file of
 * each kind it plays, each rule it refuses by, the conversions to 16
 * bits, the header it writes read back, and a hundred thousand random
 * damages of good files - after each, whatever the answer, a file taken
 * must have its sound inside the file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wav.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("wav_test: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static uint8_t file[4096];

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

/* A file: header, an optional LIST chunk of `junk` bytes (odd sizes get
 * their pad byte), fmt, data of `frames` frames. Returns its length. */
static size_t make(uint16_t tag, uint16_t channels, uint32_t rate, uint16_t bits,
                   uint32_t frames, uint32_t junk)
{
    memset(file, 0, sizeof file);
    size_t at = 12;
    if (junk > 0) {
        memcpy(file + at, "LIST", 4);
        put32(file + at + 4, junk);
        at += 8 + junk + (junk & 1);
    }
    uint16_t align = channels * bits / 8;
    memcpy(file + at, "fmt ", 4);
    if (tag == 0xFFFE) {
        put32(file + at + 4, 40);
        put16(file + at + 8 + 16, 22);
        put16(file + at + 8 + 18, bits);
        static const uint8_t guid[16] = { 1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA,
                                          0, 0x38, 0x9B, 0x71 };
        memcpy(file + at + 8 + 24, guid, 16);
    } else {
        put32(file + at + 4, 16);
    }
    put16(file + at + 8, tag);
    put16(file + at + 10, channels);
    put32(file + at + 12, rate);
    put32(file + at + 16, rate * align);
    put16(file + at + 20, align);
    put16(file + at + 22, bits);
    at += 8 + (tag == 0xFFFE ? 40 : 16);
    memcpy(file + at, "data", 4);
    put32(file + at + 4, frames * align);
    for (uint32_t i = 0; i < frames * align; i++)
        file[at + 8 + i] = (uint8_t)(i * 7 + 3);
    at += 8 + frames * align;
    memcpy(file, "RIFF", 4);
    put32(file + 4, (uint32_t)at - 8);
    memcpy(file + 8, "WAVE", 4);
    return at;
}

static void test_good(void)
{
    struct wav_info w;
    size_t n = make(1, 2, 48000, 16, 100, 0);
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    CHECK(w.channels == 2 && w.bits == 16 && w.rate == 48000 && w.block_align == 4);
    CHECK(w.frames == 100 && w.data_bytes == 400 && w.data_offset == 44);
    n = make(1, 1, 8000, 8, 10, 5);             /* a LIST chunk, odd: pad byte */
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    CHECK(w.frames == 10 && w.data_offset == 12 + 8 + 6 + 8 + 16 + 8);
    n = make(0xFFFE, 2, 44100, 24, 7, 0);
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    CHECK(w.bits == 24 && w.block_align == 6 && w.frames == 7);
    /* Trailing bytes after the RIFF are left alone. */
    n = make(1, 1, 22050, 16, 4, 0);
    CHECK(wav_parse(file, n + 100, &w) == WAV_OK);
    /* A partial last frame: its whole frames play. */
    n = make(1, 2, 48000, 16, 3, 0);
    put32(file + 40, 13);
    put32(file + 4, 36 + 13);
    CHECK(wav_parse(file, 44 + 13, &w) == WAV_OK);
    CHECK(w.frames == 3 && w.data_bytes == 12);
}

static void test_refused(void)
{
    struct wav_info w;
    size_t n;
    CHECK(wav_parse(file, 11, &w) == WAV_TOO_SHORT);
    CHECK(wav_parse(NULL, 100, &w) == WAV_TOO_SHORT);
    n = make(1, 2, 48000, 16, 10, 0);
    file[0] = 'X';
    CHECK(wav_parse(file, n, &w) == WAV_NOT_RIFF);
    n = make(1, 2, 48000, 16, 10, 0);
    CHECK(wav_parse(file, n - 1, &w) == WAV_BAD_RIFF_SIZE);    /* cut short */
    put32(file + 4, 2);
    CHECK(wav_parse(file, n, &w) == WAV_BAD_RIFF_SIZE);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 40, 1000);                     /* data past the RIFF */
    CHECK(wav_parse(file, n, &w) == WAV_BAD_CHUNK);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 16, 0xFFFFFFF0u);              /* fmt size huge */
    CHECK(wav_parse(file, n, &w) == WAV_BAD_CHUNK);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 16, 20);
    CHECK(wav_parse(file, n, &w) == WAV_BAD_FORMAT_SIZE);
    n = make(3, 2, 48000, 32, 10, 0);           /* float */
    CHECK(wav_parse(file, n, &w) == WAV_NOT_PCM);
    n = make(1, 6, 48000, 16, 10, 0);
    CHECK(wav_parse(file, n, &w) == WAV_CHANNELS);
    n = make(1, 2, 48000, 12, 10, 0);
    CHECK(wav_parse(file, n, &w) == WAV_BITS);
    n = make(1, 2, 96000, 16, 10, 0);
    CHECK(wav_parse(file, n, &w) == WAV_RATE);
    n = make(1, 2, 7999, 16, 10, 0);
    CHECK(wav_parse(file, n, &w) == WAV_RATE);
    n = make(1, 2, 48000, 16, 10, 0);
    put16(file + 32, 2);                        /* block align wrong */
    CHECK(wav_parse(file, n, &w) == WAV_INCONSISTENT);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 28, 1234);                     /* byte rate wrong */
    CHECK(wav_parse(file, n, &w) == WAV_INCONSISTENT);
    n = make(0xFFFE, 2, 48000, 16, 10, 0);
    file[12 + 8 + 24] = 3;                      /* sub-format: float */
    CHECK(wav_parse(file, n, &w) == WAV_NOT_PCM);
    n = make(0xFFFE, 2, 48000, 24, 10, 0);
    put16(file + 12 + 8 + 18, 20);              /* 20 valid bits of 24 */
    CHECK(wav_parse(file, n, &w) == WAV_BITS);
    /* Two formats; data before the format; no data at all. */
    n = make(1, 1, 48000, 16, 0, 0);
    memmove(file + 36 + 24, file + 36, 8);
    memcpy(file + 36, file + 12, 24);
    put32(file + 4, (uint32_t)(n + 24 - 8));
    CHECK(wav_parse(file, n + 24, &w) == WAV_TWO_FORMATS);
    n = make(1, 1, 48000, 16, 0, 0);
    memcpy(file + 12, "data", 4);
    put32(file + 16, 0);
    put32(file + 4, 12);
    CHECK(wav_parse(file, 20, &w) == WAV_NO_FORMAT);
    n = make(1, 1, 48000, 16, 0, 0);
    put32(file + 4, 36 - 8);                    /* the RIFF ends after fmt */
    CHECK(wav_parse(file, 36, &w) == WAV_NO_DATA);
    CHECK(strcmp(wav_error_text(WAV_RATE), "the sample rate is outside 8000-48000 Hz") == 0);
    CHECK(strcmp(wav_error_text(WAV_ERROR_COUNT), "unknown") == 0);
}

static void test_conversions(void)
{
    struct wav_info w;
    int16_t out[16];
    size_t n = make(1, 1, 8000, 8, 4, 0);
    file[44] = 0; file[45] = 128; file[46] = 255; file[47] = 129;
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    wav_to_s16(&w, file, 0, 4, out);
    CHECK(out[0] == -32768 && out[1] == 0 && out[2] == 32512 && out[3] == 256);
    n = make(1, 2, 48000, 24, 2, 0);
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    file[44] = 0x11; file[45] = 0x34; file[46] = 0x12;       /* 0x123411 -> 0x1234 */
    file[47] = 0x00; file[48] = 0x00; file[49] = 0x80;       /* most negative */
    wav_to_s16(&w, file, 0, 1, out);
    CHECK(out[0] == 0x1234 && out[1] == -32768);
    n = make(1, 2, 48000, 16, 3, 0);
    CHECK(wav_parse(file, n, &w) == WAV_OK);
    wav_to_s16(&w, file, 1, 2, out);                          /* frames 1 and 2 */
    CHECK(out[0] == (int16_t)(file[48] | file[49] << 8));
    /* The writer's header reads back. */
    uint8_t h[WAV_HEADER_BYTES + 8];
    wav_header(h, 1, 48000, 8);
    memset(h + 44, 0, 8);
    CHECK(wav_parse(h, sizeof h, &w) == WAV_OK);
    CHECK(w.channels == 1 && w.rate == 48000 && w.bits == 16 && w.frames == 4);
}

/* Damage good files at random; nothing taken may point outside. */
static void test_random(void)
{
    srand(1);
    struct wav_info w;
    int16_t out[4096];
    for (int round = 0; round < 100000; round++) {
        size_t n = make(round % 3 == 0 ? 0xFFFE : 1, 1 + round % 2, 8000 + round % 40001,
                        (uint16_t)(8 * (1 + round % 3)), (uint32_t)(round % 50), round % 7);
        int damages = 1 + rand() % 4;
        for (int d = 0; d < damages; d++)
            file[rand() % (n + 8)] = (uint8_t)rand();
        size_t length = (size_t)rand() % (n + 16);
        if (wav_parse(file, length, &w) == WAV_OK) {
            checks++;
            if (w.data_offset > length || w.data_bytes > length - w.data_offset ||
                w.frames * w.block_align != w.data_bytes || w.channels * w.frames > 4096 * 4) {
                failures++;
                printf("wav_test: FAILED round %d: sound outside the file\n", round);
            } else if (w.frames * w.channels <= 4096) {
                wav_to_s16(&w, file, 0, w.frames, out);
            }
        }
    }
}

int main(void)
{
    test_good();
    test_refused();
    test_conversions();
    test_random();
    printf("wav_test: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
