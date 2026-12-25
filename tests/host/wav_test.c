/*
 * wav_test.c - the system's WAV reader and writer (user/lib/wav.c: the
 * Recorder's and Music's) on the build machine, with the sanitizers: a
 * file of each kind it plays (PCM, float, WAVE_FORMAT_EXTENSIBLE, 96 and
 * 192 kHz), each rule it refuses by, the conversions to 16 bits, the
 * rate halving's filter measured (flat passband, 80 dB stopband, exact
 * in blocks), the header it writes read back, and a hundred thousand
 * random damages of good files - after each, whatever the answer, a file
 * taken must have its sound inside the file.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wav.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("wav_test: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static uint8_t file[200000];
static uint16_t ext_sub = 1;            /* make()'s extensible sub-format */
static uint16_t ext_valid;              /* and its valid bits (0: = bits)  */

/* The whole of `file`'s first `n` bytes is the file. */
static enum wav_error parse(size_t n, struct wav_info *w)
{
    return wav_parse(file, n, n, w);
}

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
        put16(file + at + 8 + 18, ext_valid != 0 ? ext_valid : bits);
        static const uint8_t guid[16] = { 1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA,
                                          0, 0x38, 0x9B, 0x71 };
        memcpy(file + at + 8 + 24, guid, 16);
        put16(file + at + 8 + 24, ext_sub);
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
    CHECK(parse(n, &w) == WAV_OK);
    CHECK(w.channels == 2 && w.bits == 16 && w.rate == 48000 && w.block_align == 4);
    CHECK(w.frames == 100 && w.data_bytes == 400 && w.data_offset == 44);
    n = make(1, 1, 8000, 8, 10, 5);             /* a LIST chunk, odd: pad byte */
    CHECK(parse(n, &w) == WAV_OK);
    CHECK(w.frames == 10 && w.data_offset == 12 + 8 + 6 + 8 + 16 + 8);
    n = make(0xFFFE, 2, 44100, 24, 7, 0);
    CHECK(parse(n, &w) == WAV_OK);
    CHECK(w.bits == 24 && w.block_align == 6 && w.frames == 7);
    /* Float, 32- and 64-bit; extensible float; 24 valid bits in 32. */
    n = make(3, 2, 44100, 32, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && w.is_float && w.bits == 32 && w.factor == 1);
    n = make(3, 1, 48000, 64, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && w.is_float && w.bits == 64 && w.block_align == 8);
    ext_sub = 3;
    n = make(0xFFFE, 2, 48000, 32, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && w.is_float && w.bits == 32);
    ext_sub = 1;
    ext_valid = 24;
    n = make(0xFFFE, 2, 48000, 32, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && !w.is_float && w.bits == 32 && w.valid_bits == 24);
    ext_valid = 20;
    n = make(0xFFFE, 1, 48000, 24, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && w.bits == 24 && w.valid_bits == 20);
    ext_valid = 0;
    n = make(1, 2, 48000, 32, 5, 0);
    CHECK(parse(n, &w) == WAV_OK && !w.is_float && w.bits == 32);
    /* 96 and 88.2 kHz play halved, 192 and 176.4 kHz quartered. */
    static const struct { uint32_t rate, factor; } rates[] = {
        { 8000, 1 }, { 48000, 1 }, { 88200, 2 }, { 96000, 2 }, { 64000, 2 },
        { 176400, 4 }, { 192000, 4 },
    };
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        n = make(1, 2, rates[i].rate, 16, 8, 0);
        CHECK(parse(n, &w) == WAV_OK && w.factor == rates[i].factor);
    }
    /* A longer fmt (some writers pad it) is read for its first 16. */
    n = make(1, 2, 48000, 16, 10, 0);
    memmove(file + 36 + 4, file + 36, n - 36);
    memset(file + 36, 0, 4);
    put32(file + 16, 20);
    put32(file + 4, (uint32_t)(n + 4 - 8));
    CHECK(parse(n + 4, &w) == WAV_OK && w.frames == 10 && w.data_offset == 48);
    /* The head may be shorter than the file: only the chunks' heads and
     * the format need to be in it. */
    n = make(1, 2, 48000, 16, 100, 0);
    CHECK(wav_parse(file, 44, n, &w) == WAV_OK && w.frames == 100);
    CHECK(wav_parse(file, 40, n, &w) == WAV_HEAD_TOO_LONG);
    /* Trailing bytes after the RIFF are left alone. */
    n = make(1, 1, 22050, 16, 4, 0);
    CHECK(parse(n + 100, &w) == WAV_OK);
    /* A partial last frame: its whole frames play. */
    n = make(1, 2, 48000, 16, 3, 0);
    put32(file + 40, 13);
    put32(file + 4, 36 + 13);
    CHECK(parse(44 + 13, &w) == WAV_OK);
    CHECK(w.frames == 3 && w.data_bytes == 12);
}

static void test_refused(void)
{
    struct wav_info w;
    size_t n;
    CHECK(parse(11, &w) == WAV_TOO_SHORT);
    CHECK(wav_parse(NULL, 100, 100, &w) == WAV_TOO_SHORT);
    CHECK(wav_parse(file, 100, 50, &w) == WAV_TOO_SHORT);      /* head past the file */
    n = make(1, 2, 48000, 16, 10, 0);
    file[0] = 'X';
    CHECK(parse(n, &w) == WAV_NOT_RIFF);
    n = make(1, 2, 48000, 16, 10, 0);
    CHECK(parse(n - 1, &w) == WAV_BAD_RIFF_SIZE);    /* cut short */
    put32(file + 4, 2);
    CHECK(parse(n, &w) == WAV_BAD_RIFF_SIZE);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 40, 1000);                     /* data past the RIFF */
    CHECK(parse(n, &w) == WAV_BAD_CHUNK);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 16, 0xFFFFFFF0u);              /* fmt size huge */
    CHECK(parse(n, &w) == WAV_BAD_CHUNK);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 16, 14);                       /* fmt shorter than 16 */
    CHECK(parse(n, &w) == WAV_BAD_FORMAT_SIZE);
    n = make(2, 2, 48000, 16, 10, 0);           /* ADPCM */
    CHECK(parse(n, &w) == WAV_NOT_PCM);
    n = make(1, 6, 48000, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_CHANNELS);        /* a real format, not for the Recorder */
    n = make(1, 9, 48000, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_FORMAT_CHANNELS); /* no real format */
    n = make(1, 0, 48000, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_FORMAT_CHANNELS);
    n = make(1, 2, 48000, 40, 10, 0);           /* 40 bits: no such container */
    CHECK(parse(n, &w) == WAV_BITS);
    n = make(1, 2, 48000, 12, 10, 0);           /* 12 bits in a 3-byte stereo frame */
    CHECK(parse(n, &w) == WAV_INCONSISTENT);
    n = make(3, 2, 48000, 16, 10, 0);           /* 16-bit float */
    CHECK(parse(n, &w) == WAV_BITS);
    n = make(1, 2, 7999, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_RATE);
    n = make(1, 2, 100002, 16, 10, 0);          /* above 96 kHz, not a multiple of 4 */
    CHECK(parse(n, &w) == WAV_RATE);
    n = make(1, 1, 48001, 16, 10, 0);           /* odd: can't be halved */
    CHECK(parse(n, &w) == WAV_RATE);
    n = make(1, 2, 3999, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_FORMAT_RATE);
    n = make(1, 2, 192004, 16, 10, 0);
    CHECK(parse(n, &w) == WAV_FORMAT_RATE);
    n = make(1, 2, 48000, 16, 10, 0);
    put16(file + 32, 2);                        /* block align wrong */
    CHECK(parse(n, &w) == WAV_INCONSISTENT);
    n = make(1, 2, 48000, 16, 10, 0);
    put32(file + 28, 1234);                     /* byte rate wrong */
    CHECK(parse(n, &w) == WAV_INCONSISTENT);
    n = make(0xFFFE, 2, 48000, 16, 10, 0);
    file[12 + 8 + 24] = 2;                      /* sub-format: ADPCM */
    CHECK(parse(n, &w) == WAV_NOT_PCM);
    n = make(0xFFFE, 2, 48000, 16, 10, 0);
    file[12 + 8 + 39] ^= 1;                     /* another GUID altogether */
    CHECK(parse(n, &w) == WAV_NOT_PCM);
    n = make(0xFFFE, 2, 48000, 16, 10, 0);
    put16(file + 12 + 8 + 16, 0);               /* cbSize too small */
    CHECK(parse(n, &w) == WAV_BAD_FORMAT_SIZE);
    n = make(0xFFFE, 2, 48000, 24, 10, 0);
    put16(file + 12 + 8 + 18, 32);              /* more valid bits than the sample */
    CHECK(parse(n, &w) == WAV_INCONSISTENT);
    /* The chunks before the sound must be within the head given. */
    n = make(1, 1, 48000, 16, 4, 70001);
    CHECK(wav_parse(file, WAV_HEAD_MAX, n, &w) == WAV_HEAD_TOO_LONG);
    CHECK(parse(n, &w) == WAV_OK);              /* the whole file: fine */
    /* Two formats; data before the format; no data at all. */
    n = make(1, 1, 48000, 16, 0, 0);
    memmove(file + 36 + 24, file + 36, 8);
    memcpy(file + 36, file + 12, 24);
    put32(file + 4, (uint32_t)(n + 24 - 8));
    CHECK(parse(n + 24, &w) == WAV_TWO_FORMATS);
    n = make(1, 1, 48000, 16, 0, 0);
    memcpy(file + 12, "data", 4);
    put32(file + 16, 0);
    put32(file + 4, 12);
    CHECK(parse(20, &w) == WAV_NO_FORMAT);
    n = make(1, 1, 48000, 16, 0, 0);
    put32(file + 4, 36 - 8);                    /* the RIFF ends after fmt */
    CHECK(parse(36, &w) == WAV_NO_DATA);
    for (int e = 0; e < WAV_ERROR_COUNT; e++)
        CHECK(wav_error_text((enum wav_error)e) != NULL &&
              strcmp(wav_error_text((enum wav_error)e), "unknown") != 0);
    CHECK(strcmp(wav_error_text(WAV_ERROR_COUNT), "unknown") == 0);
}

static void putf(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    put32(p, v);
}

static void test_conversions(void)
{
    struct wav_info w;
    int16_t out[16];
    size_t n = make(1, 1, 8000, 8, 4, 0);
    file[44] = 0; file[45] = 128; file[46] = 255; file[47] = 129;
    CHECK(parse(n, &w) == WAV_OK);
    wav_to_s16(&w, file + w.data_offset, 4, out);
    CHECK(out[0] == -32768 && out[1] == 0 && out[2] == 32512 && out[3] == 256);
    n = make(1, 2, 48000, 24, 2, 0);
    CHECK(parse(n, &w) == WAV_OK);
    file[44] = 0x11; file[45] = 0x34; file[46] = 0x12;       /* 0x123411 -> 0x1234 */
    file[47] = 0x00; file[48] = 0x00; file[49] = 0x80;       /* most negative */
    wav_to_s16(&w, file + w.data_offset, 1, out);
    CHECK(out[0] == 0x1234 && out[1] == -32768);
    n = make(1, 2, 48000, 16, 3, 0);
    CHECK(parse(n, &w) == WAV_OK);
    wav_to_s16(&w, file + w.data_offset + 4, 2, out);         /* frames 1 and 2 */
    CHECK(out[0] == (int16_t)(file[48] | file[49] << 8));
    n = make(1, 1, 48000, 32, 2, 0);
    CHECK(parse(n, &w) == WAV_OK);
    put32(file + 44, 0x12345678u);
    put32(file + 48, 0x80000000u);
    wav_to_s16(&w, file + w.data_offset, 2, out);
    CHECK(out[0] == 0x1234 && out[1] == -32768);
    CHECK(wav_sample(&w, file + 44) == 0x123456);
    /* Float: scaled, clipped (16 bits can't hold past 1.0), NaN silent. */
    n = make(3, 1, 48000, 32, 6, 0);
    CHECK(parse(n, &w) == WAV_OK);
    putf(file + 44, 0.5f); putf(file + 48, -1.0f); putf(file + 52, 2.0f);
    putf(file + 56, -9.0f); putf(file + 60, NAN); putf(file + 64, 0.25f);
    wav_to_s16(&w, file + w.data_offset, 6, out);
    CHECK(out[0] == 16384 && out[1] == -32768 && out[2] == 32767 && out[3] == -32768);
    CHECK(out[4] == 0 && out[5] == 8192);
    CHECK(wav_sample(&w, file + 52) == 2 << 23);              /* Music keeps 2.0 */
    CHECK(wav_sample(&w, file + 56) == -4 * (1 << 23));       /* clipped at 4x */
    n = make(3, 1, 48000, 64, 2, 0);
    CHECK(parse(n, &w) == WAV_OK);
    double d = -0.25;
    uint64_t bits;
    memcpy(&bits, &d, 8);
    put32(file + 44, (uint32_t)bits);
    put32(file + 48, (uint32_t)(bits >> 32));
    d = 1e300;
    memcpy(&bits, &d, 8);
    put32(file + 52, (uint32_t)bits);
    put32(file + 56, (uint32_t)(bits >> 32));
    wav_to_s16(&w, file + w.data_offset, 2, out);
    CHECK(out[0] == -8192 && out[1] == 32767);
    /* The writer's header reads back. */
    uint8_t h[WAV_HEADER_BYTES + 8];
    wav_header(h, 1, 48000, 8);
    memset(h + 44, 0, 8);
    CHECK(wav_parse(h, sizeof h, sizeof h, &w) == WAV_OK);
    CHECK(w.channels == 1 && w.rate == 48000 && w.bits == 16 && w.frames == 4);
}

/* The rate halving: a sine's amplitude after the filter. */
static double through(unsigned factor, double hz, uint32_t rate)
{
    enum { IN = 8192 };
    static int16_t in[IN], out[IN];
    for (int i = 0; i < IN; i++)
        in[i] = (int16_t)lrint(16000.0 * sin(2 * M_PI * hz * i / rate));
    size_t count = IN / factor;
    wav_decimate(in, 0, IN, 1, factor, 0, count, out);
    /* Away from the ends (where the input stops): the largest swing. */
    int peak = 0;
    for (size_t i = 200; i < count - 200; i++)
        peak = abs(out[i]) > peak ? abs(out[i]) : peak;
    return peak / 16000.0;
}

static void test_decimate(void)
{
    /* Flat where it is heard (to 20 kHz of the 48 kHz output) ... */
    for (double hz = 100; hz <= 20000; hz += 1000) {
        CHECK(fabs(through(2, hz, 96000) - 1.0) < 0.002);
        CHECK(fabs(through(4, hz, 192000) - 1.0) < 0.002);
    }
    /* ... and gone (80 dB, so under 2 of 16000) from 28 kHz, so nothing
     * folds back into what is heard. */
    for (double hz = 28000; hz < 48000; hz += 1500)
        CHECK(through(2, hz, 96000) < 0.00015);
    for (double hz = 28000; hz < 96000; hz += 3500)
        CHECK(through(4, hz, 192000) < 0.00015);
    /* A constant stays exactly that (the taps sum to one), in stereo,
     * each channel its own. */
    static int16_t in[2 * 1000], out[2 * 250], part[2 * 250];
    for (int i = 0; i < 1000; i++) {
        in[2 * i] = 12345;
        in[2 * i + 1] = (int16_t)(i * 37 % 20000 - 10000);
    }
    wav_decimate(in, 0, 1000, 2, 4, 0, 250, out);
    for (int i = 20; i < 230; i++)
        CHECK(out[2 * i] == 12345);
    /* In blocks, each given the frames its filter reaches, the result is
     * the same as all at once (playing from any place is exact). */
    for (size_t first = 0; first < 250; first += 50) {
        size_t lo = first * 4 > WAV_DECIMATE_REACH ? first * 4 - WAV_DECIMATE_REACH : 0;
        size_t hi = (first + 49) * 4 + WAV_DECIMATE_REACH + 1;
        if (hi > 1000)
            hi = 1000;
        wav_decimate(in + 2 * lo, lo, hi - lo, 2, 4, first, 50, part + 2 * first);
    }
    CHECK(memcmp(out, part, sizeof out) == 0);
    /* Frames outside what is given are silence, never read. */
    wav_decimate(in + 2 * 500, 500, 1, 2, 2, 250, 1, out);
    CHECK(out[0] == (int16_t)((in[1000] * 536871306LL + (1 << 29)) >> 30));
}

/* Damage good files at random; nothing taken may point outside. */
static void test_random(void)
{
    srand(1);
    struct wav_info w;
    int16_t out[4096];
    for (int round = 0; round < 100000; round++) {
        static const uint16_t tags[] = { 1, 3, 0xFFFE };
        uint16_t tag = tags[round % 3];
        ext_sub = round % 5 == 0 ? 3 : 1;
        uint16_t bits = tag == 3 || ext_sub == 3 ? (uint16_t)(32 * (1 + round % 2))
                                                 : (uint16_t)(8 * (1 + round % 4));
        size_t n = make(tag, 1 + round % 2, 8000 + (uint32_t)(round * 7) % 184001, bits,
                        (uint32_t)(round % 50), round % 7);
        int damages = 1 + rand() % 4;
        for (int d = 0; d < damages; d++)
            file[rand() % (n + 8)] = (uint8_t)rand();
        size_t length = (size_t)rand() % (n + 16);
        size_t head = length > 0 ? (size_t)rand() % length + 1 : 0;
        for (int whole = 0; whole < 2; whole++) {
            if (wav_parse(file, whole ? length : head, length, &w) != WAV_OK)
                continue;
            checks++;
            if (w.data_offset > length || w.data_bytes > length - w.data_offset ||
                w.frames * w.block_align != w.data_bytes || w.channels > 2 ||
                (w.factor != 1 && w.factor != 2 && w.factor != 4)) {
                failures++;
                printf("wav_test: FAILED round %d: sound outside the file\n", round);
            } else if (w.frames * w.channels <= 4096) {
                wav_to_s16(&w, file + w.data_offset, (size_t)w.frames, out);
            }
        }
    }
}

int main(void)
{
    test_good();
    test_refused();
    test_conversions();
    test_decimate();
    test_random();
    printf("wav_test: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
