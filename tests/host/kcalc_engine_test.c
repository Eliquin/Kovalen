/*
 * kcalc_engine_test.c - KCalculator's engine (user/musl/kcalc: kcmath,
 * expr, eval, calculus, numfmt, consts) on the build machine, under
 * AddressSanitizer and UndefinedBehaviorSanitizer: expressions read from
 * plain text, worked out, and written as the person sees them and as the
 * clipboard gets them, against values worked out by hand or taken from
 * NIST (CODATA 2022, https://physics.nist.gov/cuu/Constants/). Every
 * refusal is checked by its kind, so a wrong answer can't pass for a
 * refusal or the other way round.
 *
 * STAT's statistics and regressions (stat.c) are checked against exact
 * answers: data made from a known curve give its coefficients back to the
 * 20 digits shown, which doubles (about 15) could not.
 *
 * TABLE (table.c): row counts on the 256-bit numbers (0 to 1 by 0.1 is
 * 11 rows), the 200-row limit, every refusal, a refused row inside a
 * table, the work budget, and the clipboard's text.
 *
 *   kcalc_engine_test        prints one line per failure and the count
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "eval.h"
#include "numfmt.h"
#include "consts.h"
#include "expr.h"
#include "sci.h"

/* How a case is worked out and shown. */
enum {
    F_RAD = 1 << 0,                     /* radians (else degrees)            */
    F_CPLX = 1 << 1,                    /* complex results allowed           */
    F_SHOWN = 1 << 2,                   /* compare the shown text, not plain */
};

struct test_case {
    unsigned flags;
    enum kc_show show;
    int base;
    const char *expression;
    const char *want;                   /* plain (or shown) text, or NULL   */
    enum kc_err err;                    /* KC_OK, or the refusal expected   */
};

#define OK(e, w)          { 0, KC_SHOW_DECIMAL, 10, (e), (w), KC_OK }
#define OKF(f, e, w)      { (f), KC_SHOW_DECIMAL, 10, (e), (w), KC_OK }
#define SHOWN(e, w)       { F_SHOWN, KC_SHOW_DECIMAL, 10, (e), (w), KC_OK }
#define AS(s, b, e, w)    { F_SHOWN, (s), (b), (e), (w), KC_OK }
#define BAD(e, k)         { 0, KC_SHOW_DECIMAL, 10, (e), NULL, (k) }
#define BADF(f, e, k)     { (f), KC_SHOW_DECIMAL, 10, (e), NULL, (k) }

static const struct test_case cases[] = {
    /* precedence, signs, implied multiplication */
    OK("1+2*3", "7"), OK("2(3+4)", "14"), OK("-2^2", "-4"), OK("2^3^2", "512"),
    OK("10 mod 3", "1"), OK("-7 mod 3", "2"), OK("50%", "0.5"), OK("3!!", "720"),
    OK("0.1+0.2", "0.3"), OK("1/3*3", "1"), OK("5!", "120"), OK("nCr(10,3)", "120"),
    OK("nPr(5,2)", "20"), OK("0xFF+0b101", "260"), OK("2(3", "6"),
    /* trigonometry in degrees and radians */
    OK("sin(30)", "0.5"), OK("cos(90)", "0"), OK("tan(45)", "1"), OK("sqrt(2)*sin(45)", "1"),
    OK("asin(1)", "90"), OKF(F_RAD, "sin(pi)", "0"), OKF(F_RAD, "cos(pi)", "-1"),
    OK("30\xC2\xB0" "15\xE2\x80\xB2" "20\xE2\x80\xB3", "30.255555555555555556"),
    /* logarithms and powers */
    OK("ln(e)", "1"), OK("log(100)", "2"), OK("log(2,8)", "3"), OK("(-8)^(1/3)", "-2"),
    OK("170!", "7.2574156153079989674E306"),
    /* complex numbers */
    OKF(F_CPLX, "i^2", "-1"), OKF(F_CPLX, "(1+2i)(3-4i)", "11+2i"), OKF(F_CPLX, "2\xE2\x88\xA0" "90", "2i"),
    OKF(F_CPLX | F_RAD, "e^(i*pi)", "-1"), OKF(F_CPLX | F_RAD, "ln(-1)", "3.1415926535897932385i"),
    OKF(F_CPLX, "sqrt(-4)", "2i"),
    /* comparisons */
    OK("3>2", "1"), OK("2=3", "0"),
    /* calculus (radians where it matters) */
    OK("integral(X^2,0,3)", "9"), OK("integral(1/sqrt(X),0,1)", "2"),
    OK("integral(e^(-X^2),-inf,inf)", "1.7724538509055160273"),
    OK("integral(ln(X),0,1)", "-1"), OKF(F_RAD, "integral(sin(X)/X,0,10)", "1.6583475942188740493"),
    OK("deriv(X^3,2)", "12"), OKF(F_RAD, "lim(sin(X)/X,0)", "1"),
    OK("lim((1+1/X)^X,inf)", "2.7182818284590452354"),
    OK("solve(X^2=2,1)", "1.4142135623730950488"),
    OKF(F_RAD, "solve(cos(X)=X,1)", "0.73908513321516064166"),
    OK("sum(X,1,100)", "5050"), OK("prod(X,1,10)", "3628800"),
    /* constants (CODATA 2022) and conversions */
    OK("#c", "299792458"), OK("#hbar", "1.0545718176461563913E-34"),
    OK("#wien", "0.0028977719551851726615"), OK("1[hp>kW]", "0.74569987158227022"),
    OK("1[psi>kPa]", "6.8947572931683613367"), OK("100[C>F]", "212"), OK("-40[F>C]", "-40"),
    OK("5[mile>km][km>mile]", "5"),
    /* how results are shown */
    SHOWN("1/3", "0.333 333 333 333 333 333 33"), SHOWN("1E25", "1\xC3\x97" "10\xC2\xB2\xE2\x81\xB5"),
    SHOWN("-1/2", "\xE2\x88\x92" "0.5"),
    AS(KC_SHOW_DMS, 10, "117.2182", "117\xC2\xB0" "13\xE2\x80\xB2" "5.52\xE2\x80\xB3"),
    AS(KC_SHOW_MIXED, 10, "13/4", "3 1/4"), AS(KC_SHOW_IMPROPER, 10, "0.1", "1/10"),
    AS(KC_SHOW_RECURRING, 10, "1/6", "0.1(6)"), AS(KC_SHOW_RECURRING, 10, "1/7", "0.(142857)"),
    AS(KC_SHOW_BASE, 16, "255", "FF"), AS(KC_SHOW_BASE, 16, "-1", "FFFF FFFF"),
    AS(KC_SHOW_BASE, 2, "5", "101"),
    /* refusals, each of its kind */
    BAD("1/0", KC_E_DIVZERO), BAD("sqrt(-4)", KC_E_NONREAL), BAD("asin(2)", KC_E_NONREAL),
    BAD("1E10001", KC_E_OVERFLOW), BAD("0^0", KC_E_MATH), BAD("3249!", KC_E_OVERFLOW),
    BAD("atanh(1)", KC_E_MATH), BAD("1+", KC_E_SYNTAX), BAD("(1+2))", KC_E_SYNTAX),
    BAD("integral(1/X,0,1)", KC_E_MATH), BAD("deriv(abs(X),0)", KC_E_MATH),
    BAD("lim(1/X,0)", KC_E_MATH), BAD("solve(X^2+1,0)", KC_E_NO_ROOT),
    BAD("sum(X,1,1E7)", KC_E_TIME),
    /* found by tools/fuzz/kcalc: work hidden under few nodes is charged */
    BAD("sum(3000!,1,100000)", KC_E_TIME), BAD("sum(#wien,1,1E8)", KC_E_TIME),
    /* an angle or a dividend whose last bit is worth more than the digits shown */
    BADF(F_RAD, "sin(1E100)", KC_E_ARGUMENT), BAD("cos(1E9999)", KC_E_ARGUMENT),
    /* LibBF's two leaks (tools/libbf/0001-memory-leaks.patch): LeakSanitizer
     * fails this test at its exit without the fix */
    BAD("99E99999999999999999", KC_E_OVERFLOW), OK("9^0.5", "3"), OK("16^0.25", "2"),
    BAD("1E9999 mod 7", KC_E_ARGUMENT), OK("1E50 mod 7", "2"), OK("sin(1E30)", "-0.98480775301220805937"),
    /* audit 14: nothing is colder than absolute zero */
    OK("-273.15[C>K]", "0"), OK("-459.67[F>K]", "0"), OK("0[K>C]", "-273.15"),
    BAD("-300[C>F]", KC_E_ARGUMENT), BAD("-273.16[C>K]", KC_E_ARGUMENT),
    BAD("-460[F>C]", KC_E_ARGUMENT), BAD("-1[K>F]", KC_E_ARGUMENT),
};

static int failures;

static void run_case(struct kc_env *env, const struct test_case *t)
{
    env->m.angle = (t->flags & F_RAD) ? KC_RAD : KC_DEG;
    env->m.complex_ok = (t->flags & F_CPLX) != 0;
    struct kc_expr e;
    size_t bad = 0;
    if (!kc_expr_from_text(&e, t->expression, strlen(t->expression), &bad)) {
        if (t->err == KC_E_SYNTAX)
            return;
        printf("kcalc engine FAILED: \"%s\" doesn't read (at byte %zu)\n", t->expression, bad);
        failures++;
        return;
    }
    kc_num v;
    kc_num_init(&v);
    struct kc_result r = kc_evaluate(env, &e, &v);
    if (r.err != t->err) {
        printf("kcalc engine FAILED: \"%s\": error %d (%s), wanted %d\n", t->expression,
               (int)r.err, r.why != NULL ? r.why : "", (int)t->err);
        failures++;
    } else if (r.err == KC_OK) {
        struct kc_view_opts o = { kc_format_default(), t->show, t->base, 32, env->m.angle };
        char text[KC_NUM_TEXT_MAX];
        const char *why = NULL;
        bool shown_ok = kc_format_num(&v, &o, (t->flags & F_SHOWN) == 0, text, sizeof text, &why);
        if (!shown_ok || strcmp(text, t->want) != 0) {
            printf("kcalc engine FAILED: \"%s\" = \"%s\"%s%s, wanted \"%s\"\n", t->expression,
                   text, why != NULL ? " - " : "", why != NULL ? why : "", t->want);
            failures++;
        }
    }
    kc_num_free(&v);
}

/* Plain text reads back to the same tokens: what the history and the
 * clipboard rely on. */
static void test_round_trip(void)
{
    static const char *const texts[] = {
        "sqrt(2)*sin(45)+116.2182", "integral(X^2,0,3)", "2\xE2\x88\xA0" "90", "#hbar*2",
        "5[mile>km]", "3_k", "log(2,8)", "nCr(10,3)", "-(1E-5)", "Ans*X+Y-M",
        "0xFF+0b101", "0xFsin(1)", "30\xC2\xB2" "15\xE2\x80\xB2", "2\xE2\x81\xBB\xC2\xB9" "2", "(1e\n+2)", "2.e-1", "0xFF\t0b0b1", "5 0x1", "0E0xFF+0b1x", "e\r^(-X^2)",
    };
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        struct kc_expr a, b;
        size_t bad = 0;
        char plain[KC_TEXT_MAX];
        if (!kc_expr_from_text(&a, texts[i], strlen(texts[i]), &bad)) {
            printf("kcalc engine FAILED: \"%s\" doesn't read\n", texts[i]);
            failures++;
            continue;
        }
        kc_expr_text(&a, true, plain, sizeof plain, NULL);
        if (!kc_expr_from_text(&b, plain, strlen(plain), &bad) || a.count != b.count ||
            memcmp(a.tok, b.tok, (size_t)a.count * sizeof a.tok[0]) != 0) {
            printf("kcalc engine FAILED: \"%s\" -> \"%s\" doesn't read back the same\n",
                   texts[i], plain);
            failures++;
        }
    }
}

/* The editor: the cursor never leaves the expression, a full expression
 * refuses one more token, Backspace removes a whole function. */
static void test_editor(void)
{
    struct kc_expr e;
    kc_expr_clear(&e);
    for (int i = 0; i < 3; i++)
        kc_expr_left(&e);
    if (e.cursor != 0) {
        printf("kcalc engine FAILED: the cursor left an empty expression\n");
        failures++;
    }
    struct kc_token sinus = { T_SIN, 0 }, one = { T_D1, 0 };
    kc_expr_insert(&e, sinus);
    kc_expr_backspace(&e);
    if (e.count != 0) {
        printf("kcalc engine FAILED: Backspace left part of sin(\n");
        failures++;
    }
    int n = 0;
    while (kc_expr_insert(&e, one))
        n++;
    if (n != KC_EXPR_MAX || e.count != KC_EXPR_MAX) {
        printf("kcalc engine FAILED: the expression took %d tokens, not %d\n", n, KC_EXPR_MAX);
        failures++;
    }
}

/* ------------------------------------------------ the machine (audit 14) -- */

static struct sci machine_sci;

static void press_all(struct sci *s, const enum sci_key *k, size_t n)
{
    for (size_t i = 0; i < n; i++)
        sci_press(s, k[i]);
}
#define PRESS(s, ...) press_all((s), (const enum sci_key[]){ __VA_ARGS__ }, \
                                sizeof((const enum sci_key[]){ __VA_ARGS__ }) / sizeof(enum sci_key))

static void expect(bool ok, const char *what)
{
    if (!ok) {
        printf("kcalc engine FAILED: %s\n", what);
        failures++;
    }
}

static bool expr_is(const struct sci *s, const char *plain)
{
    char text[KC_TEXT_MAX];
    kc_expr_text(&s->expr, true, text, sizeof text, NULL);
    if (strcmp(text, plain) == 0)
        return true;
    printf("    expression \"%s\", wanted \"%s\"\n", text, plain);
    return false;
}

/* Text into the expression as if typed (a fresh calculation). */
static void type_text(struct sci *s, const char *text)
{
    sci_press(s, SK_AC);
    sci_paste(s, text, strlen(text));
}

static void test_machine(void)
{
    struct sci *s = &machine_sci;
    sci_init(s);
    char text[1024];

    /* M4: a failed M+ leaves M as it was; MR of M then reads the old M */
    type_text(s, "9E9999");
    sci_equals(s);
    expect(sci_store(s, 'M'), "x->M of 9E9999");
    expect(!sci_store(s, '+') && s->message != NULL, "M+ beyond the range is refused");
    {
        kc_num nine;
        kc_num_init(&nine);
        struct kc_expr e;
        size_t bad = 0;
        kc_expr_from_text(&e, "9E9999", 6, &bad);
        kc_evaluate(&s->env, &e, &nine);
        int c = 1;
        kc_compare(&s->env.m, &s->env.mem, &nine, &c);
        expect(c == 0, "M is exactly 9E9999 after a refused M+");
        kc_num_free(&nine);
    }
    /* the final range check: a variable beyond the range (made outside the
     * arithmetic) is refused when read, never shown */
    kc_set_literal(&s->env.mem, "1E10001", 10);
    {
        struct kc_expr e;
        size_t bad = 0;
        kc_num v;
        kc_num_init(&v);
        kc_expr_from_text(&e, "M", 1, &bad);
        struct kc_result r = kc_evaluate(&s->env, &e, &v);
        expect(r.err == KC_E_OVERFLOW, "M beyond the range is refused when read");
        kc_num_free(&v);
    }
    sci_clear_variables(s);

    /* L1: SOLVE after "=" solves the same expression */
    type_text(s, "X^2-2");
    sci_equals(s);
    sci_press(s, SK_SOLVE);
    expect(s->phase == SP_EDIT && expr_is(s, "solve(X^2-2)"), "SOLVE after = keeps the expression");

    /* L2: a paste that doesn't fit changes nothing (after a result, an
     * operator first would have cleared the expression for Ans) */
    type_text(s, "1+1");
    sci_equals(s);
    {
        static char big[2 * KC_EXPR_MAX + 8];
        size_t n = 0;
        big[n++] = '+';
        for (int i = 0; i < KC_EXPR_MAX - 1; i++)  /* 240 parts: with Ans, 241 */
            big[n++] = '1';
        big[n] = '\0';
        expect(!sci_paste(s, big, n) && s->phase == SP_RESULT && expr_is(s, "1+1") &&
               s->message != NULL && strstr(s->message, "full") != NULL,
               "a paste that doesn't fit leaves the result and the expression");
        struct kc_token toks[KC_EXPR_MAX];
        for (int i = 0; i < KC_EXPR_MAX; i++)
            toks[i] = (struct kc_token){ i == 0 ? T_ADD : T_D1, 0 };
        sci_insert(s, toks, KC_EXPR_MAX);
        expect(s->phase == SP_RESULT && expr_is(s, "1+1"), "an insert that doesn't fit changes nothing");
    }

    /* L3: nCr takes a whole hex or E number */
    type_text(s, "0x12");
    PRESS(s, SK_SHIFT, SK_5);
    expect(expr_is(s, "nCr(0x12,)"), "0x12 nCr");
    type_text(s, "1E5");
    PRESS(s, SK_SHIFT, SK_6);
    expect(expr_is(s, "nPr(1E5,)"), "1E5 nPr");
    type_text(s, "2+25");
    PRESS(s, SK_SHIFT, SK_5);
    expect(expr_is(s, "2+nCr(25,)"), "2+25 nCr takes 25 only");

    /* L10: a way of showing doesn't make "=" again a second line */
    type_text(s, "1.5");
    sci_equals(s);
    int lines = s->history_count;
    sci_press(s, SK_DMS);
    sci_equals(s);
    expect(s->history_count == lines, "= again after D°M′S adds no second line");
    type_text(s, "2.25");
    sci_equals(s);
    lines = s->history_count;
    sci_set_format(s, (struct kc_format){ KC_FIX, 1, true });
    sci_equals(s);
    expect(s->history_count == lines && strcmp(s->history[0].result, "2.3") == 0,
           "= again after a new format: the same line, shown the new way");
    sci_set_format(s, kc_format_default());

    /* L8: a way that can't show the result isn't left chosen */
    type_text(s, "0.5");
    sci_equals(s);
    PRESS(s, SK_SHIFT, SK_MUL);         /* →BIN of 0.5 */
    expect(s->show_why != NULL && s->show == KC_SHOW_DECIMAL, "→BIN of 0.5: decimal with why");

    /* Home and End */
    type_text(s, "12+3");
    sci_cursor_to(s, false);
    expect(s->expr.cursor == 0, "Home");
    sci_cursor_to(s, true);
    expect(s->expr.cursor == s->expr.count, "End");

    /* M1: the description an agent reads: caret, note, modes */
    sci_cursor_to(s, false);
    sci_describe(s, text, sizeof text);
    expect(strcmp(text, "\xE2\x80\xB8" "12+3") == 0, "the caret in the description");
    sci_press(s, SK_AC);
    sci_store(s, 'M');                  /* nothing to store: a refusal */
    expect(sci_note(s) != NULL && strstr(sci_note(s), "Work something out") != NULL,
           "the refusal is the note");
    sci_set_angle(s, KC_RAD);
    sci_set_complex(s, true);
    s->hyp = true;
    s->shift = true;
    type_text(s, "42");
    s->hyp = s->shift = true;
    sci_equals(s);
    sci_store(s, 'M');
    s->hyp = s->shift = true;
    sci_modes_text(s, text, sizeof text);
    expect(strstr(text, "radians") != NULL && strstr(text, "complex") != NULL &&
           strstr(text, "SHIFT on") != NULL && strstr(text, "hyperbolic on") != NULL &&
           strstr(text, "word size 32-bit") != NULL && strstr(text, "memory M = 42") != NULL,
           "the modes in words");
    sci_describe(s, text, sizeof text);
    expect(strcmp(text, "42 = 42") == 0, "the result in the description");
    sci_end(s);
}

/* ------------------------------------------------------------- STAT -- */

static struct sci stat_sci;

/* A value from an expression ("e^2"), worked out in degrees. */
static bool value_of(const char *text, kc_num *out)
{
    struct kc_expr e;
    size_t bad = 0;
    if (!kc_expr_from_text(&e, text, strlen(text), &bad))
        return false;
    return kc_evaluate(&stat_sci.env, &e, out).err == KC_OK;
}

/* Clear STAT and enter pairs "x,y;x,y;..." (or x values without commas). */
static bool stat_data(const char *list)
{
    sci_stat_clear(&stat_sci);
    char buf[512];
    snprintf(buf, sizeof buf, "%s", list);
    kc_num x, y;
    kc_num_init(&x);
    kc_num_init(&y);
    bool ok = true;
    for (char *save = NULL, *item = strtok_r(buf, ";", &save); item != NULL && ok;
         item = strtok_r(NULL, ";", &save)) {
        char *comma = strchr(item, ',');
        if (comma != NULL)
            *comma = '\0';
        ok = value_of(item, &x) && (comma == NULL || value_of(comma + 1, &y)) &&
             sci_stat_add(&stat_sci, &x, comma != NULL ? &y : NULL);
    }
    kc_num_free(&x);
    kc_num_free(&y);
    if (!ok) {
        printf("kcalc engine FAILED: STAT data \"%s\" not taken\n", list);
        failures++;
    }
    return ok;
}

/* Statistic `which` shown plain at 20 digits is `want` (NULL: not there). */
static void stat_is(const char *what, enum sci_stat which, const char *want)
{
    const kc_num *v = sci_stat_value(&stat_sci, which);
    char text[KC_NUM_TEXT_MAX] = "(none)";
    if (v != NULL) {
        struct kc_view_opts o = { { KC_NORM, 20, false }, KC_SHOW_DECIMAL, 10, 64, KC_DEG };
        const char *why = NULL;
        kc_format_num(v, &o, true, text, sizeof text, &why);
    }
    if ((want == NULL) != (v == NULL) || (want != NULL && strcmp(text, want) != 0)) {
        printf("kcalc engine FAILED: STAT %s: %s = %s, wanted %s (why: %s)\n", what,
               sci_stat_name(which), text, want != NULL ? want : "(none)",
               stat_sci.stat_why != NULL ? stat_sci.stat_why : "-");
        failures++;
    }
}

static void stat_fit(enum sci_fit fit, const char *data, const char *a, const char *b,
                     const char *c, const char *r)
{
    sci_stat_set_fit(&stat_sci, fit);
    if (!stat_data(data))
        return;
    stat_is(sci_fit_name(fit), STAT_A, a);
    stat_is(sci_fit_name(fit), STAT_B, b);
    stat_is(sci_fit_name(fit), STAT_C, c);
    stat_is(sci_fit_name(fit), fit == FIT_QUADRATIC ? STAT_R2 : STAT_R, r);
}

static void stat_refused(enum sci_fit fit, const char *data, const char *why_part)
{
    sci_stat_set_fit(&stat_sci, fit);
    if (!stat_data(data))
        return;
    if (sci_stat_value(&stat_sci, STAT_A) != NULL || stat_sci.stat_why == NULL ||
        strstr(stat_sci.stat_why, why_part) == NULL) {
        printf("kcalc engine FAILED: STAT %s of \"%s\" not refused with \"%s\" (%s)\n",
               sci_fit_name(fit), data, why_part,
               stat_sci.stat_why != NULL ? stat_sci.stat_why : "no reason");
        failures++;
    }
}

static void test_stat(void)
{
    sci_init(&stat_sci);
    /* one variable: 2, 4, 6 */
    stat_data("2;4;6");
    stat_is("x", STAT_N, "3");
    stat_is("x", STAT_MEAN_X, "4");
    stat_is("x", STAT_SUM_X2, "56");
    stat_is("x", STAT_SX, "2");
    stat_is("x", STAT_SIGMA_X, "1.6329931618554520655");
    stat_is("x", STAT_MIN_X, "2");
    stat_is("x", STAT_MAX_X, "6");
    stat_is("x", STAT_A, NULL);                  /* no pairs: no regression */
    /* K1261: median and quartiles (fx-991's halves), min y / max y */
    stat_is("x", STAT_MEDIAN_X, "4");
    stat_is("x", STAT_Q1_X, "2");
    stat_is("x", STAT_Q3_X, "6");
    stat_is("x", STAT_MIN_Y, NULL);              /* x values only */
    stat_data("7;1;3;9;5;11");                   /* sorted 1 3 5 7 9 11 */
    stat_is("even", STAT_MEDIAN_X, "6");
    stat_is("even", STAT_Q1_X, "3");
    stat_is("even", STAT_Q3_X, "9");
    stat_data("8;2;6;4;10;12;14");               /* 2 4 6 8 10 12 14 */
    stat_is("odd", STAT_MEDIAN_X, "8");
    stat_is("odd", STAT_Q1_X, "4");
    stat_is("odd", STAT_Q3_X, "12");
    stat_data("1;2;3;4");
    stat_is("four", STAT_MEDIAN_X, "2.5");
    stat_is("four", STAT_Q1_X, "1.5");
    stat_is("four", STAT_Q3_X, "3.5");
    stat_data("-3;-3;5");                        /* ties kept in order */
    stat_is("ties", STAT_MEDIAN_X, "-3");
    stat_is("ties", STAT_Q1_X, "-3");
    stat_is("ties", STAT_Q3_X, "5");
    stat_data("9E9999;9E9999");                  /* the middle two's mean stays in range */
    stat_is("edge", STAT_MEDIAN_X, "9E9999");
    stat_data("5");
    stat_is("one", STAT_MEDIAN_X, "5");
    stat_is("one", STAT_Q1_X, NULL);
    expect(sci_stat_why(&stat_sci, STAT_Q3_X) != NULL &&
           strstr(sci_stat_why(&stat_sci, STAT_Q3_X), "two values") != NULL,
           "one value: the quartiles say why");
    stat_data("3,-2;1,8;2,0.5");
    stat_is("pairs", STAT_MIN_Y, "-2");
    stat_is("pairs", STAT_MAX_Y, "8");
    stat_is("pairs", STAT_MEDIAN_X, "2");
    /* far from zero: 1E15 + 1, 2, 3 keep their spread (doubles lose it) */
    stat_data("1E15+1;1E15+2;1E15+3");
    stat_is("far", STAT_SX, "1");
    stat_is("far", STAT_MEAN_X, "1000000000000002");
    /* one value: no sample deviation */
    stat_data("5");
    stat_is("one", STAT_SX, NULL);
    stat_is("one", STAT_SIGMA_X, "0");
    /* the regressions, each from data on its own curve */
    stat_fit(FIT_LINEAR, "1,3;2,5;3,7", "1", "2", NULL, "1");
    stat_fit(FIT_LINEAR, "1,2;2,4;3,5", "0.66666666666666666667", "1.5", NULL,
             "0.9819805060619657157");
    stat_fit(FIT_QUADRATIC, "0,1;1,6;2,17;3,34", "1", "2", "3", "1");
    stat_fit(FIT_QUADRATIC, "-1,1;0,0;1,1;2,4.5", "-0.075", "0.025", "1.125",
             "0.99893048128342245989");
    stat_fit(FIT_LOG, "1,2;e,5;e^2,8", "2", "3", NULL, "1");
    stat_fit(FIT_EXP_E, "0,2;2,2e;4,2e^2", "2", "0.5", NULL, "1");
    stat_fit(FIT_EXP_AB, "0,3;1,6;2,12;3,24", "3", "2", NULL, "1");
    stat_fit(FIT_POWER, "1,5;2,20;3,45", "5", "2", NULL, "1");
    stat_fit(FIT_INVERSE, "1,7;2,4;3,3", "1", "6", NULL, "1");
    stat_fit(FIT_LINEAR, "1,1;2,2.5;3,2", "0.83333333333333333333", "0.5", NULL,
             "0.6546536707079771438");
    /* refusals, with the rule that decided */
    stat_refused(FIT_LOG, "0,1;1,2;2,3", "every x must be above 0");
    stat_refused(FIT_EXP_E, "1,1;2,-2;3,3", "every y must be above 0");
    stat_refused(FIT_POWER, "1,1;-2,2;3,3", "every x and y");
    stat_refused(FIT_INVERSE, "0,1;1,2;2,3", "no x may be 0");
    stat_refused(FIT_LINEAR, "2,1;2,2;2,3", "two different x");
    stat_refused(FIT_QUADRATIC, "1,1;1,2;2,3", "three different x");
    stat_refused(FIT_QUADRATIC, "1,1;2,2", "three points");
    stat_refused(FIT_LINEAR, "1,1", "two points");
    /* every y the same: a fit (b = 0) but no r */
    stat_fit(FIT_LINEAR, "1,4;2,4;3,4", "4", "0", NULL, NULL);
    /* audit 14 (M5): a sum beyond the range takes only itself out, with
     * its reason; the rest is there, an x-only list too */
    stat_data("1E5001");
    stat_is("huge", STAT_MEAN_X, "1E5001");
    stat_is("huge", STAT_SUM_X, "1E5001");
    stat_is("huge", STAT_SUM_X2, NULL);
    stat_is("huge", STAT_SIGMA_X, "0");
    stat_is("huge", STAT_MAX_X, "1E5001");
    expect(sci_stat_why(&stat_sci, STAT_SUM_X2) != NULL &&
           sci_stat_why(&stat_sci, STAT_SX) != NULL &&
           strstr(sci_stat_why(&stat_sci, STAT_SX), "two values") != NULL &&
           sci_stat_why(&stat_sci, STAT_MEAN_X) == NULL,
           "STAT says why Σx² and sx are missing");
    stat_data("-1E5001;1E5001");
    stat_is("huge pair", STAT_MEAN_X, "0");
    stat_is("huge pair", STAT_SIGMA_X, "1E5001");
    stat_is("huge pair", STAT_SX, "1.4142135623730950488E5001");
    stat_data("9E9999;9E9999");
    stat_is("sum beyond", STAT_SUM_X, NULL);
    stat_is("sum beyond", STAT_MEAN_X, "9E9999");
    stat_data("1E5001,1;2,3");
    stat_is("pairs", STAT_SUM_X2, NULL);
    stat_is("pairs", STAT_MEAN_Y, "2");
    stat_is("pairs", STAT_SY, "1.4142135623730950488");
    /* the list's own rules */
    sci_stat_clear(&stat_sci);
    kc_num v;
    kc_num_init(&v);
    kc_set_si(&v, 1);
    bool ok = sci_stat_add(&stat_sci, &v, NULL) && !sci_stat_add(&stat_sci, &v, &v);
    sci_stat_clear(&stat_sci);
    for (int i = 0; i < SCI_STAT_MAX && ok; i++)
        ok = sci_stat_add(&stat_sci, &v, &v);
    ok = ok && !sci_stat_add(&stat_sci, &v, &v) && stat_sci.stat_count == SCI_STAT_MAX;
    sci_stat_remove(&stat_sci, 0);
    sci_stat_remove(&stat_sci, -1);
    sci_stat_remove(&stat_sci, SCI_STAT_MAX);
    ok = ok && stat_sci.stat_count == SCI_STAT_MAX - 1;
    kc_num c;
    kc_num_init(&c);
    ok = ok && value_of("2+3i", &c) && !sci_stat_add(&stat_sci, &c, &v);
    kc_num_free(&c);
    kc_num_free(&v);
    if (!ok) {
        printf("kcalc engine FAILED: STAT's list rules (mixing, 200 at most, complex)\n");
        failures++;
    }
    sci_end(&stat_sci);
}

/* ------------------------------------------------------------ TABLE -- */

static struct sci table_sci;

/* f(X) from text, then a table from start, end and step. */
static bool table_make(const char *f, const char *start, const char *end, const char *step)
{
    struct sci *s = &table_sci;
    size_t bad = 0;
    if (!kc_expr_from_text(&s->expr, f, strlen(f), &bad) || !sci_table_open(s)) {
        printf("kcalc engine FAILED: TABLE of \"%s\" doesn't open\n", f);
        failures++;
        return false;
    }
    sci_table_set_text(s, 0, start, strlen(start));
    sci_table_set_text(s, 1, end, strlen(end));
    sci_table_set_text(s, 2, step, strlen(step));
    return sci_table_make(s);
}

static void table_rows(const char *f, const char *start, const char *end, const char *step,
                       int rows, int row, const char *x, const char *fx)
{
    bool ok = table_make(f, start, end, step);
    const struct sci_table *t = &table_sci.table;
    if (!ok || t->count != rows || t->why != NULL ||
        (row >= 0 && (strcmp(t->rows[row].x_plain, x) != 0 ||
                      strcmp(t->rows[row].error ? t->rows[row].fx : t->rows[row].fx_plain,
                             fx) != 0))) {
        printf("kcalc engine FAILED: TABLE %s from %s to %s by %s: %d rows (wanted %d), "
               "row %d = %s, %s (wanted %s, %s); %s\n", f, start, end, step, t->count, rows, row,
               row >= 0 && row < t->count ? t->rows[row].x_plain : "-",
               row >= 0 && row < t->count ? t->rows[row].fx_plain : "-", x, fx,
               t->why != NULL ? t->why : "no reason");
        failures++;
    }
}

static void table_refused(const char *f, const char *start, const char *end, const char *step,
                          const char *why_part)
{
    bool ok = table_make(f, start, end, step);
    const struct sci_table *t = &table_sci.table;
    if (ok || t->count != 0 || t->why == NULL || strstr(t->why, why_part) == NULL) {
        printf("kcalc engine FAILED: TABLE %s from \"%s\" to \"%s\" by \"%s\" not refused with "
               "\"%s\" (%d rows; %s)\n", f, start, end, step, why_part, t->count,
               t->why != NULL ? t->why : "no reason");
        failures++;
    }
}

static void test_table(void)
{
    struct sci *s = &table_sci;
    sci_init(s);
    /* no expression: refused, nothing opens */
    if (sci_table_open(s) || s->message == NULL || strstr(s->message, "f(X)") == NULL) {
        printf("kcalc engine FAILED: TABLE opened without an expression\n");
        failures++;
    }
    table_rows("X^2", "1", "5", "1", 5, 4, "5", "25");
    table_rows("X^2", "1", "5", "1", 5, 0, "1", "1");
    /* 0 to 1 by 0.1: 11 rows, the last X is 1 exactly */
    table_rows("2X", "0", "1", "0.1", 11, 10, "1", "2");
    table_rows("2X", "0", "1", "0.1", 11, 3, "0.3", "0.6");
    /* quotients a hair under a whole number on the binary numbers still
     * count it (the cancellation rule) */
    table_rows("X", "0", "0.3", "0.1", 4, 3, "0.3", "0.3");
    table_rows("X", "0", "1", "1/3", 4, 3, "1", "1");
    table_rows("X", "0", "0.7", "0.1", 8, 7, "0.7", "0.7");
    table_rows("X", "0", "2.2", "0.2", 12, 11, "2.2", "2.2");
    table_rows("X", "0.1", "0.9", "0.1", 9, 8, "0.9", "0.9");
    table_rows("X", "1", "0", "-0.1", 11, 10, "0", "0");
    /* by 0.3: the last row is the last X before the end */
    table_rows("X", "0", "1", "0.3", 4, 3, "0.9", "0.9");
    /* downwards, and expressions as bounds */
    table_rows("X+1", "5", "1", "-1", 5, 4, "1", "2");
    table_rows("sin(X)", "0", "pi", "pi/2", 3, 1, "1.5707963267948966192",
               "0.027412133592044293518");
    table_rows("X", "1", "1", "1", 1, 0, "1", "1");
    table_rows("X", "1", "200", "1", 200, 199, "200", "200");
    /* a row that is refused shows why and the table goes on */
    table_rows("ln(X)", "-1", "1", "1", 3, 1, "0", "Math error");
    table_rows("ln(X)", "-1", "1", "1", 3, 2, "1", "0");
    table_rows("X>2", "1", "3", "1", 3, 2, "3", "1");
    /* the limits and the rules, each in words */
    table_refused("X", "1", "201", "1", "201 rows");
    table_refused("X", "1", "1000", "1", "1000 rows");
    table_refused("X", "0", "1E100", "1", "more than 200 rows");
    table_refused("X", "1", "5", "0", "can't be 0");
    table_refused("X", "1", "5", "-1", "goes away");
    table_refused("X", "", "5", "1", "Type a number for start");
    table_refused("X", "abc", "5", "1", "Start isn't a number");
    table_refused("X", "1", "2+3i", "1", "End must be a real number");
    table_refused("X", "1", "5", "1/0", "Step:");
    table_refused("X", "1", "5", "2>1", "Step must be a real number");
    table_refused("X+", "1", "5", "1", "f(X):");
    /* a slow f(X): the table stops where its budget ends, with the rows */
    bool done = table_make("sum(X,1,39999)", "1", "200", "1");
    if (done || s->table.count < 6 || s->table.count > 15 || s->table.why == NULL ||
        strstr(s->table.why, "too long") == NULL || s->table.steps > KC_STEPS_MAX + 100) {
        printf("kcalc engine FAILED: a slow TABLE: %d rows, %s\n", s->table.count,
               s->table.why != NULL ? s->table.why : "no reason");
        failures++;
    }
    /* audit 14 (R4-L8): the budget is shared inside a row too - a table
     * of rows that each take most of one calculation's budget stops within
     * that one budget, not three */
    done = table_make("sum(X,1,150000)", "1", "200", "1");
    if (done || s->table.steps > KC_STEPS_MAX + 100 || s->table.why == NULL ||
        strstr(s->table.why, "too long") == NULL) {
        printf("kcalc engine FAILED: a heavy TABLE used %ld steps (about %d at most), %d rows, %s\n",
               s->table.steps, KC_STEPS_MAX, s->table.count,
               s->table.why != NULL ? s->table.why : "no reason");
        failures++;
    }
    /* the clipboard's text: a header and whole lines only */
    table_rows("X^2", "1", "3", "1", 3, 2, "3", "9");
    char text[256];
    size_t n = sci_table_text(s, text, sizeof text);
    char small[12];
    size_t m = sci_table_text(s, small, sizeof small);
    if (n != strlen(text) || strcmp(text, "X\tX^2\n1\t1\n2\t4\n3\t9\n") != 0 ||
        m != strlen(small) || strcmp(small, "X\tX^2\n1\t1\n") != 0 ||
        sci_table_text(s, small, 0) != 0 || sci_table_text(s, small, 3) != 0) {
        printf("kcalc engine FAILED: TABLE's text: \"%s\" / \"%s\"\n", text, small);
        failures++;
    }
    /* a field longer than it holds is cut, never overrun */
    char longer[200];
    memset(longer, '9', sizeof longer);
    sci_table_set_text(s, 0, longer, sizeof longer);
    sci_table_set_text(s, 7, longer, sizeof longer);
    sci_table_set_text(s, 1, NULL, 5);
    if (strlen(s->table.start) != SCI_TABLE_FIELD - 1 || s->table.end[0] != '\0') {
        printf("kcalc engine FAILED: TABLE's fields aren't bounded\n");
        failures++;
    }
    sci_end(s);
}

/* K946: the history's file form - a round trip, then hostile files:
 * nothing in one may crash, be taken unchecked, or replace the history
 * when it isn't ours. */
static struct sci hist_a, hist_b;
static char hist_text[SCI_HISTORY_FILE_MAX + 64];

static void hist_expect(bool ok, const char *what)
{
    if (!ok) {
        printf("kcalc engine FAILED: history file: %s\n", what);
        failures++;
    }
}

static int hist_load(const char *body)
{
    int n = snprintf(hist_text, sizeof hist_text, "%s\n%s", SCI_HISTORY_MAGIC, body);
    return sci_history_from_text(&hist_b, hist_text, (size_t)n);
}

static void test_history_file(void)
{
    struct sci *a = &hist_a, *b = &hist_b;
    sci_init(a);
    sci_init(b);
    static const enum sci_key sum[] = { SK_2, SK_ADD, SK_3, SK_EQUALS };
    for (size_t i = 0; i < sizeof sum / sizeof sum[0]; i++)
        sci_press(a, sum[i]);
    sci_history_add_basic(a, "1 \xC3\xB7 3 =", 1.0 / 3.0, "0.3333333333333333");
    static const enum sci_key root[] = { SK_AC, SK_SQRT, SK_OPEN, SK_SUB, SK_4, SK_CLOSE,
                                         SK_EQUALS };
    sci_set_complex(a, true);
    for (size_t i = 0; i < sizeof root / sizeof root[0]; i++)
        sci_press(a, root[i]);
    hist_expect(a->history_count == 3, "the three lines weren't made");
    size_t n = sci_history_to_text(a, hist_text, sizeof hist_text);
    hist_expect(n > 0 && strstr(hist_text, SCI_HISTORY_MAGIC "\n") != NULL, "not written");
    hist_expect(sci_history_from_text(b, hist_text, n) == 3, "the round trip lost lines");
    for (int i = 0; i < 3 && b->history_count == 3; i++) {
        const struct sci_history_entry *x = &a->history[i], *y = &b->history[i];
        hist_expect(x->basic == y->basic && x->approximate == y->approximate &&
                    strcmp(x->expression, y->expression) == 0 &&
                    strcmp(x->shown, y->shown) == 0 && strcmp(x->result, y->result) == 0 &&
                    strcmp(x->value, y->value) == 0, "a line came back different");
    }
    hist_expect(b->history[0].value[0] != '\0' && sci_history_basic_refusal(&b->history[0], NULL),
                "the complex line isn't refused in Basic after the round trip");
    /* too small to hold it: nothing, never a cut file */
    hist_expect(sci_history_to_text(a, hist_text, n - 1) == 0, "a cut file was written");
    hist_expect(sci_history_to_text(a, hist_text, 10) == 0, "a cut header was written");

    /* not ours, another version, too long: refused, the history unchanged */
    uint32_t generation = b->history_generation;
    hist_expect(sci_history_from_text(b, "S\t0\t1+1\t2\t2\n", 12) == -1, "no magic line taken");
    hist_expect(sci_history_from_text(b, "kcalc-history 2\nS\t0\t1\t1\t1\n", 27) == -1,
                "another version taken");
    hist_expect(sci_history_from_text(b, hist_text, SCI_HISTORY_FILE_MAX + 1) == -1,
                "an over-long file taken");
    hist_expect(sci_history_from_text(b, NULL, 0) == -1, "NULL taken");
    hist_expect(sci_history_from_text(b, "# only a comment\n", 17) == -1 &&
                sci_history_from_text(b, "", 0) == -1, "a file without the magic line taken");
    hist_expect(b->history_count == 3 && b->history_generation == generation,
                "a refused file changed the history");

    /* damaged lines are passed over, good ones around them taken */
    static const char *const bad[] = {
        "S\t0\t1+1\t2",                         /* four fields */
        "S\t0\t1+1\t2\t2\tmore",                /* six */
        "X\t0\t1+1\t2\t2",                      /* not S or B */
        "S\t2\t1+1\t2\t2",                      /* approx not 0/1 */
        "SS\t0\t1+1\t2\t2",
        "S\t0\t\t2\t2",                         /* no expression */
        "S\t0\t1+1\t\t2",                       /* no result */
        "S\t0\t1\x01+1\t2\t2",                  /* a control character */
        "S\t0\t1+1\t2\x7F\t2",
        "S\t0\t1+1\t\xC0\xB2\t2",               /* overlong UTF-8 */
        "S\t0\t1+1\t\xED\xA0\x80\t2",           /* a surrogate */
        "S\t0\t1+1\t\xE2\x82\t2",               /* cut UTF-8 */
        "S\t0\t1+1\t\xF4\x90\x80\x80\t2",       /* past U+10FFFF */
        "S\t0\t@@@\t2\t2",                      /* doesn't read */
        "S\t0\t1+1\t2\tX+1",                    /* the value not a number */
        "S\t0\t1+1\t2\tsin(1)",
        "S\t0\t1+1\t2\tpi",
        "B\t0\t1 + 1 =\t2\tnan",                /* Basic: not a finite double */
        "B\t0\t1 + 1 =\t2\tinf",
        "B\t0\t1 + 1 =\t2\t0x10",
        "B\t0\t1 + 1 =\t2\t1e999",
        "B\t1\t1 + 1 =\t2\t2",                  /* Basic is never approximate */
        "B\t0\t1 + 1 =\t2\t",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char body[256];
        snprintf(body, sizeof body, "# a comment\nS\t0\t3*3\t9\t9\n%s\nB\t0\t4 + 4 =\t8\t8\n",
                 bad[i]);
        if (hist_load(body) != 2) {
            printf("kcalc engine FAILED: history file: damaged line %zu taken\n", i);
            failures++;
        }
    }
    /* what was shown is made again from the expression, not taken */
    hist_expect(hist_load("S\t0\t2*3\tsix\t6\n") == 1 &&
                strstr(b->history[0].shown, "six") == NULL &&
                strstr(b->history[0].shown, "2") != NULL, "the shown text was taken from the file");
    /* at most SCI_HISTORY_MAX lines */
    size_t used = (size_t)snprintf(hist_text, sizeof hist_text, "%s\n", SCI_HISTORY_MAGIC);
    for (int i = 0; i < 100; i++)
        used += (size_t)snprintf(hist_text + used, sizeof hist_text - used,
                                 "S\t0\t%d\t%d\t%d\n", i, i, i);
    hist_expect(sci_history_from_text(b, hist_text, used) == SCI_HISTORY_MAX &&
                b->history_count == SCI_HISTORY_MAX, "more than the most lines taken");
    /* an empty history, CR line ends, no newline at the end */
    hist_expect(sci_history_from_text(b, SCI_HISTORY_MAGIC, sizeof SCI_HISTORY_MAGIC - 1) == 0 &&
                b->history_count == 0, "an empty history wasn't empty");
    hist_expect(hist_load("S\t0\t1+1\t2\t2\r\n") == 0, "a CR line end taken as text");
    hist_expect(hist_load("S\t0\t1+1\t2\t2") == 1, "a last line without a newline lost");

    hist_expect(sci_plain_number("-1.5E-7") && sci_plain_number("2+3i") &&
                sci_plain_number("0.3") && sci_plain_number("-2i"), "a plain number refused");
    hist_expect(!sci_plain_number("X") && !sci_plain_number("sin(1)") && !sci_plain_number("pi") &&
                !sci_plain_number("") && !sci_plain_number(NULL) && !sci_plain_number("Ans+1"),
                "something else taken as a plain number");
    sci_end(a);
    sci_end(b);
}

/* K1263: Delete forward, Ctrl+Up/Down through the history, and the
 * display's description kept within the 200 bytes kui shows of a name. */
static struct sci keys_sci;

static bool utf8_whole(const char *t)
{
    for (const unsigned char *p = (const unsigned char *)t; *p != 0;) {
        int n = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3
              : (*p & 0xF8) == 0xF0 ? 4 : 0;
        if (n == 0)
            return false;
        for (int i = 1; i < n; i++)
            if ((p[i] & 0xC0) != 0x80)
                return false;
        p += n;
    }
    return true;
}

static void test_keys_k1263(void)
{
    struct sci *s = &keys_sci;
    sci_init(s);
    char text[2048];

    /* Delete: the key after the caret, the caret stays */
    type_text(s, "12+34");
    sci_cursor_to(s, false);
    sci_delete(s);
    expect(expr_is(s, "2+34") && s->expr.cursor == 0, "Delete at the start");
    sci_press(s, SK_RIGHT);
    sci_delete(s);
    expect(expr_is(s, "234") && s->expr.cursor == 1, "Delete in the middle");
    sci_cursor_to(s, true);
    sci_delete(s);
    expect(expr_is(s, "234"), "Delete at the end changes nothing");
    /* after a result (and an error): the entry cleared, as CE */
    sci_equals(s);
    expect(s->phase == SP_RESULT, "234 =");
    sci_delete(s);
    expect(s->phase == SP_EDIT && s->expr.count == 0 && !s->has_result,
           "Delete after a result clears the entry");
    type_text(s, "1/0");
    sci_equals(s);
    sci_delete(s);
    expect(s->phase == SP_EDIT && s->expr.count == 0, "Delete after an error clears it");

    /* Ctrl+Up/Down: nothing to walk */
    sci_clear_history(s);
    sci_history_walk(s, true);
    expect(s->message != NULL && strstr(s->message, "empty") != NULL, "an empty history says so");
    /* three lines, newest first: 3*3, 2*2, 1+1; a Basic line on top */
    type_text(s, "1+1");
    sci_equals(s);
    type_text(s, "2*2");
    sci_equals(s);
    type_text(s, "3*3");
    sci_equals(s);
    sci_history_add_basic(s, "5 + 3 =", 8.0, "8");
    type_text(s, "7-");                 /* being typed */
    sci_history_walk(s, false);
    expect(expr_is(s, "7-") && s->message != NULL, "Ctrl+Down before a walk changes nothing");
    sci_history_walk(s, true);
    expect(expr_is(s, "8") && s->phase == SP_EDIT, "Ctrl+Up: the Basic line's value");
    sci_history_walk(s, true);
    expect(expr_is(s, "3*3"), "Ctrl+Up again: the next older line");
    sci_history_walk(s, true);
    sci_history_walk(s, true);
    expect(expr_is(s, "1+1"), "Ctrl+Up to the oldest line");
    sci_history_walk(s, true);
    expect(expr_is(s, "1+1") && s->message != NULL && strstr(s->message, "oldest") != NULL,
           "past the oldest line: stays, says so");
    sci_press(s, SK_LEFT);              /* a caret move keeps the walk */
    sci_history_walk(s, false);
    expect(expr_is(s, "2*2"), "Ctrl+Down: newer");
    sci_history_walk(s, false);
    sci_history_walk(s, false);
    expect(expr_is(s, "8"), "Ctrl+Down to the newest line");
    sci_history_walk(s, false);
    expect(expr_is(s, "7-") && s->expr.cursor == s->expr.count && s->walk_index < 0,
           "past the newest: what was being typed comes back");
    /* an edit ends the walk: the next Ctrl+Up starts at the newest again */
    sci_history_walk(s, true);
    sci_history_walk(s, true);
    expect(expr_is(s, "3*3"), "walk again");
    sci_press(s, SK_ADD);
    sci_press(s, SK_1);
    sci_history_walk(s, true);
    expect(expr_is(s, "8"), "an edit ends the walk");
    sci_history_walk(s, false);
    expect(expr_is(s, "3*3+1"), "the edited line is the draft given back");
    /* "=" adds a line: the walk starts over from the new newest */
    sci_history_walk(s, true);
    sci_history_walk(s, true);
    sci_equals(s);
    sci_history_walk(s, true);
    expect(expr_is(s, "3*3"), "after = the newest line is the one just worked out");

    /* the description: a short one whole; a long one within 200 bytes,
     * the caret kept while editing, the result or error whole */
    type_text(s, "12+3");
    sci_describe(s, text, sizeof text);
    expect(strcmp(text, "12+3\xE2\x80\xB8") == 0, "a short description is whole");
    /* 25 × "asinh(1)+": 100 parts, 225 bytes of plain text */
    char longx[600];
    size_t n = 0;
    for (int i = 0; i < 25; i++)
        n += (size_t)snprintf(longx + n, sizeof longx - n, "asinh(%d)+", i % 9 + 1);
    longx[n - 1] = '\0';               /* no "+" at the end */
    char longer[1400];
    snprintf(longer, sizeof longer, "%s+\xCF\x80+%s", longx, longx);   /* π in the middle */
    type_text(s, longer);
    expect(s->expr.count > 200, "the long expression was typed");
    sci_describe(s, text, sizeof text);
    if (strlen(text) > SCI_DESCRIBE_SHOWN)
        printf("    description (%zu bytes): %s\n", strlen(text), text);
    expect(strlen(text) <= SCI_DESCRIBE_SHOWN && utf8_whole(text) &&
           strstr(text, "\xE2\x80\xB8") != NULL && strncmp(text, "\xE2\x80\xA6", 3) == 0 &&
           strcmp(text + strlen(text) - 3, "\xE2\x80\xB8") == 0,
           "a long expression: cut before the caret at its end, within 200 bytes");
    sci_cursor_to(s, false);
    sci_describe(s, text, sizeof text);
    expect(strlen(text) <= SCI_DESCRIBE_SHOWN && strncmp(text, "\xE2\x80\xB8" "asinh(1)", 11) == 0 &&
           strcmp(text + strlen(text) - 3, "\xE2\x80\xA6") == 0,
           "a long expression: the caret at its start, the end cut");
    for (int i = 0; i < 101; i++)
        sci_press(s, SK_RIGHT);         /* past the π in the middle */
    sci_describe(s, text, sizeof text);
    expect(strlen(text) <= SCI_DESCRIBE_SHOWN && utf8_whole(text) &&
           strncmp(text, "\xE2\x80\xA6", 3) == 0 &&
           strcmp(text + strlen(text) - 3, "\xE2\x80\xA6") == 0,
           "a long expression: the caret in the middle, both sides cut, UTF-8 whole");
    sci_equals(s);
    sci_describe(s, text, sizeof text);
    char want[KC_NUM_TEXT_MAX + 8] = " = ";
    memcpy(want + 3, s->result_plain, strnlen(s->result_plain, KC_NUM_TEXT_MAX - 1) + 1);
    expect(s->phase == SP_RESULT && strlen(text) <= SCI_DESCRIBE_SHOWN && utf8_whole(text) &&
           strlen(text) > strlen(want) && strcmp(text + strlen(text) - strlen(want), want) == 0 &&
           strncmp(text, "\xE2\x80\xA6", 3) == 0,
           "a long expression's result: kept whole at the end");
    snprintf(longer, sizeof longer, "%s+1/0+%s", longx, longx);
    type_text(s, longer);
    sci_equals(s);
    sci_describe(s, text, sizeof text);
    expect(s->phase == SP_ERROR && strlen(text) <= SCI_DESCRIBE_SHOWN &&
           s->last.why != NULL && strstr(text, s->last.why) != NULL,
           "a long expression's error: its reason kept whole");
    sci_end(s);
}

int main(void)
{
    kc_math_init();
    consts_install();
    struct kc_env env;
    kc_env_init(&env);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        run_case(&env, &cases[i]);
    test_round_trip();
    test_editor();
    test_machine();
    test_stat();
    test_table();
    test_history_file();
    test_keys_k1263();
    kc_env_free(&env);
    kc_math_end();
    printf("kcalc engine: %zu cases, %d failed\n", sizeof cases / sizeof cases[0] + 6, failures);
    return failures == 0 ? 0 : 1;
}
