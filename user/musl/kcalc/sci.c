/*
 * sci.c - the Scientific view's machine (sci.h says what it does). Each
 * key's two meanings are in sci_press(); the rest are the steps they share:
 * starting afresh or from Ans after a result, templates, evaluating and
 * formatting and memory. STAT is stat.c, TABLE table.c, the history
 * history.c.
 */
#include "sci.h"
#include <math.h>
#include <stdarg.h>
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
    s->walk_index = -1;
    sci_stat_init(s);
}

void sci_end(struct sci *s)
{
    sci_stat_free(s);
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

/* Would n tokens fit after begin_edit(s, first)? Asked BEFORE anything
 * changes, so an insert that can't be made leaves the expression, the
 * phase and the way of showing as they were (all or nothing, sci.h). */
static bool fits_after_edit(const struct sci *s, const struct kc_token *first, int n)
{
    int count = s->expr.count;
    if (s->phase != SP_EDIT)
        count = s->phase == SP_RESULT && first != NULL && continues(first) ? 1 : 0;
    return n >= 0 && count + n <= KC_EXPR_MAX;
}

void sci_insert(struct sci *s, const struct kc_token *t, int n)
{
    if (n <= 0)
        return;
    if (!fits_after_edit(s, &t[0], n)) {
        full(s);
        return;
    }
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
    if (!fits_after_edit(s, &t[0], n)) {
        full(s);
        return;
    }
    begin_edit(s, &t[0]);
    if (!kc_expr_insert_n(&s->expr, t, n)) {
        full(s);
        return;
    }
    s->expr.cursor -= n - 1;            /* into the first slot */
}

/* Where the number that ends at token `end` starts: digits (hex digits
 * too), the point, E with its sign, and a 0x/0o/0b prefix, so "0x12",
 * "1E5" and "2.5E−3" move whole (audit 14: only decimal digits did, and
 * "1E5 nCr" became "1E nCr(5, □)"). */
static int number_start(const struct kc_expr *e, int end)
{
    int start = end;
    while (start > 0) {
        enum kc_tok k = e->tok[start - 1].kind;
        enum kc_tok_class c = kc_tok_class(k);
        if (c == TC_DIGIT || c == TC_NUMBER_PART || c == TC_PREFIX)
            start--;
        else if ((k == T_NEG || k == T_SUB) && start >= 2 && e->tok[start - 2].kind == T_EXP)
            start--;                    /* the sign of an exponent: 1E−5 */
        else
            break;
    }
    return start;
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
    int end = s->expr.cursor, start = number_start(&s->expr, end);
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
    /* after "=" or an error: the same expression is the one solved (as
     * TABLE takes it in every phase; audit 14: it was thrown away) */
    if (s->phase != SP_EDIT) {
        s->phase = SP_EDIT;
        s->show = KC_SHOW_DECIMAL;
    }
    s->message = NULL;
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
    if (kc_copy(&s->result, &v) != KC_OK || kc_copy(&s->env.ans, &v) != KC_OK) {
        /* no memory to keep the value: an error, never the old result
         * shown as the new one (audit 14) */
        kc_num_free(&v);
        s->last = (struct kc_result){ .err = KC_E_MEMORY, .where = -1,
                                      .why = "There is not enough memory to keep the result." };
        s->phase = SP_ERROR;
        s->has_result = false;
        refresh_text(s);
        return false;
    }
    kc_num_free(&v);
    s->has_result = true;
    s->boolean = r.boolean;
    s->approximate = r.approximate;
    s->error_estimate = r.error;
    s->phase = SP_RESULT;
    refresh_text(s);
    sci_history_push(s);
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
    if (s->show_why != NULL) {
        /* this way can't show the result: the decimal form is drawn with
         * the reason, and the chip and the next press say so too - the
         * way is not left chosen (audit 14: the chip read D°M′S over a
         * decimal number, and the next press "toggled back" to nothing) */
        const char *why = s->show_why;
        s->show = KC_SHOW_DECIMAL;
        refresh_text(s);
        s->show_why = why;
    }
    /* the history keeps the way shown last */
    if (s->history_count > 0 && !s->history[0].basic)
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
    kc_num *to = target == 'X' ? &s->env.x : target == 'Y' ? &s->env.y
               : target == 'M' || target == '+' || target == '-' ? &s->env.mem : NULL;
    if (to == NULL)
        return false;
    /* worked out into a temporary and checked; the variable changes only
     * when the whole value is good (audit 14: M+ moved an out-of-range sum
     * into M before the range check refused it) */
    kc_num v;
    kc_num_init(&v);
    m->why = NULL;
    enum kc_err e = target == '+' ? kc_add(m, &v, &s->env.mem, &s->result)
                  : target == '-' ? kc_sub(m, &v, &s->env.mem, &s->result)
                                  : kc_copy(&v, &s->result);
    if (e == KC_OK)
        e = kc_normalize(m, &v);
    if (e == KC_OK)
        e = kc_copy(to, &v);
    kc_num_free(&v);
    if (e != KC_OK) {
        s->message = m->why != NULL ? m->why : kc_err_title(e);
        return false;
    }
    s->message = NULL;
    return true;
}

void sci_clear_variables(struct sci *s)
{
    kc_zero(&s->env.x);
    kc_zero(&s->env.y);
    kc_zero(&s->env.mem);
    kc_zero(&s->env.ans);
}

size_t sci_expression(const struct sci *s, bool plain, char *out, size_t cap, size_t *caret)
{
    return kc_expr_text(&s->expr, plain, out, cap, caret);
}

bool sci_paste(struct sci *s, const char *text, size_t length)
{
    struct kc_expr pasted;
    size_t bad = 0;
    if (text == NULL || length > KC_TEXT_MAX ||
        !kc_expr_from_text(&pasted, text, length, &bad) || pasted.count == 0) {
        s->message = "That text isn't an expression KCalculator reads.";
        return false;
    }
    if (!fits_after_edit(s, &pasted.tok[0], pasted.count)) {
        s->message = "That doesn't fit: the expression is full (240 parts).";
        return false;
    }
    begin_edit(s, &pasted.tok[0]);
    if (!kc_expr_insert_n(&s->expr, pasted.tok, pasted.count)) {
        full(s);
        return false;
    }
    return true;
}

void sci_cursor_to(struct sci *s, bool end)
{
    if (s->phase != SP_EDIT) {
        s->phase = SP_EDIT;
        s->message = NULL;
    }
    s->expr.cursor = end ? s->expr.count : 0;
}

const char *sci_note(const struct sci *s)
{
    if (s->phase == SP_ERROR) {
        /* a refusal made after the error (a store, a paste) says more
         * than the error's own reason */
        if (s->message != NULL && s->message != s->last.why)
            return s->message;
        return s->last.why;
    }
    return s->message != NULL ? s->message : s->show_why;
}

/* Text added to a buffer, always terminated, cut at its end. */
struct text {
    char *out;
    size_t cap, len;
};

static void add(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(struct text *t, const char *fmt, ...)
{
    if (t->len + 1 >= t->cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t->out + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        t->len = (size_t)n < t->cap - t->len ? t->len + (size_t)n : t->cap - 1;
}

/* Where a cut may fall in UTF-8 text: moved back (or forward) off the
 * middle of a character. */
static size_t utf8_back(const char *t, size_t at)
{
    while (at > 0 && ((unsigned char)t[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t utf8_forward(const char *t, size_t at, size_t end)
{
    while (at < end && ((unsigned char)t[at] & 0xC0) == 0x80)
        at++;
    return at;
}

#define ELLIPSIS "\xE2\x80\xA6"       /* …, 3 bytes */
#define CARET    "\xE2\x80\xB8"       /* ‸, 3 bytes */

size_t sci_describe(const struct sci *s, char *out, size_t cap)
{
    if (cap == 0)
        return 0;
    out[0] = '\0';
    struct text t = { out, cap, 0 };
    char expr[KC_TEXT_MAX];
    size_t caret = 0;
    size_t len = kc_expr_text(&s->expr, true, expr, sizeof expr, &caret);
    if (caret > len)
        caret = len;
    if (s->phase == SP_EDIT) {
        if (len == 0) {
            add(&t, CARET " (empty)");
        } else if (len + 3 <= SCI_DESCRIBE_SHOWN) {
            /* the caret where the next key goes in */
            add(&t, "%.*s" CARET "%s", (int)caret, expr, expr + caret);
        } else {
            /* K1263: the part around the caret, "…" for what is left out
             * on either side (the caret and two ellipses: 9 bytes) */
            size_t keep = SCI_DESCRIBE_SHOWN - 9;
            size_t start = caret > keep / 2 ? caret - keep / 2 : 0;
            size_t end = start + keep;
            if (end > len) {
                end = len;
                start = len - keep;
            }
            start = utf8_forward(expr, start, caret);
            end = utf8_back(expr, end);
            if (end < caret)
                end = caret;
            add(&t, "%s%.*s" CARET "%.*s%s", start > 0 ? ELLIPSIS : "", (int)(caret - start),
                expr + start, (int)(end - caret), expr + caret, end < len ? ELLIPSIS : "");
        }
        return t.len;
    }
    /* after the expression: the result, or the error with its reason -
     * always whole; the expression gives way (keeping its end, at least
     * 24 bytes of it) */
    char tail[KC_NUM_TEXT_MAX + 256];
    if (s->phase == SP_ERROR)
        snprintf(tail, sizeof tail, ": %s. %s", kc_err_title(s->last.err),
                 s->last.why != NULL ? s->last.why : "");
    else
        snprintf(tail, sizeof tail, " %s %s", s->approximate ? "~" : "=", s->result_plain);
    size_t tl = strlen(tail);
    if (len + tl <= SCI_DESCRIBE_SHOWN) {
        add(&t, "%s%s", expr, tail);
    } else {
        size_t keep = SCI_DESCRIBE_SHOWN >= tl + 3 + 24 ? SCI_DESCRIBE_SHOWN - tl - 3 : 24;
        if (keep >= len)
            add(&t, "%s%s", expr, tail);
        else
            add(&t, ELLIPSIS "%s%s", expr + utf8_forward(expr, len - keep, len), tail);
    }
    return t.len;
}

/* The Delete key (K1263). */
void sci_delete(struct sci *s)
{
    if (s->phase != SP_EDIT) {
        sci_press(s, SK_AC);            /* the entry: expression and result */
        return;
    }
    s->shift = false;
    kc_expr_delete(&s->expr);
    s->message = NULL;
}

size_t sci_modes_text(const struct sci *s, char *out, size_t cap)
{
    if (cap == 0)
        return 0;
    out[0] = '\0';
    struct text t = { out, cap, 0 };
    static const char *const angles[] = { "degrees", "radians", "gradians" };
    unsigned angle = (unsigned)s->env.m.angle;
    add(&t, "Modes: %s", angle < 3 ? angles[angle] : "?");
    if (s->env.m.complex_ok)
        add(&t, ", complex results");
    if (s->shift)
        add(&t, ", SHIFT on");
    if (s->hyp)
        add(&t, ", hyperbolic on");
    switch (s->format.notation) {
    case KC_FIX: add(&t, ", fixed %d decimals", s->format.digits); break;
    case KC_SCI: add(&t, ", scientific %d digits", s->format.digits); break;
    case KC_ENG: add(&t, ", engineering %d digits", s->format.digits); break;
    default: break;
    }
    static const char *const shows[] = {
        [KC_SHOW_EXPONENT] = "times ten to a power", [KC_SHOW_DMS] = "degrees minutes seconds",
        [KC_SHOW_MIXED] = "a mixed fraction", [KC_SHOW_IMPROPER] = "an improper fraction",
        [KC_SHOW_RECURRING] = "a recurring decimal", [KC_SHOW_POLAR] = "magnitude and angle",
    };
    if (s->show == KC_SHOW_BASE)
        add(&t, ", shown in %s", s->base == 2 ? "binary" : s->base == 8 ? "octal"
                               : s->base == 16 ? "hexadecimal" : "decimal");
    else if ((unsigned)s->show < sizeof shows / sizeof shows[0] && shows[s->show] != NULL)
        add(&t, ", shown as %s", shows[s->show]);
    add(&t, ", word size %d-bit", s->word_bits);
    if (!kc_is_zero(&s->env.mem)) {
        char m[KC_NUM_TEXT_MAX];
        sci_variable_text(s, 'M', m, sizeof m);
        add(&t, ", memory M = %s", m);
    }
    if (s->stat_count > 0)
        add(&t, ", STAT %d %s", s->stat_count, s->stat_has_y ? "pairs" : "values");
    add(&t, ".");
    return t.len;
}

void sci_variable_text(const struct sci *s, char which, char *out, size_t cap)
{
    const kc_num *v = which == 'X' ? &s->env.x : which == 'Y' ? &s->env.y
                    : which == 'M' ? &s->env.mem : &s->env.ans;
    struct kc_view_opts o = { s->format, KC_SHOW_DECIMAL, 10, s->word_bits, s->env.m.angle };
    const char *why = NULL;
    kc_format_num(v, &o, false, out, cap, &why);
}

bool sci_has_real_result(const struct sci *s)
{
    return s->phase == SP_RESULT && s->has_result && kc_is_real(&s->result);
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
        if (shift)
            return sci_table_open(s) ? SO_TABLE : SO_NONE;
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
