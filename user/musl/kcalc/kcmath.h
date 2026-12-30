/*
 * kcmath.h - KCalculator's numbers: complex numbers with arbitrary
 * precision real and imaginary parts, on LibBF (docs/KCALCULATOR.md
 * section 5).
 *
 * WHY THIS LAYER
 * LibBF (Fabrice Bellard, MIT; tools/fetch_libbf.sh) gives correctly
 * rounded binary floating point at any precision: + - x / sqrt, exp, log,
 * pow, the trigonometric functions and their inverses. A calculator needs
 * more than that, and all of it with honest errors:
 *   - complex numbers (i, polar form, sqrt(-1) in CPLX mode) with the
 *     principal branches every textbook uses;
 *   - angles in degrees, radians or gradians, with the exact answers people
 *     expect (sin 180 deg is 0, not 1E-77; tan 90 deg is an error);
 *   - a result range (|x| < 1E10000) and an error, never NaN or infinity,
 *     when a result leaves it;
 *   - a reason for every refusal, in words (docs/AI.md 3.1: a clear refusal
 *     says which rule decided).
 *
 * PRECISION (the numbers the docs state)
 * Every value is held with KC_PREC (256) bits of mantissa, about 77
 * decimal digits. Each LibBF operation is correctly rounded to that (round
 * to nearest, ties to even); the formulas built here from several of them
 * (the complex functions, the angle conversions) work with KC_GUARD extra
 * bits and round once at the end. The display shows at most 20 significant
 * digits, so the last ~57 digits are a guard band that keeps chains of
 * operations exact in what is shown.
 *
 * Cancellation: when a sum or difference loses all but the last 16 bits of
 * its operands' precision (|a + b| < 2^-240 max(|a|, |b|)), it is taken as
 * exactly zero: that is noise from rounding, not a value (so sin(30 deg) -
 * 0.5 is 0). The same rule makes the smaller part of a complex number zero
 * when it is that far below the larger one (e^(i pi) is -1, not -1 + 1E-77
 * i), and decides comparisons (a = b when they differ by no more).
 *
 * THREADS AND MEMORY
 * One LibBF context for the program, set up by kc_math_init(); every
 * kc_num belongs to it. The calculator uses it from its one thread. LibBF
 * reports a failed allocation (BF_ST_MEM_ERROR), which comes back here as
 * KC_E_MEMORY: no allocation failure crashes the calculator.
 */
#ifndef KCALC_KCMATH_H
#define KCALC_KCMATH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "libbf.h"

#define KC_PREC   256                   /* mantissa bits of every value      */
#define KC_GUARD  32                    /* extra bits inside formulas        */
#define KC_SNAP_BITS (KC_PREC - 16)     /* cancellation rule (see above)     */
#define KC_DIGITS_MAX 20                /* significant digits shown, at most */

/* The largest magnitude a result may have: |x| < 1E10000 (and the smallest
 * one that isn't taken as zero: 1E-10000). Factorials stop at 3248! for
 * the same reason (3249! > 1E10000). */
#define KC_EXP10_LIMIT 10000
#define KC_FACT_MAX    3248

enum kc_err {
    KC_OK = 0,
    KC_E_SYNTAX,            /* the expression can't be read              */
    KC_E_MATH,              /* outside a function's domain               */
    KC_E_DIVZERO,           /* division by zero                          */
    KC_E_OVERFLOW,          /* |result| >= 1E10000                       */
    KC_E_NONREAL,           /* a complex result with CPLX off            */
    KC_E_ARGUMENT,          /* an argument of the wrong kind             */
    KC_E_MEMORY,            /* no memory for the numbers                 */
    KC_E_DEPTH,             /* nested too deeply                         */
    KC_E_TIME,              /* a computation took too many steps         */
    KC_E_NO_ROOT,           /* SOLVE found no root                       */
    KC_E_NOT_BUILT,         /* a feature this version refuses (debt row) */
    KC_E_COUNT
};

/* Angle units. */
enum kc_angle { KC_DEG, KC_RAD, KC_GRAD };

/* A complex number. A real number has im == 0 (a zero, never NaN). Every
 * kc_num is initialised (kc_num_init) before use and freed (kc_num_free)
 * after; a freed one may be initialised again. */
typedef struct {
    bf_t re, im;
} kc_num;

/* How an operation is worked out, and where it says why it refused. */
struct kc_math {
    enum kc_angle angle;
    bool complex_ok;            /* CPLX mode: real input may give complex  */
    const char *why;            /* the reason of the last refusal          */
    long work;                  /* loop rounds of the costly functions (n!,
                                   nCr, nPr, formula constants): the
                                   evaluator charges them to its step
                                   budget (eval.c, KC_WORK_PER_STEP)      */
};

/* Set up the one LibBF context. Call once, before anything else. */
void kc_math_init(void);
/* Give back LibBF's caches (the constants pi and log 2). */
void kc_math_end(void);
/* The context, for callers that need a bf_t of their own. */
bf_context_t *kc_bf(void);

void kc_num_init(kc_num *a);
void kc_num_free(kc_num *a);
enum kc_err kc_copy(kc_num *r, const kc_num *a);
void kc_zero(kc_num *r);
enum kc_err kc_set_si(kc_num *r, int64_t v);
/* A decimal literal ("12.5", "6.02e23"; ASCII digits, '.', 'e', a sign
 * after 'e') or, with radix 2, 8 or 16, a whole number in that base. */
enum kc_err kc_set_literal(kc_num *r, const char *text, int radix);
enum kc_err kc_set_double(kc_num *r, double v);

bool kc_is_real(const kc_num *a);
bool kc_is_zero(const kc_num *a);
/* Is the real number a whole number (within the cancellation rule)? If so
 * and out != NULL, the nearest whole number as int64 when it fits
 * (*fits tells). */
bool kc_is_int(const kc_num *a, int64_t *out, bool *fits);
/* The real part as a double (for the few uses that need one). */
double kc_to_double(const kc_num *a);

/* Round r to KC_PREC and apply the result rules (range, the cancellation
 * rule between the parts, no negative zero): for values made outside the
 * functions below (the calculus' sums). */
enum kc_err kc_normalize(struct kc_math *m, kc_num *r);

/* Arithmetic. r may be the same as a or b. All return KC_OK or an error
 * with m->why set. */
enum kc_err kc_add(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
enum kc_err kc_sub(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
enum kc_err kc_mul(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
enum kc_err kc_div(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
enum kc_err kc_neg(struct kc_math *m, kc_num *r, const kc_num *a);
enum kc_err kc_pow(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
/* The n-th root of x: real roots of negative numbers for odd n (also with
 * CPLX on, as on every calculator: cube root of -8 is -2). */
enum kc_err kc_root(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *x);
enum kc_err kc_sqrt(struct kc_math *m, kc_num *r, const kc_num *a);

enum kc_err kc_exp(struct kc_math *m, kc_num *r, const kc_num *a);
enum kc_err kc_ln(struct kc_math *m, kc_num *r, const kc_num *a);
enum kc_err kc_log10(struct kc_math *m, kc_num *r, const kc_num *a);
/* log base b of x. */
enum kc_err kc_logb(struct kc_math *m, kc_num *r, const kc_num *b, const kc_num *x);

enum kc_fn {
    KC_SIN, KC_COS, KC_TAN, KC_ASIN, KC_ACOS, KC_ATAN,
    KC_SINH, KC_COSH, KC_TANH, KC_ASINH, KC_ACOSH, KC_ATANH,
};
/* A trigonometric or hyperbolic function; angles in m->angle. */
enum kc_err kc_fn(struct kc_math *m, kc_num *r, enum kc_fn fn, const kc_num *a);

/* An angle given in `from` converted to m->angle (the ° ′ ″ r g marks). */
enum kc_err kc_angle_from(struct kc_math *m, kc_num *r, const kc_num *a, enum kc_angle from);
/* r∠θ: the complex number of magnitude r and angle θ (in m->angle). */
enum kc_err kc_polar(struct kc_math *m, kc_num *r, const kc_num *mag, const kc_num *angle);

enum kc_err kc_factorial(struct kc_math *m, kc_num *r, const kc_num *a);
enum kc_err kc_ncr(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *k);
enum kc_err kc_npr(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *k);
/* a mod b, with the sign of b (as floor division: -7 mod 3 = 2). */
enum kc_err kc_mod(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b);
enum kc_err kc_abs(struct kc_math *m, kc_num *r, const kc_num *a);

enum kc_part { KC_RE, KC_IM, KC_ARG, KC_CONJ, KC_FLOOR, KC_CEIL, KC_ROUND, KC_INT,
               KC_FRAC, KC_SIGN };
enum kc_err kc_part(struct kc_math *m, kc_num *r, enum kc_part part, const kc_num *a);
enum kc_err kc_gcd(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b, bool lcm);

/* Comparisons of real numbers: -1, 0, 1 in *out (equal within the
 * cancellation rule). Complex operands: KC_E_ARGUMENT. */
enum kc_err kc_compare(struct kc_math *m, const kc_num *a, const kc_num *b, int *out);

/* |a| as a real kc_num (also for the polar display). */
enum kc_err kc_magnitude(kc_num *r, const kc_num *a);
/* arg(a) in radians, (-pi, pi]. */
enum kc_err kc_arg_rad(kc_num *r, const kc_num *a);
/* An angle in radians converted to m->angle (and back). */
enum kc_err kc_rad_to_unit(enum kc_angle unit, kc_num *r, const kc_num *rad);

/* The rational number p/q closest to the real a, with q <= max_den, if a
 * equals it within the cancellation rule: true and p, q (q > 0, the
 * fraction in lowest terms). For fractions and recurring decimals. */
bool kc_rational(const kc_num *a, int64_t max_den, int64_t *p, int64_t *q);

/* The words for an error: "Math error", "Syntax error" ... */
const char *kc_err_title(enum kc_err e);

#endif
