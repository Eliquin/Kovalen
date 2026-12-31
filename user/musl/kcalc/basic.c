/*
 * basic.c - KCalculator's Basic view: today's Calculator
 * (user/programs/calc/view.c), cloned. Its engine is the Calculator's own
 * (user/programs/calc/engine.c and number.c, compiled into KCalculator),
 * so the Basic view works exactly as the system Calculator does; what
 * changed is around it: the header is KCalculator's (the view drop-down,
 * history and more buttons, look.c), the messages are app.h's, the window
 * and its pop-ups are app.c's, and its keys have a high-contrast look too.
 *
 * The Calculator's notes follow.
 *
 * THE KEYS are kui buttons with the calculator's own templates (TOOLKIT.md
 * section 6b): flat, round-cornered faces a shade apart - digits lighter
 * than operators, "=" in the accent - in their normal, hover, pressed and
 * disabled looks, and a "flashing" twin of each that shows a key typed on
 * the keyboard pressed for a moment. Their labels take the size that fits
 * the key (.font_size). Two labels are signs the fonts don't have - the
 * square root √ (U+221A) and "erase to the left" ⌫ - so those two keys are
 * custom controls that draw them with anti-aliased lines (painters with
 * their state: hover and pressed).
 *
 * THE DISPLAY, the history's entries, the bin and the standalone close
 * button are painters too: the display picks the largest of the
 * calculator's own digit fonts that fits (display_font.c), and the
 * expression line draws "√" as the sign, which text can't.
 *
 * THE SIZES are today's, in points (pixels at 100%): a 40-point header
 * whose title sits 6 points into the display box's top, the display 15%
 * of the height (52-96), the memory row 6% (30-44), and the grid sharing
 * the rest, each key's edge worked out so the leftover pixels spread
 * (kui shares GROW room so since TK4).
 */
#include "app.h"
#include "kcalc_font.h"
#include "../../programs/calc/display_font.h"

enum key_style { STYLE_DIGIT, STYLE_FUNCTION, STYLE_EQUALS, STYLE_MEMORY, STYLE_COUNT };

#define GRID_ROWS      6
#define GRID_COLUMNS   4
#define MEMORY_KEYS    5
#define MARGIN         10
#define GAP            6
#define RADIUS         8
#define HEADER_HEIGHT  KC_HEADER_H
#define EXPRESSION_HEIGHT 28

/* ------------------------------------------------------------ colours -- */

/* What isn't one of the theme's tokens: the calculator's own, a set for
 * each theme (K481). The dark set is the reference look; the light one
 * follows the light theme's faces (white keys on a light grey window, as
 * Windows' light calculator). The view picks the set each frame. */
struct calc_palette {
    uint32_t display;                   /* behind the number                  */
    uint32_t text_pressed, text_disabled;
    uint32_t accent_disabled, accent_text, accent_text_pressed;
    uint32_t key_disabled;
    uint32_t digit[3];                  /* a digit key: normal, hover, pressed */
    uint32_t function[3];               /* a function key (the drawn sqrt-x and
                                           backspace too), a shade darker, so the
                                           number pad stands out, as in GNOME's
                                           and elementary's calculators        */
    uint32_t memory_badge;
    uint32_t panel_line;                /* left of the history panel          */
};

#define DARK_DISPLAY        0xFF212121u
#define DARK_TEXT_PRESSED   0xFFD8D8D8u
#define DARK_TEXT_DISABLED  0xFF707070u
#define DARK_ACCENT_DISABLED 0xFF2E455Eu
#define DARK_ACCENT_TEXT    0xFFFFFFFFu
#define DARK_ACCENT_TEXT_PRESSED 0xFFDDEAF8u
#define DARK_KEY_DISABLED   0xFF333333u
#define DARK_DIGIT          0xFF464646u, 0xFF505050u, 0xFF3C3C3Cu
#define DARK_FUNCTION       0xFF383838u, 0xFF424242u, 0xFF303030u

#define LIGHT_DISPLAY       0xFFFFFFFFu
#define LIGHT_TEXT_PRESSED  0xFF5C5C5Cu
#define LIGHT_TEXT_DISABLED 0xFFA3A3A3u
#define LIGHT_ACCENT_DISABLED 0xFFA9C4E6u
#define LIGHT_ACCENT_TEXT   0xFFFFFFFFu
#define LIGHT_ACCENT_TEXT_PRESSED 0xFFE3EEFAu
#define LIGHT_KEY_DISABLED  0xFFEDEDEDu
#define LIGHT_DIGIT         0xFFFFFFFFu, 0xFFF5F5F5u, 0xFFEBEBEBu
#define LIGHT_FUNCTION      0xFFF7F7F7u, 0xFFEEEEEEu, 0xFFE4E4E4u

static const struct calc_palette dark_palette = {
    DARK_DISPLAY, DARK_TEXT_PRESSED, DARK_TEXT_DISABLED, DARK_ACCENT_DISABLED,
    DARK_ACCENT_TEXT, DARK_ACCENT_TEXT_PRESSED, DARK_KEY_DISABLED, { DARK_DIGIT },
    { DARK_FUNCTION }, 0x602D7DD2u, 0x60000000u,
};
/* High contrast: black faces with white edges (the keys' templates), the
 * theme's colours (high-contrast.theme) for the rest. */
#define HC_DISPLAY          0xFF000000u
#define HC_TEXT_PRESSED     0xFFFFFFFFu
#define HC_TEXT_DISABLED    0xFF3FF23Fu
#define HC_ACCENT_DISABLED  0xFF000000u
#define HC_ACCENT_TEXT      0xFF000000u
#define HC_ACCENT_TEXT_PRESSED 0xFF000000u
#define HC_KEY_DISABLED     0xFF000000u
#define HC_DIGIT            0xFF000000u, 0xFF063B40u, 0xFF0A5A60u
#define HC_FUNCTION         0xFF000000u, 0xFF063B40u, 0xFF0A5A60u

static const struct calc_palette hc_palette = {
    HC_DISPLAY, HC_TEXT_PRESSED, HC_TEXT_DISABLED, HC_ACCENT_DISABLED,
    HC_ACCENT_TEXT, HC_ACCENT_TEXT_PRESSED, HC_KEY_DISABLED, { HC_DIGIT },
    { HC_FUNCTION }, 0xFF1AEBFFu, 0xFFFFFFFFu,
};
static const struct calc_palette light_palette = {
    LIGHT_DISPLAY, LIGHT_TEXT_PRESSED, LIGHT_TEXT_DISABLED, LIGHT_ACCENT_DISABLED,
    LIGHT_ACCENT_TEXT, LIGHT_ACCENT_TEXT_PRESSED, LIGHT_KEY_DISABLED, { LIGHT_DIGIT },
    { LIGHT_FUNCTION }, 0x402D7DD2u, 0x18000000u,
};
/* The set the painters draw with: chosen by the view each frame (the
 * calculator has one window; its painters run after its view). */
static const struct calc_palette *palette = &dark_palette;

/* ----------------------------------------------------------- the keys -- */

/* The grid, row by row. "\xE2\x88\x9A" is √ and "\xE2\x8C\xAB" is ⌫: their
 * keys draw them (a name says what they are). */
static const struct {
    enum calc_key   key;
    const char     *label;
    enum key_style  style;
    const char     *name;
} grid_keys[GRID_ROWS * GRID_COLUMNS] = {
    { CALC_KEY_PERCENT,     "%",                      STYLE_FUNCTION, NULL },
    { CALC_KEY_CLEAR_ENTRY, "CE",                     STYLE_FUNCTION, "Clear entry" },
    { CALC_KEY_CLEAR,       "C",                      STYLE_FUNCTION, "Clear" },
    { CALC_KEY_BACKSPACE,   "\xE2\x8C\xAB",           STYLE_FUNCTION, "Backspace" },
    { CALC_KEY_RECIPROCAL,  "1/x",                    STYLE_FUNCTION, NULL },
    { CALC_KEY_SQUARE,      "x\xC2\xB2",              STYLE_FUNCTION, NULL },
    { CALC_KEY_SQRT,        "\xE2\x88\x9Ax",          STYLE_FUNCTION, "Square root" },
    { CALC_KEY_DIVIDE,      "\xC3\xB7",               STYLE_FUNCTION, NULL },
    { CALC_KEY_7,           "7",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_8,           "8",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_9,           "9",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_MULTIPLY,    "\xC3\x97",               STYLE_FUNCTION, NULL },
    { CALC_KEY_4,           "4",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_5,           "5",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_6,           "6",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_SUBTRACT,    "\xE2\x88\x92",           STYLE_FUNCTION, NULL },
    { CALC_KEY_1,           "1",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_2,           "2",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_3,           "3",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_ADD,         "+",                      STYLE_FUNCTION, NULL },
    { CALC_KEY_NEGATE,      "+/\xE2\x88\x92",         STYLE_DIGIT,    "Change sign" },
    { CALC_KEY_0,           "0",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_POINT,       ".",                      STYLE_DIGIT,    NULL },
    { CALC_KEY_EQUALS,      "=",                      STYLE_EQUALS,   NULL },
};

static const struct {
    enum calc_key key;
    const char   *label;
    const char   *name;
} memory_keys[MEMORY_KEYS] = {
    { CALC_KEY_MEMORY_CLEAR,    "MC",            "Memory clear" },
    { CALC_KEY_MEMORY_RECALL,   "MR",            "Memory recall" },
    { CALC_KEY_MEMORY_ADD,      "M+",            "Memory add" },
    { CALC_KEY_MEMORY_SUBTRACT, "M\xE2\x88\x92", "Memory subtract" },
    { CALC_KEY_MEMORY_STORE,    "MS",            "Memory store" },
};

/* ---------------------------------------------------- the key looks -- */

/* A key's template: a round-cornered face (by state) and its label in the
 * key's font, centred. The flashing twin starts from the pressed look.
 * Templates hold colours, so there is a set for each palette: KEY_LOOKS
 * makes one from a palette's macros (DARK_..., LIGHT_...). */
#define FACE_SETTERS(hot, pressed, disabled)                                         \
    KUI_SET_ARGB(KUI_ST_HOT, KUI_PR_BACKGROUND, hot),                                \
    KUI_SET_ARGB(KUI_ST_PRESSED, KUI_PR_BACKGROUND, pressed),                        \
    KUI_SET_ARGB(KUI_ST_DISABLED, KUI_PR_BACKGROUND, disabled)

#define N(a) (uint32_t)(sizeof (a) / sizeof (a)[0])
#define NO_COLOR ((struct kui_color){ .kind = 0 })
#define KEY_PARTS(face_color, face, label_color, label)                              \
    {                                                                                \
        { .kind = KUI_STACK, .depth = 0,                                             \
          .props = { .size = sizeof(struct kui_props), .background = face_color,     \
                     .border = KEY_BORDER, .radius = RADIUS },                       \
          .setters = face, .setter_count = N(face) },                                \
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,                     \
          .bind = KUI_PROP_BIT(KUI_PR_FONT),                                         \
          .props = { .size = sizeof(struct kui_props), .width = KUI_GROW,            \
                     .height = KUI_GROW, .text_align = KUI_CENTER, .color = label_color }, \
          .setters = label, .setter_count = N(label) },                              \
    }
#define FIRST3(a, b, c) a
#define SECOND3(a, b, c) b
#define THIRD3(a, b, c) c
#define FIRST(x) FIRST3(x)
#define SECOND(x) SECOND3(x)
#define THIRD(x) THIRD3(x)

#define KEY_LOOKS(P)                                                                 \
static const struct kui_setter P##_digit_face[] = {                                  \
    FACE_SETTERS(SECOND(P##_DIGIT), THIRD(P##_DIGIT), P##_KEY_DISABLED),             \
};                                                                                   \
static const struct kui_setter P##_function_face[] = {                               \
    FACE_SETTERS(SECOND(P##_FUNCTION), THIRD(P##_FUNCTION), P##_KEY_DISABLED),       \
};                                                                                   \
static const struct kui_setter P##_equals_face[] = {                                 \
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_ACCENT_HOVER),                \
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),          \
    KUI_SET_ARGB(KUI_ST_DISABLED, KUI_PR_BACKGROUND, P##_ACCENT_DISABLED),           \
};                                                                                   \
static const struct kui_setter P##_memory_face[] = {                                 \
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),                       \
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),                 \
};                                                                                   \
static const struct kui_setter P##_key_label[] = {                                   \
    KUI_SET_ARGB(KUI_ST_PRESSED, KUI_PR_COLOR, P##_TEXT_PRESSED),                    \
    KUI_SET_ARGB(KUI_ST_DISABLED, KUI_PR_COLOR, P##_TEXT_DISABLED),                  \
};                                                                                   \
static const struct kui_setter P##_equals_label[] = {                                \
    KUI_SET_ARGB(KUI_ST_PRESSED, KUI_PR_COLOR, P##_ACCENT_TEXT_PRESSED),             \
    KUI_SET_ARGB(KUI_ST_DISABLED, KUI_PR_COLOR, P##_ACCENT_TEXT),                    \
};                                                                                   \
static const struct kui_setter P##_memory_label[] = {                                \
    KUI_SET_ARGB(KUI_ST_DISABLED, KUI_PR_COLOR, P##_TEXT_DISABLED),                  \
};                                                                                   \
/* the flashing twins: pressed from the start */                                    \
static const struct kui_setter P##_digit_flash[] = {                                 \
    KUI_SET_ARGB(0, KUI_PR_BACKGROUND, THIRD(P##_DIGIT)),                            \
};                                                                                   \
static const struct kui_setter P##_function_flash[] = {                              \
    KUI_SET_ARGB(0, KUI_PR_BACKGROUND, THIRD(P##_FUNCTION)),                         \
};                                                                                   \
static const struct kui_setter P##_equals_flash[] = {                                \
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),                       \
};                                                                                   \
static const struct kui_setter P##_memory_flash[] = {                                \
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_PRESSED),                              \
};                                                                                   \
static const struct kui_setter P##_key_label_flash[] = {                             \
    KUI_SET_ARGB(0, KUI_PR_COLOR, P##_TEXT_PRESSED),                                 \
};                                                                                   \
static const struct kui_setter P##_equals_label_flash[] = {                          \
    KUI_SET_ARGB(0, KUI_PR_COLOR, P##_ACCENT_TEXT_PRESSED),                          \
};                                                                                   \
static const struct kui_part P##_digit_parts[] =                                     \
    KEY_PARTS(KUI_ARGB(FIRST(P##_DIGIT)), P##_digit_face, KUI_TOKEN(KUI_C_TEXT),     \
              P##_key_label);                                                        \
static const struct kui_part P##_function_parts[] =                                  \
    KEY_PARTS(KUI_ARGB(FIRST(P##_FUNCTION)), P##_function_face, KUI_TOKEN(KUI_C_TEXT), \
              P##_key_label);                                                        \
static const struct kui_part P##_equals_parts[] =                                    \
    KEY_PARTS(KUI_TOKEN(KUI_C_ACCENT), P##_equals_face, KUI_ARGB(P##_ACCENT_TEXT),   \
              P##_equals_label);                                                     \
static const struct kui_part P##_memory_parts[] =                                    \
    KEY_PARTS(NO_COLOR, P##_memory_face, KUI_TOKEN(KUI_C_TEXT_2), P##_memory_label); \
static const struct kui_part P##_digit_flash_parts[] =                               \
    KEY_PARTS(KUI_ARGB(FIRST(P##_DIGIT)), P##_digit_flash, KUI_TOKEN(KUI_C_TEXT),    \
              P##_key_label_flash);                                                  \
static const struct kui_part P##_function_flash_parts[] =                            \
    KEY_PARTS(KUI_ARGB(FIRST(P##_FUNCTION)), P##_function_flash, KUI_TOKEN(KUI_C_TEXT), \
              P##_key_label_flash);                                                  \
static const struct kui_part P##_equals_flash_parts[] =                              \
    KEY_PARTS(KUI_TOKEN(KUI_C_ACCENT), P##_equals_flash, KUI_ARGB(P##_ACCENT_TEXT),  \
              P##_equals_label_flash);                                               \
static const struct kui_part P##_memory_flash_parts[] =                              \
    KEY_PARTS(NO_COLOR, P##_memory_flash, KUI_TOKEN(KUI_C_TEXT_2), P##_memory_label);

#define KEY_BORDER NO_COLOR
KEY_LOOKS(DARK)
KEY_LOOKS(LIGHT)
#undef KEY_BORDER
#define KEY_BORDER KUI_TOKEN(KUI_C_TEXT)
KEY_LOOKS(HC)
#undef KEY_BORDER

#define TEMPLATE(name, parts) { sizeof(struct kui_template), name, parts, 2 }
/* [light, dark, high contrast][style][flashing] */
static const struct kui_template key_templates[3][STYLE_COUNT][2] = {
    { [STYLE_DIGIT] = { TEMPLATE("kcalc-digit-light", LIGHT_digit_parts),
                        TEMPLATE("kcalc-digit-flash-light", LIGHT_digit_flash_parts) },
      [STYLE_FUNCTION] = { TEMPLATE("kcalc-function-light", LIGHT_function_parts),
                           TEMPLATE("kcalc-function-flash-light", LIGHT_function_flash_parts) },
      [STYLE_EQUALS] = { TEMPLATE("kcalc-equals-light", LIGHT_equals_parts),
                         TEMPLATE("kcalc-equals-flash-light", LIGHT_equals_flash_parts) },
      [STYLE_MEMORY] = { TEMPLATE("kcalc-memory-light", LIGHT_memory_parts),
                         TEMPLATE("kcalc-memory-flash-light", LIGHT_memory_flash_parts) } },
    { [STYLE_DIGIT] = { TEMPLATE("kcalc-digit", DARK_digit_parts),
                        TEMPLATE("kcalc-digit-flash", DARK_digit_flash_parts) },
      [STYLE_FUNCTION] = { TEMPLATE("kcalc-function", DARK_function_parts),
                           TEMPLATE("kcalc-function-flash", DARK_function_flash_parts) },
      [STYLE_EQUALS] = { TEMPLATE("kcalc-equals", DARK_equals_parts),
                         TEMPLATE("kcalc-equals-flash", DARK_equals_flash_parts) },
      [STYLE_MEMORY] = { TEMPLATE("kcalc-memory", DARK_memory_parts),
                         TEMPLATE("kcalc-memory-flash", DARK_memory_flash_parts) } },
    { [STYLE_DIGIT] = { TEMPLATE("kcalc-digit-hc", HC_digit_parts),
                        TEMPLATE("kcalc-digit-flash-hc", HC_digit_flash_parts) },
      [STYLE_FUNCTION] = { TEMPLATE("kcalc-function-hc", HC_function_parts),
                           TEMPLATE("kcalc-function-flash-hc", HC_function_flash_parts) },
      [STYLE_EQUALS] = { TEMPLATE("kcalc-equals-hc", HC_equals_parts),
                         TEMPLATE("kcalc-equals-flash-hc", HC_equals_flash_parts) },
      [STYLE_MEMORY] = { TEMPLATE("kcalc-memory-hc", HC_memory_parts),
                         TEMPLATE("kcalc-memory-flash-hc", HC_memory_flash_parts) } },
};

/* The templates' ids in the one window's ui (calc_templates). */
static uint32_t template_ids[3][STYLE_COUNT][2];
/* The current palette's: template_id[style][flashing]. */
static uint32_t (*template_id)[2] = template_ids[1];

int basic_templates(kui_ui *ui)
{
    for (int d = 0; d < 3; d++)
        for (int s = 0; s < STYLE_COUNT; s++)
            for (int f = 0; f < 2; f++) {
                int r = kui_template_add(ui, &key_templates[d][s][f], &template_ids[d][s][f]);
                if (r < 0)
                    return r;
            }
    return 0;
}

/* ------------------------------------------------------------- fonts -- */

static const struct gfx_font *font(enum gfx_font_style style, int32_t size, uint32_t scale)
{
    return gfx_font_get(style, size * (int32_t)scale / 100);
}

/* The label size for a key `h` points tall: as big as looks right. */
static uint16_t label_size(int32_t h)
{
    return h >= 64 ? 28 : h >= 48 ? 20 : h >= 34 ? 16 : 13;
}

static bool is_operator_symbol(enum calc_key key)
{
    return key == CALC_KEY_ADD || key == CALC_KEY_SUBTRACT || key == CALC_KEY_MULTIPLY ||
           key == CALC_KEY_DIVIDE || key == CALC_KEY_EQUALS;
}

/* ------------------------------------------------------- drawn signs -- */

#define ROOT_UTF8 "\xE2\x88\x9A"
#define ELLIPSIS  "\xE2\x80\xA6"

/* The width the root sign takes in text of this font. */
static int32_t root_width(const struct gfx_font *f)
{
    return f->size * 6 / 10 + 2;
}

/* A square root sign in a line box at (x, y): a short tick, a stroke down
 * to the baseline, a long stroke up to the top of the capitals - and an
 * overbar to bar_end if that is further right (the "√x" key's covers the
 * x). */
static void draw_root(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                      float bar_end, uint32_t color)
{
    float w = (float)root_width(f) - 2.0f;
    float base = (float)(y + f->ascent) - 0.5f;
    float cap = (float)f->size * 0.72f;
    float line = (float)f->size / 14.0f;
    if (line < 1.1f)
        line = 1.1f;
    float x0 = (float)x + 1.0f;
    float ax = x0, ay = base - 0.40f * cap;
    float bx = x0 + 0.20f * w, by = base - 0.50f * cap;
    float cx = x0 + 0.45f * w, cy = base;
    float dx = x0 + 0.95f * w, dy = base - 1.02f * cap;
    gfx_draw_line_smooth(s, ax, ay, bx, by, line * 0.8f, color);
    gfx_draw_line_smooth(s, bx, by, cx, cy, line * 1.25f, color);
    gfx_draw_line_smooth(s, cx, cy, dx, dy, line * 0.9f, color);
    if (bar_end > dx)
        gfx_draw_line_smooth(s, dx, dy, bar_end, dy, line * 0.9f, color);
}

/* The Backspace key's sign: an arrow-shaped outline with an x in it. */
static void draw_backspace_icon(struct gfx_surface *s, struct gfx_rect r, int32_t size,
                                uint32_t color)
{
    float h = (float)size * 0.80f, w = (float)size * 1.20f;
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float x0 = cx - w / 2.0f, x1 = cx + w / 2.0f, xm = x0 + h / 2.0f;
    float top = cy - h / 2.0f, bottom = cy + h / 2.0f;
    float line = (float)size / 16.0f;
    if (line < 1.1f)
        line = 1.1f;
    gfx_draw_line_smooth(s, x0, cy, xm, top, line, color);
    gfx_draw_line_smooth(s, xm, top, x1, top, line, color);
    gfx_draw_line_smooth(s, x1, top, x1, bottom, line, color);
    gfx_draw_line_smooth(s, x1, bottom, xm, bottom, line, color);
    gfx_draw_line_smooth(s, xm, bottom, x0, cy, line, color);
    float xc = (xm + x1) / 2.0f, d = h * 0.18f;
    gfx_draw_line_smooth(s, xc - d, cy - d, xc + d, cy + d, line, color);
    gfx_draw_line_smooth(s, xc - d, cy + d, xc + d, cy - d, line, color);
}

/* A waste bin, for "clear the history". */
static void draw_bin_icon(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float line = 1.2f;
    gfx_draw_line_smooth(s, cx - 7, cy - 5, cx + 7, cy - 5, line, color);   /* lid */
    gfx_draw_line_smooth(s, cx - 2.5f, cy - 7.5f, cx + 2.5f, cy - 7.5f, line, color);
    gfx_draw_line_smooth(s, cx - 5.5f, cy - 5, cx - 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx + 5.5f, cy - 5, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 8, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 1.8f, cy - 2, cx - 1.6f, cy + 5, line, color);
    gfx_draw_line_smooth(s, cx + 1.8f, cy - 2, cx + 1.6f, cy + 5, line, color);
}

/* Width of text[0..length) with every "√" drawn as the root sign. */
static int32_t rich_width(const struct gfx_font *f, const char *text, size_t length)
{
    int32_t w = 0;
    size_t start = 0;
    for (size_t i = 0; i + 3 <= length; i++)
        if (memcmp(text + i, ROOT_UTF8, 3) == 0) {
            w += gfx_text_width_n(f, text + start, i - start) + root_width(f);
            start = i + 3;
            i += 2;
        }
    return w + gfx_text_width_n(f, text + start, length - start);
}

/* Draw text[0..length) at (x, y) (line box top-left), "√" as the sign. */
static void draw_rich(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                      const char *text, size_t length, uint32_t color)
{
    size_t start = 0;
    for (size_t i = 0; i + 3 <= length; i++)
        if (memcmp(text + i, ROOT_UTF8, 3) == 0) {
            x = gfx_draw_text_n(s, f, x, y, text + start, i - start, color);
            draw_root(s, f, x, y, 0, color);
            x += root_width(f);
            start = i + 3;
            i += 2;
        }
    gfx_draw_text_n(s, f, x, y, text + start, length - start, color);
}

/* Right-aligned in r, vertically centred. Too wide: the START is cut and
 * "…" put there - the end of an expression is what is being worked on. */
static void draw_rich_right(struct gfx_surface *s, const struct gfx_font *f, struct gfx_rect r,
                            const char *text, uint32_t color)
{
    size_t length = strlen(text);
    int32_t y = r.y + (r.h - f->line_height) / 2;
    int32_t w = rich_width(f, text, length);
    if (w <= r.w) {
        draw_rich(s, f, r.x + r.w - w, y, text, length, color);
        return;
    }
    int32_t ellipsis_w = gfx_text_width(f, ELLIPSIS);
    const char *p = text, *end = text + length;
    while (p < end) {
        gfx_utf8_next(&p, end);         /* drop one more character */
        w = rich_width(f, p, (size_t)(end - p));
        if (w + ellipsis_w <= r.w)
            break;
    }
    int32_t x = r.x + r.w - w - ellipsis_w;
    x = gfx_draw_text(s, f, x, y, ELLIPSIS, color);
    draw_rich(s, f, x, y, p, (size_t)(end - p), color);
}

/* A line from the Scientific view (a history line, a recalled expression)
 * right-aligned in r in KCalculator's own font, which has its signs (∫,
 * ⁻¹, ×10ⁿ) that the shared fonts may lack; too wide, its start is cut. */
static void draw_sci_right(struct gfx_surface *s, int32_t pixels, struct gfx_rect r,
                           const char *text, uint32_t color)
{
    const struct gfx_font *f = kcalc_sans_pick(pixels);
    size_t length = strlen(text);
    int32_t w = kc_text_width(f, text, length);
    const char *p = text, *end = text + length;
    while (w > r.w && p < end) {
        gfx_utf8_next(&p, end);
        w = kc_text_width(f, p, (size_t)(end - p));
    }
    struct gfx_rect old = s->clip;
    s->clip = gfx_rect_intersect(old, r);
    kc_text_draw(s, f, r.x + r.w - w, r.y + (r.h - f->line_height) / 2, p, (size_t)(end - p),
                 color);
    s->clip = old;
}

/* A version number for a painter: changes when what it draws does. */
static uint64_t hash_text(uint64_t h, const char *text)
{
    for (; text != NULL && *text != '\0'; text++)
        h = (h ^ (uint8_t)*text) * 0x100000001B3ull;
    return h * 0x100000001B3ull;
}

/* --------------------------------------------------------- painters -- */

/* The display: the dark box, the expression line, the number in the
 * largest font that fits, the memory badge. */
static void paint_display(void *user, struct gfx_surface *s, struct gfx_rect box,
                          const struct kui_theme *theme, uint32_t scale)
{
    const struct kc_app *app = user;
    const struct calc *c = &app->basic.calc;
    int32_t px = (int32_t)scale;
#define P(v) ((v) * px / 100)
    gfx_fill_round_rect(s, box, P(10), palette->display);
    gfx_draw_round_rect(s, box, P(10), 1, theme->color[KUI_C_CARD_BORDER]);
    struct gfx_rect expression = gfx_rect_make(box.x + P(14), box.y + P(6), box.w - P(28),
                                               P(EXPRESSION_HEIGHT));
    if (app->basic.line_from_sci)
        draw_sci_right(s, P(16), expression, c->expression, theme->color[KUI_C_TEXT_2]);
    else
        draw_rich_right(s, font(GFX_FONT_SANS, 16, scale), expression, c->expression,
                        theme->color[KUI_C_TEXT_2]);
    struct gfx_rect display = gfx_rect_make(expression.x, expression.y + expression.h,
                                            expression.w, box.h - P(38));
    /* room for the memory badge (drawn last, once the number's line is
     * known) at the display's left */
    struct gfx_rect number = display;
    if (c->has_memory) {
        number.x += P(28);
        number.w -= P(28);
    }
    /* The biggest font that fits the display's height and the number's
     * width: the calculator's own big digits, then the shared fonts. An
     * error message has letters, which the digit fonts don't have, and is
     * shown smaller anyway, as in Windows. (The digit fonts are drawn at
     * their own sizes: at other scales the shared fonts take over.) */
    const struct gfx_font *candidates[] = {
        &calc_display_font_64, &calc_display_font_48, &calc_display_font_36,
        font(GFX_FONT_SANS_BOLD, 28, scale), font(GFX_FONT_SANS_BOLD, 20, scale),
        font(GFX_FONT_SANS_BOLD, 16, scale), font(GFX_FONT_SANS_BOLD, 13, scale),
    };
    size_t count = sizeof candidates / sizeof candidates[0];
    size_t first = c->error != CALC_OK ? (display.h >= P(80) ? 3 : 4) : scale == 100 ? 0 : 3;
    const struct gfx_font *f = candidates[count - 1];
    for (size_t i = first; i < count; i++) {
        if (candidates[i]->line_height > number.h - 2)
            continue;
        if (gfx_text_width(candidates[i], c->display) <= number.w) {
            f = candidates[i];
            break;
        }
    }
    /* bottom-aligned, like Windows: the number sits on the memory row */
    struct gfx_rect line = gfx_rect_make(number.x, number.y + number.h - f->line_height - P(4),
                                         number.w, f->line_height);
    gfx_draw_text_in(s, f, line, c->display, GFX_ALIGN_RIGHT, theme->color[KUI_C_TEXT]);
    /* the memory badge: a small "M", level with the middle of the digits
     * (about 0.36 of the font size above the baseline) */
    if (c->has_memory) {
        int32_t middle = line.y + f->ascent - f->size * 36 / 100;
        struct gfx_rect badge = gfx_rect_make(display.x, middle - P(10), P(22), P(20));
        gfx_fill_round_rect(s, badge, P(5), palette->memory_badge);
        gfx_draw_text_in(s, font(GFX_FONT_SANS_BOLD, 13, scale), badge, "M", GFX_ALIGN_CENTER,
                         theme->color[KUI_C_TEXT]);
    }
}

/* What a drawn key or entry needs to know (painter.user). */
struct paint_ref {
    const struct kc_app *app;
    int index;                          /* a grid key, a history entry */
};
static struct paint_ref key_refs[GRID_ROWS * GRID_COLUMNS];
static struct paint_ref history_refs[SCI_HISTORY_MAX];
static char history_names[SCI_HISTORY_MAX][256];  /* the meaning tree shows 200 bytes */

/* The √x and ⌫ keys: a function key's face by state, and the sign. */
static void paint_sign_key(void *user, struct gfx_surface *s, struct gfx_rect r,
                           const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct paint_ref *ref = user;
    enum calc_key key = grid_keys[ref->index].key;
    bool enabled = !(state & KUI_ST_DISABLED);
    bool flash = ref->app->flash == MSG_BASIC_TYPED + (int)key;
    bool pressed = enabled && ((state & KUI_ST_PRESSED) || flash);
    int look = pressed ? 2 : (enabled && (state & KUI_ST_HOT)) ? 1 : 0;
    gfx_fill_round_rect(s, r, RADIUS * (int32_t)scale / 100,
                        enabled ? palette->function[look] : palette->key_disabled);
    uint32_t color = !enabled ? palette->text_disabled : pressed ? palette->text_pressed
                                                              : theme->color[KUI_C_TEXT];
    const struct gfx_font *f = font(GFX_FONT_SANS, label_size(r.h * 100 / (int32_t)scale), scale);
    if (key == CALC_KEY_BACKSPACE) {
        draw_backspace_icon(s, r, f->size, color);
        return;
    }
    /* "√x": the root sign with its bar over the x */
    int32_t xw = gfx_text_width(f, "x");
    int32_t total = root_width(f) + xw;
    int32_t x = r.x + (r.w - total) / 2;
    int32_t y = r.y + (r.h - f->line_height) / 2;
    draw_root(s, f, x, y, (float)(x + total) + 1.0f, color);
    gfx_draw_text(s, f, x + root_width(f), y, "x", color);
}

/* A history line (the history both views share, K945): the hover pill,
 * the expression, the result. A line from the Scientific view is drawn in
 * KCalculator's font (its signs); one the Basic view can't take is grey. */
static void paint_entry(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct paint_ref *ref = user;
    const struct sci *sc = &ref->app->sci;
    if (ref->index >= sc->history_count)
        return;
    const struct sci_history_entry *e = &sc->history[ref->index];
    bool off = (state & KUI_ST_DISABLED) != 0;
    if ((state & KUI_ST_HOT) && !off)
        gfx_fill_round_rect(s, r, RADIUS * (int32_t)scale / 100,
                            theme->color[(state & KUI_ST_PRESSED) ? KUI_C_PRESSED : KUI_C_HOVER]);
    /* the theme's body and title fonts: they grow with the text size */
    const struct gfx_font *small = kui_theme_font(theme, KUI_F_BODY, scale);
    const struct gfx_font *big = kui_theme_font(theme, KUI_F_TITLE, scale);
    int32_t pad = 10 * (int32_t)scale / 100;
    struct gfx_rect text = gfx_rect_make(r.x + pad, r.y + 8 * (int32_t)scale / 100, r.w - 2 * pad,
                                         small->line_height);
    struct gfx_rect result = gfx_rect_make(r.x + pad, text.y + text.h + 4 * (int32_t)scale / 100,
                                           r.w - 2 * pad, big->line_height);
    uint32_t c2 = theme->color[off ? KUI_C_DISABLED : KUI_C_TEXT_2];
    uint32_t c1 = theme->color[off ? KUI_C_DISABLED : KUI_C_TEXT];
    if (e->basic) {
        draw_rich_right(s, small, text, e->expression, c2);
        gfx_draw_text_in(s, big, result, e->result, GFX_ALIGN_RIGHT, c1);
        return;
    }
    char top[SCI_HIST_TEXT + 8];
    snprintf(top, sizeof top, "%s %s", e->shown, e->approximate ? "\xE2\x89\x88" : "=");
    draw_sci_right(s, small->size, text, top, c2);
    /* a long result (1/7 at 20 digits): the body's size, then its end cut,
     * as the Scientific view's list does - never its first digits */
    const struct gfx_font *f = kcalc_sans_pick(big->size);
    size_t len = strlen(e->result);
    if (kc_text_width(f, e->result, len) > result.w)
        f = kcalc_sans_pick(small->size);
    int32_t w = kc_text_width(f, e->result, len);
    struct gfx_rect old = s->clip;
    s->clip = gfx_rect_intersect(old, result);
    kc_text_draw(s, f, w > result.w ? result.x : result.x + result.w - w,
                 result.y + (result.h - f->line_height) / 2, e->result, len, c1);
    s->clip = old;
}

static void paint_bin(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    if (state & KUI_ST_HOT)
        gfx_fill_round_rect(s, r, RADIUS * (int32_t)scale / 100,
                            theme->color[(state & KUI_ST_PRESSED) ? KUI_C_PRESSED : KUI_C_HOVER]);
    draw_bin_icon(s, r, theme->color[KUI_C_TEXT]);
}

/* ---------------------------------------------------------- the view -- */

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* Grid key i, `h` points tall. */
static void grid_key(kui_ui *ui, const struct kc_app *a, int i, int32_t h)
{
    enum calc_key key = grid_keys[i].key;
    uint32_t flags = calc_key_enabled(&a->basic.calc, key) ? KUI_FOCUSABLE : KUI_DISABLED;
    if (key == CALC_KEY_SQRT || key == CALC_KEY_BACKSPACE) {
        key_refs[i] = (struct paint_ref){ a, i };
        struct kui_painter painter = {
            .paint_state = paint_sign_key, .user = &key_refs[i],
            .version = (uint64_t)(a->flash == MSG_BASIC_TYPED + (int)key) | (uint64_t)flags << 1,
        };
        kui_custom(ui, KUI_KEY_N("key", key), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &painter, .msg = MSG_BASIC_KEY + key, .flags = flags,
                   .name = grid_keys[i].name);
        return;
    }
    enum key_style style = grid_keys[i].style;
    bool bold = style == STYLE_DIGIT && key != CALC_KEY_NEGATE;
    /* + - x / = are small glyphs: one size up, so they weigh as much as
     * the digits beside them */
    uint16_t size = label_size(is_operator_symbol(key) ? h + 16 : h);
    kui_button(ui, grid_keys[i].label, KUI_KEY_N("key", key), .width = KUI_GROW,
               .height = KUI_GROW, .msg = MSG_BASIC_KEY + key,
               .template_id = template_id[style][a->flash == MSG_BASIC_TYPED + (int)key],
               .font = KUI_FONT(bold ? KUI_F_STRONG : KUI_F_BODY), .font_size = size,
               .flags = flags & KUI_DISABLED, .name = grid_keys[i].name);
}

static void history_panel(kui_ui *ui, const struct kc_app *a, int32_t width, int32_t height)
{
    const struct sci *sc = &a->sci;          /* the history both views share */
    kui_row(ui, KUI_KEY("history"), .width = KUI_FIXED(width), .height = KUI_FIXED(height),
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW, .background = KUI_ARGB(palette->panel_line));
        kui_column(ui, KUI_KEY("panel"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = { .left = 7, .right = 8 }) {
            kui_text(ui, "History", KUI_KEY("title"), .width = KUI_GROW,
                     .height = KUI_FIXED(HEADER_HEIGHT), .pad = { .left = 8, .right = 38 },
                     .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_box(ui, .height = KUI_FIXED(4));
            if (sc->history_count == 0) {
                kui_text(ui, "There's no history yet", KUI_KEY("none"), .width = KUI_GROW,
                         .height = KUI_FIXED(44), .pad = { .left = 8, .top = 4, .right = 8 },
                         .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_box(ui, .height = KUI_GROW);
            } else {
                /* in points: the theme's fonts at 100% (paint_entry's) */
                const struct kui_theme *theme = kui_get_theme(ui);
                const struct gfx_font *small = kui_theme_font(theme, KUI_F_BODY, 100);
                const struct gfx_font *big = kui_theme_font(theme, KUI_F_TITLE, 100);
                int32_t item_h = small->line_height + big->line_height + 22;
                /* a new generation after "=": a new list, scrolled to the
                 * top, where the newest entry is */
                kui_scroll(ui, KUI_KEY_N("entries", sc->history_generation), .width = KUI_GROW,
                           .height = KUI_GROW, .gap = 4, .pad = { .bottom = 4 }) {
                    for (int i = 0; i < sc->history_count; i++) {
                        const struct sci_history_entry *e = &sc->history[i];
                        const char *refusal = sci_history_basic_refusal(e, NULL);
                        sci_history_entry_name(e, history_names[i], sizeof history_names[i]);
                        history_refs[i] = (struct paint_ref){ a, i };
                        struct kui_painter painter = {
                            .paint_state = paint_entry, .user = &history_refs[i],
                            .version = hash_text(hash_text((uint64_t)e->basic << 1 |
                                                           (refusal != NULL), e->shown),
                                                 e->result),
                        };
                        kui_custom(ui, KUI_KEY_N("entry", (uint64_t)i), .width = KUI_GROW,
                                   .height = KUI_FIXED(item_h - 4), .painter = &painter,
                                   .msg = MSG_BASIC_HISTORY + i,
                                   .flags = refusal != NULL ? KUI_DISABLED : KUI_FOCUSABLE,
                                   .tooltip = refusal, .name = history_names[i]);
                    }
                }
            }
            /* the bin, to clear the history (it does nothing while empty) */
            kui_row(ui, KUI_KEY("bottom"), .width = KUI_GROW, .height = KUI_FIXED(52),
                    .pad = { .top = 4, .right = 4 }, .align_x = KUI_END) {
                static const struct kui_painter bin = { .paint_state = paint_bin };
                /* keyboard-reachable, and disabled while there is nothing to
                 * clear, as the Scientific panel's (audit 14) */
                kui_custom(ui, KUI_KEY("clear"), .width = KUI_FIXED(36), .height = KUI_FIXED(36),
                           .painter = &bin, .name = "Clear history",
                           .msg = sc->history_count > 0 ? MSG_CLEAR_HISTORY : 0,
                           .flags = sc->history_count > 0 ? KUI_FOCUSABLE : KUI_DISABLED,
                           .tooltip = "Clear the history (Ctrl+Shift+D)");
            }
        }
    }
}

void basic_view(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    /* the colours of the theme in use (K481): the painters and the keys'
     * templates follow */
    int look = kui_high_contrast(ui) ? 2 : kui_get_choices(ui)->dark ? 1 : 0;
    palette = look == 2 ? &hc_palette : look == 1 ? &dark_palette : &light_palette;
    template_id = template_ids[look];
    const struct calc *c = &a->basic.calc;
    bool history = w >= KC_BASIC_HISTORY_W;
    int32_t panel_w = history ? clamp32(w * 36 / 100, 240, 400) : 0;
    int32_t display_h = clamp32(h * 15 / 100, 52, 96);
    int32_t memory_h = clamp32(h * 6 / 100, 30, 44);
    int32_t grid_y = HEADER_HEIGHT + EXPRESSION_HEIGHT + display_h + 12 + memory_h + 4;
    int32_t avail_h = h - grid_y - MARGIN;

    /* the keyboard's commands (agents see and use them too) */
    static const char memory_shortcuts[MEMORY_KEYS] = { 'l', 'r', 'p', 'q', 'm' };
    for (int i = 0; i < MEMORY_KEYS; i++)
        kui_command(ui, KUI_KEY_N("memory-command", (uint64_t)i), .name = memory_keys[i].name,
                    .msg = MSG_BASIC_TYPED + memory_keys[i].key,
                    .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, memory_shortcuts[i]),
                    .flags = calc_key_enabled(c, memory_keys[i].key) ? 0 : KUI_DISABLED);

    kui_row(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("calculator"), .width = KUI_GROW, .height = KUI_GROW) {
            kc_header(ui, a, !history);
            kui_row(ui, KUI_KEY("display-row"), .width = KUI_GROW,
                    .pad = { .left = MARGIN, .right = MARGIN }) {
                struct kui_painter display = {
                    .paint = paint_display, .user = (void *)a,
                    .version = kc_hash(kc_hash((uint64_t)c->has_memory << 8 | c->error |
                                               (uint64_t)a->basic.line_from_sci << 16,
                                               c->expression), c->display) ^ (uint64_t)look,
                };
                /* the meaning tree's name: the expression line and the
                 * number, and the memory badge (audit 14: only the number
                 * was there, not the pending "12 +") */
                static char display_name[CALC_EXPRESSION_MAX + 128];
                snprintf(display_name, sizeof display_name, "%s%s%s%s", c->expression,
                         c->expression[0] != '\0' ? " " : "", c->display,
                         c->has_memory ? ". Memory holds a value" : "");
                kui_custom(ui, KUI_KEY("display"), .width = KUI_GROW,
                           .height = KUI_FIXED(EXPRESSION_HEIGHT + 10 + display_h),
                           .painter = &display, .name = display_name);
            }
            kui_row(ui, KUI_KEY("memory"), .width = KUI_GROW, .height = KUI_FIXED(memory_h + 8),
                    .pad = { .left = MARGIN, .top = 8, .right = MARGIN }) {
                uint16_t size = memory_h >= 40 ? 16 : 13;
                for (int i = 0; i < MEMORY_KEYS; i++)
                    kui_column(ui, KUI_KEY_N("cell", (uint64_t)i), .width = KUI_GROW,
                               .height = KUI_GROW, .pad = { .left = 1, .right = 1 }) {
                        enum calc_key key = memory_keys[i].key;
                        kui_button(ui, memory_keys[i].label, KUI_KEY_N("key", key),
                                   .width = KUI_GROW, .height = KUI_GROW,
                                   .msg = MSG_BASIC_KEY + key, .font_size = size,
                                   .template_id =
                                       template_id[STYLE_MEMORY][a->flash == MSG_BASIC_TYPED + (int)key],
                                   .flags = calc_key_enabled(c, key) ? 0 : KUI_DISABLED,
                                   .name = memory_keys[i].name);
                    }
            }
            kui_column(ui, KUI_KEY("keys"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = { .left = MARGIN, .top = 4, .right = MARGIN, .bottom = MARGIN },
                       .gap = GAP) {
                for (int row = 0; row < GRID_ROWS; row++) {
                    /* the label's size follows the key's height, as the
                     * rows share the room (their edges, as kui does) */
                    int32_t y0 = (avail_h + GAP) * row / GRID_ROWS;
                    int32_t y1 = (avail_h + GAP) * (row + 1) / GRID_ROWS - GAP;
                    kui_row(ui, KUI_KEY_N("row", (uint64_t)row), .width = KUI_GROW,
                            .height = KUI_GROW, .gap = GAP)
                        for (int col = 0; col < GRID_COLUMNS; col++)
                            grid_key(ui, a, row * GRID_COLUMNS + col, y1 - y0);
                }
            }
        }
        if (history)
            history_panel(ui, a, panel_w, h);
    }
}

/* -------------------------------------------------------- the update -- */

void basic_press(struct kc_app *a, enum calc_key key)
{
    struct calc *c = &a->basic.calc;
    uint32_t serial = c->history_serial;
    calc_press(c, key);
    a->basic.line_from_sci = false;     /* the line is the engine's own again */
    /* a new line: into the history both views share (K945) */
    if (c->history_serial != serial && c->history_count > 0)
        sci_history_add_basic(&a->sci, c->history[0].expression, c->history[0].value,
                              c->history[0].result);
}

void basic_recall(struct kc_app *a, int index)
{
    if (index < 0 || index >= a->sci.history_count)
        return;
    const struct sci_history_entry *e = &a->sci.history[index];
    double v = 0;
    if (sci_history_basic_refusal(e, &v) != NULL)
        return;                         /* greyed in the list: not pressed */
    a->basic.line_from_sci = !e->basic;
    if (e->basic) {
        calc_recall(&a->basic.calc, v, e->expression);
    } else {
        /* a Scientific result: its value, the line it came from above */
        char line[CALC_EXPRESSION_MAX];
        snprintf(line, sizeof line, "%s %s", e->shown, e->approximate ? "\xE2\x89\x88" : "=");
        calc_recall(&a->basic.calc, v, line);
    }
}

/* The calculator key a key that no element used means, or CALC_KEY_COUNT. */
enum calc_key basic_key_for_key(int64_t key, int64_t mods)
{
    if (mods != 0)
        return CALC_KEY_COUNT;
    switch (key) {
    case KUI_KEY_ENTER:     return CALC_KEY_EQUALS;
    case KUI_KEY_ESCAPE:    return CALC_KEY_CLEAR;
    case KUI_KEY_DELETE:    return CALC_KEY_CLEAR_ENTRY;
    case KUI_KEY_BACKSPACE: return CALC_KEY_BACKSPACE;
    case KUI_KEY_F9:        return CALC_KEY_NEGATE;
    default:                return CALC_KEY_COUNT;
    }
}

/* ... and a character typed: by the character, so they work in every
 * keyboard layout ('+' is Shift+= on a US keyboard, elsewhere on others). */
enum calc_key basic_key_for_char(char ch)
{
    if (ch >= '0' && ch <= '9')
        return (enum calc_key)(CALC_KEY_0 + (ch - '0'));
    switch (ch) {
    case '.':           return CALC_KEY_POINT;
    case '+':           return CALC_KEY_ADD;
    case '-':           return CALC_KEY_SUBTRACT;
    case '*':           return CALC_KEY_MULTIPLY;
    case '/':           return CALC_KEY_DIVIDE;
    case '=':           return CALC_KEY_EQUALS;
    case '%':           return CALC_KEY_PERCENT;
    case 'r': case 'R': return CALC_KEY_RECIPROCAL;
    case 'q': case 'Q': return CALC_KEY_SQUARE;
    case '@':           return CALC_KEY_SQRT;
    default:            return CALC_KEY_COUNT;
    }
}
