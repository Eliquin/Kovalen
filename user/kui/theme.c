/*
 * theme.c - reading a Kovalen UI theme file (theme.h; the format is
 * written at the top of res/themes/dark.theme).
 *
 * A theme file is input: it may be damaged, cut short, from a newer
 * Kovalen, or written to break the reader. So nothing in it is trusted
 * and everything is refused that isn't exactly the format:
 *   - more than KUI_THEME_FILE_MAX bytes, a NUL anywhere, a line longer
 *     than KUI_THEME_LINE_MAX, control bytes outside comments;
 *   - a first line other than "kui-theme 1" (a newer version is refused
 *     with its number, so the message says why);
 *   - an unknown name, a name given twice, a malformed or out-of-range
 *     value (sizes 0-512, fonts 6-200, motion 0-2000 ms);
 *   - for a whole theme (no base): any token missing, or no name.
 * The first problem wins and is reported with its line. Nothing is
 * allocated; the result is built aside and copied out only when the whole
 * file was good, so a refused file changes nothing.
 */
#include "kui/sys.h"
#include "kui/theme.h"

/* ------------------------------------------------------ the token list -- */

#define C_NAME(ID, NAME, VALUE) NAME,
#define S_NAME(ID, NAME, VALUE) NAME,
#define F_NAME(ID, NAME, STYLE, SIZE) NAME,
#define M_NAME(ID, NAME, VALUE) NAME,
static const char *const color_names[KUI_COLOR_COUNT] = { KUI_COLOR_TOKENS(C_NAME) };
static const char *const size_names[KUI_SIZE_COUNT] = { KUI_SIZE_TOKENS(S_NAME) };
static const char *const font_names[KUI_FONT_COUNT] = { KUI_FONT_TOKENS(F_NAME) };
static const char *const motion_names[KUI_MOTION_COUNT] = { KUI_MOTION_TOKENS(M_NAME) };

#define C_VALUE(ID, NAME, VALUE) VALUE,
#define S_VALUE(ID, NAME, VALUE) VALUE,
#define F_VALUE(ID, NAME, STYLE, SIZE) { KUI_FONT_##STYLE, SIZE },
#define M_VALUE(ID, NAME, VALUE) VALUE,
static const struct kui_theme builtin = {
    .name = "Dark",
    .color = { KUI_COLOR_TOKENS(C_VALUE) },
    .size = { KUI_SIZE_TOKENS(S_VALUE) },
    .font = { KUI_FONT_TOKENS(F_VALUE) },
    .motion = { KUI_MOTION_TOKENS(M_VALUE) },
};

const struct kui_theme *kui_theme_builtin(void)
{
    return &builtin;
}

const char *kui_color_name(enum kui_color_token t)
{
    return (unsigned)t < KUI_COLOR_COUNT ? color_names[t] : NULL;
}

const char *kui_size_name(enum kui_size_token t)
{
    return (unsigned)t < KUI_SIZE_COUNT ? size_names[t] : NULL;
}

const char *kui_font_name(enum kui_font_token t)
{
    return (unsigned)t < KUI_FONT_COUNT ? font_names[t] : NULL;
}

const char *kui_motion_name(enum kui_motion_token t)
{
    return (unsigned)t < KUI_MOTION_COUNT ? motion_names[t] : NULL;
}

/* ---------------------------------------------------------- helpers -- */

/* A view of part of the file: never NUL-terminated, never written. */
struct span {
    const char *p;
    size_t n;
};

static bool span_is(struct span s, const char *word)
{
    size_t n = strlen(word);
    return s.n == n && memcmp(s.p, word, n) == 0;
}

static struct span trim(struct span s)
{
    while (s.n > 0 && (s.p[0] == ' ' || s.p[0] == '\t'))
        s.p++, s.n--;
    while (s.n > 0 && (s.p[s.n - 1] == ' ' || s.p[s.n - 1] == '\t'))
        s.n--;
    return s;
}

/* The index of `name` in `names`, or -1. */
static int find(struct span name, const char *const *names, int count)
{
    for (int i = 0; i < count; i++)
        if (span_is(name, names[i]))
            return i;
    return -1;
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "#RRGGBB" or "#RRGGBBAA" -> 0xAARRGGBB. */
static bool parse_color(struct span v, uint32_t *out)
{
    if ((v.n != 7 && v.n != 9) || v.p[0] != '#')
        return false;
    uint32_t value = 0;
    for (size_t i = 1; i < v.n; i++) {
        int d = hex_digit(v.p[i]);
        if (d < 0)
            return false;
        value = value << 4 | (uint32_t)d;
    }
    *out = v.n == 7 ? 0xFF000000u | value : (value >> 8) | (value & 0xFFu) << 24;
    return true;
}

/* A plain decimal number, 1-4 digits, <= max. */
static bool parse_number(struct span v, uint32_t max, uint32_t *out)
{
    if (v.n == 0 || v.n > 4)
        return false;
    uint32_t value = 0;
    for (size_t i = 0; i < v.n; i++) {
        if (v.p[i] < '0' || v.p[i] > '9')
            return false;
        value = value * 10 + (uint32_t)(v.p[i] - '0');
    }
    if (value > max)
        return false;
    *out = value;
    return true;
}

/* "sans 13", "sans-bold 16", "mono 14". */
static bool parse_font(struct span v, struct kui_font_spec *out)
{
    size_t gap = 0;
    while (gap < v.n && v.p[gap] != ' ' && v.p[gap] != '\t')
        gap++;
    struct span style = { v.p, gap }, size = trim((struct span){ v.p + gap, v.n - gap });
    uint32_t points;
    if (!parse_number(size, KUI_THEME_FONT_MAX, &points) || points < KUI_THEME_FONT_MIN)
        return false;
    if (span_is(style, "sans"))
        out->style = KUI_FONT_SANS;
    else if (span_is(style, "sans-bold"))
        out->style = KUI_FONT_SANS_BOLD;
    else if (span_is(style, "mono"))
        out->style = KUI_FONT_MONO;
    else
        return false;
    out->size = (uint8_t)points;
    return true;
}

/* ------------------------------------------------------------ parsing -- */

struct seen {
    bool name;
    bool color[KUI_COLOR_COUNT];
    bool size[KUI_SIZE_COUNT];
    bool font[KUI_FONT_COUNT];
    bool motion[KUI_MOTION_COUNT];
};

static int refuse(struct kui_theme_error *err, uint32_t line, const char *what, struct span about)
{
    if (err != NULL) {
        err->line = line;
        int n = about.n > 40 ? 40 : (int)about.n;
        if (about.p != NULL && n > 0)
            snprintf(err->message, sizeof err->message, "%s \"%.*s\"", what, n, about.p);
        else
            snprintf(err->message, sizeof err->message, "%s", what);
    }
    return -EINVAL;
}

#define NONE ((struct span){ NULL, 0 })

/* One "kind.name = value" line into t. 0 or -EINVAL. */
static int setting(struct span key, struct span value, uint32_t line, struct kui_theme *t,
                   struct seen *seen, struct kui_theme_error *err)
{
    if (span_is(key, "name")) {
        if (seen->name)
            return refuse(err, line, "the name is given twice", NONE);
        if (value.n == 0 || value.n >= KUI_THEME_NAME_MAX)
            return refuse(err, line, "the name must be 1-47 characters", NONE);
        for (size_t i = 0; i < value.n; i++)
            if ((unsigned char)value.p[i] < 0x20 || (unsigned char)value.p[i] > 0x7E)
                return refuse(err, line, "the name must be plain text", NONE);
        memcpy(t->name, value.p, value.n);
        t->name[value.n] = '\0';
        seen->name = true;
        return 0;
    }
    size_t dot = 0;
    while (dot < key.n && key.p[dot] != '.')
        dot++;
    if (dot == key.n)
        return refuse(err, line, "not a setting:", key);
    struct span kind = { key.p, dot }, name = { key.p + dot + 1, key.n - dot - 1 };
    int i;
    if (span_is(kind, "color")) {
        if ((i = find(name, color_names, KUI_COLOR_COUNT)) < 0)
            return refuse(err, line, "unknown colour", name);
        if (seen->color[i])
            return refuse(err, line, "given twice:", key);
        if (!parse_color(value, &t->color[i]))
            return refuse(err, line, "a colour is #RRGGBB or #RRGGBBAA, not", value);
        seen->color[i] = true;
    } else if (span_is(kind, "size")) {
        uint32_t v;
        if ((i = find(name, size_names, KUI_SIZE_COUNT)) < 0)
            return refuse(err, line, "unknown size", name);
        if (seen->size[i])
            return refuse(err, line, "given twice:", key);
        if (!parse_number(value, KUI_THEME_SIZE_MAX, &v))
            return refuse(err, line, "a size is 0-512, not", value);
        t->size[i] = (uint16_t)v;
        seen->size[i] = true;
    } else if (span_is(kind, "font")) {
        if ((i = find(name, font_names, KUI_FONT_COUNT)) < 0)
            return refuse(err, line, "unknown font", name);
        if (seen->font[i])
            return refuse(err, line, "given twice:", key);
        if (!parse_font(value, &t->font[i]))
            return refuse(err, line, "a font is sans|sans-bold|mono and 6-200, not", value);
        seen->font[i] = true;
    } else if (span_is(kind, "motion")) {
        uint32_t v;
        if ((i = find(name, motion_names, KUI_MOTION_COUNT)) < 0)
            return refuse(err, line, "unknown motion", name);
        if (seen->motion[i])
            return refuse(err, line, "given twice:", key);
        if (!parse_number(value, KUI_THEME_MOTION_MAX, &v))
            return refuse(err, line, "a motion is 0-2000 ms, not", value);
        t->motion[i] = (uint16_t)v;
        seen->motion[i] = true;
    } else {
        return refuse(err, line, "unknown kind of setting:", kind);
    }
    return 0;
}

/* For a whole theme: the first token the file didn't give, or 0. */
static int complete(const struct seen *seen, struct kui_theme_error *err)
{
    if (!seen->name)
        return refuse(err, 0, "the theme has no name", NONE);
    for (int i = 0; i < KUI_COLOR_COUNT; i++)
        if (!seen->color[i])
            return refuse(err, 0, "missing colour",
                          (struct span){ color_names[i], strlen(color_names[i]) });
    for (int i = 0; i < KUI_SIZE_COUNT; i++)
        if (!seen->size[i])
            return refuse(err, 0, "missing size",
                          (struct span){ size_names[i], strlen(size_names[i]) });
    for (int i = 0; i < KUI_FONT_COUNT; i++)
        if (!seen->font[i])
            return refuse(err, 0, "missing font",
                          (struct span){ font_names[i], strlen(font_names[i]) });
    for (int i = 0; i < KUI_MOTION_COUNT; i++)
        if (!seen->motion[i])
            return refuse(err, 0, "missing motion",
                          (struct span){ motion_names[i], strlen(motion_names[i]) });
    return 0;
}

int kui_theme_parse(const char *text, size_t length, const struct kui_theme *base,
                    struct kui_theme *out, struct kui_theme_error *err)
{
    if (err != NULL) {
        err->line = 0;
        err->message[0] = '\0';
    }
    if (text == NULL || out == NULL)
        return refuse(err, 0, "no theme given", NONE);
    if (length > KUI_THEME_FILE_MAX) {
        refuse(err, 0, "the theme file is larger than 64 KiB", NONE);
        return -E2BIG;
    }
    struct kui_theme t;
    struct seen seen;
    memset(&t, 0, sizeof t);
    memset(&seen, 0, sizeof seen);
    if (base != NULL)
        t = *base;
    bool versioned = false;
    uint32_t line = 0;
    size_t at = 0;
    while (at < length) {
        size_t end = at;
        while (end < length && text[end] != '\n')
            end++;
        line++;
        struct span l = { text + at, end - at };
        at = end < length ? end + 1 : end;
        if (l.n > 0 && l.p[l.n - 1] == '\r')
            l.n--;
        if (l.n > KUI_THEME_LINE_MAX)
            return refuse(err, line, "the line is longer than 200 characters", NONE);
        for (size_t i = 0; i < l.n; i++)
            if (l.p[i] == '\0')
                return refuse(err, line, "a NUL byte in the file", NONE);
        l = trim(l);
        if (l.n == 0 || l.p[0] == '#')
            continue;
        for (size_t i = 0; i < l.n; i++)
            if ((unsigned char)l.p[i] < 0x20 && l.p[i] != '\t')
                return refuse(err, line, "a control character", NONE);
        if (!versioned) {
            struct span word = { l.p, l.n < 10 ? l.n : 10 };
            uint32_t version;
            if (!span_is(word, "kui-theme ") ||
                !parse_number(trim((struct span){ l.p + 10, l.n - 10 }), 9999, &version))
                return refuse(err, line, "not a theme file (it must start with \"kui-theme 1\")",
                              NONE);
            if (version != KUI_THEME_VERSION) {
                if (err != NULL) {
                    err->line = line;
                    snprintf(err->message, sizeof err->message,
                             "a version %u theme; this Kovalen reads version %d",
                             (unsigned)version, KUI_THEME_VERSION);
                }
                return -EINVAL;
            }
            versioned = true;
            continue;
        }
        size_t eq = 0;
        while (eq < l.n && l.p[eq] != '=')
            eq++;
        if (eq == l.n)
            return refuse(err, line, "expected NAME = VALUE, not", l);
        struct span key = trim((struct span){ l.p, eq });
        struct span value = trim((struct span){ l.p + eq + 1, l.n - eq - 1 });
        int e = setting(key, value, line, &t, &seen, err);
        if (e < 0)
            return e;
    }
    if (!versioned)
        return refuse(err, 0, "the file is empty (no \"kui-theme 1\" line)", NONE);
    if (base == NULL) {
        int e = complete(&seen, err);
        if (e < 0)
            return e;
    }
    *out = t;
    return 0;
}
