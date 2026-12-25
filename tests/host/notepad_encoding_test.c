/*
 * notepad_encoding_test.c - Notepad's text encodings (user/programs/
 * notepad/encoding.c, K559) on the build machine, with the sanitizers:
 * what encoding_detect calls each kind of file (and what it must not
 * guess), every byte of Windows-1252 and every 16-bit unit of UTF-16
 * read and written back unchanged, lone surrogates kept, text an
 * encoding can't hold refused at the right place, the encoder fed in
 * pieces cut anywhere, and encoding_size equal to what is written.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "encoding.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("notepad_encoding_test: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static enum text_encoding detect(const char *bytes, size_t n, size_t *bom)
{
    return encoding_detect((const uint8_t *)bytes, n, bom);
}

/* Encode all of `text` in pieces of `piece` bytes (0: whole); the bytes
 * written, or -1 with *bad. */
static long encode(enum text_encoding e, const char *text, size_t n, size_t piece,
                   uint8_t *out, uint64_t *bad)
{
    struct text_encoder enc;
    encoder_start(&enc, e);
    size_t w = 0;
    for (size_t at = 0; at < n || (n == 0 && at == 0);) {
        size_t take = piece == 0 || n - at < piece ? n - at : piece;
        long put = encoder_put(&enc, text + at, take, out + w, bad);
        if (put < 0)
            return -1;
        w += (size_t)put;
        at += take;
        if (n == 0)
            break;
    }
    long end = encoder_finish(&enc, out + w, bad);
    return end < 0 ? -1 : (long)(w + (size_t)end);
}

static void test_detect(void)
{
    size_t bom;
    CHECK(detect("\xEF\xBB\xBFhi", 5, &bom) == ENC_UTF8_BOM && bom == 3);
    CHECK(detect("\xFF\xFEh\0", 4, &bom) == ENC_UTF16LE && bom == 2);
    CHECK(detect("\xFE\xFF\0h", 4, &bom) == ENC_UTF16BE && bom == 2);
    CHECK(detect("plain text\n", 11, &bom) == ENC_UTF8 && bom == 0);
    CHECK(detect("", 0, &bom) == ENC_UTF8);
    CHECK(detect("caf\xC3\xA9\n", 6, &bom) == ENC_UTF8);
    CHECK(detect("caf\xE9 au lait\n", 13, &bom) == ENC_CP1252);       /* Latin-1 */
    CHECK(detect("\x93quoted\x94", 8, &bom) == ENC_CP1252);
    /* A UTF-8 file with one damaged byte stays UTF-8 (kept as it is). */
    CHECK(detect("caf\xC3\xA9 \xE9", 7, &bom) == ENC_UTF8);
    /* No BOM: UTF-16 only when every sign agrees. */
    CHECK(detect("H\0i\0\r\0\n\0", 8, &bom) == ENC_UTF16LE && bom == 0);
    CHECK(detect("\0H\0i\0\r\0\n", 8, &bom) == ENC_UTF16BE && bom == 0);
    CHECK(detect("H\0i\0!", 5, &bom) != ENC_UTF16LE);                /* odd length */
    CHECK(detect("H\0\0\0", 4, &bom) == ENC_UTF8);                   /* a NUL unit */
    CHECK(detect("H\0\x01\0", 4, &bom) == ENC_UTF8);                 /* a control unit */
    CHECK(detect("H\0\0\xD8i\0", 6, &bom) == ENC_UTF8);              /* lone surrogate */
    CHECK(detect("Hi\0x", 4, &bom) == ENC_UTF8);                     /* too few zeros */
    CHECK(detect("H\0i\0j\0\x41\x42", 8, &bom) == ENC_UTF16LE);     /* three in four */
    CHECK(detect("\x2D\x4E\x87\x65", 4, &bom) == ENC_CP1252);        /* CJK: no zero bytes */
    /* A binary file is no Windows text: as it is (Notepad: read-only). */
    CHECK(detect("\x7F" "ELF\0\0\x90", 7, &bom) == ENC_UTF8);
}

static void test_round_trips(void)
{
    static uint8_t bytes[256 * 2], again[256 * 4];
    static char text[256 * 6];
    uint64_t bad = 0;
    /* Every byte of Windows-1252, the five undefined ones included. */
    for (int i = 0; i < 256; i++)
        bytes[i] = (uint8_t)i;
    long n = encoding_decode(ENC_CP1252, bytes, 256, text);
    CHECK(n > 0 && (size_t)n <= encoding_decoded_max(ENC_CP1252, 256));
    CHECK(memcmp(text + 0x80, "\xE2\x82\xAC", 3) == 0);               /* 0x80: euro */
    for (size_t piece = 0; piece < 5; piece++) {
        long m = encode(ENC_CP1252, text, (size_t)n, piece, again, &bad);
        CHECK(m == 256 && memcmp(again, bytes, 256) == 0);
    }
    CHECK(encoding_size(ENC_CP1252, text, (size_t)n) == 256);
    /* Every 16-bit unit of UTF-16, both orders, lone surrogates too. */
    static uint8_t units[65536 * 2], back[65536 * 2 + 8];
    static char wide[65536 * 3];
    for (int big = 0; big < 2; big++) {
        enum text_encoding e = big ? ENC_UTF16BE : ENC_UTF16LE;
        for (uint32_t u = 0; u < 65536; u++) {
            units[2 * u + (big ? 0 : 1)] = (uint8_t)(u >> 8);
            units[2 * u + (big ? 1 : 0)] = (uint8_t)u;
        }
        n = encoding_decode(e, units, sizeof units, wide);
        CHECK(n > 0 && (size_t)n <= encoding_decoded_max(e, sizeof units));
        long m = encode(e, wide, (size_t)n, 0, back, &bad);
        CHECK(m == (long)sizeof units && memcmp(back, units, sizeof units) == 0);
        m = encode(e, wide, (size_t)n, 7, back, &bad);
        CHECK(m == (long)sizeof units && memcmp(back, units, sizeof units) == 0);
        CHECK(encoding_size(e, wide, (size_t)n) == sizeof units);
        CHECK(encoding_decode(e, units, 3, wide) == -1);              /* odd length */
    }
    /* A surrogate pair is one character of four UTF-8 bytes. */
    n = encoding_decode(ENC_UTF16LE, (const uint8_t *)"\x3D\xD8\x00\xDE", 4, text);
    CHECK(n == 4 && memcmp(text, "\xF0\x9F\x98\x80", 4) == 0);
    /* Random UTF-16 cut into random pieces. */
    srand(7);
    for (int round = 0; round < 2000; round++) {
        size_t count = (size_t)(rand() % 300) * 2;
        for (size_t i = 0; i < count; i++)
            units[i] = (uint8_t)(rand() % 4 == 0 ? 0xD8 + rand() % 8 : rand());
        enum text_encoding e = round & 1 ? ENC_UTF16BE : ENC_UTF16LE;
        n = encoding_decode(e, units, count, wide);
        long m = encode(e, wide, (size_t)n, 1 + (size_t)(rand() % 9), back, &bad);
        CHECK(m == (long)count && memcmp(back, units, count) == 0);
    }
}

static void test_refusals(void)
{
    uint8_t out[64];
    uint64_t bad = 99;
    /* An emoji can't be Windows-1252: refused where it starts. */
    CHECK(encode(ENC_CP1252, "a\xF0\x9F\x98\x80" "b", 6, 0, out, &bad) == -1 && bad == 1);
    CHECK(encode(ENC_CP1252, "ab\xF0\x9F\x98\x80", 6, 3, out, &bad) == -1 && bad == 2);
    /* U+0080 is not Windows-1252 either (0x80 is the euro sign). */
    CHECK(encode(ENC_CP1252, "x\xC2\x80", 3, 0, out, &bad) == -1 && bad == 1);
    /* Bytes that aren't UTF-8 can't be UTF-16 or Windows-1252. */
    CHECK(encode(ENC_UTF16LE, "ok\xFFok", 5, 0, out, &bad) == -1 && bad == 2);
    CHECK(encode(ENC_CP1252, "ok\xC3", 3, 0, out, &bad) == -1 && bad == 2);  /* cut short */
    CHECK(encode(ENC_UTF16BE, "\xE2\x82", 2, 1, out, &bad) == -1 && bad == 0);
    /* UTF-8 passes as it is, whatever it holds. */
    CHECK(encode(ENC_UTF8, "\xFF\xFE", 2, 0, out, &bad) == 2 && memcmp(out, "\xFF\xFE", 2) == 0);
    uint8_t b[3];
    CHECK(encoding_bom(ENC_UTF8, b) == 0 && encoding_bom(ENC_UTF8_BOM, b) == 3 &&
          encoding_bom(ENC_UTF16BE, b) == 2 && b[0] == 0xFE);
    for (int e = 0; e < ENC_COUNT; e++)
        CHECK(encoding_name((enum text_encoding)e)[0] != '\0');
    CHECK(strcmp(encoding_name(ENC_CP1252), "Windows-1252") == 0);
}

int main(void)
{
    test_detect();
    test_round_trips();
    test_refusals();
    printf("notepad_encoding_test: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
