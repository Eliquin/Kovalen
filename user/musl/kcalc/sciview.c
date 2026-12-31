/*
 * sciview.c - KCalculator's Scientific view: the display (mode chips, the
 * expression with its caret, the result) and the 55 keys, each with its
 * second meaning written small above it, in two shapes:
 *
 *   portrait   (narrower than KC_WIDE_WIDTH): the top row, the scientific
 *              block (6 columns) and the number pad (5 columns) under the
 *              display; the history opens from the header's clock;
 *   landscape  the top row, then the scientific block and the number pad
 *              side by side (11 columns), and the history panel beside.
 *
 * The owner's mockup (29 December 2026) gives the sizes: a 38-point
 * header, a display of 132 points (118 in landscape), 36-point top-row
 * keys, 39-point scientific keys with a 17-point label strip, and the
 * number pad taking the rest. Here they scale with the window: the keys
 * share the height in the mockup's proportions.
 *
 * Every key is one element (a custom painter: its face, its label and the
 * shifted label above), named for the meaning tree by what pressing it
 * does NOW: "sine", "inverse sine" while SHIFT is on, "hyperbolic sine"
 * while hyp is on (its labels then read sinh, sinh⁻¹).
 */
#include "app.h"
#include "kcalc_font.h"
#include "consts.h"
#include <stdio.h>

/* --------------------------------------------------------- the keys -- */

enum key_style {
    KS_DIGIT,                           /* the digit face, a bold label      */
    KS_FUNCTION,
    KS_VARIABLE,                        /* accent text                       */
    KS_SHIFT,                           /* accent text, filled while on      */
    KS_WARNING,                         /* AC and backspace: warning text    */
    KS_EQUALS,                          /* accent face                       */
};

struct key_info {
    const char *label, *shifted;        /* look.c's markup                   */
    const char *name, *shifted_name;    /* for a person or an agent          */
    uint8_t style;
};

#define M "\xE2\x88\x92"                /* − */
static const struct key_info keys[SK_COUNT] = {
    [SK_SHIFT] = { "SHIFT", "", "Shift", "Shift", KS_SHIFT },
    [SK_MENU] = { "MENU", "", "Menu", "Menu", KS_FUNCTION },
    [SK_LEFT] = { "{LEFT}", "", "Cursor left", "Cursor left", KS_FUNCTION },
    [SK_RIGHT] = { "{RIGHT}", "", "Cursor right", "Cursor right", KS_FUNCTION },
    [SK_BACK] = { "{BACK}", "", "Backspace", "Backspace", KS_WARNING },
    [SK_AC] = { "AC", "", "All clear", "All clear", KS_WARNING },

    [SK_DRG] = { "DRG", "\xE2\x86\x92" "DRG", "Angle unit", "Angle marks", KS_FUNCTION },
    [SK_XE] = { "x\xE2\x87\x94" "E", "FSE", "Exponent view", "Number format", KS_FUNCTION },
    [SK_MTRX] = { "{MTRX}", "MTRX", "Matrices", "Matrix menu", KS_FUNCTION },
    [SK_SUM] = { "\xCE\xA3", "\xCE\xA0", "Sum", "Product", KS_FUNCTION },
    [SK_INTEGRAL] = { "\xE2\x88\xAB" "dx", "d/dx", "Integral", "Derivative", KS_FUNCTION },
    [SK_SOLVE] = { "SOLVE", "TABLE", "Solve", "Table", KS_FUNCTION },

    [SK_PI] = { "\xCF\x80", "hyp", "Pi", "Hyperbolic", KS_FUNCTION },
    [SK_SIN] = { "sin", "sin^{" M "1}", "Sine", "Inverse sine", KS_FUNCTION },
    [SK_COS] = { "cos", "cos^{" M "1}", "Cosine", "Inverse cosine", KS_FUNCTION },
    [SK_TAN] = { "tan", "tan^{" M "1}", "Tangent", "Inverse tangent", KS_FUNCTION },
    [SK_I] = { "i", "{ANG}", "Imaginary unit", "Polar angle", KS_FUNCTION },
    [SK_E] = { "e", "log_{x}y", "Euler's number", "Logarithm to a base", KS_FUNCTION },

    [SK_INV] = { "x^{" M "1}", "lim", "Reciprocal", "Limit", KS_FUNCTION },
    [SK_SQUARE] = { "x^{2}", "x^{3}", "Square", "Cube", KS_FUNCTION },
    [SK_SQRT] = { "\xE2\x88\x9Ax", "^{3}\xE2\x88\x9Ax", "Square root", "Cube root", KS_FUNCTION },
    [SK_POW] = { "x^{y}", "^{x}\xE2\x88\x9Ay", "Power", "Root", KS_FUNCTION },
    [SK_LOG] = { "log_{10}", "10^{x}", "Common logarithm", "Ten to the power", KS_FUNCTION },
    [SK_LN] = { "ln", "e^{x}", "Natural logarithm", "Exponential", KS_FUNCTION },

    [SK_DMS] = { "D\xC2\xB0M\xE2\x80\xB2S", "STAT", "Degrees minutes seconds", "Statistics",
                 KS_FUNCTION },
    [SK_FRAC] = { "a^{b}/_{c}", "^{d}/_{c}", "Mixed fraction", "Improper fraction",
                  KS_FUNCTION },
    [SK_X] = { "X", "Y", "Variable X", "Variable Y", KS_VARIABLE },
    [SK_XYM] = { "XY,M", "HISTORY", "Variables", "History", KS_VARIABLE },
    [SK_MR] = { "MR", "M+", "Memory recall", "Memory add", KS_VARIABLE },
    [SK_STO] = { "x\xE2\x86\x92M", "M" M, "Store in memory", "Memory subtract", KS_VARIABLE },

    [SK_7] = { "7", "CPLX", "Seven", "Complex mode", KS_DIGIT },
    [SK_8] = { "8", "\xE2\x88\x9E", "Eight", "Infinity", KS_DIGIT },
    [SK_9] = { "9", "{REC}", "Nine", "Recurring decimal", KS_DIGIT },
    [SK_OPEN] = { "(", "%", "Open parenthesis", "Percent", KS_FUNCTION },
    [SK_CLOSE] = { ")", "mod", "Close parenthesis", "Modulo", KS_FUNCTION },
    [SK_4] = { "4", "n!", "Four", "Factorial", KS_DIGIT },
    [SK_5] = { "5", "nCr", "Five", "Combinations", KS_DIGIT },
    [SK_6] = { "6", "nPr", "Six", "Permutations", KS_DIGIT },
    [SK_MUL] = { "\xC3\x97", "[BIN", "Multiply", "To binary", KS_FUNCTION },
    [SK_DIV] = { "\xC3\xB7", "[OCT", "Divide", "To octal", KS_FUNCTION },
    [SK_1] = { "1", "CNST", "One", "Constants", KS_DIGIT },
    [SK_2] = { "2", "CONV", "Two", "Unit conversions", KS_DIGIT },
    [SK_3] = { "3", "abs", "Three", "Absolute value", KS_DIGIT },
    [SK_ADD] = { "+", "[DEC", "Add", "To decimal", KS_FUNCTION },
    [SK_SUB] = { M, "[HEX", "Subtract", "To hexadecimal", KS_FUNCTION },
    [SK_0] = { "0", "OTHER", "Zero", "Other functions", KS_DIGIT },
    [SK_POINT] = { ".", "ran#", "Decimal point", "Random number", KS_DIGIT },
    [SK_NEG] = { "+/" M, "Ans", "Negative", "Last answer", KS_DIGIT },
    [SK_EXP] = { "EXP", "EXP SI", "Exponent", "SI prefix", KS_FUNCTION },
    [SK_EQUALS] = { "=", "=, <, >", "Equals", "Comparisons", KS_EQUALS },
};
#undef M

const char *sci_key_label(enum sci_key k, bool shifted)
{
    if ((unsigned)k >= SK_COUNT)
        return "";
    return shifted ? keys[k].shifted : keys[k].label;
}

/* sin, cos and tan while hyp is on (SHIFT π): what they insert then -
 * sinh(, or asinh( with SHIFT (audit 14: the names and labels said sine
 * while sinh( went in). [inverse][which]. */
static const char *const hyp_names[2][3] = {
    { "Hyperbolic sine", "Hyperbolic cosine", "Hyperbolic tangent" },
    { "Inverse hyperbolic sine", "Inverse hyperbolic cosine", "Inverse hyperbolic tangent" },
};
static const char *const hyp_labels[2][3] = {
    { "sinh", "cosh", "tanh" },
    { "sinh^{\xE2\x88\x92" "1}", "cosh^{\xE2\x88\x92" "1}", "tanh^{\xE2\x88\x92" "1}" },
};

static bool is_trig(enum sci_key k)
{
    return k == SK_SIN || k == SK_COS || k == SK_TAN;
}

const char *sci_key_name(const struct sci *s, enum sci_key k)
{
    if ((unsigned)k >= SK_COUNT)
        return "";
    bool shifted = s->shift && k != SK_SHIFT && keys[k].shifted[0] != '\0';
    if (s->hyp && is_trig(k))
        return hyp_names[shifted][k - SK_SIN];
    return shifted ? keys[k].shifted_name : keys[k].name;
}

/* The key's label, and the small one above it, as they read now. */
static const char *key_label(const struct sci *s, enum sci_key k, bool shifted)
{
    if (s->hyp && is_trig(k))
        return hyp_labels[shifted][k - SK_SIN];
    return shifted ? keys[k].shifted : keys[k].label;
}

/* MTRX is a key of the layout (the owner's mockup) whose stage isn't built
 * (K947): disabled, with the reason as its tooltip, so a person and an
 * agent see before pressing that it does nothing (audit 14). */
#define MTRX_WHY "Matrices are not part of KCalculator yet (PLAN.md K947)."
#define KEY_DISABLED(k) ((k) == SK_MTRX)

/* ------------------------------------------------- the keys' painter -- */

struct key_ref {
    const struct kc_app *app;
    int key;
    bool strip;                         /* a shifted label above the face    */
    bool dark;
    uint16_t size;                      /* the label's points                */
};
static struct key_ref key_refs[SK_COUNT];

static bool is_operator(const char *label)
{
    static const char *const ops[] = { "\xC3\x97", "\xC3\xB7", "+", "\xE2\x88\x92", "=" };
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        if (strcmp(label, ops[i]) == 0)
            return true;
    return false;
}

static bool plain_ascii(const char *s)
{
    for (; *s != '\0'; s++)
        if ((uint8_t)*s >= 0x80 || *s == '{' || *s == '^' || *s == '_')
            return false;
    return true;
}

static void paint_shifted(struct gfx_surface *s, const struct kc_palette *p, const char *label,
                          struct gfx_rect strip, uint32_t scale, uint32_t color)
{
    if (label[0] == '\0')
        return;
    float cx = (float)strip.x + (float)strip.w / 2.0f;
    float cy = (float)strip.y + (float)strip.h / 2.0f + 0.5f;
    int32_t size = kui_scaled(12, scale);
    if (label[0] == '[') {
        /* the base conversions: a small pill, "→BIN" */
        char text[16];
        snprintf(text, sizeof text, "\xE2\x86\x92%s", label + 1);
        const struct gfx_font *f = kcalc_sans_pick(kui_scaled(11, scale));
        int32_t w = gfx_text_width(f, text) + kui_scaled(12, scale);
        int32_t h = kui_scaled(15, scale);
        struct gfx_rect pill = gfx_rect_make((int32_t)(cx - (float)w / 2.0f),
                                             (int32_t)(cy - (float)h / 2.0f), w, h);
        if (p->high_contrast)
            gfx_draw_round_rect(s, pill, h / 2, 1, p->text);
        else
            gfx_fill_round_rect(s, pill, h / 2, p->pill);
        gfx_draw_text(s, f, pill.x + (w - gfx_text_width(f, text)) / 2,
                      pill.y + (h - f->line_height) / 2, text, color);
        return;
    }
    kc_label_draw(s, label, size, cx, cy, color, false);
}

static void paint_key(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct key_ref *ref = user;
    const struct key_info *k = &keys[ref->key];
    const struct sci *sc = &ref->app->sci;
    struct kc_palette p;
    kc_palette_make(&p, theme, ref->dark);

    struct gfx_rect face = r;
    if (ref->strip) {
        int32_t strip_h = kui_scaled(17, scale);
        struct gfx_rect strip = gfx_rect_make(r.x, r.y, r.w, strip_h);
        paint_shifted(s, &p, key_label(sc, (enum sci_key)ref->key, true), strip, scale,
                      sc->shift ? p.accent_text : p.text_3);
        face.y += strip_h;
        face.h -= strip_h;
    }
    if (face.h <= 0)
        return;

    bool flash = ref->app->flash == MSG_SCI_TYPED + ref->key;
    int level = (state & KUI_ST_PRESSED) || flash ? 2 : (state & KUI_ST_HOT) ? 1 : 0;
    bool on = ref->key == SK_SHIFT && sc->shift;
    uint32_t fill, color;
    switch (k->style) {
    case KS_DIGIT:
        fill = p.digit[level];
        color = level == 2 ? p.text_pressed : p.text;
        break;
    case KS_EQUALS:
        fill = level == 2 ? p.accent_pressed : level == 1 ? theme->color[KUI_C_ACCENT_HOVER]
                                                          : p.accent;
        color = p.on_accent;
        break;
    case KS_SHIFT:
        fill = on ? (level == 2 ? p.accent_pressed : p.accent) : p.function[level];
        color = on ? p.on_accent : p.accent_text;
        break;
    case KS_VARIABLE:
        fill = p.function[level];
        color = p.accent_text;
        break;
    case KS_WARNING:
        fill = p.function[level];
        color = p.warning;
        break;
    default:
        fill = p.function[level];
        color = level == 2 ? p.text_pressed : p.text;
        break;
    }
    int32_t radius = kui_scaled(KC_RADIUS, scale);
    gfx_fill_round_rect(s, face, radius, fill);
    if (p.key_border != 0 && !(k->style == KS_EQUALS || on))
        gfx_draw_round_rect(s, face, radius, 1, p.key_border);
    if (state & KUI_ST_FOCUSED)
        gfx_draw_round_rect(s, face, radius, kui_scaled(2, scale),
                            theme->color[KUI_C_FOCUS_RING]);

    float cx = (float)face.x + (float)face.w / 2.0f;
    float cy = (float)face.y + (float)face.h / 2.0f;
    int32_t size = kui_scaled(ref->size, scale);
    if (is_operator(k->label))
        size = size * 5 / 4;                /* the operators' signs, as the Calculator's */
    const char *label = key_label(sc, (enum sci_key)ref->key, false);
    bool bold = k->style == KS_DIGIT && plain_ascii(label);
    if (label[0] == '{' && strcmp(label, "{BACK}") == 0)
        kc_draw_backspace(s, cx, cy, (float)size * 1.05f, color);
    else
        kc_label_draw(s, label, size, cx, cy, color, bold);
}

static void key_cell(kui_ui *ui, const struct kc_app *a, enum sci_key key, bool strip,
                     uint16_t size, bool dark, struct kui_length width, struct kui_length height)
{
    struct key_ref *ref = &key_refs[key];
    *ref = (struct key_ref){ a, (int)key, strip, dark, size };
    const struct sci *s = &a->sci;
    bool hyp = s->hyp && is_trig(key);
    struct kui_painter painter = {
        .paint_state = paint_key, .user = ref,
        .version = (uint64_t)s->shift | (uint64_t)(a->flash == MSG_SCI_TYPED + (int)key) << 1 |
                   (uint64_t)strip << 2 | (uint64_t)dark << 3 | (uint64_t)hyp << 4 |
                   (uint64_t)size << 8,
    };
    char tip[128];
    if (KEY_DISABLED(key))
        snprintf(tip, sizeof tip, "%s", MTRX_WHY);
    else if (hyp)
        snprintf(tip, sizeof tip, "%s (Shift: %s)", hyp_names[0][key - SK_SIN],
                 hyp_names[1][key - SK_SIN]);
    else if (keys[key].shifted[0] != '\0')
        snprintf(tip, sizeof tip, "%s (Shift: %s)", keys[key].name, keys[key].shifted_name);
    else
        snprintf(tip, sizeof tip, "%s", keys[key].name);
    kui_custom(ui, KUI_KEY_N("key", key), .width = width, .height = height, .painter = &painter,
               .msg = KEY_DISABLED(key) ? 0 : MSG_SCI_KEY + key,
               .flags = KEY_DISABLED(key) ? KUI_DISABLED : KUI_FOCUSABLE,
               .name = sci_key_name(s, key), .tooltip = tip);
}

/* ------------------------------------------------------ the display -- */

static const struct gfx_font *result_font(const char *text, int32_t want, int32_t room)
{
    static const struct gfx_font *const fonts[] = {
        &kcalc_font_48, &kcalc_font_40, &kcalc_font_32, &kcalc_font_24,
    };
    for (size_t i = 0; i < sizeof fonts / sizeof fonts[0]; i++)
        if (fonts[i]->size <= want && kc_text_width(fonts[i], text, strlen(text)) <= room)
            return fonts[i];
    return NULL;
}

/* The chips' texts: what modes are on. */
static int mode_chips(const struct sci *s, const char *chips[], char *buf, size_t cap)
{
    int n = 0;
    if (s->shift)
        chips[n++] = "SHIFT";
    if (s->hyp)
        chips[n++] = "hyp";
    static const char *const angles[] = { "DEG", "RAD", "GRA" };
    chips[n++] = angles[s->env.m.angle];
    if (s->env.m.complex_ok)
        chips[n++] = "CPLX";
    if (s->format.notation != KC_NORM) {
        static const char *const names[] = { "NORM", "FIX", "SCI", "ENG" };
        snprintf(buf, cap, "%s %d", names[s->format.notation], s->format.digits);
        chips[n++] = buf;
    }
    switch (s->show) {
    case KC_SHOW_EXPONENT:  chips[n++] = "\xC3\x97" "10\xE2\x81\xBF"; break;
    case KC_SHOW_DMS:       chips[n++] = "D\xC2\xB0M\xE2\x80\xB2S"; break;
    case KC_SHOW_MIXED:     chips[n++] = "a b/c"; break;
    case KC_SHOW_IMPROPER:  chips[n++] = "d/c"; break;
    case KC_SHOW_RECURRING: chips[n++] = "0.(3)"; break;
    case KC_SHOW_POLAR:     chips[n++] = "r\xE2\x88\xA0\xCE\xB8"; break;
    case KC_SHOW_BASE: {
        static const char *bin[] = { "BIN 8", "BIN 16", "BIN 32", "BIN 64" };
        static const char *oct[] = { "OCT 8", "OCT 16", "OCT 32", "OCT 64" };
        static const char *hex[] = { "HEX 8", "HEX 16", "HEX 32", "HEX 64" };
        int w = s->word_bits == 8 ? 0 : s->word_bits == 16 ? 1 : s->word_bits == 32 ? 2 : 3;
        chips[n++] = s->base == 2 ? bin[w] : s->base == 8 ? oct[w] : s->base == 16 ? hex[w]
                                                                         : "DEC";
        break;
    }
    default:
        break;
    }
    if (!kc_is_zero(&s->env.mem))
        chips[n++] = "M";
    if (s->stat_count > 0)
        chips[n++] = "STAT";
    return n;
}

struct display_ref {
    const struct kc_app *app;
    bool dark, wide;
};
static struct display_ref display_ref;

static void paint_display(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    const struct display_ref *ref = user;
    const struct sci *sc = &ref->app->sci;
    struct kc_palette p;
    kc_palette_make(&p, theme, ref->dark);
    int32_t radius = kui_scaled(KC_RADIUS, scale);
    gfx_fill_round_rect(s, r, radius, p.display);
    gfx_draw_round_rect(s, r, radius, 1, p.display_border);

    int32_t pad = kui_scaled(12, scale);
    /* the mode chips */
    const char *chips[12];
    char notation[16];
    int n = mode_chips(sc, chips, notation, sizeof notation);
    const struct gfx_font *cf = kcalc_sans_pick(kui_scaled(11, scale));
    int32_t cx = r.x + pad, cy = r.y + kui_scaled(10, scale), ch = kui_scaled(18, scale);
    int32_t chips_end = r.x + r.w - kui_scaled(40, scale);
    for (int i = 0; i < n; i++) {
        int32_t cw = kc_text_width(cf, chips[i], strlen(chips[i])) + kui_scaled(12, scale);
        if (cx + cw > chips_end)
            break;
        bool shift = i == 0 && sc->shift;
        struct gfx_rect chip = gfx_rect_make(cx, cy, cw, ch);
        gfx_fill_round_rect(s, chip, kui_scaled(5, scale), shift ? p.accent : p.chip);
        kc_text_draw(s, cf, cx + kui_scaled(6, scale), cy + (ch - cf->line_height) / 2, chips[i],
                     strlen(chips[i]), shift || p.high_contrast ? p.on_accent : p.text);
        cx += cw + kui_scaled(6, scale);
    }

    /* the expression with its caret, scrolled to keep the caret in sight */
    char text[KC_TEXT_MAX];
    size_t caret = 0;
    size_t len = sci_expression(sc, false, text, sizeof text, &caret);
    const struct gfx_font *ef = kcalc_sans_pick(kui_scaled(19, scale));
    int32_t ex = r.x + kui_scaled(14, scale);
    int32_t room = r.w - 2 * kui_scaled(14, scale);
    int32_t ey = r.y + kui_scaled(ref->wide ? 34 : 38, scale);
    int32_t full = kc_text_width(ef, text, len);
    int32_t caret_x = kc_text_width(ef, text, caret);
    int32_t shift_x = 0;
    if (full > room) {
        shift_x = caret_x - room + kui_scaled(4, scale);
        if (shift_x < 0)
            shift_x = 0;
        if (shift_x > full - room)
            shift_x = full - room;
    }
    struct gfx_rect old_clip = s->clip;
    struct gfx_rect line = gfx_rect_make(ex, ey, room + 2, ef->line_height);
    s->clip = gfx_rect_intersect(old_clip, line);
    kc_text_draw(s, ef, ex - shift_x, ey, text, len, p.text);
    if (sc->phase != SP_RESULT)
        gfx_fill_rect(s, gfx_rect_make(ex - shift_x + caret_x, ey + 1, kui_scaled(2, scale),
                                       ef->line_height - 2),
                      sc->phase == SP_ERROR ? p.warning : p.accent);
    s->clip = old_clip;

    /* a refusal, the error's reason, or why the chosen view can't be used */
    const char *note = sci_note(sc);
    int32_t bottom = r.y + r.h - kui_scaled(10, scale);
    const struct gfx_font *nf = kcalc_sans_pick(kui_scaled(13, scale));
    int32_t note_y = ey + ef->line_height + kui_scaled(4, scale);

    if (sc->phase == SP_ERROR) {
        /* the error's title (plain words) in the shared bold font, small
         * enough to leave two lines for its reason */
        const char *title = kc_err_title(sc->last.err);
        const struct gfx_font *tf = gfx_font_get(GFX_FONT_SANS_BOLD, kui_scaled(20, scale));
        int32_t ty = bottom - tf->line_height;
        gfx_draw_text(s, tf, r.x + r.w - kui_scaled(16, scale) - gfx_text_width(tf, title), ty,
                      title, p.text);
        if (note != NULL && note[0] != '\0')
            gfx_draw_text_wrapped(s, nf, gfx_rect_make(ex, note_y, room, ty - note_y), note,
                                  GFX_ALIGN_LEFT, p.text_2);
        return;
    }
    if (note != NULL && note[0] != '\0') {
        int32_t note_h = 2 * nf->line_height;
        gfx_draw_text_wrapped(s, nf, gfx_rect_make(ex, note_y, room, note_h), note,
                              GFX_ALIGN_LEFT, p.text_2);
    }
    if (sc->phase != SP_RESULT)
        return;

    /* the result, right-aligned, with "=" (or "≈" for an estimate) */
    const char *res = sc->result_text;
    int32_t right = r.x + r.w - kui_scaled(16, scale);
    const char *sign = sc->approximate ? "\xE2\x89\x88" : "=";
    const struct gfx_font *sf = kcalc_sans_pick(kui_scaled(ref->wide ? 24 : 26, scale));
    int32_t sign_w = gfx_text_width(sf, sign) + kui_scaled(10, scale);
    int32_t want = kui_scaled(ref->wide ? 40 : 44, scale);
    int32_t res_room = r.w - 2 * kui_scaled(16, scale) - sign_w;
    const struct gfx_font *rf = result_font(res, want, res_room);
    if (rf != NULL) {
        int32_t rw = kc_text_width(rf, res, strlen(res));
        int32_t ry = bottom - rf->line_height;
        kc_text_draw(s, rf, right - rw, ry, res, strlen(res), p.text);
        gfx_draw_text(s, sf, right - rw - sign_w,
                      ry + rf->ascent - sf->ascent, sign, p.text_2);
        return;
    }
    /* too long for one line even at 24 pixels (64 binary digits): wrapped
     * at the digit groups, right-aligned, smaller */
    const struct gfx_font *wf = kcalc_sans_pick(kui_scaled(17, scale));
    int32_t lines[8][2];
    int count = 0;
    size_t at = 0, total = strlen(res);
    while (at < total && count < 8) {
        size_t next = 0;
        size_t take = gfx_text_line(wf, res + at, total - at, res_room, &next);
        lines[count][0] = (int32_t)at;
        lines[count][1] = (int32_t)take;
        count++;
        at += next > 0 ? next : take;
    }
    int32_t y = bottom - count * wf->line_height;
    if (y < note_y)
        y = note_y;
    gfx_draw_text(s, sf, right - res_room - sign_w, y, sign, p.text_2);
    for (int i = 0; i < count; i++, y += wf->line_height) {
        size_t start = (size_t)lines[i][0], n2 = (size_t)lines[i][1];
        while (n2 > 0 && res[start + n2 - 1] == ' ')
            n2--;
        int32_t w = kc_text_width(wf, res + start, n2);
        kc_text_draw(s, wf, right - w, y, res + start, n2, p.text);
    }
}

static void paint_info(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    if ((state & KUI_ST_HOT) && !(state & KUI_ST_DISABLED))
        gfx_fill_circle(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f,
                        (float)r.w / 2.0f, theme->color[KUI_C_HOVER]);
    uint32_t color = theme->color[(state & KUI_ST_DISABLED) ? KUI_C_DISABLED : KUI_C_TEXT_2];
    kc_draw_info(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f,
                 8.5f * (float)scale / 100.0f, color, NULL);
    if (state & KUI_ST_FOCUSED)
        gfx_draw_circle(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f,
                        (float)r.w / 2.0f - 1.0f, 2.0f, theme->color[KUI_C_FOCUS_RING]);
}

static uint64_t display_version(const struct sci *s, bool dark)
{
    char text[KC_TEXT_MAX];
    size_t caret = 0;
    sci_expression(s, false, text, sizeof text, &caret);
    uint64_t h = kc_hash(0xCBF29CE484222325ull, text);
    h = kc_hash(h, s->result_text);
    h = kc_hash(h, s->message);
    h = kc_hash(h, s->show_why);
    h = kc_hash(h, s->last.why);
    h ^= (uint64_t)caret << 1 ^ (uint64_t)s->phase << 20 ^ (uint64_t)s->shift << 23 ^
         (uint64_t)s->hyp << 24 ^ (uint64_t)s->env.m.angle << 25 ^
         (uint64_t)s->env.m.complex_ok << 27 ^ (uint64_t)s->show << 28 ^
         (uint64_t)s->base << 32 ^ (uint64_t)s->word_bits << 37 ^
         (uint64_t)s->format.notation << 45 ^ (uint64_t)s->format.digits << 47 ^
         (uint64_t)(s->stat_count > 0) << 55 ^ (uint64_t)!kc_is_zero(&s->env.mem) << 56 ^
         (uint64_t)dark << 57 ^ (uint64_t)s->approximate << 58;
    return h;
}

static void display(kui_ui *ui, const struct kc_app *a, bool dark, bool wide, int32_t height)
{
    const struct sci *s = &a->sci;
    display_ref = (struct display_ref){ a, dark, wide };
    struct kui_painter painter = { .paint = paint_display, .user = &display_ref,
                                   .version = display_version(s, dark) ^ (uint64_t)wide << 59 };
    /* What the display says, for the meaning tree (docs/AI.md 3.1): an
     * agent reads the state the person sees - the expression with its
     * caret or the result (the display's name), the refusal or reason
     * under it ("note") and the mode chips in words ("modes"; audit 14:
     * only the expression and result were there). Three elements, as the
     * meaning tree shows at most 200 bytes of a name; the note and modes
     * have no painter (the display draws them) and take the spacer's place
     * in the top row, so nothing moves. */
    static char name[KC_TEXT_MAX + KC_NUM_TEXT_MAX + 64], modes[KC_NUM_TEXT_MAX + 200];
    sci_describe(s, name, sizeof name);
    sci_modes_text(s, modes, sizeof modes);
    const char *note = sci_note(s);
    kui_stack(ui, KUI_KEY("display-stack"), .width = KUI_GROW, .height = KUI_FIXED(height)) {
        kui_custom(ui, KUI_KEY("display"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &painter, .name = name);
        kui_row(ui, KUI_KEY("display-top"), .width = KUI_GROW, .height = KUI_FIXED(38),
                .pad = { .top = 8, .right = 10 }, .align_y = KUI_START) {
            kui_custom(ui, KUI_KEY("modes"), .width = KUI_GROW, .height = KUI_GROW,
                       .name = modes);
            kui_custom(ui, KUI_KEY("note"), .width = KUI_FIXED(0), .height = KUI_GROW,
                       .name = note != NULL && note[0] != '\0' && !(s->phase == SP_ERROR &&
                                                                    note == s->last.why)
                                   ? note : NULL);
            static const struct kui_painter info = { .paint_state = paint_info };
            kui_custom(ui, KUI_KEY("info"), .width = KUI_FIXED(22), .height = KUI_FIXED(22),
                       .painter = &info, .msg = MSG_INFO,
                       .flags = s->phase == SP_RESULT && !s->boolean ? KUI_FOCUSABLE : KUI_DISABLED,
                       .name = "About this result", .tooltip = "More about this result");
        }
    }
}

/* ------------------------------------------------- the history panel -- */

struct history_ref {
    const struct sci_history_entry *e;
};
static struct history_ref history_refs[SCI_HISTORY_MAX];
static char history_names[SCI_HISTORY_MAX][256];  /* the meaning tree shows 200 bytes */

static void paint_history_entry(void *user, struct gfx_surface *s, struct gfx_rect r,
                                const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct sci_history_entry *e = ((const struct history_ref *)user)->e;
    if (state & (KUI_ST_HOT | KUI_ST_PRESSED))
        gfx_fill_round_rect(s, r, kui_scaled(4, scale),
                            theme->color[(state & KUI_ST_PRESSED) ? KUI_C_PRESSED : KUI_C_HOVER]);
    if (state & KUI_ST_FOCUSED)
        gfx_draw_round_rect(s, r, kui_scaled(4, scale), kui_scaled(2, scale),
                            theme->color[KUI_C_FOCUS_RING]);
    int32_t pad = kui_scaled(10, scale);
    const struct gfx_font *small = kcalc_sans_pick(kui_scaled(12, scale));
    char top[SCI_HIST_TEXT + 8];
    if (e->basic)
        snprintf(top, sizeof top, "%s", e->shown);      /* "5 + 3 =" has its = */
    else
        snprintf(top, sizeof top, "%s %s", e->shown, e->approximate ? "\xE2\x89\x88" : "=");
    bool off = (state & KUI_ST_DISABLED) != 0;
    int32_t room = r.w - 2 * pad;
    size_t len = strlen(top);
    int32_t w = kc_text_width(small, top, len);
    struct gfx_rect old = s->clip;
    s->clip = gfx_rect_intersect(old, gfx_rect_make(r.x + pad, r.y, room, r.h));
    kc_text_draw(s, small, w > room ? r.x + pad : r.x + r.w - pad - w, r.y + kui_scaled(6, scale),
                 top, len, theme->color[off ? KUI_C_DISABLED : KUI_C_TEXT_2]);
    const struct gfx_font *big = kcalc_sans_pick(kui_scaled(19, scale));
    len = strlen(e->result);
    w = kc_text_width(big, e->result, len);
    if (w > room) {
        big = kcalc_sans_pick(kui_scaled(13, scale));
        w = kc_text_width(big, e->result, len);
    }
    kc_text_draw(s, big, w > room ? r.x + pad : r.x + r.w - pad - w,
                 r.y + r.h - kui_scaled(6, scale) - big->line_height, e->result, len,
                 theme->color[off ? KUI_C_DISABLED : KUI_C_TEXT]);
    s->clip = old;
}

static void paint_bin(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    (void)scale;
    if ((state & KUI_ST_HOT) && !(state & KUI_ST_DISABLED))
        gfx_fill_round_rect(s, r, 4, theme->color[KUI_C_HOVER]);
    kc_draw_bin(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f,
                theme->color[(state & KUI_ST_DISABLED) ? KUI_C_DISABLED : KUI_C_TEXT_2]);
}

void sci_history_list(kui_ui *ui, const struct kc_app *a, bool for_basic)
{
    const struct sci *s = &a->sci;
    if (s->history_count == 0) {
        kui_text(ui, "There's no history yet", KUI_KEY("empty"), .width = KUI_GROW,
                 .pad = { .left = 16, .top = 8, .right = 16 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_box(ui, .height = KUI_GROW);
        return;
    }
    kui_scroll(ui, KUI_KEY_N("entries", s->history_generation), .width = KUI_GROW,
               .height = KUI_GROW, .pad = { .left = 6, .right = 6 }, .gap = 2) {
        for (int i = 0; i < s->history_count; i++) {
            const struct sci_history_entry *e = &s->history[i];
            /* the Basic view can't take every line: greyed, with why */
            const char *refusal = for_basic ? sci_history_basic_refusal(e, NULL) : NULL;
            history_refs[i].e = e;
            sci_history_entry_name(e, history_names[i], sizeof history_names[i]);
            struct kui_painter painter = {
                .paint_state = paint_history_entry, .user = &history_refs[i],
                .version = kc_hash(kc_hash(0, e->shown), e->result) ^ (refusal != NULL),
            };
            kui_custom(ui, KUI_KEY_N("entry", (uint64_t)i), .width = KUI_GROW,
                       .height = KUI_FIXED(58), .painter = &painter,
                       .msg = (for_basic ? MSG_BASIC_HISTORY : MSG_SCI_HISTORY) + i,
                       .flags = refusal != NULL ? KUI_DISABLED : KUI_FOCUSABLE,
                       .name = history_names[i],
                       .tooltip = refusal != NULL ? refusal : e->expression);
        }
    }
}

static void history_panel(kui_ui *ui, const struct kc_app *a, int32_t width)
{
    kui_column(ui, KUI_KEY("history"), .width = KUI_FIXED(width), .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .name = "History") {
        kui_row(ui, KUI_KEY("history-head"), .width = KUI_GROW, .height = KUI_FIXED(KC_HEADER_H),
                .pad = { .left = 16, .right = 8 }, .align_y = KUI_CENTER) {
            kui_text(ui, "History", KUI_KEY("title"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG));
        }
        sci_history_list(ui, a, false);
        kui_row(ui, KUI_KEY("history-foot"), .width = KUI_GROW, .height = KUI_FIXED(40),
                .pad = { .right = 10, .bottom = 6 }, .align_y = KUI_CENTER) {
            kui_box(ui, .width = KUI_GROW);
            static const struct kui_painter bin = { .paint_state = paint_bin };
            kui_custom(ui, KUI_KEY("clear-history"), .width = KUI_FIXED(30),
                       .height = KUI_FIXED(30), .painter = &bin,
                       .msg = a->sci.history_count > 0 ? MSG_CLEAR_HISTORY : 0,
                       .flags = a->sci.history_count > 0 ? KUI_FOCUSABLE : KUI_DISABLED,
                       .name = "Clear history", .tooltip = "Clear history");
        }
    }
}

/* ------------------------------------------------------------ layout -- */

static void top_row(kui_ui *ui, const struct kc_app *a, bool dark, int32_t key_h)
{
    kui_row(ui, KUI_KEY("top-row"), .width = KUI_GROW, .height = KUI_FIXED(key_h),
            .gap = KC_GAP) {
        for (int k = SK_SHIFT; k <= SK_AC; k++)
            key_cell(ui, a, (enum sci_key)k, false, 14, dark, KUI_GROW, KUI_GROW);
    }
}

/* rows x cols keys from `first`, each row label strip + key_h tall (key_h
 * 0: the rows share what is left). */
static void block(kui_ui *ui, const struct kc_app *a, bool dark, const char *name, int first,
                  int rows, int cols, int32_t key_h, int32_t row_gap, uint16_t size,
                  struct kui_length width)
{
    kui_column(ui, KUI_KEY(name), .width = width, .height = key_h > 0 ? KUI_FIT : KUI_GROW,
               .gap = (uint16_t)row_gap) {
        for (int row = 0; row < rows; row++)
            kui_row(ui, KUI_KEY_N("row", (uint64_t)row), .width = KUI_GROW,
                    .height = key_h > 0 ? KUI_FIXED(17 + key_h) : KUI_GROW, .gap = KC_GAP) {
                for (int col = 0; col < cols; col++)
                    key_cell(ui, a, (enum sci_key)(first + row * cols + col), true, size, dark,
                             KUI_GROW, KUI_GROW);
            }
    }
}

void sci_view(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    bool dark = kui_get_choices(ui)->dark;
    bool wide = w >= KC_WIDE_WIDTH;
    bool panel = wide && !a->history_hidden;
    int32_t panel_w = panel ? (w * 26 / 100 < 240 ? 240 : w * 26 / 100 > 340 ? 340 : w * 26 / 100)
                            : 0;
    kui_row(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("calculator"), .width = KUI_GROW, .height = KUI_GROW) {
            kc_header(ui, a, true);
            int32_t client = h - KC_HEADER_H;
            if (!wide) {
                /* the mockup's proportions (784 points of client): a
                 * display of 132, keys 36 : 39 : 62 */
                int32_t disp = h * 132 / 784;
                disp = disp < 92 ? 92 : disp > 150 ? 150 : disp;
                int32_t fixed = disp + 10 + 3 + 4 + KC_MARGIN + 4 * 17 + 4 * 1 + 4 * 17 + 3 * 2;
                int32_t units = client - fixed;
                int32_t top_h = units * 36 / 440, sci_h = units * 39 / 440;
                top_h = top_h < 24 ? 24 : top_h > 48 ? 48 : top_h;
                sci_h = sci_h < 24 ? 24 : sci_h > 52 ? 52 : sci_h;
                kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                           .pad = { .left = KC_MARGIN, .right = KC_MARGIN, .bottom = KC_MARGIN }) {
                    display(ui, a, dark, false, disp);
                    kui_box(ui, .height = KUI_FIXED(10));
                    top_row(ui, a, dark, top_h);
                    kui_box(ui, .height = KUI_FIXED(3));
                    block(ui, a, dark, "scientific", SK_DRG, 4, 6, sci_h, 1, 15, KUI_GROW);
                    kui_box(ui, .height = KUI_FIXED(4));
                    block(ui, a, dark, "pad", SK_7, 4, 5, 0, 2, 20, KUI_GROW);
                }
            } else {
                int32_t disp = h * 118 / 524;
                disp = disp < 92 ? 92 : disp > 140 ? 140 : disp;
                int32_t main_w = w - panel_w;
                int32_t inner = main_w - 2 * KC_MARGIN;
                int32_t col = (inner - 14 - 9 * KC_GAP) / 11;
                int32_t sci_w = 6 * col + 5 * KC_GAP;
                int32_t top_h = (client - disp) * 36 / 400;
                top_h = top_h < 26 ? 26 : top_h > 44 ? 44 : top_h;
                kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                           .pad = { .left = KC_MARGIN, .right = KC_MARGIN, .bottom = KC_MARGIN }) {
                    display(ui, a, dark, true, disp);
                    kui_box(ui, .height = KUI_FIXED(10));
                    top_row(ui, a, dark, top_h);
                    kui_box(ui, .height = KUI_FIXED(3));
                    kui_row(ui, KUI_KEY("blocks"), .width = KUI_GROW, .height = KUI_GROW,
                            .gap = 14) {
                        block(ui, a, dark, "scientific", SK_DRG, 4, 6, 0, 2, 15,
                              KUI_FIXED(sci_w));
                        block(ui, a, dark, "pad", SK_7, 4, 5, 0, 2, 20, KUI_GROW);
                    }
                }
            }
        }
        if (panel) {
            kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                    .background = KUI_TOKEN(KUI_C_SEPARATOR));
            history_panel(ui, a, panel_w - 1);
        }
    }
}
