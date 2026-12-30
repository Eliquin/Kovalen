/*
 * appconf.c - app.conf, strictly (appconf.h).
 */
#include "kovalen.h"
#include "appconf.h"

bool appconf_name_ok(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if ((!alnum && !(n > 0 && (c == '-' || c == '_'))) || n == APPCONF_NAME_MAX)
            return false;
    }
    return n > 0;
}

bool appconf_path_ok(const char *path)
{
    size_t n = 0, parts = 1, part = 0;
    for (; path[n] != '\0'; n++) {
        char c = path[n];
        if (n == APPCONF_PROGRAM_MAX)
            return false;
        if (c == '/') {
            if (part == 0 || ++parts > 4)
                return false;
            part = 0;
            continue;
        }
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        if (!ok || (part == 0 && c == '.'))
            return false;
        part++;
    }
    return n > 0 && part > 0;
}

static bool ends_with(const char *s, const char *tail)
{
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && strcmp(s + a - b, tail) == 0;
}

static int fail(char *why, size_t size, int line, const char *reason)
{
    if (why != NULL && size > 0) {
        if (line > 0)
            snprintf(why, size, "app.conf line %d: %s", line, reason);
        else
            snprintf(why, size, "app.conf: %s", reason);
    }
    return -1;
}

/* The value of `key = value` from [p, end): unquoted (trimmed) or in
 * double quotes with \" and \\. False if it is not well formed or longer
 * than `size` - 1. */
static bool take_value(const char *p, const char *end, char *out, size_t size)
{
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    size_t n = 0;
    if (p < end && *p == '"') {
        p++;
        bool closed = false;
        while (p < end) {
            char c = *p++;
            if (c == '"') {
                closed = true;
                break;
            }
            if (c == '\\') {
                if (p == end || (*p != '"' && *p != '\\'))
                    return false;
                c = *p++;
            }
            if (n + 1 >= size)
                return false;
            out[n++] = c;
        }
        if (!closed || p != end)
            return false;
    } else {
        for (; p < end; p++) {
            if (*p == '"' || n + 1 >= size)
                return false;
            out[n++] = *p;
        }
    }
    out[n] = '\0';
    return true;
}

/*
 * One UTF-8 character at *p (before `end`), strictly: no overlong form,
 * no surrogate half, nothing past U+10FFFF, nothing cut off. Moves *p past
 * it; false for a malformed sequence.
 */
static bool utf8_take(const unsigned char **p, const unsigned char *end, uint32_t *out)
{
    const unsigned char *s = *p;
    uint32_t c = s[0];
    size_t extra;
    uint32_t minimum;
    if (c < 0x80) {
        *out = c;
        *p = s + 1;
        return true;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        extra = 1, minimum = 0x80, c &= 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        extra = 2, minimum = 0x800, c &= 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        extra = 3, minimum = 0x10000, c &= 0x07;
    } else {
        return false;
    }
    if ((size_t)(end - s) <= extra)
        return false;
    for (size_t i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return false;
        c = c << 6 | (s[i] & 0x3F);
    }
    if (c < minimum || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF)
        return false;
    *out = c;
    *p = s + 1 + extra;
    return true;
}

bool appconf_invisible(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0xA0) ||  /* C0, DEL, C1, no-break space */
           c == 0xAD ||                            /* soft hyphen                  */
           c == 0x34F ||                           /* combining grapheme joiner    */
           c == 0x61C ||                           /* Arabic letter mark           */
           c == 0x115F || c == 0x1160 ||           /* Hangul fillers               */
           c == 0x17B4 || c == 0x17B5 ||           /* Khmer inherent vowels        */
           c == 0x180E ||                          /* Mongolian vowel separator    */
           (c >= 0x2000 && c <= 0x200F) ||         /* odd spaces, zero widths, marks */
           (c >= 0x2028 && c <= 0x202F) ||         /* separators, embeddings       */
           (c >= 0x205F && c <= 0x206F) ||         /* word joiner, invisible maths */
           c == 0x3000 || c == 0x3164 ||           /* ideographic space, filler    */
           (c >= 0xFE00 && c <= 0xFE0F) ||         /* variation selectors          */
           c == 0xFEFF || c == 0xFFA0 ||           /* byte order mark, filler      */
           (c >= 0xFFF0 && c <= 0xFFFB) ||         /* specials, interlinear marks  */
           (c >= 0x1BCA0 && c <= 0x1BCA3) ||       /* shorthand format controls    */
           (c >= 0xE0000 && c <= 0xE0FFF);         /* tags, variation selectors    */
}

bool appconf_text_ok(const char *text)
{
    const unsigned char *p = (const unsigned char *)text, *end = p + strlen(text);
    while (p < end) {
        uint32_t c;
        if (!utf8_take(&p, end, &c) || appconf_invisible(c))
            return false;
    }
    return true;
}

/* `terminal = NAME [ARGS]`: typed into the shell (kosh) as it is, so only
 * characters no shell reads specially, and the app's own name first. */
static bool terminal_ok(const char *line, const char *name)
{
    size_t n = strlen(name);
    if (strncmp(line, name, n) != 0 || (line[n] != '\0' && line[n] != ' '))
        return false;
    for (const char *c = line; *c; c++) {
        char b = *c;
        if (!((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') ||
              b == ' ' || b == '.' || b == '_' || b == '-' || b == '=' || b == '/' ||
              b == ':' || b == ',' || b == '+'))
            return false;
    }
    return true;
}

int appconf_parse(const char *text, size_t size, struct appconf *out, char *why,
                  size_t why_size)
{
    static const char *const keys[] = { "name", "version", "program", "title", "icon",
                                         "description", "terminal", "selftest", "requires",
                                         "network", "category" };
    enum { K_NAME, K_VERSION, K_PROGRAM, K_TITLE, K_ICON, K_DESC, K_TERMINAL, K_SELFTEST,
           K_REQUIRES, K_NETWORK, K_CATEGORY, K_COUNT };
    char requires[8] = "", network[8] = "", category[16] = "";
    memset(out, 0, sizeof *out);
    if (size > APPCONF_MAX)
        return fail(why, why_size, 0, "longer than 4096 bytes");
    bool seen[K_COUNT] = { false };
    int line_number = 0;
    size_t i = 0;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        const char *line = text + i, *line_end = text + end;
        i = end + 1;
        line_number++;
        for (const char *c = line; c < line_end; c++) {
            unsigned char b = (unsigned char)*c;
            if ((b < 0x20 && b != '\t') || b == 0x7f)
                return fail(why, why_size, line_number, "a control character");
        }
        const char *p = line;
        while (p < line_end && (*p == ' ' || *p == '\t'))
            p++;
        if (p == line_end || *p == '#')
            continue;
        const char *key = p;
        while (p < line_end && ((*p >= 'a' && *p <= 'z') || *p == '_'))
            p++;
        size_t key_length = (size_t)(p - key);
        while (p < line_end && (*p == ' ' || *p == '\t'))
            p++;
        if (key_length == 0 || p == line_end || *p != '=')
            return fail(why, why_size, line_number, "not 'key = value'");
        p++;
        int k = 0;
        for (; k < K_COUNT; k++)
            if (strlen(keys[k]) == key_length && memcmp(keys[k], key, key_length) == 0)
                break;
        if (k == K_COUNT)
            return fail(why, why_size, line_number, "an unknown key");
        if (seen[k])
            return fail(why, why_size, line_number, "a key given twice");
        seen[k] = true;
        char *field = k == K_NAME ? out->name : k == K_VERSION ? out->version
                    : k == K_PROGRAM ? out->program : k == K_TITLE ? out->title
                    : k == K_ICON ? out->icon : k == K_DESC ? out->description
                    : k == K_TERMINAL ? out->terminal : k == K_SELFTEST ? out->selftest
                    : k == K_REQUIRES ? requires : k == K_NETWORK ? network : category;
        size_t field_size = k == K_NAME ? sizeof out->name : k == K_VERSION ? sizeof out->version
                          : k == K_PROGRAM ? sizeof out->program : k == K_TITLE ? sizeof out->title
                          : k == K_ICON ? sizeof out->icon
                          : k == K_DESC ? sizeof out->description
                          : k == K_TERMINAL ? sizeof out->terminal
                          : k == K_SELFTEST ? sizeof out->selftest
                          : k == K_REQUIRES ? sizeof requires
                          : k == K_NETWORK ? sizeof network : sizeof category;
        if (!take_value(p, line_end, field, field_size))
            return fail(why, why_size, line_number, "a value too long or badly quoted");
        for (const char *c = field; *c; c++)
            if ((unsigned char)*c < 0x20)
                return fail(why, why_size, line_number, "a control character");
        if (field[0] == '\0')
            return fail(why, why_size, line_number, "an empty value");
        /* What a person reads as the app's name: real UTF-8 with nothing
         * invisible in it, so "Camera" plus a hidden character can't pass
         * for "Camera" (K670 review). Plain spaces are fine. */
        if ((k == K_TITLE || k == K_DESC) && !appconf_text_ok(field))
            return fail(why, why_size, line_number,
                        "text that is not UTF-8, or has an invisible character");
    }
    if (!seen[K_NAME] || !seen[K_VERSION] || !seen[K_PROGRAM])
        return fail(why, why_size, 0, "name, version and program are required");
    if (!appconf_name_ok(out->name))
        return fail(why, why_size, 0, "the name must be 1-32 of a-z 0-9 - _");
    if (!appconf_path_ok(out->program))
        return fail(why, why_size, 0, "the program must be a plain path inside the app");
    if (strcmp(out->program, "app.conf") == 0)
        return fail(why, why_size, 0, "app.conf can't be the program");
    if (out->icon[0] != '\0' &&
        (!appconf_path_ok(out->icon) || !(ends_with(out->icon, ".bmp") ||
                                          ends_with(out->icon, ".png"))))
        return fail(why, why_size, 0, "the icon must be a .bmp or .png inside the app");
    if (out->terminal[0] != '\0' && !terminal_ok(out->terminal, out->name))
        return fail(why, why_size, 0, "terminal must be the app's name, then plain arguments");
    if (out->selftest[0] != '\0' && !terminal_ok(out->selftest, out->name))
        return fail(why, why_size, 0, "selftest must be the app's name, then plain arguments");
    out->requires = 1;
    if (requires[0] != '\0') {
        unsigned v = 0;
        for (const char *c = requires; *c; c++) {
            if (*c < '0' || *c > '9' || v > APPCONF_REQUIRES_MAX)
                return fail(why, why_size, 0, "requires must be a whole number from 1");
            v = v * 10 + (unsigned)(*c - '0');
        }
        if (v == 0 || v > APPCONF_REQUIRES_MAX || (requires[0] == '0'))
            return fail(why, why_size, 0, "requires must be a whole number from 1");
        out->requires = v;
    }
    /* The kernel reads this line too (security/apps.h, THE NETWORK LINE):
     * only the two words it knows. */
    out->network = APPCONF_NETWORK_UNDECLARED;
    if (strcmp(network, "yes") == 0)
        out->network = APPCONF_NETWORK_YES;
    else if (strcmp(network, "no") == 0)
        out->network = APPCONF_NETWORK_NO;
    else if (network[0] != '\0')
        return fail(why, why_size, 0, "network must be yes or no");
    out->category = APPCONF_CATEGORY_ACCESSORIES;
    if (category[0] != '\0') {
        unsigned c = 0;
        while (c < APPCONF_CATEGORY_COUNT && strcmp(category, appconf_category_word(c)) != 0)
            c++;
        if (c == APPCONF_CATEGORY_COUNT)
            return fail(why, why_size, 0,
                        "category must be system, media, office, accessories or games");
        out->category = c;
    }
    if (out->title[0] == '\0')
        snprintf(out->title, sizeof out->title, "%s", out->name);
    return 0;
}

const char *appconf_category_word(unsigned category)
{
    static const char *const words[APPCONF_CATEGORY_COUNT] = {
        "accessories", "system", "media", "office", "games"
    };
    return category < APPCONF_CATEGORY_COUNT ? words[category] : NULL;
}
