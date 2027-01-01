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
#include "lib/format.h"
#include <stdint.h>
#include <stdbool.h>

static const char hex[] = "0123456789abcdef";

/* The length of the valid UTF-8 sequence at `p` (2-4), or 0. Reads at
 * most `left` bytes (a sequence cut by the end of a piece is not valid). */
static size_t utf8_length_in(const uint8_t *p, size_t left)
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
    if (n > left)
        return 0;
    if (p[1] < low || p[1] > high)
        return 0;
    for (size_t i = 2; i < n; i++)
        if (p[i] < 0x80 || p[i] > 0xBF)  /* (a '\0' ends it: not valid) */
            return 0;
    return n;
}

/* A '\0'-terminated string: a '\0' inside a sequence makes it invalid. */
static size_t utf8_length(const uint8_t *p)
{
    return utf8_length_in(p, 4);
}

/* What make_safe keeps as it is. */
enum safe_mode {
    MODE_NAME,      /* safe_name: every control escaped, '\\' doubled   */
    MODE_TEXT,      /* safe_text: line breaks, CR and tab kept           */
    MODE_INLINE,    /* a name inside a message (safe_vformat): every
                     * control escaped, '\\' single                     */
};

/* Append `in` (`length` bytes, or up to a '\0') made safe to out[*used],
 * `size` bytes in all. false once a piece didn't fit (nothing more
 * should be appended then: an escape is never cut in half, and no later
 * piece lands after a gap). */
static bool append_safe(const char *in, size_t length, char *out, size_t size, size_t *used,
                        enum safe_mode mode)
{
    const uint8_t *p = (const uint8_t *)in;
    size_t left = length;               /* SIZE_MAX: up to the '\0' */
    while (left > 0 && *p != '\0') {
        char piece[8];
        size_t plen = 0, take = 1;
        size_t n = utf8_length_in(p, left);
        if (n == 2 && p[0] == 0xC2 && p[1] <= 0x9F) {
            /* A C1 control written in UTF-8. */
            piece[0] = '\\'; piece[1] = 'u'; piece[2] = '0'; piece[3] = '0';
            piece[4] = hex[p[1] >> 4]; piece[5] = hex[p[1] & 15];
            plen = 6;
            take = 2;
        } else if (n > 0) {
            for (size_t i = 0; i < n; i++)
                piece[i] = (char)p[i];
            plen = n;
            take = n;
        } else if (mode == MODE_TEXT && (*p == '\n' || *p == '\r' || *p == '\t')) {
            piece[0] = (char)*p;
            plen = 1;
        } else if (*p < 0x20 || *p == 0x7F || *p >= 0x80) {
            piece[0] = '\\'; piece[1] = 'x';
            piece[2] = hex[*p >> 4]; piece[3] = hex[*p & 15];
            plen = 4;
        } else if (*p == '\\' && mode == MODE_NAME) {
            piece[0] = piece[1] = '\\';
            plen = 2;
        } else {
            piece[0] = (char)*p;
            plen = 1;
        }
        if (*used + plen + 1 > size)
            return false;               /* never half an escape */
        for (size_t i = 0; i < plen; i++)
            out[(*used)++] = piece[i];
        p += take;
        left -= take;
    }
    return true;
}

/* safe_name and safe_text: `text` keeps line breaks and tabs, and
 * leaves backslashes as they are (a message, not a name to retype). */
static size_t make_safe(const char *in, char *out, size_t size, bool text)
{
    if (size == 0)
        return 0;
    size_t used = 0;
    append_safe(in, SIZE_MAX, out, size, &used, text ? MODE_TEXT : MODE_NAME);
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

/* ------------------------------------------------------- safe_vformat -- */

struct vformat_out {
    char  *out;
    size_t size;
    size_t used;
    bool   full;
};

static void literal_run(const char *text, size_t length, void *context)
{
    struct vformat_out *o = context;
    if (!o->full)
        o->full = !append_safe(text, length, o->out, o->size, &o->used, MODE_TEXT);
}

static void argument_run(const char *text, size_t length, void *context)
{
    struct vformat_out *o = context;
    if (!o->full)
        o->full = !append_safe(text, length, o->out, o->size, &o->used, MODE_INLINE);
}

size_t safe_vformat(char *out, size_t size, const char *format, va_list args)
{
    if (size == 0)
        return 0;
    struct vformat_out o = { .out = out, .size = size, .used = 0, .full = false };
    kvformat_args(literal_run, argument_run, &o, format, args);
    out[o.used] = '\0';
    return o.used;
}

size_t safe_format(char *out, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t n = safe_vformat(out, size, format, args);
    va_end(args);
    return n;
}
