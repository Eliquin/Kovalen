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
 * "contrast = high" (1.5, optional; "normal" is the default) marks a
 * high-contrast theme (KUI_THEME_HIGH_CONTRAST): kui draws with forced
 * colours under it (style.c).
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

/* "High contrast black" (TK9, the owner's choice of 23 December 2026):
 * res/themes/high-contrast.theme's colours, compiled in like the dark
 * theme's, so a person who needs it never loses it to a damaged file;
 * tests/host/kui_test.c checks the file against these, and the WCAG
 * contrast of every pair. Sizes, fonts and motion are the dark theme's.
 */
static const struct kui_theme builtin_high_contrast = {
    .name = "High contrast black",
    .flags = KUI_THEME_HIGH_CONTRAST,
    .size = { KUI_SIZE_TOKENS(S_VALUE) },
    .font = { KUI_FONT_TOKENS(F_VALUE) },
    .motion = { KUI_MOTION_TOKENS(M_VALUE) },
    .color = {
        [KUI_C_WINDOW] = 0xFF000000u, [KUI_C_SIDEBAR] = 0xFF000000u,
        [KUI_C_TOOLBAR] = 0xFF000000u, [KUI_C_EDITOR] = 0xFF000000u,
        [KUI_C_CARD] = 0xFF000000u, [KUI_C_CARD_BORDER] = 0xFFFFFFFFu,
        [KUI_C_DIALOG] = 0xFF000000u, [KUI_C_FLYOUT] = 0xFF000000u,
        [KUI_C_SEPARATOR] = 0xFFFFFFFFu, [KUI_C_TOOLBAR_LINE] = 0xFFFFFFFFu,
        [KUI_C_TEXT] = 0xFFFFFFFFu, [KUI_C_TEXT_2] = 0xFFFFFFFFu,
        [KUI_C_TEXT_3] = 0xFFFFFFFFu, [KUI_C_DISABLED] = 0xFF3FF23Fu,
        [KUI_C_HOVER] = 0xFF063B40u, [KUI_C_PRESSED] = 0xFF0A5A60u,
        [KUI_C_MENU_HOVER] = 0xFF1AEBFFu, [KUI_C_ACCENT] = 0xFF1AEBFFu,
        [KUI_C_ACCENT_HOVER] = 0xFF1AEBFFu, [KUI_C_ACCENT_PRESSED] = 0xFF1AEBFFu,
        [KUI_C_ON_ACCENT] = 0xFF000000u, [KUI_C_FOCUS_RING] = 0xFFFFFF00u,
        [KUI_C_ROW_SELECTED] = 0xFF1AEBFFu, [KUI_C_ROW_SELECTED_AWAY] = 0xFFFFFFFFu,
        [KUI_C_TILE_SELECTED] = 0xFF1AEBFFu, [KUI_C_TEXT_SELECTION] = 0xFF1AEBFFu,
        [KUI_C_TEXT_SELECTION_AWAY] = 0xFFFFFFFFu, [KUI_C_BOX] = 0xFF000000u,
        [KUI_C_BOX_HOVER] = 0xFF063B40u, [KUI_C_BOX_FOCUSED] = 0xFF000000u,
        [KUI_C_BOX_OFF] = 0xFF000000u, [KUI_C_BOX_EDGE] = 0xFFFFFFFFu,
        [KUI_C_BOX_BOTTOM] = 0xFFFFFFFFu, [KUI_C_FIELD] = 0xFF000000u,
        [KUI_C_FIELD_BORDER] = 0xFFFFFFFFu, [KUI_C_GOOD] = 0xFFFFFFFFu,
        [KUI_C_WARNING] = 0xFFFFFF00u, [KUI_C_DANGER] = 0xFFFF7070u,
        [KUI_C_SCROLL_THUMB] = 0xFFFFFFFFu, [KUI_C_SCROLL_THUMB_NEAR] = 0xFFFFFFFFu,
        [KUI_C_SCROLL_THUMB_DRAG] = 0xFFFFFF00u, [KUI_C_SCROLL_TRACK] = 0xFF000000u,
        [KUI_C_GRID_LINE] = 0xFFFFFFFFu, [KUI_C_CELL_LINE] = 0xFFFFFFFFu,
        [KUI_C_WEEKEND] = 0xFF1A1A1Au, [KUI_C_RESOURCE_CPU] = 0xFF00E5FFu,
        [KUI_C_RESOURCE_MEMORY] = 0xFFC08CFFu, [KUI_C_RESOURCE_DISK] = 0xFFFFB000u,
        [KUI_C_RESOURCE_NETWORK] = 0xFF4DFFA6u, [KUI_C_RESOURCE_GPU] = 0xFFFF66E0u,
        [KUI_C_RESOURCE_TEMPERATURE] = 0xFFFF7A45u, [KUI_C_RESOURCE_SOUND] = 0xFFFFFF00u,
        [KUI_C_RESOURCE_BATTERY] = 0xFFFFFFFFu, [KUI_C_AGENT] = 0xFFFFFF00u,
        [KUI_C_SUGGESTION] = 0xFF4D4D00u, [KUI_C_BUTTON] = 0xFF000000u,
        [KUI_C_BUTTON_HOVER] = 0xFF063B40u, [KUI_C_BUTTON_PRESSED] = 0xFF0A5A60u,
        [KUI_C_BUTTON_DANGER] = 0xFFFF7070u, [KUI_C_BUTTON_DANGER_HOVER] = 0xFFFF8C8Cu,
        [KUI_C_BUTTON_DANGER_PRESSED] = 0xFFFF7070u, [KUI_C_SWITCH_OFF] = 0xFF5C5C5Cu,
        [KUI_C_SWITCH_KNOB] = 0xFFFFFFFFu, [KUI_C_SWITCH_KNOB_OFF] = 0xFF3FF23Fu,
        [KUI_C_TRACK] = 0xFF000000u, [KUI_C_SLIDER_TRACK] = 0xFF5C5C5Cu,
        [KUI_C_PROGRESS_TRACK] = 0xFF5C5C5Cu, [KUI_C_KNOB] = 0xFFFFFFFFu,
        [KUI_C_KNOB_OFF] = 0xFF3FF23Fu, [KUI_C_KNOB_SHADOW] = 0x00000000u,
        [KUI_C_LINK] = 0xFFFFFF00u, [KUI_C_LINK_HOVER] = 0xFFFFFF00u,
        [KUI_C_ROW_CHOSEN] = 0xFF0A5A60u, [KUI_C_DIM] = 0xC0000000u,
        [KUI_C_FLYOUT_SHADOW] = 0x00000000u, [KUI_C_DIALOG_SHADOW] = 0x00000000u,
        [KUI_C_TAB_CHOSEN] = 0xFF1AEBFFu, [KUI_C_EMPTY_GLYPH] = 0xFFFFFFFFu,
        [KUI_C_DIALOG_BORDER] = 0xFFFFFFFFu, [KUI_C_SHARE_GROUND] = 0xFF000000u,
        [KUI_C_SHARE_FREE] = 0xFF000000u, [KUI_C_SHARE_LINE] = 0xFFFFFFFFu,
        [KUI_C_SHARE_LINE_HOT] = 0xFFFFFF00u, [KUI_C_PANEL] = 0xFF000000u,
        [KUI_C_PANEL_EDGE] = 0xFFFFFFFFu, [KUI_C_PANEL_PILL] = 0xFF063B40u,
        [KUI_C_TITLE_BAR] = 0xFF000000u, [KUI_C_TITLE_BAR_AWAY] = 0xFF000000u,
        [KUI_C_WINDOW_EDGE] = 0xFFFFFFFFu, [KUI_C_WINDOW_EDGE_AWAY] = 0xFF3FF23Fu,
        [KUI_C_WINDOW_SHADOW] = 0x00000000u, [KUI_C_WINDOW_SHADOW_AWAY] = 0x00000000u,
        [KUI_C_ISLAND] = 0xFF000000u, [KUI_C_ISLAND_EDGE] = 0xFFFFFFFFu,
        [KUI_C_PRIVACY_EDGE] = 0xFFFF7070u,
    },
};

const struct kui_theme *kui_theme_builtin_high_contrast(void)
{
    return &builtin_high_contrast;
}

bool kui_theme_is_high_contrast(const struct kui_theme *t)
{
    return t != NULL && (t->flags & KUI_THEME_HIGH_CONTRAST) != 0;
}

/* ------------------------------------------------- the person's choices -- */

/* Accent sets: accent, hover, pressed, link, link hover; dark then light.
 * Measured (WCAG contrast): white on the accent >= 4.0:1 on dark (today's
 * blue is 4.2) and >= 5.0:1 on light (the light theme's blue is 5.1),
 * links >= 4.5:1 on the window (#2C2C2C, #F3F3F3); hover lighter on dark,
 * darker on light. tests/host/kui_theme_test.c checks every number. */
static const char *const accent_names[KUI_ACCENT_COUNT] = {
    "blue", "purple", "pink", "red", "orange", "green", "teal", "graphite"
};

static const struct { uint32_t dark[5], light[5]; } accents[KUI_ACCENT_COUNT - 1] = {
    { { 0xFF7B5CD6u, 0xFF8A6EDBu, 0xFF6744D0u, 0xFF9C85E0u, 0xFFB6A5E8u }, { 0xFF7858D5u, 0xFF6F4ED2u, 0xFF5531C2u, 0xFF6F4ED2u, 0xFF5531C2u } },   /* Purple */
    { { 0xFFD0428Au, 0xFFD55495u, 0xFFC3307Bu, 0xFFDB6FA6u, 0xFFE390BAu }, { 0xFFC7317Du, 0xFFB92E74u, 0xFF90245Bu, 0xFFB92E74u, 0xFF90245Bu } },   /* Pink */
    { { 0xFFD23F3Fu, 0xFFD65252u, 0xFFC42E2Eu, 0xFFDE7373u, 0xFFE69494u }, { 0xFFCF3333u, 0xFFC22E2Eu, 0xFF972323u, 0xFFC22E2Eu, 0xFF972323u } },   /* Red */
    { { 0xFFBC691Cu, 0xFFD0741Fu, 0xFFA15A18u, 0xFFDB7A21u, 0xFFE38F41u }, { 0xFFA55C19u, 0xFF9A5617u, 0xFF774212u, 0xFF9A5617u, 0xFF774212u } },   /* Orange */
    { { 0xFF2B8F55u, 0xFF30A15Fu, 0xFF247747u, 0xFF32A763u, 0xFF3DC576u }, { 0xFF267D4Bu, 0xFF237646u, 0xFF1B5A36u, 0xFF237646u, 0xFF1B5A36u } },   /* Green */
    { { 0xFF1C8A97u, 0xFF1F9CAAu, 0xFF17727Du, 0xFF20A2B1u, 0xFF27C1D3u }, { 0xFF187A86u, 0xFF16707Bu, 0xFF125961u, 0xFF16707Bu, 0xFF125961u } },   /* Teal */
    { { 0xFF6B7280u, 0xFF767D8Cu, 0xFF5D636Fu, 0xFF8D94A0u, 0xFFA4A9B3u }, { 0xFF656B78u, 0xFF616773u, 0xFF4C515Au, 0xFF616773u, 0xFF4C515Au } },   /* Graphite */
};

const char *kui_accent_name(uint32_t accent)
{
    return accent < KUI_ACCENT_COUNT ? accent_names[accent] : NULL;
}

int kui_accent_find(const char *name)
{
    if (name == NULL)
        return -1;
    for (int i = 0; i < KUI_ACCENT_COUNT; i++)
        if (strcmp(name, accent_names[i]) == 0)
            return i;
    return -1;
}

uint32_t kui_accent_swatch(uint32_t accent)
{
    if (accent == 0 || accent >= KUI_ACCENT_COUNT)
        return builtin.color[KUI_C_ACCENT];
    return accents[accent - 1].dark[0];
}

/* The accent's colour with the theme's own alpha for this token. */
static void recolor(struct kui_theme *t, enum kui_color_token c, uint32_t rgb)
{
    t->color[c] = (t->color[c] & 0xFF000000u) | (rgb & 0x00FFFFFFu);
}

int kui_theme_set_accent(struct kui_theme *t, uint32_t accent, bool dark)
{
    if (accent >= KUI_ACCENT_COUNT)
        return -EINVAL;
    if (accent == 0)
        return 0;
    const uint32_t *v = dark ? accents[accent - 1].dark : accents[accent - 1].light;
    t->color[KUI_C_ACCENT] = v[0];
    t->color[KUI_C_ACCENT_HOVER] = v[1];
    t->color[KUI_C_ACCENT_PRESSED] = v[2];
    t->color[KUI_C_LINK] = v[3];
    t->color[KUI_C_LINK_HOVER] = v[4];
    recolor(t, KUI_C_FOCUS_RING, v[0]);
    recolor(t, KUI_C_ROW_SELECTED, v[0]);
    recolor(t, KUI_C_TILE_SELECTED, v[0]);
    recolor(t, KUI_C_TEXT_SELECTION, v[0]);
    return 0;
}

void kui_theme_set_text_size(struct kui_theme *t, uint32_t percent)
{
    percent = percent < 100 ? 100 : percent > 200 ? 200 : percent;
    for (int i = 0; i < KUI_FONT_COUNT; i++) {
        uint32_t size = (t->font[i].size * percent + 50) / 100;
        t->font[i].size = (uint8_t)(size > KUI_THEME_FONT_MAX ? KUI_THEME_FONT_MAX : size);
    }
}

void kui_theme_reduce_motion(struct kui_theme *t)
{
    for (int i = 0; i < KUI_MOTION_COUNT; i++)
        t->motion[i] = 0;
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
    bool name, contrast;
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
    if (span_is(key, "contrast")) {     /* 1.5: a high-contrast theme */
        if (seen->contrast)
            return refuse(err, line, "the contrast is given twice", NONE);
        if (span_is(value, "high"))
            t->flags |= KUI_THEME_HIGH_CONTRAST;
        else if (span_is(value, "normal"))
            t->flags &= ~KUI_THEME_HIGH_CONTRAST;
        else
            return refuse(err, line, "the contrast is high or normal, not", value);
        seen->contrast = true;
        return 0;
    }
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
