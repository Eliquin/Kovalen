/*
 * encoding.c - UTF-8, UTF-16 and Windows-1252 for Notepad (encoding.h
 * says what and why, and how nothing is lost). A file's bytes are
 * outside data: every read here is bounded by the length given, and
 * every output by the room encoding.h promises.
 *
 * The Windows-1252 table is Microsoft's ("cp1252", the WHATWG Encoding
 * Standard's index-windows-1252 for 0x80-0x9F); 0xA0-0xFF are Latin-1,
 * the same numbers as Unicode.
 */
#ifdef NOTEPAD_HOST
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "encoding.h"

/* 0x80-0x9F in Windows-1252; the five it leaves undefined read as the
 * control characters of the same number (as Windows reads them). */
static const uint16_t cp1252_high[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

const char *encoding_name(enum text_encoding e)
{
    switch (e) {
    case ENC_UTF8:     return "UTF-8";
    case ENC_UTF8_BOM: return "UTF-8 with BOM";
    case ENC_UTF16LE:  return "UTF-16 LE";
    case ENC_UTF16BE:  return "UTF-16 BE";
    case ENC_CP1252:   return "Windows-1252";
    case ENC_COUNT:    break;
    }
    return "UTF-8";
}

size_t encoding_bom(enum text_encoding e, uint8_t out[3])
{
    switch (e) {
    case ENC_UTF8_BOM: out[0] = 0xEF; out[1] = 0xBB; out[2] = 0xBF; return 3;
    case ENC_UTF16LE:  out[0] = 0xFF; out[1] = 0xFE; return 2;
    case ENC_UTF16BE:  out[0] = 0xFE; out[1] = 0xFF; return 2;
    default:           return 0;
    }
}

/* ------------------------------------------------------------- UTF-8 -- */

static inline bool continuation(uint8_t b)
{
    return (b & 0xC0) == 0x80;
}

/*
 * Strict UTF-8 (RFC 3629): no "overlong" encodings (a character written
 * with more bytes than needed), no UTF-16 surrogates (U+D800-DFFF), nothing
 * above U+10FFFF. The checks on the SECOND byte for E0, ED, F0 and F4 are
 * what rule those out; every other lead byte accepts any continuation.
 * (Moved here from buffer.c for K559.)
 */
uint32_t utf8_decode(const char *text, size_t length, size_t *size)
{
    const uint8_t *p = (const uint8_t *)text;
    *size = 1;
    if (length == 0) {
        *size = 0;
        return 0;
    }
    uint8_t b = p[0];
    if (b < 0x80)
        return b;
    size_t need;
    uint32_t c;
    uint8_t low = 0x80, high = 0xBF;        /* allowed range of byte 2 */
    if (b >= 0xC2 && b <= 0xDF) {
        need = 1;
        c = b & 0x1F;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 2;
        c = b & 0x0F;
        if (b == 0xE0) low = 0xA0;          /* else overlong            */
        if (b == 0xED) high = 0x9F;         /* else a surrogate         */
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 3;
        c = b & 0x07;
        if (b == 0xF0) low = 0x90;          /* else overlong            */
        if (b == 0xF4) high = 0x8F;         /* else above U+10FFFF      */
    } else {
        return 0xFFFD;                      /* a stray continuation, C0, C1, F5+ */
    }
    if (length < need + 1 || p[1] < low || p[1] > high)
        return 0xFFFD;
    c = c << 6 | (p[1] & 0x3F);
    for (size_t i = 2; i <= need; i++) {
        if (!continuation(p[i]))
            return 0xFFFD;
        c = c << 6 | (p[i] & 0x3F);
    }
    *size = need + 1;
    return c;
}

/* A code point (or a lone surrogate) as UTF-8 at out: how many bytes. */
static size_t put_utf8(uint32_t c, char *out)
{
    uint8_t *o = (uint8_t *)out;
    if (c < 0x80) {
        o[0] = (uint8_t)c;
        return 1;
    }
    if (c < 0x800) {
        o[0] = (uint8_t)(0xC0 | c >> 6);
        o[1] = (uint8_t)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        o[0] = (uint8_t)(0xE0 | c >> 12);
        o[1] = (uint8_t)(0x80 | (c >> 6 & 0x3F));
        o[2] = (uint8_t)(0x80 | (c & 0x3F));
        return 3;
    }
    o[0] = (uint8_t)(0xF0 | c >> 18);
    o[1] = (uint8_t)(0x80 | (c >> 12 & 0x3F));
    o[2] = (uint8_t)(0x80 | (c >> 6 & 0x3F));
    o[3] = (uint8_t)(0x80 | (c & 0x3F));
    return 4;
}

/* The bytes a character starting with `lead` takes in UTF-8 (1 for a
 * byte that starts none). */
static size_t utf8_expected(uint8_t lead)
{
    return lead >= 0xC2 && lead <= 0xDF ? 2 : lead >= 0xE0 && lead <= 0xEF ? 3
         : lead >= 0xF0 && lead <= 0xF4 ? 4 : 1;
}

/* ---------------------------------------------------------- detecting -- */

static uint16_t unit_at(const uint8_t *p, bool big)
{
    return big ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[0] | p[1] << 8);
}

/* Every sign of UTF-16 in that byte order (encoding_detect's rules). */
static bool looks_utf16(const uint8_t *data, size_t length, bool big)
{
    if (length < 4 || length % 2 != 0)
        return false;
    size_t units = length / 2, zero_high = 0, other = 0;
    for (size_t i = 0; i < units; i++) {
        const uint8_t *p = data + 2 * i;
        uint8_t high = big ? p[0] : p[1], low = big ? p[1] : p[0];
        if (low == 0)
            return false;               /* a zero on the other side, or a NUL */
        if (high == 0)
            zero_high++;
        else if (++other * 4 > units)
            return false;               /* three in four can't have a zero any
                                         * more: plain 8-bit text stops here,
                                         * not after a pass over all of it */
        uint16_t u = unit_at(p, big);
        if (u < 0x20 && u != '\t' && u != '\n' && u != '\r' && u != '\f')
            return false;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 >= units)
                return false;
            uint16_t next = unit_at(p + 2, big);
            if (next < 0xDC00 || next > 0xDFFF)
                return false;
            i++;                        /* the pair's second half */
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            return false;
        }
    }
    return zero_high * 4 >= units * 3;
}

enum text_encoding encoding_detect(const uint8_t *data, size_t length, size_t *bom)
{
    *bom = 0;
    if (length >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        *bom = 3;
        return ENC_UTF8_BOM;
    }
    if (length >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
        *bom = 2;
        return ENC_UTF16LE;
    }
    if (length >= 2 && data[0] == 0xFE && data[1] == 0xFF) {
        *bom = 2;
        return ENC_UTF16BE;
    }
    if (looks_utf16(data, length, false))
        return ENC_UTF16LE;
    if (looks_utf16(data, length, true))
        return ENC_UTF16BE;
    /* Not UTF-8 and not one UTF-8 character of two bytes or more: an
     * 8-bit Windows file. A NUL makes it no text file at all: as it is. */
    size_t invalid = 0, multibyte = 0;
    for (size_t i = 0; i < length;) {
        /* Eight bytes at a time while they are plain ASCII without a
         * NUL (most of a big file): no high bit, and no zero byte (the
         * usual has-zero test on the word). */
        while (length - i >= 8) {
            uint64_t w;
            memcpy(&w, data + i, 8);
            if ((w & 0x8080808080808080ull) != 0 ||
                ((w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull) != 0)
                break;
            i += 8;
        }
        if (i >= length)
            break;
        if (data[i] == 0)
            return ENC_UTF8;
        if (data[i] < 0x80) {
            i++;
            continue;
        }
        size_t size;
        uint32_t c = utf8_decode((const char *)data + i, length - i, &size);
        if (c == 0xFFFD && size == 1)
            invalid++;
        else
            multibyte++;
        i += size;
    }
    return invalid > 0 && multibyte == 0 ? ENC_CP1252 : ENC_UTF8;
}

/* ----------------------------------------------------------- decoding -- */

size_t encoding_decoded_max(enum text_encoding e, size_t length)
{
    switch (e) {
    case ENC_UTF16LE:
    case ENC_UTF16BE:
        return length / 2 * 3;          /* a unit: at most 3 bytes; a pair: 4 */
    case ENC_CP1252:
        return length * 3;              /* the euro sign is 3 bytes */
    default:
        return length;
    }
}

long encoding_decode(enum text_encoding e, const uint8_t *in, size_t length, char *out)
{
    size_t w = 0;
    switch (e) {
    case ENC_UTF16LE:
    case ENC_UTF16BE: {
        if (length % 2 != 0)
            return -1;
        bool big = e == ENC_UTF16BE;
        size_t units = length / 2;
        for (size_t i = 0; i < units; i++) {
            uint32_t u = unit_at(in + 2 * i, big);
            if (u >= 0xD800 && u <= 0xDBFF && i + 1 < units) {
                uint32_t next = unit_at(in + 2 * i + 2, big);
                if (next >= 0xDC00 && next <= 0xDFFF) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (next - 0xDC00);
                    i++;
                }
            }
            /* A lone surrogate is put as its three bytes all the same:
             * not valid UTF-8, so shown as replacement characters, and
             * encoder_put writes it back as the unit it was. */
            w += put_utf8(u, out + w);
        }
        return (long)w;
    }
    case ENC_CP1252:
        for (size_t i = 0; i < length; i++) {
            uint8_t b = in[i];
            uint32_t c = b >= 0x80 && b < 0xA0 ? cp1252_high[b - 0x80] : b;
            w += put_utf8(c, out + w);
        }
        return (long)w;
    default:
        memcpy(out, in, length);
        return (long)length;
    }
}

/* ----------------------------------------------------------- encoding -- */

void encoder_start(struct text_encoder *e, enum text_encoding encoding)
{
    memset(e, 0, sizeof *e);
    e->encoding = encoding;
}

static size_t put_unit(uint16_t u, bool big, uint8_t *out)
{
    out[big ? 0 : 1] = (uint8_t)(u >> 8);
    out[big ? 1 : 0] = (uint8_t)u;
    return 2;
}

/* Windows-1252's byte for code point c, or -1. */
static int cp1252_byte(uint32_t c)
{
    if (c < 0x80 || (c >= 0xA0 && c <= 0xFF))
        return (int)c;
    for (int i = 0; i < 32; i++)
        if (cp1252_high[i] == c)
            return 0x80 + i;
    return -1;
}

/*
 * One character at p[0..n) (n >= its length: the caller made sure) into
 * out: the bytes it took in *took and the bytes written, or -1 when the
 * encoding can't hold it.
 */
static long encode_one(enum text_encoding enc, const uint8_t *p, size_t n, size_t *took,
                       uint8_t *out)
{
    size_t size;
    uint32_t c = utf8_decode((const char *)p, n, &size);
    *took = size;
    if (c == 0xFFFD && size == 1 && p[0] >= 0x80) {
        /* Not UTF-8. For UTF-16, the three bytes of a lone surrogate (as
         * encoding_decode made them) are written back as that unit. */
        if ((enc == ENC_UTF16LE || enc == ENC_UTF16BE) && n >= 3 && p[0] == 0xED &&
            p[1] >= 0xA0 && p[1] <= 0xBF && continuation(p[2])) {
            *took = 3;
            uint16_t u = (uint16_t)(0xD000 | (p[1] & 0x3F) << 6 | (p[2] & 0x3F));
            return (long)put_unit(u, enc == ENC_UTF16BE, out);
        }
        return -1;
    }
    if (enc == ENC_CP1252) {
        int b = cp1252_byte(c);
        if (b < 0)
            return -1;
        out[0] = (uint8_t)b;
        return 1;
    }
    bool big = enc == ENC_UTF16BE;
    if (c < 0x10000)
        return (long)put_unit((uint16_t)c, big, out);
    c -= 0x10000;
    put_unit((uint16_t)(0xD800 + (c >> 10)), big, out);
    put_unit((uint16_t)(0xDC00 + (c & 0x3FF)), big, out + 2);
    return 4;
}

/* Could p[0..n) be the start of a character that goes on in the next
 * piece? (A lead byte, and only continuation bytes after it.) */
static bool cut_short(const uint8_t *p, size_t n)
{
    size_t want = utf8_expected(p[0]);
    if (want <= n)
        return false;
    for (size_t i = 1; i < n; i++)
        if (!continuation(p[i]))
            return false;
    return true;
}

long encoder_put(struct text_encoder *e, const char *text, size_t n, uint8_t *out,
                 uint64_t *bad)
{
    const uint8_t *in = (const uint8_t *)text;
    if (e->encoding == ENC_UTF8 || e->encoding == ENC_UTF8_BOM) {
        memcpy(out, in, n);
        e->offset += n;
        return (long)n;
    }
    size_t w = 0, i = 0;
    /* First the character cut at the last piece's end, completed with
     * this one's first bytes. */
    while (e->pending_count > 0) {
        uint8_t joined[8];
        size_t have = e->pending_count, more = n < 4 ? n : 4;
        memcpy(joined, e->pending, have);
        memcpy(joined + have, in, more);
        if (cut_short(joined, have + more)) {
            if (have + more > sizeof e->pending)    /* can't be: 4 is a whole one */
                return -1;
            memcpy(e->pending, joined, have + more);
            e->pending_count = have + more;
            e->offset += n;
            return 0;                   /* still cut: this piece was tiny */
        }
        size_t took;
        long put = encode_one(e->encoding, joined, have + more, &took, out);
        if (put < 0) {
            *bad = e->offset - have;
            return -1;
        }
        w += (size_t)put;
        if (took >= have) {
            i = took - have;            /* bytes of this piece it used */
            e->pending_count = 0;
        } else {
            /* It ended inside what was pending (a byte that starts no
             * character, then more): the rest stays pending. */
            memmove(e->pending, e->pending + took, have - took);
            e->pending_count = have - took;
        }
    }
    while (i < n) {
        if (in[i] < 0x80 && e->encoding == ENC_CP1252) {
            out[w++] = in[i++];         /* ASCII: the same byte */
            continue;
        }
        if (cut_short(in + i, n - i)) {
            memcpy(e->pending, in + i, n - i);
            e->pending_count = n - i;
            break;
        }
        size_t took;
        long put = encode_one(e->encoding, in + i, n - i, &took, out + w);
        if (put < 0) {
            *bad = e->offset + i;
            return -1;
        }
        w += (size_t)put;
        i += took;
    }
    e->offset += n;
    return (long)w;
}

long encoder_finish(struct text_encoder *e, uint8_t *out, uint64_t *bad)
{
    (void)out;
    if (e->pending_count == 0)
        return 0;
    *bad = e->offset - e->pending_count;     /* a character cut short */
    return -1;
}

uint64_t encoding_size(enum text_encoding e, const char *text, size_t n)
{
    const uint8_t *p = (const uint8_t *)text;
    uint64_t size = 0;
    switch (e) {
    case ENC_UTF16LE:
    case ENC_UTF16BE:
        for (size_t i = 0; i < n; i++)
            size += p[i] < 0x80 ? 2 : p[i] < 0xC0 ? 0 : p[i] < 0xF0 ? 2 : 4;
        return size;
    case ENC_CP1252:
        for (size_t i = 0; i < n; i++)
            size += !continuation(p[i]);
        return size;
    default:
        return n;
    }
}
