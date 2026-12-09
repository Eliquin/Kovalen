/*
 * kz_names.c - entry names: decoding them to UTF-8, the safety rules, and
 * fitting them to the file system they are extracted onto.
 *
 * THE SAFETY RULES (kz_name_check). An archive's names are someone
 * else's text; extracting must never put a file outside the target folder.
 * Refused, with the reason:
 *   - an empty name, or one that is only "/" and "." parts (for a file)
 *   - an absolute name: "/etc/x", "\x", "//server/share/x"
 *   - a drive letter: "C:x", "C:\x" (Windows reads them as absolute)
 *   - any ".." part, also spelled with backslashes: "a\..\..\x"
 *   - control characters below 0x20 are not refused here; they are made
 *     visible by kz_name_fit
 * "\" counts as a separator everywhere: Windows' zip tools write it, and
 * on Kovalen's FAT disks it can't be part of a name anyway. "." parts and
 * empty parts ("a//b") are dropped. The archive's top folder itself ("./",
 * as `tar -C dir .` writes it) is not an error: there is nothing to make.
 */
#include "kz_internal.h"

/* CP437's upper half as Unicode (the IBM PC's characters, which zip
 * names without the UTF-8 flag are in). */
static const uint16_t cp437_high[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
    0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

static size_t put_utf8(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | c >> 12);
    out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[2] = (char)(0x80 | (c & 0x3F));
    return 3;
}

char *kz_name_from_cp437(const uint8_t *raw, size_t length)
{
    char *out = malloc(length * 3 + 1);
    if (out == NULL)
        return NULL;
    size_t n = 0;
    for (size_t i = 0; i < length; i++)
        n += put_utf8(out + n, raw[i] < 0x80 ? raw[i] : cp437_high[raw[i] - 0x80]);
    out[n] = '\0';
    return out;
}

/* The length of the valid UTF-8 sequence at p (0: not valid). */
static size_t utf8_valid(const uint8_t *p, size_t left)
{
    uint8_t b = p[0];
    if (b < 0x80)
        return 1;
    size_t n;
    uint32_t c;
    if (b >= 0xC2 && b <= 0xDF) { n = 2; c = b & 0x1F; }
    else if (b >= 0xE0 && b <= 0xEF) { n = 3; c = b & 0x0F; }
    else if (b >= 0xF0 && b <= 0xF4) { n = 4; c = b & 0x07; }
    else
        return 0;
    if (left < n)
        return 0;
    for (size_t i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80)
            return 0;
        c = c << 6 | (p[i] & 0x3F);
    }
    if ((n == 3 && c < 0x800) || (n == 4 && (c < 0x10000 || c > 0x10FFFF)) ||
        (c >= 0xD800 && c <= 0xDFFF))
        return 0;
    return n;
}

char *kz_name_from_utf8(const uint8_t *raw, size_t length)
{
    char *out = malloc(length * 2 + 1);
    if (out == NULL)
        return NULL;
    size_t n = 0;
    for (size_t i = 0; i < length;) {
        size_t v = utf8_valid(raw + i, length - i);
        if (v == 0) {                   /* not UTF-8: read the byte as Latin-1 */
            n += put_utf8(out + n, raw[i]);
            i++;
        } else {
            memcpy(out + n, raw + i, v);
            n += v;
            i += v;
        }
    }
    out[n] = '\0';
    return out;
}

/* ------------------------------------------------------------- safety -- */

static bool is_separator(char c)
{
    return c == '/' || c == '\\';
}

int kz_name_check(const char *name, bool *top, char *why, size_t size)
{
    if (top != NULL)
        *top = false;
    const char *reason = NULL;
    if (name[0] == '\0')
        reason = "an empty name";
    else if (is_separator(name[0]))
        reason = "an absolute name (it starts with a slash)";
    else if (((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z')) &&
             name[1] == ':')
        reason = "a drive letter";
    if (reason == NULL) {
        bool any = false;
        const char *p = name;
        while (*p != '\0' && reason == NULL) {
            while (is_separator(*p))
                p++;
            const char *start = p;
            while (*p != '\0' && !is_separator(*p))
                p++;
            size_t n = (size_t)(p - start);
            if (n == 2 && start[0] == '.' && start[1] == '.')
                reason = "a \"..\" part (it would climb out of the folder)";
            else if (n > 0 && !(n == 1 && start[0] == '.'))
                any = true;
        }
        if (reason == NULL && !any) {
            if (top != NULL)
                *top = true;
            reason = "no name left (only \".\" and slashes)";
        }
    }
    if (reason == NULL)
        return KZ_OK;
    if (why != NULL && size > 0)
        kz_strlcpy(why, reason, size);
    return KZ_ERR_UNSAFE_PATH;
}

char *kz_name_clean(const char *name)
{
    size_t length = strlen(name);
    char *out = malloc(length + 1);
    if (out == NULL)
        return NULL;
    size_t n = 0;
    const char *p = name;
    while (*p != '\0') {
        while (is_separator(*p))
            p++;
        const char *start = p;
        while (*p != '\0' && !is_separator(*p))
            p++;
        size_t part = (size_t)(p - start);
        if (part == 0 || (part == 1 && start[0] == '.'))
            continue;
        if (n > 0)
            out[n++] = '/';
        memcpy(out + n, start, part);
        n += part;
    }
    out[n] = '\0';
    return out;
}

/* ------------------------------------------------- fitting a file system -- */

static bool windows_bad(unsigned char c)
{
    return c < 0x20 || c == 0x7F || strchr("<>:\"|?*\\", c) != NULL;
}

/* CON, PRN, AUX, NUL, COM1-9, LPT1-9 - with or without an extension. */
static bool windows_reserved(const char *name)
{
    static const char *const words[] = { "CON", "PRN", "AUX", "NUL" };
    size_t base = 0;
    while (name[base] != '\0' && name[base] != '.')
        base++;
    char upper[8];
    if (base == 0 || base > 4)
        return false;
    for (size_t i = 0; i < base; i++)
        upper[i] = (char)(name[i] >= 'a' && name[i] <= 'z' ? name[i] - 'a' + 'A' : name[i]);
    upper[base] = '\0';
    for (size_t i = 0; i < 4; i++)
        if (strcmp(upper, words[i]) == 0)
            return true;
    return base == 4 && (memcmp(upper, "COM", 3) == 0 || memcmp(upper, "LPT", 3) == 0) &&
           upper[3] >= '1' && upper[3] <= '9';
}

/* Cut `s` (UTF-8) to at most `max` bytes without splitting a character. */
static size_t utf8_cut(const char *s, size_t length, size_t max)
{
    if (length <= max)
        return length;
    size_t n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
        n--;
    return n;
}

int kz_name_fit(const char *component, const struct kzp_fs *fs, char *out, size_t size,
                bool *changed, const char **why)
{
    bool windows = fs != NULL && fs->windows_names;
    const char *reason = NULL;
    if (size > 0)
        out[0] = '\0';
    *changed = false;
    if (why != NULL)
        *why = NULL;
    char *work = kz_strdup(component);
    if (work == NULL)
        return KZ_ERR_NO_MEMORY;
    size_t n = strlen(work);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)work[i];
        if (c < 0x20 || c == 0x7F) {
            work[i] = '_';
            reason = "control characters made '_'";
        } else if (windows && windows_bad(c)) {
            work[i] = '_';
            reason = "characters this disk can't hold ( < > : \" | ? * \\ ) made '_'";
        }
    }
    if (windows) {
        /* Windows drops trailing dots and spaces: "a." would be "a". */
        while (n > 0 && (work[n - 1] == '.' || work[n - 1] == ' ')) {
            work[--n] = '\0';
            reason = "trailing dots and spaces dropped";
        }
        if (n == 0) {
            free(work);
            work = kz_strdup("_");
            n = 1;
            reason = "a name of only dots and spaces made '_'";
            if (work == NULL)
                return KZ_ERR_NO_MEMORY;
        }
        if (windows_reserved(work)) {
            /* "CON.txt" -> "CON_.txt" */
            size_t base = 0;
            while (work[base] != '\0' && work[base] != '.')
                base++;
            char *longer = malloc(n + 2);
            if (longer == NULL) {
                free(work);
                return KZ_ERR_NO_MEMORY;
            }
            memcpy(longer, work, base);
            longer[base] = '_';
            memcpy(longer + base + 1, work + base, n - base + 1);
            free(work);
            work = longer;
            n++;
            reason = "a name Windows reserves (CON, NUL, COM1, ...) got a '_'";
        }
    }
    if (n > KZ_COMPONENT_MAX) {
        /* Keep the extension (if short) and cut the rest. */
        const char *dot = strrchr(work, '.');
        size_t ext = dot != NULL && strlen(dot) <= 16 ? strlen(dot) : 0;
        size_t keep = utf8_cut(work, n - ext, KZ_COMPONENT_MAX - ext - 1);
        memmove(work + keep, "~", 1);
        memmove(work + keep + 1, work + n - ext, ext + 1);
        n = keep + 1 + ext;
        reason = "the name was too long: shortened";
    }
    if (n >= size) {                    /* never cut silently: that would skip the rules */
        free(work);
        return KZ_ERR_NAME_TOO_LONG;
    }
    memcpy(out, work, n + 1);
    free(work);
    *changed = reason != NULL;
    if (why != NULL)
        *why = reason;
    return KZ_OK;
}
