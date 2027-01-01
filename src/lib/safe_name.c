/*
 * safe_name.c - a name made safe to print on a terminal. See safe_name.h
 * for what is escaped and why (audit 13: names on ext4 may carry terminal
 * control sequences).
 *
 * The UTF-8 check follows RFC 3629: a lead byte C2-DF takes one
 * continuation byte, E0-EF two, F0-F4 three; overlong forms (E0 followed
 * by 80-9F, F0 by 80-8F), the UTF-16 surrogates (ED A0-BF) and code points
 * past U+10FFFF (F4 90-BF) are not valid. Anything else is escaped byte by
 * byte, so no sequence a terminal could act on survives.
 */
#include "lib/safe_name.h"
#include <stdint.h>
#include <stdbool.h>

static const char hex[] = "0123456789abcdef";

/* The length of the valid UTF-8 sequence at `p` (2-4), or 0. */
static size_t utf8_length(const uint8_t *p)
{
    uint8_t b = p[0];
    size_t n;
    uint8_t low = 0x80, high = 0xBF;    /* the second byte's range */
    if (b >= 0xC2 && b <= 0xDF) {
        n = 2;
    } else if (b >= 0xE0 && b <= 0xEF) {
        n = 3;
        if (b == 0xE0)
            low = 0xA0;                 /* overlong */
        else if (b == 0xED)
            high = 0x9F;                /* surrogates */
    } else if (b >= 0xF0 && b <= 0xF4) {
        n = 4;
        if (b == 0xF0)
            low = 0x90;                 /* overlong */
        else if (b == 0xF4)
            high = 0x8F;                /* past U+10FFFF */
    } else {
        return 0;
    }
    if (p[1] < low || p[1] > high)
        return 0;
    for (size_t i = 2; i < n; i++)
        if (p[i] < 0x80 || p[i] > 0xBF)  /* (a '\0' ends it: not valid) */
            return 0;
    return n;
}

/* safe_name and safe_text: `text` keeps line breaks and tabs, and
 * leaves backslashes as they are (a message, not a name to retype). */
static size_t make_safe(const char *in, char *out, size_t size, bool text)
{
    size_t used = 0;
    const uint8_t *p = (const uint8_t *)in;
    if (size == 0)
        return 0;
    while (*p != '\0') {
        char piece[8];
        size_t length = 0, take = 1;
        size_t n = utf8_length(p);
        if (n == 2 && p[0] == 0xC2 && p[1] <= 0x9F) {
            /* A C1 control written in UTF-8. */
            piece[0] = '\\'; piece[1] = 'u'; piece[2] = '0'; piece[3] = '0';
            piece[4] = hex[p[1] >> 4]; piece[5] = hex[p[1] & 15];
            length = 6;
            take = 2;
        } else if (n > 0) {
            for (size_t i = 0; i < n; i++)
                piece[i] = (char)p[i];
            length = n;
            take = n;
        } else if (text && (*p == '\n' || *p == '\r' || *p == '\t')) {
            piece[0] = (char)*p;
            length = 1;
        } else if (*p < 0x20 || *p == 0x7F || *p >= 0x80) {
            piece[0] = '\\'; piece[1] = 'x';
            piece[2] = hex[*p >> 4]; piece[3] = hex[*p & 15];
            length = 4;
        } else if (*p == '\\' && !text) {
            piece[0] = piece[1] = '\\';
            length = 2;
        } else {
            piece[0] = (char)*p;
            length = 1;
        }
        if (used + length + 1 > size)
            break;                      /* never half an escape */
        for (size_t i = 0; i < length; i++)
            out[used++] = piece[i];
        p += take;
    }
    out[used] = '\0';
    return used;
}

size_t safe_name(const char *in, char *out, size_t size)
{
    return make_safe(in, out, size, false);
}

size_t safe_text(const char *in, char *out, size_t size)
{
    return make_safe(in, out, size, true);
}

bool safe_name_is_plain(const char *in)
{
    const uint8_t *p = (const uint8_t *)in;
    while (*p != '\0') {
        size_t n = utf8_length(p);
        if (n == 2 && p[0] == 0xC2 && p[1] <= 0x9F)
            return false;               /* a C1 control */
        if (n > 0) {
            p += n;
            continue;
        }
        if (*p < 0x20 || *p == 0x7F || *p >= 0x80)
            return false;
        p++;
    }
    return true;
}

void safe_text_in_place(char *text)
{
    uint8_t *p = (uint8_t *)text;
    while (*p != '\0') {
        size_t n = utf8_length(p);
        if (n == 2 && p[0] == 0xC2 && p[1] <= 0x9F) {
            p[0] = p[1] = '?';          /* a C1 control written in UTF-8 */
            p += 2;
        } else if (n > 0) {
            p += n;                     /* valid UTF-8: kept */
        } else {
            if (*p < 0x20 || *p == 0x7F || *p >= 0x80)
                *p = '?';               /* C0, DEL, a byte that isn't UTF-8 */
            p++;
        }
    }
}
