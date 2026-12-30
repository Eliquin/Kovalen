/*
 * sci.c - the Scientific view's machine (sci.h says what it does). Each
 * key's two meanings are in sci_press(); the rest are the steps they share:
 * starting afresh or from Ans after a result, templates, evaluating and
 * formatting, memory, the history and STAT.
 */
#include "sci.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define TOK(k) ((struct kc_token){ (uint16_t)(k), 0 })

/* ------------------------------------------------------- formatting -- */

/* The result's text from s->result and the way of showing. */
static void refresh_text(struct sci *s)
{
    s->show_why = NULL;
    if (s->phase == SP_ERROR || !s->has_result) {
        s->result_text[0] = s->result_plain[0] = '\0';
        return;
    }
    if (s->boolean) {
        bool t = !kc_is_zero(&s->result);
        snprintf(s->result_text, sizeof s->result_text, "%s", t ? "True" : "False");
        snprintf(s->result_plain, sizeof s->result_plain, "%s", t ? "1" : "0");
        return;
    }
    struct kc_view_opts o = { s->format, s->show, s->base, s->word_bits, s->env.m.angle };
    const char *why = NULL;
    kc_format_num(&s->result, &o, false, s->result_text, sizeof s->result_text, &why);
    s->show_why = why;
    /* the clipboard gets the value as it is shown, in text that reads back */
    kc_format_num(&s->result, &o, true, s->result_plain, sizeof s->result_plain, &why);
}

void sci_init(struct sci *s)
{
    memset(s, 0, sizeof *s);
    kc_env_init(&s->env);
    kc_num_init(&s->result);
    kc_expr_clear(&s->expr);
    s->format = kc_format_default();
    s->show = KC_SHOW_DECIMAL;
    s->base = 10;
    s->word_bits = 32;
    s->phase = SP_EDIT;
}

void sci_end(struct sci *s)
{
    kc_num_free(&s->result);
    kc_env_free(&s->env);
}

/* --------------------------------------------------------- editing -- */

/* Tokens that continue from what comes before them: after a result, they
 * start from Ans (× 2 is Ans × 2). */
static bool continues(const struct kc_token *t)
{
    enum kc_tok_class c = kc_tok_class(t->kind);
    return c == TC_BINARY || c == TC_POSTFIX;
}

/* Before a key that edits: leave the result or error behind. */
static void begin_edit(struct sci *s, const struct kc_token *first)
{
    s->message = NULL;
    if (s->phase == SP_EDIT)
        return;
    bool from_ans = s->phase == SP_RESULT && first != NULL && continues(first);
    kc_expr_clear(&s->expr);
    if (from_ans)
        kc_expr_insert(&s->expr, TOK(T_ANS));
    s->phase = SP_EDIT;
    s->show = KC_SHOW_DECIMAL;          /* a new calculation: shown plainly */
}

static void full(struct sci *s)
{
    s->message = "The expression is full (240 parts).";
}

void sci_insert(struct sci *s, const struct kc_token *t, int n)
{
    if (n <= 0)
        return;
    begin_edit(s, &t[0]);
    if (!kc_expr_insert_n(&s->expr, t, n))
        full(s);
}

static void insert1(struct sci *s, enum kc_tok k)
{
    struct kc_token t = TOK(k);
    sci_insert(s, &t, 1);
}

void sci_insert_template(struct sci *s, enum kc_tok kind, int slots)
{
    struct kc_token t[4];
    int n = 0;
    t[n++] = TOK(kind);
    for (int i = 1; i < slots && n < 3; i++)
        t[n++] = TOK(T_COMMA);
    t[n++] = TOK(T_CLOSE);
    begin_edit(s, &t[0]);
    if (!kc_expr_insert_n(&s->expr, t, n)) {
        full(s);
        return;
    }
    s->expr.cursor -= n - 1;            /* into the first slot */
}

/* nCr and nPr: a number just before the cursor becomes the first argument
 * (5 nCr → nCr(5, □)), as the key's place after the number suggests. */
static void insert_pair_function(struct sci *s, enum kc_tok kind)
{
    if (s->phase == SP_RESULT) {
        /* after a result: nCr(Ans, □) */
        begin_edit(s, NULL);
        struct kc_token t[4] = { TOK(kind), TOK(T_ANS), TOK(T_COMMA), TOK(T_CLOSE) };
        if (!kc_expr_insert_n(&s->expr, t, 4))
            full(s);
        else
            s->expr.cursor--;
        return;
    }
    begin_edit(s, NULL);
    int end = s->expr.cursor, start = end;
    while (start > 0) {
        enum kc_tok k = s->expr.tok[start - 1].kind;
        if ((k >= T_D0 && k <= T_D9) || k == T_POINT)
            start--;
        else
            break;
    }
    if (start == end || s->expr.count + 3 > KC_EXPR_MAX) {
        if (start == end)
            sci_insert_template(s, kind, 2);
        else
            full(s);
        return;
    }
    /* [start, end) are the digits: put "f(" before and ", )" after */
    struct kc_expr *e = &s->expr;
    memmove(&e->tok[start + 1], &e->tok[start], (size_t)(e->count - start) * sizeof e->tok[0]);
    e->tok[start] = TOK(kind);
    e->count++;
    e->cursor = end + 1;
    struct kc_token tail[2] = { TOK(T_COMMA), TOK(T_CLOSE) };
    kc_expr_insert_n(e, tail, 2);
    e->cursor--;                        /* in the second slot */
}

/* D°M′S while editing: °, then ′, then ″ after the number being typed. */
static void insert_dms_mark(struct sci *s)
{
    begin_edit(s, NULL);
    int i = s->expr.cursor;
    while (i > 0) {
        enum kc_tok k = s->expr.tok[i - 1].kind;
        if ((k >= T_D0 && k <= T_D9) || k == T_POINT)
            i--;
        else
            break;
    }
    enum kc_tok mark = T_DEGMARK;
    if (i > 0 && s->expr.tok[i - 1].kind == T_DEGMARK)
        mark = T_MINMARK;
    else if (i > 0 && s->expr.tok[i - 1].kind == T_MINMARK)
        mark = T_SECMARK;
    if (!kc_expr_insert(&s->expr, TOK(mark)))
        full(s);
}

/* SOLVE: the whole expression becomes SOLVE(expression) with the cursor
 * before ")" (a guess or bounds can follow after a comma). */
static void wrap_solve(struct sci *s)
{
    begin_edit(s, NULL);
    struct kc_expr *e = &s->expr;
    bool already = e->count > 0 && e->tok[0].kind == T_SOLVE;
    if (e->count == 0 || already) {
        if (!already)
            sci_insert_template(s, T_SOLVE, 1);
        return;
    }
    if (e->count + 2 > KC_EXPR_MAX) {
        full(s);
        return;
    }
    memmove(&e->tok[1], &e->tok[0], (size_t)e->count * sizeof e->tok[0]);
    e->tok[0] = TOK(T_SOLVE);
    e->tok[e->count + 1] = TOK(T_CLOSE);
    e->count += 2;
    e->cursor = e->count - 1;
}

/* The trigonometric key: hyp and SHIFT decide which function. */
static void trig(struct sci *s, int which, bool inverse)
{
    static const enum kc_tok table[2][2][3] = {
        { { T_SIN, T_COS, T_TAN }, { T_ASIN, T_ACOS, T_ATAN } },
        { { T_SINH, T_COSH, T_TANH }, { T_ASINH, T_ACOSH, T_ATANH } },
    };
    enum kc_tok k = table[s->hyp][inverse][which];
    s->hyp = false;
    insert1(s, k);
}

/* ----------------------------------------------------- evaluating -- */

static void push_history(struct sci *s)
{
    struct sci_history_entry entry;
    memset(&entry, 0, sizeof entry);
    kc_expr_text(&s->expr, true, entry.expression, sizeof entry.expression, NULL);
    kc_expr_text(&s->expr, false, entry.shown, sizeof entry.shown, NULL);
    snprintf(entry.result, sizeof entry.result, "%s", s->result_text);
    entry.approximate = s->approximate;
    if (s->history_count > 0 && strcmp(s->history[0].expression, entry.expression) == 0 &&
        strcmp(s->history[0].result, entry.result) == 0)
        return;                         /* "=" again: the same line */
    int keep = s->history_count < SCI_HISTORY_MAX ? s->history_count : SCI_HISTORY_MAX - 1;
    memmove(&s->history[1], &s->history[0], (size_t)keep * sizeof s->history[0]);
    s->history[0] = entry;
    s->history_count = keep + 1;
    s->history_generation++;
}

/* Work the expression out; true if there is a value. */
static bool evaluate(struct sci *s)
{
    s->message = NULL;
    if (s->phase == SP_RESULT && s->has_result)
        return true;
    kc_num v;
    kc_num_init(&v);
    struct kc_result r = kc_evaluate(&s->env, &s->expr, &v);
    s->last = r;
    if (r.err != KC_OK) {
        s->phase = SP_ERROR;
        s->has_result = false;
        kc_num_free(&v);
        refresh_text(s);
        return false;
    }
    kc_copy(&s->result, &v);
    kc_copy(&s->env.ans, &v);
    kc_num_free(&v);
    s->has_result = true;
    s->boolean = r.boolean;
    s->approximate = r.approximate;
    s->error_estimate = r.error;
    s->phase = SP_RESULT;
    refresh_text(s);
    push_history(s);
    return true;
}

void sci_equals(struct sci *s)
{
    if (s->phase == SP_RESULT) {
        /* "=" again works the same expression out again (Ran# changes) */
        s->phase = SP_EDIT;
    }
    if (s->phase == SP_ERROR)
        s->phase = SP_EDIT;
    if (s->expr.count == 0) {
        s->message = NULL;
        return;                         /* nothing typed: nothing to do */
    }
    evaluate(s);
}

void sci_set_show(struct sci *s, enum kc_show show, int base)
{
    if (s->phase == SP_EDIT && s->expr.count > 0) {
        if (!evaluate(s))
            return;
    }
    if (!s->has_result || s->phase != SP_RESULT)
        return;
    /* the same way again toggles back (a b/c, D°M′S, x⇔E ...) */
    if (s->show == show && (show != KC_SHOW_BASE || s->base == base))
        s->show = KC_SHOW_DECIMAL;
    else
        s->show = show;
    s->base = base;
    refresh_text(s);
    /* the history keeps the way shown last */
    if (s->history_count > 0)
        snprintf(s->history[0].result, sizeof s->history[0].result, "%s", s->result_text);
}

void sci_set_format(struct sci *s, struct kc_format f)
{
    if (f.notation == KC_FIX && (f.digits < 0 || f.digits > 15))
        f.digits = f.digits < 0 ? 0 : 15;
    if ((f.notation == KC_SCI || f.notation == KC_ENG) && (f.digits < 1 || f.digits > 20))
        f.digits = f.digits < 1 ? 1 : 20;
    if (f.notation == KC_NORM && (f.digits < 1 || f.digits > KC_DIGITS_MAX))
        f.digits = KC_DIGITS_MAX;
    s->format = f;
    refresh_text(s);
}

void sci_set_word_bits(struct sci *s, int bits)
{
    if (bits == 8 || bits == 16 || bits == 32 || bits == 64) {
        s->word_bits = bits;
        refresh_text(s);
    }
}

void sci_set_angle(struct sci *s, enum kc_angle a)
{
    if (a != KC_DEG && a != KC_RAD && a != KC_GRAD)
        return;
    s->env.m.angle = a;
    refresh_text(s);                    /* r∠θ shows θ in the new unit */
}

void sci_set_complex(struct sci *s, bool on)
{
    s->env.m.complex_ok = on;
}

bool sci_store(struct sci *s, char target)
{
    if (s->phase != SP_RESULT || !s->has_result) {
        if (s->expr.count == 0) {
            s->message = "Work something out first: there is no result to store.";
            return false;
        }
        s->phase = SP_EDIT;
        if (!evaluate(s))
            return false;
    }
    struct kc_math *m = &s->env.m;
    enum kc_err e = KC_OK;
    switch (target) {
    case 'X': e = kc_copy(&s->env.x, &s->result); break;
    case 'Y': e = kc_copy(&s->env.y, &s->result); break;
    case 'M': e = kc_copy(&s->env.mem, &s->result); break;
    case '+': e = kc_add(m, &s->env.mem, &s->env.mem, &s->result); break;
    case '-': e = kc_sub(m, &s->env.mem, &s->env.mem, &s->result); break;
    default: return false;
    }
    if (e != KC_OK) {
        s->message = m->why != NULL ? m->why : kc_err_title(e);
        return false;
    }
    return true;
}

void sci_clear_variables(struct sci *s)
{
    kc_zero(&s->env.x);
    kc_zero(&s->env.y);
    kc_zero(&s->env.mem);
    kc_zero(&s->env.ans);
}

void sci_recall(struct sci *s, int index)
{
    if (index < 0 || index >= s->history_count)
        return;
    struct kc_expr e;
    size_t bad = 0;
    const char *text = s->history[index].expression;
    if (!kc_expr_from_text(&e, text, strlen(text), &bad)) {
        s->message = "This history line can't be read back.";
        return;
    }
    s->expr = e;
    s->phase = SP_EDIT;
    s->message = NULL;
    s->has_result = false;
    refresh_text(s);
}

void sci_clear_history(struct sci *s)
{
    s->history_count = 0;
    s->history_generation++;
}

size_t sci_expression(const struct sci *s, bool plain, char *out, size_t cap, size_t *caret)
{
    return kc_expr_text(&s->expr, plain, out, cap, caret);
}

bool sci_paste(struct sci *s, const char *text, size_t length)
{
    struct kc_expr pasted;
    size_t bad = 0;
    if (length > KC_TEXT_MAX || !kc_expr_from_text(&pasted, text, length, &bad))
        return false;
    if (pasted.count == 0)
        return false;
    begin_edit(s, &pasted.tok[0]);
    if (!kc_expr_insert_n(&s->expr, pasted.tok, pasted.count)) {
        full(s);
        return false;
    }
    return true;
}

void sci_variable_text(const struct sci *s, char which, char *out, size_t cap)
{
    const kc_num *v = which == 'X' ? &s->env.x : which == 'Y' ? &s->env.y
                    : which == 'M' ? &s->env.mem : &s->env.ans;
    struct kc_view_opts o = { s->format, KC_SHOW_DECIMAL, 10, s->word_bits, s->env.m.angle };
    const char *why = NULL;
    kc_format_num(v, &o, false, out, cap, &why);
}

bool sci_result_double(const struct sci *s, double *out)
{
    if (s->phase != SP_RESULT || !s->has_result || !kc_is_real(&s->result))
        return false;
    double d = kc_to_double(&s->result);
    if (!isfinite(d))
        return false;
    *out = d;
    return true;
}

/* ------------------------------------------------------------ keys -- */

enum sci_open sci_press(struct sci *s, enum sci_key key)
{
    bool shift = s->shift;
    if (key != SK_SHIFT)
        s->shift = false;
    switch (key) {
    case SK_SHIFT:
        s->shift = !shift;
        return SO_NONE;
    case SK_MENU:
        return SO_MENU;
    case SK_LEFT:
    case SK_RIGHT:
        if (s->phase == SP_ERROR) {
            /* back to the expression, the cursor where the parser stopped */
            s->phase = SP_EDIT;
            s->message = NULL;
            if (s->last.where >= 0 && s->last.where <= s->expr.count)
                s->expr.cursor = s->last.where;
            return SO_NONE;
        }
        if (s->phase == SP_RESULT) {
            s->phase = SP_EDIT;
            s->expr.cursor = key == SK_LEFT ? s->expr.count : 0;
            return SO_NONE;
        }
        if (key == SK_LEFT)
            kc_expr_left(&s->expr);
        else
            kc_expr_right(&s->expr);
        return SO_NONE;
    case SK_BACK:
        if (s->phase != SP_EDIT) {
            s->phase = SP_EDIT;
            s->message = NULL;
            s->expr.cursor = s->expr.count;
            return SO_NONE;
        }
        kc_expr_backspace(&s->expr);
        s->message = NULL;
        return SO_NONE;
    case SK_AC:
        kc_expr_clear(&s->expr);
        s->phase = SP_EDIT;
        s->has_result = false;
        s->message = NULL;
        s->hyp = false;
        s->show = KC_SHOW_DECIMAL;
        refresh_text(s);
        return SO_NONE;

    case SK_DRG:
        if (shift)
            return SO_DRG_MARKS;
        sci_set_angle(s, s->env.m.angle == KC_DEG ? KC_RAD
                         : s->env.m.angle == KC_RAD ? KC_GRAD : KC_DEG);
        return SO_NONE;
    case SK_XE:
        if (shift)
            return SO_FORMAT;
        sci_set_show(s, KC_SHOW_EXPONENT, s->base);
        return SO_NONE;
    case SK_MTRX:
        s->message = "Matrices are not part of KCalculator yet (PLAN.md K947).";
        return SO_NONE;
    case SK_SUM:
        sci_insert_template(s, shift ? T_PROD : T_SUM, 3);
        return SO_NONE;
    case SK_INTEGRAL:
        sci_insert_template(s, shift ? T_DERIV : T_INTEGRAL, shift ? 2 : 3);
        return SO_NONE;
    case SK_SOLVE:
        if (shift) {
            s->message = "TABLE is not part of KCalculator yet (PLAN.md K948).";
            return SO_NONE;
        }
        wrap_solve(s);
        return SO_NONE;

    case SK_PI:
        if (shift) {
            s->hyp = !s->hyp;
            return SO_NONE;
        }
        insert1(s, T_PI);
        return SO_NONE;
    case SK_SIN: trig(s, 0, shift); return SO_NONE;
    case SK_COS: trig(s, 1, shift); return SO_NONE;
    case SK_TAN: trig(s, 2, shift); return SO_NONE;
    case SK_I:
        insert1(s, shift ? T_POLAR : T_I);
        return SO_NONE;
    case SK_E:
        if (shift)
            sci_insert_template(s, T_LOG, 2);
        else
            insert1(s, T_E);
        return SO_NONE;

    case SK_INV:
        if (shift)
            sci_insert_template(s, T_LIMIT, 2);
        else
            insert1(s, T_INV);
        return SO_NONE;
    case SK_SQUARE: insert1(s, shift ? T_CUBE : T_SQUARE); return SO_NONE;
    case SK_SQRT:   insert1(s, shift ? T_CBRT : T_SQRT); return SO_NONE;
    case SK_POW:    insert1(s, shift ? T_ROOT : T_POW); return SO_NONE;
    case SK_LOG:
        if (shift)
            sci_insert_template(s, T_EXP10, 1);
        else
            sci_insert_template(s, T_LOG, 1);
        return SO_NONE;
    case SK_LN:
        sci_insert_template(s, shift ? T_EXPE : T_LN, 1);
        return SO_NONE;

    case SK_DMS:
        if (shift)
            return SO_STAT;
        if (s->phase == SP_RESULT)
            sci_set_show(s, KC_SHOW_DMS, s->base);
        else
            insert_dms_mark(s);
        return SO_NONE;
    case SK_FRAC:
        sci_set_show(s, shift ? KC_SHOW_IMPROPER : KC_SHOW_MIXED, s->base);
        return SO_NONE;
    case SK_X:
        insert1(s, shift ? T_Y : T_X);
        return SO_NONE;
    case SK_XYM:
        return shift ? SO_HISTORY : SO_VARIABLES;
    case SK_MR:
        if (shift)
            sci_store(s, '+');
        else
            insert1(s, T_M);
        return SO_NONE;
    case SK_STO:
        sci_store(s, shift ? '-' : 'M');
        return SO_NONE;

    case SK_7:
        if (shift) {
            sci_set_complex(s, !s->env.m.complex_ok);
            return SO_NONE;
        }
        insert1(s, T_D7);
        return SO_NONE;
    case SK_8: insert1(s, shift ? T_INF : T_D8); return SO_NONE;
    case SK_9:
        if (shift)
            sci_set_show(s, KC_SHOW_RECURRING, s->base);
        else
            insert1(s, T_D9);
        return SO_NONE;
    case SK_OPEN:  insert1(s, shift ? T_PERCENT : T_OPEN); return SO_NONE;
    case SK_CLOSE: insert1(s, shift ? T_MOD : T_CLOSE); return SO_NONE;
    case SK_4: insert1(s, shift ? T_FACT : T_D4); return SO_NONE;
    case SK_5:
        if (shift)
            insert_pair_function(s, T_NCR);
        else
            insert1(s, T_D5);
        return SO_NONE;
    case SK_6:
        if (shift)
            insert_pair_function(s, T_NPR);
        else
            insert1(s, T_D6);
        return SO_NONE;
    case SK_MUL:
        if (shift)
            sci_set_show(s, KC_SHOW_BASE, 2);
        else
            insert1(s, T_MUL);
        return SO_NONE;
    case SK_DIV:
        if (shift)
            sci_set_show(s, KC_SHOW_BASE, 8);
        else
            insert1(s, T_DIV);
        return SO_NONE;
    case SK_1:
        if (shift)
            return SO_CONSTANTS;
        insert1(s, T_D1);
        return SO_NONE;
    case SK_2:
        if (shift)
            return SO_CONVERSIONS;
        insert1(s, T_D2);
        return SO_NONE;
    case SK_3:
        if (shift)
            sci_insert_template(s, T_ABS, 1);
        else
            insert1(s, T_D3);
        return SO_NONE;
    case SK_ADD:
        if (shift) {
            /* →DEC: back to the decimal form */
            if (s->phase == SP_EDIT && s->expr.count > 0 && !evaluate(s))
                return SO_NONE;
            s->show = KC_SHOW_DECIMAL;
            refresh_text(s);
            return SO_NONE;
        }
        insert1(s, T_ADD);
        return SO_NONE;
    case SK_SUB:
        if (shift)
            sci_set_show(s, KC_SHOW_BASE, 16);
        else
            insert1(s, T_SUB);
        return SO_NONE;
    case SK_0:
        if (shift)
            return SO_OTHER;
        insert1(s, T_D0);
        return SO_NONE;
    case SK_POINT: insert1(s, shift ? T_RAN : T_POINT); return SO_NONE;
    case SK_NEG:   insert1(s, shift ? T_ANS : T_NEG); return SO_NONE;
    case SK_EXP:
        if (shift)
            return SO_SI;
        insert1(s, T_EXP);
        return SO_NONE;
    case SK_EQUALS:
        if (shift)
            return SO_COMPARE;
        sci_equals(s);
        return SO_NONE;
    default:
        return SO_NONE;
    }
}

/* ------------------------------------------------------------ STAT -- */

bool sci_stat_add(struct sci *s, double x, const double *y)
{
    if (s->stat_count < 0 || s->stat_count >= SCI_STAT_MAX || !isfinite(x) ||
        (y != NULL && !isfinite(*y))) {
        s->message = s->stat_count >= SCI_STAT_MAX ? "STAT holds 200 values at most."
                                                   : "Only real numbers go into STAT.";
        return false;
    }
    if (y != NULL && s->stat_count > 0 && !s->stat_has_y) {
        s->message = "This list has x values only: clear it to enter x, y pairs.";
        return false;
    }
    if (y == NULL && s->stat_count > 0 && s->stat_has_y) {
        s->message = "This list has x, y pairs: add a pair, or clear it.";
        return false;
    }
    if (s->stat_count == 0)
        s->stat_has_y = y != NULL;
    s->stat_x[s->stat_count] = x;
    s->stat_y[s->stat_count] = y != NULL ? *y : 0;
    s->stat_count++;
    return true;
}

void sci_stat_remove(struct sci *s, int index)
{
    if (index < 0 || index >= s->stat_count)
        return;
    memmove(&s->stat_x[index], &s->stat_x[index + 1],
            (size_t)(s->stat_count - index - 1) * sizeof s->stat_x[0]);
    memmove(&s->stat_y[index], &s->stat_y[index + 1],
            (size_t)(s->stat_count - index - 1) * sizeof s->stat_y[0]);
    s->stat_count--;
    if (s->stat_count == 0)
        s->stat_has_y = false;
}

void sci_stat_clear(struct sci *s)
{
    s->stat_count = 0;
    s->stat_has_y = false;
}

const char *sci_stat_name(enum sci_stat which)
{
    static const char *const names[STAT_COUNT] = {
        "n", "mean x", "\xCE\xA3x", "\xCE\xA3x\xC2\xB2", "sx", "\xCF\x83x", "min x",
        "max x", "mean y", "\xCE\xA3y", "\xCE\xA3y\xC2\xB2", "\xCE\xA3xy", "sy",
        "\xCF\x83y", "a", "b", "r",
    };
    return (unsigned)which < STAT_COUNT ? names[which] : "?";
}

/* Means and the sums of squared deviations by Welford's method: no
 * cancellation when the data sit far from zero (1E9 + small spreads). */
struct moments {
    double n, mx, my, sxx, syy, sxy, sum_x, sum_y, sum_x2, sum_y2, sum_xy, min, max;
};

static void moments(const struct sci *s, struct moments *m)
{
    memset(m, 0, sizeof *m);
    for (int i = 0; i < s->stat_count; i++) {
        double x = s->stat_x[i], y = s->stat_y[i];
        m->n += 1;
        double dx = x - m->mx, dy = y - m->my;
        m->mx += dx / m->n;
        m->my += dy / m->n;
        m->sxx += dx * (x - m->mx);
        m->syy += dy * (y - m->my);
        m->sxy += dx * (y - m->my);
        m->sum_x += x;
        m->sum_y += y;
        m->sum_x2 += x * x;
        m->sum_y2 += y * y;
        m->sum_xy += x * y;
        if (i == 0 || x < m->min)
            m->min = x;
        if (i == 0 || x > m->max)
            m->max = x;
    }
}

bool sci_stat_value(const struct sci *s, enum sci_stat which, double *out)
{
    struct moments m;
    moments(s, &m);
    bool pairs = s->stat_has_y;
    double v = 0;
    switch (which) {
    case STAT_N: v = m.n; break;
    case STAT_MEAN_X: if (m.n < 1) return false; v = m.mx; break;
    case STAT_SUM_X: v = m.sum_x; break;
    case STAT_SUM_X2: v = m.sum_x2; break;
    case STAT_SX: if (m.n < 2) return false; v = sqrt(m.sxx / (m.n - 1)); break;
    case STAT_SIGMA_X: if (m.n < 1) return false; v = sqrt(m.sxx / m.n); break;
    case STAT_MIN_X: if (m.n < 1) return false; v = m.min; break;
    case STAT_MAX_X: if (m.n < 1) return false; v = m.max; break;
    case STAT_MEAN_Y: if (!pairs || m.n < 1) return false; v = m.my; break;
    case STAT_SUM_Y: if (!pairs) return false; v = m.sum_y; break;
    case STAT_SUM_Y2: if (!pairs) return false; v = m.sum_y2; break;
    case STAT_SUM_XY: if (!pairs) return false; v = m.sum_xy; break;
    case STAT_SY: if (!pairs || m.n < 2) return false; v = sqrt(m.syy / (m.n - 1)); break;
    case STAT_SIGMA_Y: if (!pairs || m.n < 1) return false; v = sqrt(m.syy / m.n); break;
    case STAT_B:
    case STAT_A:
        /* y = a + b x by least squares: needs two different x */
        if (!pairs || m.n < 2 || m.sxx <= 0)
            return false;
        v = m.sxy / m.sxx;
        if (which == STAT_A)
            v = m.my - v * m.mx;
        break;
    case STAT_R:
        if (!pairs || m.n < 2 || m.sxx <= 0 || m.syy <= 0)
            return false;
        v = m.sxy / sqrt(m.sxx * m.syy);
        break;
    default:
        return false;
    }
    if (!isfinite(v))
        return false;
    *out = v;
    return true;
}
