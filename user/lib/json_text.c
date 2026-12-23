/*
 * json_text.c - text from outside as JSON string contents (json_text.h):
 * escapes, valid UTF-8 copied, every other byte \ufffd.
 */
#include "json_text.h"

#include <stdint.h>

size_t json_utf8_length(const unsigned char *s, size_t left)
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
        return 0;                       /* a continuation byte, C0, C1, F5..FF */
    }
    if (left < n)
        return 0;                       /* cut short */
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        cp = cp << 6 | (s[i] & 0x3F);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;                       /* overlong, past U+10FFFF, a surrogate */
    return n;
}

size_t json_text_piece(const unsigned char *s, size_t left, char out[JSON_TEXT_PIECE_MAX],
                       size_t *used)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char c = s[0];
    *used = 1;
    switch (c) {
    case '"':  out[0] = '\\'; out[1] = '"';  return 2;
    case '\\': out[0] = '\\'; out[1] = '\\'; return 2;
    case '\n': out[0] = '\\'; out[1] = 'n';  return 2;
    case '\r': out[0] = '\\'; out[1] = 'r';  return 2;
    case '\t': out[0] = '\\'; out[1] = 't';  return 2;
    default:
        break;
    }
    if (c < 0x20 || c == 0x7f) {
        out[0] = '\\';
        out[1] = 'u';
        out[2] = '0';
        out[3] = '0';
        out[4] = hex[c >> 4];
        out[5] = hex[c & 15];
        return 6;
    }
    size_t n = json_utf8_length(s, left);
    if (n == 0) {
        const char bad[6] = { '\\', 'u', 'f', 'f', 'f', 'd' };
        for (int i = 0; i < 6; i++)
            out[i] = bad[i];
        return 6;
    }
    for (size_t i = 0; i < n; i++)
        out[i] = (char)s[i];
    *used = n;
    return n;
}
