/*
 * fuzz_json_string.c - the Task Manager's JSON string writer
 * (user/programs/taskmgr/json_string.c, `taskmgr --json`) with random
 * texts and buffer sizes. Its input is outside data (program and account
 * names), so every output is checked to be a valid JSON string: it fits
 * its buffer and ends there, starts and ends with a quote, holds no raw
 * control character, every backslash starts a whole escape, and the rest
 * is valid UTF-8. With room enough nothing is cut: decoding the output
 * gives the input back, each invalid byte as U+FFFD.
 *
 * Since K1790 the pieces come from user/lib/json_text.c, the escaper
 * every /bin command's --json uses, so this fuzzes that one too; and the
 * strict reader json_whole (user/lib/json_write.c) must accept every
 * output and survive the raw input as a document.
 *
 * Input: the first byte picks the buffer size (3..258, or 0..2 to check
 * the refusal); the rest is the text, which may hold NULs (they end it).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "json_string.h"
#include "json_write.h"             /* json_whole: the strict reader */

#define MUST(c) do { if (!(c)) abort(); } while (0)

/* The length of the valid UTF-8 sequence at s, or 0 (as RFC 3629). */
static size_t utf8_valid(const unsigned char *s, size_t left)
{
    if (s[0] < 0x80)
        return 1;
    size_t n = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    if (s[0] < 0xC2 || s[0] > 0xF4 || left < n)
        return 0;
    for (size_t i = 1; i < n; i++)
        if ((s[i] & 0xC0) != 0x80)
            return 0;
    if (s[0] == 0xE0 && s[1] < 0xA0)
        return 0;                       /* overlong */
    if (s[0] == 0xED && s[1] >= 0xA0)
        return 0;                       /* a surrogate */
    if (s[0] == 0xF0 && s[1] < 0x90)
        return 0;                       /* overlong */
    if (s[0] == 0xF4 && s[1] >= 0x90)
        return 0;                       /* past U+10FFFF */
    return n;
}

static char out[260 + 8];
static char big[4096 * 6 + 8];

/* Check one JSON string of `n` bytes; with `whole`, that it decodes to
 * text[0..length) (invalid bytes as U+FFFD). */
static void check(const char *o, size_t n, const unsigned char *text, size_t length, bool whole)
{
    MUST(n >= 2 && o[0] == '"' && o[n - 1] == '"' && o[n] == '\0');
    size_t at = 0;                      /* where in the text the output is */
    for (size_t i = 1; i < n - 1;) {
        unsigned char c = (unsigned char)o[i];
        MUST(c >= 0x20 && c != 0x7F && c != '"');
        if (c == '\\') {
            MUST(i + 1 < n - 1);
            char e = o[i + 1];
            if (e == '"' || e == '\\') {
                if (whole)
                    MUST(at < length && text[at] == (unsigned char)e);
                at++;
                i += 2;
                continue;
            }
            if (e == 'n' || e == 'r' || e == 't') {
                if (whole)
                    MUST(at < length && text[at] == (e == 'n' ? '\n' : e == 'r' ? '\r' : '\t'));
                at++;
                i += 2;
                continue;
            }
            MUST(e == 'u' && i + 5 < n - 1);
            char hex[5] = { o[i + 2], o[i + 3], o[i + 4], o[i + 5], 0 };
            MUST(strspn(hex, "0123456789abcdef") == 4);
            unsigned long v = strtoul(hex, NULL, 16);
            if (v == 0xFFFD) {
                if (whole)
                    MUST(at < length && utf8_valid(text + at, length - at) == 0);
            } else {
                MUST(v < 0x20 || v == 0x7F);
                if (whole)
                    MUST(at < length && text[at] == v);
            }
            at++;
            i += 6;
            continue;
        }
        size_t u = utf8_valid((const unsigned char *)o + i, n - 1 - i);
        MUST(u > 0);
        if (whole)
            MUST(at + u <= length && memcmp(text + at, o + i, u) == 0);
        at += u;
        i += u;
    }
    if (whole)
        MUST(at == length);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0)
        return 0;
    size_t buffer = data[0] + 1u;       /* 1..256 */
    if (buffer > 3)
        buffer += 2;
    const unsigned char *text = data + 1;
    size_t length = size - 1;
    if (length > 4096)
        length = 4096;
    size_t text_length = strnlen((const char *)text, length);

    memset(out, 0x55, sizeof out);
    size_t n = json_string(out, buffer, (const char *)text, length);
    if (buffer < 3) {
        MUST(n == 0);
        MUST(buffer == 0 || out[0] == '\0');
        return 0;
    }
    MUST(n < buffer);                   /* never past its buffer */
    for (size_t i = buffer; i < sizeof out; i++)
        MUST(out[i] == 0x55);
    check(out, n, text, text_length, false);

    /* With room for every byte as an escape, nothing is cut. */
    size_t m = json_string(big, sizeof big, (const char *)text, length);
    check(big, m, text, text_length, true);
    /* A cut output is the start of the whole one, closed with a quote. */
    MUST(n <= m && memcmp(out, big, n - 1) == 0);
    /* The strict reader the commands' self-tests and /bin/jsoncheck use
     * (K1790) takes every string the writer makes, cut or whole, and is
     * fed the raw input too: it must never read past the end or crash. */
    MUST(json_whole(out) && json_whole(big));
    static char raw[4096 + 1];
    memcpy(raw, text, text_length);
    raw[text_length] = '\0';
    (void)json_whole(raw);
    return 0;
}
