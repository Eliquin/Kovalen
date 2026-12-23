/*
 * json_string.c - one text as a JSON string, for `taskmgr --json`
 * (json.c). On its own, with no library calls at all, so the host fuzzer (tools/fuzz/taskmgr) runs exactly this code.
 *
 * The texts are outside data - the kernel's program names, the accounts'
 * names, a processor's brand - so nothing about them is trusted: quotes,
 * backslashes and control characters are escaped, a byte that does not
 * start valid UTF-8 (overlong, a surrogate, past U+10FFFF, cut short)
 * becomes U+FFFD, and the output never passes its buffer: a piece that
 * doesn't fit ends the string there, never half an escape, and the
 * closing quote always fits.
 */
#include "json_string.h"

/* The length of the valid UTF-8 sequence at s (at most `left` bytes), or
 * 0 if it is not one (overlong, a surrogate, past U+10FFFF, cut short). */
static size_t utf8_length(const unsigned char *s, size_t left)
{
    unsigned char c = s[0];
    size_t n;
    uint32_t cp;
    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF) {
        n = 2;
        cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        n = 3;
        cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4;
        cp = c & 0x07;
    } else {
        return 0;
    }
    if (left < n)
        return 0;
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        cp = cp << 6 | (s[i] & 0x3F);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    return n;
}

size_t json_string(char *out, size_t size, const char *text, size_t length)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    /* Room is checked per piece; a piece that doesn't fit ends the
     * string there (never half an escape), and the quote still closes. */
#define PUT(piece, piece_length)                                                  \
    do {                                                                          \
        if (n + (piece_length) + 2 > size)                                        \
            goto done;                                                            \
        for (size_t k_ = 0; k_ < (piece_length); k_++)                            \
            out[n++] = ((const char *)(piece))[k_];                               \
    } while (0)
    if (size < 3) {
        if (size > 0)
            out[0] = '\0';
        return 0;
    }
    out[n++] = '"';
    const unsigned char *s = (const unsigned char *)text;
    for (size_t i = 0; i < length && s[i] != '\0';) {
        unsigned char c = s[i];
        char esc[8];
        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            PUT(esc, 2);
            i++;
        } else if (c < 0x20 || c == 0x7F) {
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = hex[c >> 4];
            esc[5] = hex[c & 15];
            PUT(esc, 6);
            i++;
        } else {
            size_t u = utf8_length(s + i, length - i);
            if (u == 0) {
                PUT("\\ufffd", 6);      /* not UTF-8: the replacement mark */
                i++;
            } else {
                PUT(s + i, u);
                i += u;
            }
        }
    }
done:
#undef PUT
    out[n++] = '"';
    out[n] = '\0';
    return n;
}
