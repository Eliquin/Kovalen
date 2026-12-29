/* unicode.c - UTF-16 <-> UTF-8 (see unicode.h). */
#include "lib/unicode.h"
#include "lib/string.h"
#include "lib/errno.h"

/* UTF-16 (from disk) to UTF-8. False if it doesn't fit (or is empty). */
bool utf16_to_utf8(const uint16_t *in, size_t units, char *out, size_t size)
{
    /* No room even for the '\0': write nothing at all (G8c - before, an
     * empty name still stored its terminator into a buffer of size 0). */
    if (size == 0)
        return false;
    size_t n = 0;
    for (size_t i = 0; i < units && in[i] != 0; i++) {
        uint32_t cp = in[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units &&
            in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (in[i + 1] - 0xDC00u);
            i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;                    /* a broken pair */
        }
        uint8_t bytes[4];
        size_t length;
        if (cp < 0x80) {
            bytes[0] = (uint8_t)cp; length = 1;
        } else if (cp < 0x800) {
            bytes[0] = (uint8_t)(0xC0 | (cp >> 6));
            bytes[1] = (uint8_t)(0x80 | (cp & 0x3F)); length = 2;
        } else if (cp < 0x10000) {
            bytes[0] = (uint8_t)(0xE0 | (cp >> 12));
            bytes[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            bytes[2] = (uint8_t)(0x80 | (cp & 0x3F)); length = 3;
        } else {
            bytes[0] = (uint8_t)(0xF0 | (cp >> 18));
            bytes[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
            bytes[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            bytes[3] = (uint8_t)(0x80 | (cp & 0x3F)); length = 4;
        }
        if (n + length >= size) {
            out[0] = '\0';             /* false: an empty string, never a cut-off one */
            return false;
        }
        memcpy(out + n, bytes, length);
        n += length;
    }
    out[n] = '\0';
    return n > 0;
}

/* UTF-8 (from a program) to UTF-16. Rejects malformed UTF-8 (-EINVAL). */
int utf8_to_utf16(const char *s, size_t length, uint16_t *out, size_t max_units,
                  size_t *units)
{
    static const uint32_t minimum[4] = { 0, 0x80, 0x800, 0x10000 };
    size_t n = 0;
    for (size_t i = 0; i < length;) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp;
        size_t extra;
        if (c < 0x80)                { cp = c;        extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else return -EINVAL;
        if (extra >= length - i)
            return -EINVAL;
        for (size_t k = 1; k <= extra; k++) {
            uint8_t b = (uint8_t)s[i + k];
            if ((b & 0xC0) != 0x80)
                return -EINVAL;
            cp = (cp << 6) | (b & 0x3F);
        }
        if (cp < minimum[extra] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return -EINVAL;
        if (cp >= 0x10000) {
            if (n + 2 > max_units)
                return -ENAMETOOLONG;
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 | (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            if (n + 1 > max_units)
                return -ENAMETOOLONG;
            out[n++] = (uint16_t)cp;
        }
        i += extra + 1;
    }
    *units = n;
    return 0;
}


void name_make_safe(char *name)
{
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        name[0] = '_';
        name[1] = '\0';
        return;
    }
    for (char *p = name; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F || *p == '/' || *p == '\\')
            *p = '_';
}
