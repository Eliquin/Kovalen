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
    if (done || s->table.count < 15 || s->table.count > 30 || s->table.why == NULL ||
        strstr(s->table.why, "too long") == NULL) {
        printf("kcalc engine FAILED: a slow TABLE: %d rows, %s\n", s->table.count,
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
    test_stat();
    test_table();
    kc_env_free(&env);
    kc_math_end();
    printf("kcalc engine: %zu cases, %d failed\n", sizeof cases / sizeof cases[0] + 4, failures);
    return failures == 0 ? 0 : 1;
}
