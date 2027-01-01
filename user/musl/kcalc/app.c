/*
 * app.c - KCalculator's window around the two views: the header's view
 * drop-down, the ⋯ menu, every pop-up (menus, the format dialog, the
 * variables, constants, conversions, STAT, the result's details), the
 * keyboard, the clipboard and the remembered settings.
 *
 * ONE STATE, TWO VIEWS. The Basic view is today's Calculator (its engine,
 * user/programs/calc/engine.c, compiled in) and the Scientific view is
 * sci.c's machine; both live all the time, so switching views loses
 * nothing. The view in use, the modes, the number format and X, Y, M and
 * Ans are saved in the settings domain "kcalc" (docs/KCALCULATOR.md 6).
 *
 * FOR AGENTS (docs/AI.md 3.1): every key, menu item and control is named
 * by what it does now, the display's element carries the expression and
 * the result in plain text, and everything a person can do here an agent
 * can do through the same elements. Nothing in KCalculator is destructive
 * beyond clearing the history or the variables, which a person can see.
 */
#include "app.h"
#include "consts.h"
#include "kcalc_font.h"
#include "clipboard.h"
#include "settings.h"
#include <stdio.h>
#include <stdlib.h>

#define TOK(k) ((struct kc_token){ (uint16_t)(k), 0 })

const struct kc_other_item kc_other_items[] = {
    { "Re", "Real part", T_RE, 1 },          { "Im", "Imaginary part", T_IM, 1 },
    { "arg", "Argument (angle)", T_ARG, 1 }, { "conj", "Complex conjugate", T_CONJ, 1 },
    { "abs", "Absolute value", T_ABS, 1 },   { "sign", "Sign", T_SIGN, 1 },
    { "floor", "Round down", T_FLOOR, 1 },   { "ceil", "Round up", T_CEIL, 1 },
    { "round", "Round to nearest", T_ROUND, 1 }, { "int", "Integer part", T_INTP, 1 },
    { "frac", "Fractional part", T_FRACP, 1 }, { "gcd", "Greatest common divisor", T_GCD, 2 },
    { "lcm", "Least common multiple", T_LCM, 2 }, { ",", "Comma", T_COMMA, 0 },
    { "polar", "Show the result as magnitude and angle", T_NONE, -1 },
};
const int kc_other_count = (int)(sizeof kc_other_items / sizeof kc_other_items[0]);

/* ---------------------------------------------------- state, settings -- */

void kc_app_init(struct kc_app *a, bool standalone, bool selftest)
{
    memset(a, 0, sizeof *a);
    calc_init(&a->basic.calc);
    sci_init(&a->sci);
    a->view = KC_VIEW_BASIC;
    a->standalone = standalone;
    a->selftest = selftest;
    a->flash = -1;
    a->keep_folder = SETTINGS_FOLDER;
}

void kc_app_end(struct kc_app *a)
{
    sci_end(&a->sci);
}

/* A variable from its saved plain text (app.h); a value that doesn't read
 * back as a plain number is refused (a damaged settings file breaks
 * nothing: the variable stays 0). */
bool kc_variable_from_text(struct kc_env *env, const char *text, kc_num *out)
{
    if (text == NULL || strlen(text) > 400)
        return false;
    struct kc_expr e;
    size_t bad = 0;
    if (!kc_expr_from_text(&e, text, strlen(text), &bad))
        return false;
    /* only numbers, signs and i: never variables (no loops through Ans),
     * functions or constants */
    for (int i = 0; i < e.count; i++) {
        enum kc_tok k = e.tok[i].kind;
        if (!(kc_tok_class(k) == TC_DIGIT || kc_tok_class(k) == TC_NUMBER_PART ||
              k == T_ADD || k == T_SUB || k == T_MUL || k == T_I || k == T_NEG ||
              k == T_OPEN || k == T_CLOSE))
            return false;
    }
    kc_num v;
    kc_num_init(&v);
    struct kc_result r = kc_evaluate(env, &e, &v);
    bool ok = r.err == KC_OK;
    if (ok)
        kc_copy(out, &v);
    kc_num_free(&v);
    return ok;
}

static void load_variable(struct kc_app *a, struct settings *st, const char *key, kc_num *out)
{
    kc_variable_from_text(&a->sci.env, settings_get_string(st, "variables", key, NULL), out);
}

void kc_prefs_load(struct kc_app *a)
{
    if (a->selftest)
        return;
    struct settings *st = settings_open("kcalc");
    if (st == NULL)
        return;
    a->view = (enum kc_view)settings_get_int_in(st, "view", "view", KC_VIEW_BASIC, 0, 1);
    a->history_hidden = settings_get_bool(st, "view", "history_hidden", false);
    struct sci *s = &a->sci;
    sci_set_angle(s, (enum kc_angle)settings_get_int_in(st, "modes", "angle", KC_DEG, 0, 2));
    sci_set_complex(s, settings_get_bool(st, "modes", "complex", false));
    struct kc_format f = s->format;
    f.notation = (enum kc_notation)settings_get_int_in(st, "format", "notation", KC_NORM, 0, 3);
    f.digits = (int)settings_get_int_in(st, "format", "digits", f.digits, 0, 20);
    f.group = settings_get_bool(st, "format", "group", true);
    sci_set_format(s, f);
    int bits = (int)settings_get_int_in(st, "format", "word_bits", 32, 8, 64);
    sci_set_word_bits(s, bits == 8 || bits == 16 || bits == 64 ? bits : 32);
    load_variable(a, st, "X", &s->env.x);
    load_variable(a, st, "Y", &s->env.y);
    load_variable(a, st, "M", &s->env.mem);
    load_variable(a, st, "Ans", &s->env.ans);
    a->keep = settings_get_bool(st, "history", "keep", false);
    if (a->keep) {
        kc_keep_state_load(a, settings_get_string(st, "state", "expression", NULL),
                           settings_get_string(st, "state", "basic_value", NULL),
                           settings_get_string(st, "state", "basic_line", NULL));
        /* a line recalled from Scientific: drawn in KCalculator's font */
        a->basic.line_from_sci = settings_get_bool(st, "state", "basic_line_sci", false);
        int err = kc_keep_load(a);
        if (err < 0)
            printf("kcalc: the kept history can't be read (%s); it starts empty, and the "
                   "file is replaced at the next save\n", error_name(err));
    }
    settings_close(st);
    a->kept_generation = a->sci.history_generation;
    a->kept_state = kc_keep_state_hash(a);
}

/* The expressions kept (K946), from the settings: each checked, and one
 * that doesn't read is passed over (the view starts empty). */
void kc_keep_state_load(struct kc_app *a, const char *expression, const char *basic_value,
                        const char *basic_line)
{
    struct kc_expr e;
    size_t bad = 0;
    if (expression != NULL && expression[0] != '\0' && strlen(expression) < SCI_HIST_TEXT &&
        kc_expr_from_text(&e, expression, strlen(expression), &bad)) {
        a->sci.expr = e;
        a->sci.expr.cursor = e.count;
    }
    if (basic_value == NULL || basic_value[0] == '\0' || strlen(basic_value) > 40)
        return;
    char *end = NULL;
    double v = strtod(basic_value, &end);
    if (end == NULL || *end != '\0')
        return;
    const char *line = basic_line != NULL ? basic_line : "";
    if (strlen(line) >= CALC_EXPRESSION_MAX)
        line = "";
    for (const char *p = line; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F)
            line = "";                  /* no control characters on screen */
    calc_recall(&a->basic.calc, v, line);
}

/* What the kept expressions are now, as a number that changes when they
 * do: a save is due when it differs from the one saved. */
uint64_t kc_keep_state_hash(const struct kc_app *a)
{
    char text[SCI_HIST_TEXT];
    kc_expr_text(&a->sci.expr, true, text, sizeof text, NULL);
    const struct calc *c = &a->basic.calc;
    char value[48];
    snprintf(value, sizeof value, "%.17g", c->value);
    return kc_hash(kc_hash(kc_hash(0, text), value), c->expression);
}

/* A variable as it is saved (app.h): plain text at the full 40 digits, so
 * a value comes back as it was shown (and more). */
bool kc_variable_text(const kc_num *v, char *out, size_t size)
{
    struct kc_view_opts o = { { KC_NORM, 40, false }, KC_SHOW_DECIMAL, 10, 64, KC_DEG };
    const char *why = NULL;
    return kc_format_num(v, &o, true, out, size, &why);
}

static void save_variable(struct settings *st, const char *key, const kc_num *v)
{
    char text[KC_NUM_TEXT_MAX];
    if (kc_variable_text(v, text, sizeof text))
        settings_set_string(st, "variables", key, text);
}

void kc_prefs_save(const struct kc_app *a)
{
    if (a->selftest)
        return;
    struct settings *st = settings_open("kcalc");
    if (st == NULL)
        return;
    const struct sci *s = &a->sci;
    settings_set_int(st, "view", "view", a->view);
    settings_set_bool(st, "view", "history_hidden", a->history_hidden);
    settings_set_int(st, "modes", "angle", s->env.m.angle);
    settings_set_bool(st, "modes", "complex", s->env.m.complex_ok);
    settings_set_int(st, "format", "notation", s->format.notation);
    settings_set_int(st, "format", "digits", s->format.digits);
    settings_set_bool(st, "format", "group", s->format.group);
    settings_set_int(st, "format", "word_bits", s->word_bits);
    save_variable(st, "X", &s->env.x);
    save_variable(st, "Y", &s->env.y);
    save_variable(st, "M", &s->env.mem);
    save_variable(st, "Ans", &s->env.ans);
    settings_set_bool(st, "history", "keep", a->keep);
    if (a->keep) {
        char text[SCI_HIST_TEXT];
        kc_expr_text(&s->expr, true, text, sizeof text, NULL);
        settings_set_string(st, "state", "expression", text);
        const struct calc *c = &a->basic.calc;
        char value[48];
        if (c->error == CALC_OK && snprintf(value, sizeof value, "%.17g", c->value) > 0) {
            settings_set_string(st, "state", "basic_value", value);
            settings_set_string(st, "state", "basic_line", c->expression);
            settings_set_bool(st, "state", "basic_line_sci", a->basic.line_from_sci);
        } else {
            settings_remove(st, "state", "basic_value");    /* an error isn't kept */
            settings_remove(st, "state", "basic_line");
            settings_remove(st, "state", "basic_line_sci");
        }
    } else {
        /* off: nothing of what was worked on stays in the file */
        settings_remove(st, "state", "expression");
        settings_remove(st, "state", "basic_value");
        settings_remove(st, "state", "basic_line");
        settings_remove(st, "state", "basic_line_sci");
    }
    int err = settings_save(st);
    if (err < 0)
        printf("kcalc: can't save the settings: %s\n", error_name(err));
    settings_close(st);
}

int kc_app_setup(kui_ui *ui)
{
    return basic_templates(ui);
}

/* ------------------------------------------------------------ pop-ups -- */

static uint64_t layer_key(const struct kc_app *a, const char *name)
{
    return kui_key_n(name, a->generation);
}

/* A row of a picker: a sign or name on the left, words after it, a
 * detail on the right (a constant's unit). Drawn by us: the signs need
 * KCalculator's fonts. */
struct pick_row {
    const char *left, *middle, *right;
};
#define PICK_ROWS 96
static struct pick_row pick_rows[PICK_ROWS];
static int pick_used;

static void paint_pick(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct pick_row *row = user;
    if (state & (KUI_ST_HOT | KUI_ST_PRESSED))
        gfx_fill_round_rect(s, r, kui_scaled(4, scale),
                            theme->color[(state & KUI_ST_PRESSED) ? KUI_C_PRESSED : KUI_C_HOVER]);
    if (state & KUI_ST_FOCUSED)
        gfx_draw_round_rect(s, r, kui_scaled(4, scale), kui_scaled(2, scale),
                            theme->color[KUI_C_FOCUS_RING]);
    const struct gfx_font *f = kcalc_sans_pick(kui_scaled(15, scale));
    const struct gfx_font *small = kcalc_sans_pick(kui_scaled(13, scale));
    int32_t pad = kui_scaled(10, scale);
    int32_t y = r.y + (r.h - f->line_height) / 2;
    int32_t x = kc_text_draw(s, f, r.x + pad, y, row->left, strlen(row->left),
                             theme->color[KUI_C_TEXT]);
    int32_t right_w = 0;
    if (row->right != NULL && row->right[0] != '\0') {
        right_w = kc_text_width(small, row->right, strlen(row->right));
        kc_text_draw(s, small, r.x + r.w - pad - right_w, r.y + (r.h - small->line_height) / 2,
                     row->right, strlen(row->right), theme->color[KUI_C_TEXT_3]);
    }
    if (row->middle != NULL && row->middle[0] != '\0') {
        int32_t mx = x + kui_scaled(12, scale) > r.x + kui_scaled(70, scale)
                         ? x + kui_scaled(12, scale) : r.x + kui_scaled(70, scale);
        struct gfx_rect old = s->clip;
        s->clip = gfx_rect_intersect(old, gfx_rect_make(mx, r.y, r.x + r.w - pad - right_w -
                                                        kui_scaled(8, scale) - mx, r.h));
        gfx_draw_text(s, small, mx, r.y + (r.h - small->line_height) / 2, row->middle,
                      theme->color[KUI_C_TEXT_2]);
        s->clip = old;
    }
}

static void pick_with(kui_ui *ui, uint64_t key, const char *left, const char *middle,
                      const char *right, uint32_t msg, const char *name, const char *tip)
{
    if (pick_used >= PICK_ROWS)
        return;                         /* asserted by the selftest: never */
    struct pick_row *row = &pick_rows[pick_used++];
    *row = (struct pick_row){ left, middle, right };
    struct kui_painter painter = { .paint_state = paint_pick, .user = row,
                                   .version = kc_hash(kc_hash(kc_hash(0, left), middle), right) };
    kui_custom(ui, .key = key, .width = KUI_GROW, .height = KUI_FIXED(32), .painter = &painter,
               .msg = msg, .flags = msg != 0 ? KUI_FOCUSABLE : KUI_DISABLED, .name = name,
               .tooltip = tip);
}

static void pick(kui_ui *ui, uint64_t key, const char *left, const char *middle,
                 const char *right, uint32_t msg, const char *name)
{
    pick_with(ui, key, left, middle, right, msg, name, NULL);
}

static void dialog_foot(kui_ui *ui, const char *close_label)
{
    kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .pad = { .top = 10 }, .gap = 8) {
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, close_label, KUI_KEY("close"), .msg = MSG_LAYER, .min_width = 90);
    }
}

static void views_list(kui_ui *ui, const struct kc_app *a)
{
    static const char *const names[2] = { "Basic", "Scientific" };
    kui_layer(ui, .key = layer_key(a, "views"), .variant = KUI_LAYER_LIST,
              .placement = KUI_PLACE_OVER, .anchor = a->anchor, .msg = MSG_LAYER,
              .name = "View") {
        for (int v = 0; v < 2; v++)
            kui_menu_item(ui, names[v], KUI_KEY_N("view", (uint64_t)v),
                          .variant = KUI_MENU_ITEM_CHOICE, .checked = a->view == (enum kc_view)v,
                          .msg = MSG_PICK + PICK_VIEW + v);
    }
}

static void more_menu(kui_ui *ui, const struct kc_app *a)
{
    const struct sci *s = &a->sci;
    kui_menu(ui, .key = layer_key(a, "more"), .placement = KUI_PLACE_BELOW, .anchor = a->anchor,
             .msg = MSG_LAYER, .min_width = 220, .name = "Settings and more") {
        if (a->view == KC_VIEW_SCIENTIFIC) {
            static const char *const angles[3] = { "Degrees", "Radians", "Gradians" };
            static const char *const keys3[3] = { "DEG", "RAD", "GRA" };
            for (int i = 0; i < 3; i++)
                kui_menu_item(ui, angles[i], KUI_KEY_N("angle", (uint64_t)i),
                              .checked = s->env.m.angle == (enum kc_angle)i,
                              .detail = keys3[i], .msg = MSG_PICK + PICK_ANGLE + i);
            kui_menu_separator(ui);
            kui_menu_item(ui, "Complex results", KUI_KEY("complex"),
                          .checked = s->env.m.complex_ok, .detail = "CPLX",
                          .msg = MSG_PICK + PICK_COMPLEX);
            kui_menu_item(ui, "Number format...", KUI_KEY("format"), .detail = "FSE",
                          .msg = MSG_PICK + PICK_FORMAT);
            char word[32];
            snprintf(word, sizeof word, "Word size: %d-bit...", s->word_bits);
            kui_menu_item(ui, word, KUI_KEY("word"), .msg = MSG_PICK + PICK_WORD_MENU);
            kui_menu_separator(ui);
        }
        kui_menu_item(ui, "Copy", KUI_KEY("copy"), .detail = "Ctrl+C", .msg = MSG_PICK + PICK_COPY);
        kui_menu_item(ui, "Paste", KUI_KEY("paste"), .detail = "Ctrl+V",
                      .msg = MSG_PICK + PICK_PASTE);
        kui_menu_separator(ui);
        if (a->view == KC_VIEW_SCIENTIFIC)
            kui_menu_item(ui, "Clear variables", KUI_KEY("clear-variables"),
                          .msg = MSG_PICK + PICK_CLEAR_VARIABLES);
        kui_menu_item(ui, "Clear history", KUI_KEY("clear-history"),
                      .msg = MSG_PICK + PICK_CLEAR_HISTORY);
        kui_menu_item(ui, "Keep history after closing", KUI_KEY("keep-history"),
                      .checked = a->keep, .msg = MSG_PICK + PICK_KEEP);
        kui_menu_separator(ui);
        kui_menu_item(ui, "About KCalculator", KUI_KEY("about"), .msg = MSG_PICK + PICK_ABOUT);
    }
}

static void word_menu(kui_ui *ui, const struct kc_app *a)
{
    kui_menu(ui, .key = layer_key(a, "word"), .placement = KUI_PLACE_BELOW, .anchor = a->anchor,
             .msg = MSG_LAYER, .name = "Word size") {
        static const char *const names[4] = { "8-bit", "16-bit", "32-bit", "64-bit" };
        static const int bits[4] = { 8, 16, 32, 64 };
        for (int i = 0; i < 4; i++)
            kui_menu_item(ui, names[i], KUI_KEY_N("bits", (uint64_t)i),
                          .checked = a->sci.word_bits == bits[i],
                          .msg = MSG_PICK + PICK_WORD + bits[i] / 8);
    }
}

static void small_menu(kui_ui *ui, const struct kc_app *a, const char *name,
                       const char *const labels[], const char *const details[], int count,
                       int first_pick)
{
    kui_menu(ui, .key = layer_key(a, name), .placement = KUI_PLACE_BELOW, .anchor = a->anchor,
             .msg = MSG_LAYER, .min_width = 160, .name = name) {
        for (int i = 0; i < count; i++)
            kui_menu_item(ui, labels[i], KUI_KEY_N("item", (uint64_t)i),
                          .detail = details != NULL ? details[i] : NULL,
                          .msg = MSG_PICK + (uint32_t)(first_pick + i));
    }
}

/* A flyout of buttons in a grid (OTHER, EXP SI). */
static void grid_flyout(kui_ui *ui, const struct kc_app *a, const char *name, int columns,
                        const char *const labels[], const char *const names[], int count,
                        int first_pick)
{
    kui_layer(ui, .key = layer_key(a, name), .variant = KUI_LAYER_FLYOUT,
              .placement = KUI_PLACE_ABOVE, .anchor = a->anchor, .msg = MSG_LAYER,
              .name = name) {
        kui_grid(ui, KUI_KEY("grid"), .columns = (uint8_t)columns, .gap = 4) {
            for (int i = 0; i < count; i++)
                kui_button(ui, labels[i], KUI_KEY_N("item", (uint64_t)i),
                           .width = KUI_FIXED(72), .height = KUI_FIXED(32),
                           .msg = MSG_PICK + (uint32_t)(first_pick + i),
                           .name = names != NULL ? names[i] : labels[i]);
        }
    }
}

static void variables_flyout(kui_ui *ui, const struct kc_app *a)
{
    static char values[4][KC_NUM_TEXT_MAX];
    static const char which[4] = { 'X', 'Y', 'M', 'A' };
    static const char *const labels[4] = { "X", "Y", "M", "Ans" };
    static const char *const names[4] = { "Insert X", "Insert Y", "Insert M", "Insert Ans" };
    kui_layer(ui, .key = layer_key(a, "variables"), .variant = KUI_LAYER_FLYOUT,
              .placement = KUI_PLACE_ABOVE, .anchor = a->anchor, .msg = MSG_LAYER,
              .name = "Variables") {
        kui_column(ui, KUI_KEY("list"), .width = KUI_FIXED(300), .gap = 2) {
            kui_text(ui, "Variables", KUI_KEY("title"), .font = KUI_FONT(KUI_F_STRONG),
                     .pad = { .left = 4, .bottom = 4 });
            for (int i = 0; i < 4; i++) {
                sci_variable_text(&a->sci, which[i], values[i], sizeof values[i]);
                pick(ui, kui_key_n("var", (uint64_t)i), labels[i], NULL, values[i],
                     MSG_PICK + PICK_INSERT_VAR + (uint32_t)i, names[i]);
            }
            kui_separator(ui);
            kui_row(ui, KUI_KEY("store"), .width = KUI_GROW, .gap = 6, .pad = { .top = 6 }) {
                bool can = a->sci.phase != SP_ERROR &&
                           (a->sci.has_result || a->sci.expr.count > 0);
                static const char *const store[3] = { "\xE2\x86\x92X", "\xE2\x86\x92Y",
                                                      "\xE2\x86\x92M" };
                static const char *const store_names[3] = { "Store the result in X",
                                                            "Store the result in Y",
                                                            "Store the result in M" };
                for (int i = 0; i < 3; i++)
                    kui_button(ui, store[i], KUI_KEY_N("store", (uint64_t)i), .width = KUI_GROW,
                               .msg = MSG_PICK + PICK_STORE + (uint32_t)i,
                               .flags = can ? 0 : KUI_DISABLED, .name = store_names[i]);
            }
        }
    }
}

static void history_dialog(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    int32_t dw = w - 40 < 420 ? w - 40 : 420, dh = h - 80 < 560 ? h - 80 : 560;
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "history"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(dw), .height = KUI_FIXED(dh), .name = "History"),
                    "History");
    /* one history for both views (K945): the Basic view greys the lines
     * it can't take */
    sci_history_list(ui, a, a->view == KC_VIEW_BASIC);
    kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .pad = { .top = 10 }, .gap = 8) {
        bool any = a->sci.history_count > 0;
        kui_button(ui, "Clear history", KUI_KEY("clear"), .msg = MSG_CLEAR_HISTORY,
                   .flags = any ? 0 : KUI_DISABLED);
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Close", KUI_KEY("close"), .msg = MSG_LAYER, .min_width = 90);
    }
    kui_close(ui);
}

static void constants_dialog(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    int32_t dw = w - 40 < 520 ? w - 40 : 520, dh = h - 80 < 600 ? h - 80 : 600;
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "constants"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(dw), .height = KUI_FIXED(dh),
                              .name = "Constants"),
                    "Constants (CODATA 2022)");
    kui_scroll(ui, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW, .gap = 1) {
        for (int i = 0; i < consts_count(); i++) {
            const struct kc_constant_info *c = consts_info(i);
            pick(ui, kui_key_n("constant", (uint64_t)i), c->shown, c->name, c->unit,
                 MSG_PICK + PICK_CONSTANT + (uint32_t)i, c->name);
        }
    }
    dialog_foot(ui, "Close");
    kui_close(ui);
}

static void conversions_dialog(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    int32_t dw = w - 40 < 460 ? w - 40 : 460, dh = h - 80 < 600 ? h - 80 : 600;
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "conversions"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(dw), .height = KUI_FIXED(dh),
                              .name = "Unit conversions"),
                    "Unit conversions");
    kui_scroll(ui, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW, .gap = 1) {
        const char *group = NULL;
        for (int i = 0; i < conversions_count(); i++) {
            const struct kc_conversion_info *c = conversions_info(i);
            if (group == NULL || strcmp(group, c->group) != 0) {
                group = c->group;
                kui_text(ui, group, KUI_KEY_N("group", (uint64_t)i),
                         .font = KUI_FONT(KUI_F_STRONG), .pad = { .left = 10, .top = 8, .bottom = 2 });
            }
            pick(ui, kui_key_n("conversion", (uint64_t)i), c->shown, c->name, NULL,
                 MSG_PICK + PICK_CONVERSION + (uint32_t)i, c->name);
        }
    }
    dialog_foot(ui, "Close");
    kui_close(ui);
}

static void format_dialog(kui_ui *ui, const struct kc_app *a)
{
    const struct kc_format *f = &a->format_draft;
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "format"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(340), .name = "Number format"),
                    "Number format");
    static const char *const names[4] = {
        "Normal (up to 20 digits)", "Fixed decimals (1.2346)",
        "Scientific (1.23\xC3\x97" "10\xC2\xB3)", "Engineering (12.3\xC3\x97" "10\xC2\xB3)",
    };
    kui_column(ui, KUI_KEY("notations"), .width = KUI_GROW, .gap = 6) {
        for (int i = 0; i < 4; i++)
            kui_radio(ui, names[i], KUI_KEY_N("notation", (uint64_t)i),
                      .checked = f->notation == (enum kc_notation)i,
                      .msg = MSG_FORMAT_NOTATION + (uint32_t)i);
    }
    int lo = f->notation == KC_FIX ? 0 : 1, hi = f->notation == KC_FIX ? 15 : 20;
    const char *what = f->notation == KC_FIX ? "Decimals" : "Significant digits";
    kui_row(ui, KUI_KEY("digits-row"), .width = KUI_GROW, .gap = 10, .pad = { .top = 12 },
            .align_y = KUI_CENTER) {
        kui_text(ui, what, KUI_KEY("digits-label"), .width = KUI_GROW);
        kui_spinbox(ui, KUI_KEY("digits"), .value = f->digits, .min = lo, .max = hi, .step = 1,
                    .msg = MSG_FORMAT_DIGITS, .width = KUI_FIXED(96), .name = what);
    }
    kui_checkbox(ui, "Group digits in threes", KUI_KEY("groups"), .checked = f->group,
                 .msg = MSG_FORMAT_GROUPS, .pad = { .top = 10 });
    kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .pad = { .top = 14 }, .gap = 8) {
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "OK", KUI_KEY("ok"), .variant = KUI_BUTTON_PRIMARY,
                   .msg = MSG_FORMAT_DONE, .value = 1, .min_width = 90);
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_FORMAT_DONE, .value = 0,
                   .min_width = 90);
    }
    kui_close(ui);
}

/* STAT's shown texts, made again only when the data, the regression or
 * the number format changed (formatting 200 numbers is not per-frame
 * work). */
static struct {
    uint32_t generation;
    struct kc_format format;
    bool valid;
    char data[SCI_STAT_MAX][2 * 64 + 8];
    char values[STAT_COUNT][64];
    /* the meaning tree's names (docs/AI.md 3.1; audit 14: the rows were
     * all "Remove this value" and the statistics had no numbers): a row's
     * value with what pressing it does, a statistic with its value, or a
     * missing one with the reason */
    char data_names[SCI_STAT_MAX][2 * 64 + 32];
    char value_names[STAT_COUNT][64 + 200];
} stat_texts;

static void stat_format(const struct sci *s, const kc_num *v, char *out, size_t cap)
{
    /* the person's format, at 12 digits at most: the lists are half a
     * dialog wide (a value pressed goes in at the 20 digits) */
    struct kc_view_opts o = { s->format, KC_SHOW_DECIMAL, 10, s->word_bits, s->env.m.angle };
    if (o.format.notation != KC_FIX && o.format.digits > 12)
        o.format.digits = 12;
    const char *why = NULL;
    char text[KC_NUM_TEXT_MAX];
    kc_format_num(v, &o, false, text, sizeof text, &why);
    if (strlen(text) >= cap) {
        /* too long for the list (40 grouped digits): fewer digits */
        o.format = (struct kc_format){ KC_SCI, 12, false };
        kc_format_num(v, &o, false, text, sizeof text, &why);
    }
    snprintf(out, cap, "%s", text);
}

static void stat_texts_make(const struct sci *s)
{
    if (stat_texts.valid && stat_texts.generation == s->stat_generation &&
        memcmp(&stat_texts.format, &s->format, sizeof s->format) == 0)
        return;
    for (int i = 0; i < s->stat_count; i++) {
        char x[64], y[64];
        stat_format(s, &s->stat_x[i], x, sizeof x);
        if (s->stat_has_y) {
            stat_format(s, &s->stat_y[i], y, sizeof y);
            snprintf(stat_texts.data[i], sizeof stat_texts.data[i], "%s,  %s", x, y);
            snprintf(stat_texts.data_names[i], sizeof stat_texts.data_names[i],
                     "Remove x = %s, y = %s", x, y);
        } else {
            snprintf(stat_texts.data[i], sizeof stat_texts.data[i], "%s", x);
            snprintf(stat_texts.data_names[i], sizeof stat_texts.data_names[i], "Remove %s", x);
        }
    }
    for (int i = 0; i < STAT_COUNT; i++) {
        const kc_num *v = sci_stat_value(s, (enum sci_stat)i);
        const char *why = sci_stat_why(s, (enum sci_stat)i);
        stat_texts.values[i][0] = stat_texts.value_names[i][0] = '\0';
        if (v != NULL) {
            char value[sizeof stat_texts.values[i]];
            stat_format(s, v, value, sizeof value);
            memcpy(stat_texts.values[i], value, sizeof value);
            snprintf(stat_texts.value_names[i], sizeof stat_texts.value_names[i], "%s = %s",
                     sci_stat_name((enum sci_stat)i), value);
        } else if (why != NULL) {
            snprintf(stat_texts.values[i], sizeof stat_texts.values[i], "\xE2\x80\x94");
            snprintf(stat_texts.value_names[i], sizeof stat_texts.value_names[i],
                     "%s: none. %s", sci_stat_name((enum sci_stat)i), why);
        }
    }
    stat_texts.generation = s->stat_generation;
    stat_texts.format = s->format;
    stat_texts.valid = true;
}

/* The order of the statistics in the list: with pairs, the regression's
 * a, b, c, r and R² first (what a person came for), then the rest. */
static const enum sci_stat stat_order_pairs[STAT_COUNT] = {
    STAT_A, STAT_B, STAT_C, STAT_R, STAT_R2, STAT_N, STAT_MEAN_X, STAT_SUM_X, STAT_SUM_X2,
    STAT_SX, STAT_SIGMA_X, STAT_MIN_X, STAT_MAX_X, STAT_Q1_X, STAT_MEDIAN_X, STAT_Q3_X,
    STAT_MEAN_Y, STAT_SUM_Y, STAT_SUM_Y2, STAT_SUM_XY, STAT_SY, STAT_SIGMA_Y, STAT_MIN_Y,
    STAT_MAX_Y,
};

static void stat_dialog(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    const struct sci *s = &a->sci;
    int32_t dw = w - 40 < 560 ? w - 40 : 560, dh = h - 60 < 620 ? h - 60 : 620;
    stat_texts_make(s);
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "stat"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(dw), .height = KUI_FIXED(dh),
                              .name = "Statistics"),
                    "Statistics");
    bool have = sci_has_real_result(s);
    kui_row(ui, KUI_KEY("add"), .width = KUI_GROW, .gap = 6) {
        kui_button(ui, "Add result as x", KUI_KEY("add-x"), .msg = MSG_STAT_ADD,
                   .flags = have && !s->stat_has_y ? 0 : KUI_DISABLED,
                   .tooltip = "Adds the result shown");
        kui_button(ui, "Add (X, result) as x, y", KUI_KEY("add-xy"), .msg = MSG_STAT_ADD_XY,
                   .flags = have && (s->stat_count == 0 || s->stat_has_y) ? 0 : KUI_DISABLED,
                   .tooltip = "x from the variable X, y the result shown");
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Clear", KUI_KEY("clear"), .msg = MSG_STAT_CLEAR,
                   .flags = s->stat_count > 0 ? 0 : KUI_DISABLED);
    }
    if (s->message != NULL)
        kui_text(ui, s->message, KUI_KEY("message"), .color = KUI_TOKEN(KUI_C_WARNING),
                 .pad = { .top = 4 });
    kui_row(ui, KUI_KEY("panes"), .width = KUI_GROW, .height = KUI_GROW, .gap = 12,
            .pad = { .top = 8 }) {
        kui_column(ui, KUI_KEY("data"), .width = KUI_GROW, .height = KUI_GROW) {
            char head[32];
            snprintf(head, sizeof head, "Data (%d)", s->stat_count);
            kui_text(ui, head, KUI_KEY("data-title"), .font = KUI_FONT(KUI_F_STRONG));
            kui_scroll(ui, KUI_KEY("data-list"), .width = KUI_GROW, .height = KUI_GROW, .gap = 1) {
                for (int i = 0; i < s->stat_count; i++)
                    pick(ui, kui_key_n("datum", (uint64_t)i), stat_texts.data[i], NULL, "\xC3\x97",
                         MSG_STAT_REMOVE + (uint32_t)i, stat_texts.data_names[i]);
            }
        }
        kui_column(ui, KUI_KEY("results"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_text(ui, "Statistics (click to insert)", KUI_KEY("results-title"),
                     .font = KUI_FONT(KUI_F_STRONG));
            if (s->stat_has_y) {
                kui_dropdown(ui, sci_fit_name(s->stat_fit), KUI_KEY("fit"), .width = KUI_GROW,
                             .height = KUI_FIXED(30), .msg = MSG_STAT_FIT_OPEN,
                             .checked = a->stat_fit_open, .name = "Regression",
                             .tooltip = "The curve fitted to the x, y pairs");
                kui_text(ui, s->stat_why != NULL ? s->stat_why : sci_fit_formula(s->stat_fit),
                         KUI_KEY("fit-why"), .width = KUI_GROW, .flags = KUI_WRAP,
                         .color = KUI_TOKEN(s->stat_why != NULL ? KUI_C_WARNING : KUI_C_TEXT_2),
                         .pad = { .left = 4, .top = 4, .bottom = 4 });
            }
            kui_scroll(ui, KUI_KEY("results-list"), .width = KUI_GROW, .height = KUI_GROW,
                       .gap = 1) {
                for (int k = 0; k < STAT_COUNT; k++) {
                    enum sci_stat i = s->stat_has_y ? stat_order_pairs[k] : (enum sci_stat)k;
                    const char *why = sci_stat_why(s, i);
                    if (sci_stat_value(s, i) != NULL)
                        pick(ui, kui_key_n("stat", (uint64_t)i), sci_stat_name(i), NULL,
                             stat_texts.values[i], MSG_STAT_INSERT + (uint32_t)i,
                             stat_texts.value_names[i]);
                    else if (why != NULL)
                        /* left out with its reason, not silently (audit 14) */
                        pick_with(ui, kui_key_n("stat", (uint64_t)i), sci_stat_name(i), NULL,
                                  stat_texts.values[i], 0, stat_texts.value_names[i], why);
                }
            }
        }
    }
    kui_text(ui, "Worked out with 256 bits (about 77 digits), as every result.", KUI_KEY("note"),
             .color = KUI_TOKEN(KUI_C_TEXT_3), .pad = { .top = 6 });
    dialog_foot(ui, "Close");
    kui_close(ui);
    if (a->stat_fit_open && s->stat_has_y) {
        /* the regressions' list, over the dialog, under its drop-down */
        kui_layer(ui, .key = layer_key(a, "fits"), .variant = KUI_LAYER_LIST,
                  .placement = KUI_PLACE_BELOW,
                  .anchor = a->stat_fit_anchor, .msg = MSG_STAT_FIT_CLOSE, .name = "Regression") {
            for (int f = 0; f < FIT_COUNT; f++)
                kui_menu_item(ui, sci_fit_name((enum sci_fit)f), KUI_KEY_N("fit", (uint64_t)f),
                              .variant = KUI_MENU_ITEM_CHOICE,
                              .checked = s->stat_fit == (enum sci_fit)f,
                              .msg = MSG_STAT_FIT + (uint32_t)f);
        }
    }
}

/* A line of text with the signs only KCalculator's fonts have (the
 * function in TABLE's dialog), left-aligned, cut at the right. */
static void paint_label(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)state;
    const char *text = user;
    const struct gfx_font *f = kcalc_sans_pick(kui_scaled(15, scale));
    struct gfx_rect old = s->clip;
    s->clip = gfx_rect_intersect(old, r);
    kc_text_draw(s, f, r.x, r.y + (r.h - f->line_height) / 2, text, strlen(text),
                 theme->color[KUI_C_TEXT]);
    s->clip = old;
}

static void table_field(kui_ui *ui, const char *label, const char *text, const char *key,
                        uint32_t msg)
{
    kui_column(ui, .key = kui_key(key), .width = KUI_GROW, .gap = 2) {
        kui_text(ui, label, KUI_KEY("label"), .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_field(ui, text, KUI_KEY("field"), .width = KUI_GROW, .msg = msg,
                  .max_length = SCI_TABLE_FIELD - 1, .name = label);
    }
}

static void table_dialog(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    const struct sci *s = &a->sci;
    const struct sci_table *t = &s->table;
    int32_t dw = w - 40 < 480 ? w - 40 : 480, dh = h - 60 < 640 ? h - 60 : 640;
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "table"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(dw), .height = KUI_FIXED(dh), .name = "Table"),
                    "Table");
    static char function[KC_TEXT_MAX + 16];
    char shown[KC_TEXT_MAX];
    kc_expr_text(&t->func, false, shown, sizeof shown, NULL);
    snprintf(function, sizeof function, "f(X) = %s", shown);
    char plain[KC_TEXT_MAX];
    kc_expr_text(&t->func, true, plain, sizeof plain, NULL);
    struct kui_painter label = { .paint_state = paint_label, .user = function,
                                 .version = kc_hash(0, function) };
    kui_custom(ui, KUI_KEY("function"), .width = KUI_GROW, .height = KUI_FIXED(28),
               .painter = &label, .name = plain, .tooltip = "The expression when TABLE was pressed");
    kui_row(ui, KUI_KEY("bounds"), .width = KUI_GROW, .gap = 8, .pad = { .top = 6 },
            .align_y = KUI_END) {
        table_field(ui, "Start", t->start, "start", MSG_TABLE_START);
        table_field(ui, "End", t->end, "end", MSG_TABLE_END);
        table_field(ui, "Step", t->step, "step", MSG_TABLE_STEP);
        kui_button(ui, "Make table", KUI_KEY("make"), .variant = KUI_BUTTON_PRIMARY,
                   .msg = MSG_TABLE_MAKE, .tooltip = "Work f(X) out for each X (Enter)");
    }
    if (t->why != NULL)
        kui_text(ui, t->why, KUI_KEY("why"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(KUI_C_WARNING), .pad = { .top = 6 });
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .pad = { .left = 10, .top = 8, .right = 10 }) {
        kui_text(ui, "X", KUI_KEY("x"), .width = KUI_GROW, .font = KUI_FONT(KUI_F_STRONG));
        kui_text(ui, "f(X)  (click to insert)", KUI_KEY("fx"), .font = KUI_FONT(KUI_F_STRONG));
    }
    static char fx[SCI_TABLE_MAX][SCI_TABLE_CELL + 8];
    kui_scroll(ui, KUI_KEY_N("rows", t->generation), .width = KUI_GROW, .height = KUI_GROW,
               .gap = 1) {
        for (int i = 0; i < t->count; i++) {
            const struct sci_table_row *row = &t->rows[i];
            snprintf(fx[i], sizeof fx[i], "%s%s", row->approximate ? "\xE2\x89\x88 " : "",
                     row->fx);
            pick(ui, kui_key_n("row", (uint64_t)i), row->x, NULL, fx[i],
                 row->error ? 0 : MSG_TABLE_INSERT + (uint32_t)i,
                 row->error ? row->fx : row->fx_plain);
        }
    }
    kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .pad = { .top = 10 }, .gap = 8) {
        kui_button(ui, "Copy table", KUI_KEY("copy"), .msg = MSG_TABLE_COPY,
                   .flags = t->count > 0 ? 0 : KUI_DISABLED,
                   .tooltip = "X and f(X), tab-separated, one row a line");
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Close", KUI_KEY("close"), .msg = MSG_LAYER, .min_width = 90);
    }
    kui_close(ui);
}

static const char about_text[] =
    "KCalculator: a scientific calculator for Kovalen, beside the Calculator.\n\n"
    "Numbers are worked out with 256-bit binary floating point (about 77 "
    "decimal digits) by LibBF (Fabrice Bellard, MIT licence) and shown to 20 "
    "digits. Constants are CODATA 2022 (NIST).";

/* One fact of the info flyout: its name, and its value at the right. Plain
 * text, not a row to press: nothing happens when it is clicked, so it
 * takes no focus and draws no hover. */
static void info_line(kui_ui *ui, uint64_t key, const char *name, const char *value)
{
    kui_row(ui, .key = key, .width = KUI_GROW, .pad = { .left = 10, .top = 4, .right = 10, .bottom = 4 }) {
        kui_text(ui, name, KUI_KEY("name"), .width = KUI_GROW);
        kui_text(ui, value, KUI_KEY("value"), .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

static void info_flyout(kui_ui *ui, const struct kc_app *a)
{
    const struct sci *s = &a->sci;
    static char digits40[KC_NUM_TEXT_MAX], fraction[64], error[64];
    struct kc_view_opts o = { { KC_NORM, 40, true }, KC_SHOW_DECIMAL, 10, 64, s->env.m.angle };
    const char *why = NULL;
    kc_format_num(&s->result, &o, false, digits40, sizeof digits40, &why);
    int64_t p = 0, q = 0;
    bool rational = kc_is_real(&s->result) && kc_rational(&s->result, 1000000000, &p, &q) &&
                    q > 1;
    if (rational)
        snprintf(fraction, sizeof fraction, "%lld/%lld", (long long)p, (long long)q);
    if (s->approximate)
        snprintf(error, sizeof error, "\xC2\xB1%.2g (estimated)", s->error_estimate);
    kui_layer(ui, .key = layer_key(a, "info"), .variant = KUI_LAYER_FLYOUT,
              .placement = KUI_PLACE_BELOW, .anchor = a->anchor, .msg = MSG_LAYER,
              .name = "About this result") {
        kui_column(ui, KUI_KEY("info"), .width = KUI_FIXED(300), .gap = 2) {
            kui_text(ui, "40 digits", KUI_KEY("digits"), .font = KUI_F_STRONG,
                     .pad = { .left = 10, .top = 6, .right = 10, .bottom = 2 });
            kui_text(ui, digits40, KUI_KEY("digits-value"), .width = KUI_GROW,
                     .flags = KUI_WRAP, .pad = { .left = 10, .right = 10, .bottom = 6 });
            if (rational)
                info_line(ui, kui_key("fraction"), "Fraction", fraction);
            if (s->approximate)
                info_line(ui, kui_key("error"), "Error", error);
            kui_text(ui, "Worked out with 256 bits (about 77 digits); shown to the "
                         "digits the format asks for.", KUI_KEY("precision"),
                     .width = KUI_GROW, .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2),
                     .pad = { .left = 10, .top = 4, .right = 10 });
            kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .pad = { .top = 8 }) {
                kui_box(ui, .width = KUI_GROW);
                kui_button(ui, "Copy 40 digits", KUI_KEY("copy"), .msg = MSG_INFO_COPY);
            }
        }
    }
}

static void about_dialog(kui_ui *ui, const struct kc_app *a)
{
    kui_dialog_open(ui, KUI_P(.key = layer_key(a, "about"), .msg = MSG_LAYER,
                              .width = KUI_FIXED(380), .name = "About KCalculator"),
                    "About KCalculator");
    kui_text(ui, about_text, KUI_KEY("text"), .width = KUI_GROW);
    dialog_foot(ui, "Close");
    kui_close(ui);
}

static void layers(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h)
{
    pick_used = 0;
    switch (a->layer) {
    case L_VIEWS: views_list(ui, a); break;
    case L_MENU: more_menu(ui, a); break;
    case L_WORD: word_menu(ui, a); break;
    case L_HISTORY: history_dialog(ui, a, w, h); break;
    case L_FORMAT: format_dialog(ui, a); break;
    case L_VARIABLES: variables_flyout(ui, a); break;
    case L_CONSTANTS: constants_dialog(ui, a, w, h); break;
    case L_CONVERSIONS: conversions_dialog(ui, a, w, h); break;
    case L_STAT: stat_dialog(ui, a, w, h); break;
    case L_TABLE: table_dialog(ui, a, w, h); break;
    case L_INFO:
        if (a->about != NULL)
            about_dialog(ui, a);
        else
            info_flyout(ui, a);
        break;
    case L_DRG: {
        static const char *const labels[3] = { "\xC2\xB0 degrees", "\xCA\xB3 radians",
                                               "\xE1\xB5\x8D gradians" };
        small_menu(ui, a, "Angle marks", labels, NULL, 3, PICK_MARK);
        break;
    }
    case L_COMPARE: {
        static const char *const labels[6] = { "=", "\xE2\x89\xA0", "<", ">", "\xE2\x89\xA4",
                                               "\xE2\x89\xA5" };
        static const char *const names[6] = { "Equal to", "Not equal to", "Less than",
                                              "Greater than", "Less than or equal to",
                                              "Greater than or equal to" };
        grid_flyout(ui, a, "Comparisons", 3, labels, names, 6, PICK_COMPARE);
        break;
    }
    case L_OTHER: {
        const char *labels[32], *names[32];
        for (int i = 0; i < kc_other_count && i < 32; i++) {
            labels[i] = kc_other_items[i].label;
            names[i] = kc_other_items[i].name;
        }
        grid_flyout(ui, a, "Other functions", 3, labels, names, kc_other_count, PICK_OTHER);
        break;
    }
    case L_SI: {
        const char *labels[SI_COUNT], *names[SI_COUNT];
        for (int i = 0; i < SI_COUNT; i++) {
            labels[i] = kc_si_table[i].symbol;
            names[i] = kc_si_table[i].name;
        }
        grid_flyout(ui, a, "SI prefixes", 5, labels, names, SI_COUNT, PICK_SI);
        break;
    }
    default:
        break;
    }
}

/* ---------------------------------------------------------- the view -- */

void kc_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct kc_app *a = state;
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);

    kui_command(ui, KUI_KEY("copy"), .name = "Copy", .msg = MSG_COPY,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'c'));
    kui_command(ui, KUI_KEY("paste"), .name = "Paste", .msg = MSG_PASTE,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'v'));
    kui_command(ui, KUI_KEY("history-command"), .name = "History", .msg = MSG_HISTORY_BUTTON,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'h'));
    kui_command(ui, KUI_KEY("clear-history-command"), .name = "Clear history",
                .msg = MSG_CLEAR_HISTORY, .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT,
                                                                   KUI_KEY_DELETE));

    kui_column(ui, KUI_KEY("window"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        if (a->view == KC_VIEW_BASIC)
            basic_view(ui, a, w, h);
        else
            sci_view(ui, a, w, h);
    }
    layers(ui, a, w, h);
}

/* -------------------------------------------------------- the update -- */

static void open_layer(struct kc_app *a, enum kc_layer layer, kui_id anchor)
{
    a->layer = layer;
    a->anchor = anchor;
    a->generation++;
    a->about = NULL;
    a->stat_fit_open = false;
}

static void copy_text(const char *text)
{
    if (clipboard_put_text(text, strlen(text)) < 0)
        printf("kcalc: can't copy to the clipboard\n");
}

static void copy(struct kc_app *a)
{
    if (a->view == KC_VIEW_BASIC) {
        char text[CALC_PARSE_MAX + 1];
        calc_copy(&a->basic.calc, text, sizeof text);
        copy_text(text);
        return;
    }
    const struct sci *s = &a->sci;
    if (s->phase == SP_RESULT && s->result_plain[0] != '\0') {
        copy_text(s->result_plain);
        return;
    }
    char text[KC_TEXT_MAX];
    sci_expression(s, true, text, sizeof text, NULL);
    copy_text(text);
}

static void paste(struct kc_app *a)
{
    size_t length = 0;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return;                                 /* no text there */
    if (a->view == KC_VIEW_BASIC) {
        if (length <= CALC_PARSE_MAX)
            calc_paste(&a->basic.calc, text, length);
    } else {
        sci_paste(&a->sci, text, length);   /* all or nothing; says why it can't */
    }
    free(text);
}

/* Clear history: the one both views show, and the Basic engine's own. */
static void clear_history(struct kc_app *a)
{
    calc_clear_history(&a->basic.calc);
    sci_clear_history(&a->sci);
    kc_keep_now(a);                     /* no history: no file, at once */
}

/* K946: keep what is to be kept now - the history's file (removed when
 * the history is empty or keeping is off) and the expressions with the
 * settings. Called by the debounced timer, Clear history and at exit. */
void kc_keep_now(struct kc_app *a)
{
    if (a->selftest)
        return;
    int err = 0;
    if (!a->keep || a->sci.history_count == 0)
        err = kc_keep_forget(a);
    else if (a->kept_generation != a->sci.history_generation)
        err = kc_keep_save(a);
    if (err < 0)
        printf("kcalc: can't keep the history: %s\n", error_name(err));
    else
        a->kept_generation = a->sci.history_generation;
    uint64_t state = kc_keep_state_hash(a);
    if (state != a->kept_state || !a->keep) {
        kc_prefs_save(a);
        a->kept_state = state;
    }
}

/* After every message: a change to the history or the expressions saves
 * them KC_KEEP_MS later (one save for a burst of keys, not one per key). */
static void keep_soon(kui_app *app, struct kc_app *a)
{
    if (!a->keep || a->selftest || a->keep_timer != 0)
        return;
    if (a->kept_generation == a->sci.history_generation && a->kept_state == kc_keep_state_hash(a))
        return;
    int id = kui_timer_start(app, MSG_KEEP_SAVE, KC_KEEP_MS, false);
    a->keep_timer = id > 0 ? id : 0;
}

static void flash(kui_app *app, struct kc_app *a, int msg)
{
    if (a->flash_timer != 0)
        kui_timer_stop(app, a->flash_timer);
    int id = kui_timer_start(app, MSG_FLASH_END, KC_FLASH_MS, false);
    a->flash_timer = id > 0 ? id : 0;
    a->flash = id > 0 ? msg : -1;
}

static void sci_key(struct kc_app *a, enum sci_key key, kui_id anchor)
{
    enum sci_open open = sci_press(&a->sci, key);
    static const enum kc_layer layer_of[] = {
        [SO_NONE] = L_NONE, [SO_MENU] = L_MENU, [SO_DRG_MARKS] = L_DRG, [SO_FORMAT] = L_FORMAT,
        [SO_VARIABLES] = L_VARIABLES, [SO_HISTORY] = L_HISTORY, [SO_CONSTANTS] = L_CONSTANTS,
        [SO_CONVERSIONS] = L_CONVERSIONS, [SO_OTHER] = L_OTHER, [SO_SI] = L_SI,
        [SO_COMPARE] = L_COMPARE, [SO_STAT] = L_STAT, [SO_TABLE] = L_TABLE,
    };
    if (open == SO_NONE)
        return;
    if (open == SO_FORMAT)
        a->format_draft = a->sci.format;
    open_layer(a, layer_of[open], anchor);
}

/* A key typed in the Scientific view: by the character, so it works in
 * every keyboard layout. shift: the key's second meaning. */
struct typed { char ch; uint8_t key; bool shift; };
static const struct typed typed_keys[] = {
    { '0', SK_0, false }, { '1', SK_1, false }, { '2', SK_2, false }, { '3', SK_3, false },
    { '4', SK_4, false }, { '5', SK_5, false }, { '6', SK_6, false }, { '7', SK_7, false },
    { '8', SK_8, false }, { '9', SK_9, false }, { '.', SK_POINT, false },
    { '+', SK_ADD, false }, { '-', SK_SUB, false }, { '*', SK_MUL, false },
    { '/', SK_DIV, false }, { '^', SK_POW, false }, { '(', SK_OPEN, false },
    { ')', SK_CLOSE, false }, { '%', SK_OPEN, true }, { '!', SK_4, true },
    { '=', SK_EQUALS, false }, { 'p', SK_PI, false }, { 'e', SK_E, false },
    { 'i', SK_I, false }, { 's', SK_SIN, false }, { 'c', SK_COS, false },
    { 't', SK_TAN, false }, { 'l', SK_LN, false }, { 'g', SK_LOG, false },
    { 'r', SK_SQRT, false }, { 'x', SK_X, false }, { 'X', SK_X, false },
    { 'y', SK_X, true }, { 'Y', SK_X, true }, { 'm', SK_MR, false }, { 'M', SK_MR, false },
    { 'E', SK_EXP, false }, { 'a', SK_NEG, true }, { 'n', SK_NEG, false },
};

static int sci_key_for_char(char ch, bool *shift)
{
    for (size_t i = 0; i < sizeof typed_keys / sizeof typed_keys[0]; i++)
        if (typed_keys[i].ch == ch) {
            *shift = typed_keys[i].shift;
            return typed_keys[i].key;
        }
    return -1;
}

/* Characters beyond ASCII that name a key: what the person sees on the
 * keys, typed or from an input method (audit 14: everything longer than
 * one byte was dropped without a word). */
struct typed_utf8 { const char *text; uint8_t key; bool shift; };
static const struct typed_utf8 typed_utf8_keys[] = {
    { "\xC3\x97", SK_MUL, false },           /* × */
    { "\xC3\xB7", SK_DIV, false },           /* ÷ */
    { "\xE2\x88\x92", SK_SUB, false },       /* − */
    { "\xCF\x80", SK_PI, false },            /* π */
    { "\xE2\x88\x9A", SK_SQRT, false },      /* √ */
    { "\xC2\xB2", SK_SQUARE, false },        /* ² */
    { "\xC2\xB3", SK_SQUARE, true },         /* ³ */
};

static int sci_key_for_utf8(const char *text, size_t len, bool *shift)
{
    for (size_t i = 0; i < sizeof typed_utf8_keys / sizeof typed_utf8_keys[0]; i++)
        if (strlen(typed_utf8_keys[i].text) == len &&
            memcmp(typed_utf8_keys[i].text, text, len) == 0) {
            *shift = typed_utf8_keys[i].shift;
            return typed_utf8_keys[i].key;
        }
    return -1;
}

/* Keys that aren't a key of the face: Home, End and the angle unit (F3
 * degrees, F4 radians, F5 gradians, as Windows' Calculator). */
enum { TYPED_HOME = -2, TYPED_END = -3, TYPED_DEG = -4, TYPED_RAD = -5, TYPED_GRAD = -6 };

static int sci_key_for_key(int64_t key, int64_t mods)
{
    if (mods != 0)
        return -1;
    switch (key) {
    case KUI_KEY_ENTER:     return SK_EQUALS;
    case KUI_KEY_ESCAPE:    return SK_AC;
    case KUI_KEY_BACKSPACE: return SK_BACK;
    case KUI_KEY_LEFT:      return SK_LEFT;
    case KUI_KEY_RIGHT:     return SK_RIGHT;
    case KUI_KEY_HOME:      return TYPED_HOME;
    case KUI_KEY_END:       return TYPED_END;
    case KUI_KEY_F2:        return SK_SHIFT;
    case KUI_KEY_F3:        return TYPED_DEG;
    case KUI_KEY_F4:        return TYPED_RAD;
    case KUI_KEY_F5:        return TYPED_GRAD;
    case KUI_KEY_F9:        return SK_NEG;
    default:                return -1;
    }
}

/* Typed text no key takes: said, not dropped (a space is let pass). */
static void no_key_for(struct kc_app *a, const char *text, size_t len)
{
    if (len == 1 && text[0] == ' ')
        return;
    char shown[32];
    size_t n = len < sizeof shown - 1 ? len : sizeof shown - 1;
    /* only printable text goes on screen (control bytes as ?) */
    for (size_t i = 0; i < n; i++)
        shown[i] = (unsigned char)text[i] < 0x20 || text[i] == 0x7F ? '?' : text[i];
    shown[n] = '\0';
    snprintf(a->typed_note, sizeof a->typed_note,
             "KCalculator has no key for \xE2\x80\x9C%s\xE2\x80\x9D.", shown);
    a->sci.message = a->typed_note;
}

static void typed(kui_app *app, struct kc_app *a, const struct kui_msg *m)
{
    if (a->view == KC_VIEW_BASIC) {
        enum calc_key key = CALC_KEY_COUNT;
        if (m->what == KUI_WHAT_KEY)
            key = basic_key_for_key(m->value, m->last);
        else if (m->what == KUI_WHAT_TEXT && m->text_len == 1)
            key = basic_key_for_char(m->text[0]);
        if (key != CALC_KEY_COUNT) {
            basic_press(a, key);
            flash(app, a, MSG_BASIC_TYPED + (int)key);
        }
        return;
    }
    int key = -1;
    bool shift = false;
    if (m->what == KUI_WHAT_KEY) {
        /* K1263: Delete deletes forward (or clears a result: CE);
         * Ctrl+Up/Down walk the history into the expression - plain
         * Up/Down stay kui's keyboard focus moves */
        if (m->value == KUI_KEY_DELETE && m->last == 0) {
            a->shift_typed = false;
            sci_delete(&a->sci);
            return;
        }
        if ((m->value == KUI_KEY_UP || m->value == KUI_KEY_DOWN) && m->last == KUI_MOD_CTRL) {
            a->shift_typed = false;
            sci_history_walk(&a->sci, m->value == KUI_KEY_UP);
            return;
        }
        key = sci_key_for_key(m->value, m->last);
        switch (key) {
        case TYPED_HOME: case TYPED_END:
            sci_cursor_to(&a->sci, key == TYPED_END);
            return;
        case TYPED_DEG: case TYPED_RAD: case TYPED_GRAD:
            sci_set_angle(&a->sci, key == TYPED_DEG ? KC_DEG : key == TYPED_RAD ? KC_RAD
                                                                                : KC_GRAD);
            kc_prefs_save(a);
            return;
        default:
            break;
        }
        if (key < 0)
            return;
        if (key == SK_SHIFT) {
            /* the keyboard's SHIFT: for the next typed key */
            sci_key(a, SK_SHIFT, kui_child_id(0, kui_key("kui-root")));
            a->shift_typed = a->sci.shift;
            flash(app, a, MSG_SCI_TYPED + key);
            return;
        }
        a->sci.shift = a->sci.shift && a->shift_typed;     /* as for characters */
        a->shift_typed = false;
    } else if (m->what == KUI_WHAT_TEXT && m->text != NULL && m->text_len > 0) {
        /* one character at a time: an input method can give several at
         * once. A character no key takes stops there and is said. */
        size_t at = 0;
        while (at < m->text_len) {
            unsigned char lead = (unsigned char)m->text[at];
            size_t n = lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (n > m->text_len - at)
                n = m->text_len - at;
            const char *ch = m->text + at;
            at += n;
            if (n == 1 && ch[0] == ',') {
                /* the argument separator of log(b, x), gcd, nCr, Σ - as
                 * Paste reads ',' (audit 14: it typed a decimal point) */
                struct kc_token comma = { T_COMMA, 0 };
                a->sci.shift = a->shift_typed = false;
                sci_insert(&a->sci, &comma, 1);
                continue;
            }
            key = n == 1 ? sci_key_for_char(ch[0], &shift) : sci_key_for_utf8(ch, n, &shift);
            if (key < 0) {
                no_key_for(a, ch, n);
                return;
            }
            /* a typed character means itself (or its own second meaning,
             * '%' '!' 'y'); SHIFT lit on the screen doesn't change it
             * (audit 14: "7" toggled CPLX) - only the keyboard's SHIFT
             * (F2) does */
            a->sci.shift = shift || (a->sci.shift && a->shift_typed);
            a->shift_typed = false;
            sci_key(a, (enum sci_key)key, kui_child_id(0, kui_key("kui-root")));
            flash(app, a, MSG_SCI_TYPED + key);
        }
        return;
    } else {
        return;
    }
    sci_key(a, (enum sci_key)key, kui_child_id(0, kui_key("kui-root")));
    flash(app, a, MSG_SCI_TYPED + key);
}

static void insert_tok(struct kc_app *a, enum kc_tok kind, uint16_t arg)
{
    struct kc_token t = { (uint16_t)kind, arg };
    sci_insert(&a->sci, &t, 1);
}

static void picked(kui_app *app, struct kc_app *a, int p)
{
    struct sci *s = &a->sci;
    enum kc_layer was = a->layer;
    a->layer = L_NONE;
    if (p >= PICK_VIEW && p < PICK_VIEW + 2) {
        /* each view keeps its own window size: the Basic view the
         * Calculator's, the Scientific view a tall portrait one */
        enum kc_view v = (enum kc_view)(p - PICK_VIEW);
        if (v != a->view) {
            int32_t w = 0, h = 0;
            kui_frame_points(kui_app_ui(app), &w, &h);
            a->view_w[a->view] = w;
            a->view_h[a->view] = h;
            a->view = v;
            int32_t nw = a->view_w[v] > 0 ? a->view_w[v] : v == KC_VIEW_BASIC ? 336 : 440;
            int32_t nh = a->view_h[v] > 0 ? a->view_h[v] : v == KC_VIEW_BASIC ? 540 : 740;
            if (nw != w || nh != h)
                kui_resize(app, nw, nh);    /* a hint: the desktop may hold it */
            kc_prefs_save(a);
        }
    } else if (p >= PICK_ANGLE && p < PICK_ANGLE + 3) {
        sci_set_angle(s, (enum kc_angle)(p - PICK_ANGLE));
        kc_prefs_save(a);
    } else if (p == PICK_COMPLEX) {
        sci_set_complex(s, !s->env.m.complex_ok);
        kc_prefs_save(a);
    } else if (p == PICK_FORMAT) {
        a->format_draft = s->format;
        open_layer(a, L_FORMAT, a->anchor);
    } else if (p == PICK_WORD_MENU) {
        open_layer(a, L_WORD, a->anchor);
    } else if (p >= PICK_WORD && p <= PICK_WORD + 8) {
        sci_set_word_bits(s, (p - PICK_WORD) * 8);
        kc_prefs_save(a);
    } else if (p == PICK_COPY) {
        copy(a);
    } else if (p == PICK_PASTE) {
        paste(a);
    } else if (p == PICK_CLEAR_VARIABLES) {
        sci_clear_variables(s);
        kc_prefs_save(a);
    } else if (p == PICK_CLEAR_HISTORY) {
        clear_history(a);
    } else if (p == PICK_KEEP) {
        /* on: kept from now (saved at once); off: the file and the kept
         * expressions removed at once */
        a->keep = !a->keep;
        a->kept_generation = a->sci.history_generation - 1;
        a->kept_state = 0;
        kc_keep_now(a);                 /* saves the settings too */
    } else if (p == PICK_ABOUT) {
        open_layer(a, L_INFO, a->anchor);
        a->about = about_text;
    } else if (p >= PICK_MARK && p < PICK_MARK + 3) {
        static const enum kc_tok marks[3] = { T_DEGMARK, T_RADMARK, T_GRADMARK };
        insert_tok(a, marks[p - PICK_MARK], 0);
    } else if (p >= PICK_STORE && p < PICK_STORE + 3) {
        static const char targets[3] = { 'X', 'Y', 'M' };
        sci_store(s, targets[p - PICK_STORE]);
        kc_prefs_save(a);
    } else if (p >= PICK_INSERT_VAR && p < PICK_INSERT_VAR + 4) {
        static const enum kc_tok vars[4] = { T_X, T_Y, T_M, T_ANS };
        insert_tok(a, vars[p - PICK_INSERT_VAR], 0);
    } else if (p >= PICK_COMPARE && p < PICK_COMPARE + 6) {
        static const enum kc_tok cmp[6] = { T_EQ, T_NE, T_LT, T_GT, T_LE, T_GE };
        insert_tok(a, cmp[p - PICK_COMPARE], 0);
    } else if (p >= PICK_OTHER && p < PICK_OTHER + kc_other_count) {
        const struct kc_other_item *it = &kc_other_items[p - PICK_OTHER];
        if (it->slots < 0)
            sci_set_show(s, KC_SHOW_POLAR, s->base);
        else if (it->slots == 0)
            insert_tok(a, it->kind, 0);
        else
            sci_insert_template(s, it->kind, it->slots);
    } else if (p >= PICK_SI && p < PICK_SI + SI_COUNT) {
        insert_tok(a, T_SI, (uint16_t)(p - PICK_SI));
    } else if (p >= PICK_CONSTANT && p < PICK_CONSTANT + consts_count()) {
        insert_tok(a, T_CONST, (uint16_t)(p - PICK_CONSTANT));
    } else if (p >= PICK_CONVERSION && p < PICK_CONVERSION + conversions_count()) {
        insert_tok(a, T_CONV, (uint16_t)(p - PICK_CONVERSION));
    } else {
        a->layer = was;                 /* not a pick we know: nothing changes */
    }
}

static void update(kui_app *app, struct kc_app *a, const struct kui_msg *m);

void kc_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    update(app, state, m);
    keep_soon(app, state);
}

static void update(kui_app *app, struct kc_app *a, const struct kui_msg *m)
{
    uint32_t msg = m->msg;
    if (msg >= MSG_BASIC_KEY && msg < MSG_BASIC_KEY + CALC_KEY_COUNT) {
        basic_press(a, (enum calc_key)(msg - MSG_BASIC_KEY));
        return;
    }
    if (msg >= MSG_BASIC_TYPED && msg < MSG_BASIC_TYPED + CALC_KEY_COUNT) {
        basic_press(a, (enum calc_key)(msg - MSG_BASIC_TYPED));
        flash(app, a, (int)msg);
        return;
    }
    if (msg >= MSG_BASIC_HISTORY && msg < MSG_BASIC_HISTORY + SCI_HISTORY_MAX) {
        basic_recall(a, (int)(msg - MSG_BASIC_HISTORY));
        a->layer = L_NONE;
        return;
    }
    if (msg >= MSG_SCI_KEY && msg < MSG_SCI_KEY + SK_COUNT) {
        a->shift_typed = false;         /* a SHIFT pressed on the face */
        sci_key(a, (enum sci_key)(msg - MSG_SCI_KEY), m->element);
        if (msg - MSG_SCI_KEY == SK_MR || msg - MSG_SCI_KEY == SK_STO)
            kc_prefs_save(a);           /* M changed */
        return;
    }
    if (msg >= MSG_SCI_HISTORY && msg < MSG_SCI_HISTORY + SCI_HISTORY_MAX) {
        sci_recall(&a->sci, (int)(msg - MSG_SCI_HISTORY));
        if (a->layer == L_HISTORY)
            a->layer = L_NONE;
        return;
    }
    if (msg >= MSG_STAT_REMOVE && msg < MSG_STAT_REMOVE + SCI_STAT_MAX) {
        sci_stat_remove(&a->sci, (int)(msg - MSG_STAT_REMOVE));
        return;
    }
    if (msg >= MSG_STAT_INSERT && msg < MSG_STAT_INSERT + STAT_COUNT) {
        /* the value at the 20 digits shown, as text that reads back */
        const kc_num *v = sci_stat_value(&a->sci, (enum sci_stat)(msg - MSG_STAT_INSERT));
        if (v != NULL) {
            char text[KC_NUM_TEXT_MAX];
            struct kc_view_opts o = { { KC_NORM, KC_DIGITS_MAX, false }, KC_SHOW_DECIMAL, 10, 64,
                                      a->sci.env.m.angle };
            const char *why = NULL;
            if (!kc_format_num(v, &o, true, text, sizeof text, &why))
                a->sci.message = "This value can't be inserted.";
            else
                sci_paste(&a->sci, text, strlen(text));     /* says why when it can't */
            a->layer = L_NONE;
            a->stat_fit_open = false;
        }
        return;
    }
    if (msg >= MSG_TABLE_INSERT && msg < MSG_TABLE_INSERT + SCI_TABLE_MAX) {
        int i = (int)(msg - MSG_TABLE_INSERT);
        const struct sci_table *t = &a->sci.table;
        if (i < t->count && !t->rows[i].error) {
            const char *text = t->rows[i].fx_plain;
            sci_paste(&a->sci, text, strlen(text));         /* says why when it can't */
            a->layer = L_NONE;
        }
        return;
    }
    if (msg >= MSG_STAT_FIT && msg < MSG_STAT_FIT + FIT_COUNT) {
        sci_stat_set_fit(&a->sci, (enum sci_fit)(msg - MSG_STAT_FIT));
        a->stat_fit_open = false;
        return;
    }
    if (msg >= MSG_FORMAT_NOTATION && msg < MSG_FORMAT_NOTATION + 4) {
        enum kc_notation n = (enum kc_notation)(msg - MSG_FORMAT_NOTATION);
        if (n != a->format_draft.notation)
            a->format_draft.digits = n == KC_NORM ? 20 : n == KC_FIX ? 4 : 6;
        a->format_draft.notation = n;
        return;
    }
    if (msg >= MSG_PICK && msg < MSG_PICK + PICK_END) {
        picked(app, a, (int)(msg - MSG_PICK));
        return;
    }
    switch (msg) {
    case MSG_KEYS:
        if (a->layer == L_NONE)
            typed(app, a, m);
        break;
    case MSG_KEEP_SAVE:
        if (m->value == a->keep_timer) {
            a->keep_timer = 0;
            kc_keep_now(a);
        }
        break;
    case MSG_FLASH_END:
        if (m->value == a->flash_timer) {
            a->flash = -1;
            a->flash_timer = 0;
        }
        break;
    case MSG_VIEW_OPEN:
        if (a->layer == L_VIEWS)
            a->layer = L_NONE;
        else
            open_layer(a, L_VIEWS, m->element);
        break;
    case MSG_MORE:
        open_layer(a, L_MENU, m->element);
        break;
    case MSG_HISTORY_BUTTON:
        if (a->view == KC_VIEW_SCIENTIFIC) {
            int32_t w = 0, h = 0;
            kui_frame_points(kui_app_ui(app), &w, &h);
            if (w >= KC_WIDE_WIDTH) {
                a->history_hidden = !a->history_hidden;     /* the panel */
                kc_prefs_save(a);
                break;
            }
        } else {
            int32_t w = 0, h = 0;
            kui_frame_points(kui_app_ui(app), &w, &h);
            if (w >= KC_BASIC_HISTORY_W)
                break;                  /* the panel is there already */
        }
        open_layer(a, L_HISTORY, m->element);
        break;
    case MSG_LAYER:
        a->layer = L_NONE;
        a->about = NULL;
        a->stat_fit_open = false;
        break;
    case MSG_INFO:
        if (a->sci.phase == SP_RESULT)
            open_layer(a, L_INFO, m->element);
        break;
    case MSG_INFO_COPY: {
        char text[KC_NUM_TEXT_MAX];
        struct kc_view_opts o = { { KC_NORM, 40, false }, KC_SHOW_DECIMAL, 10, 64,
                                  a->sci.env.m.angle };
        const char *why = NULL;
        kc_format_num(&a->sci.result, &o, true, text, sizeof text, &why);
        copy_text(text);
        a->layer = L_NONE;
        break;
    }
    case MSG_COPY:
        copy(a);
        break;
    case MSG_PASTE:
        paste(a);
        break;
    case MSG_CLEAR_HISTORY:
        clear_history(a);
        break;
    case MSG_FORMAT_DIGITS:
        a->format_draft.digits = (int)m->value;
        break;
    case MSG_FORMAT_GROUPS:
        a->format_draft.group = m->value != 0;
        break;
    case MSG_FORMAT_DONE:
        if (m->value == 1) {
            sci_set_format(&a->sci, a->format_draft);
            kc_prefs_save(a);
        }
        a->layer = L_NONE;
        break;
    case MSG_STAT_ADD:
        sci_stat_add_result(&a->sci, false);
        break;
    case MSG_STAT_ADD_XY:
        sci_stat_add_result(&a->sci, true);
        break;
    case MSG_STAT_FIT_OPEN:
        a->stat_fit_open = !a->stat_fit_open;
        a->stat_fit_anchor = m->element;
        break;
    case MSG_STAT_FIT_CLOSE:
        a->stat_fit_open = false;
        break;
    case MSG_TABLE_START:
    case MSG_TABLE_END:
    case MSG_TABLE_STEP:
        sci_table_set_text(&a->sci, (int)(msg - MSG_TABLE_START), m->text, m->text_len);
        if (m->value == KUI_EDIT_SUBMIT)
            sci_table_make(&a->sci);
        break;
    case MSG_TABLE_MAKE:
        sci_table_make(&a->sci);
        break;
    case MSG_TABLE_COPY: {
        /* 200 rows of two 20-digit numbers fit with room to spare */
        size_t cap = (size_t)SCI_TABLE_MAX * (2 * SCI_TABLE_CELL + 2) + KC_TEXT_MAX + 8;
        char *text = malloc(cap);
        if (text == NULL) {
            a->sci.table.why = "No memory to copy the table.";
            break;
        }
        sci_table_text(&a->sci, text, cap);
        copy_text(text);
        free(text);
        break;
    }
    case MSG_STAT_CLEAR:
        sci_stat_clear(&a->sci);
        break;
    case MSG_CLOSE:
        kui_quit(app, 0);
        break;
    default:
        break;
    }
}
