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
 *   kcalc_engine_test        prints one line per failure and the count
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "eval.h"
#include "numfmt.h"
#include "consts.h"
#include "expr.h"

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
    kc_env_free(&env);
    kc_math_end();
    printf("kcalc engine: %zu cases, %d failed\n", sizeof cases / sizeof cases[0] + 2, failures);
    return failures == 0 ? 0 : 1;
}
