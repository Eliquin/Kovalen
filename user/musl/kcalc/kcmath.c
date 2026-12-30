/*
 * kcmath.c - KCalculator's complex numbers on LibBF: arithmetic, powers
 * and roots, logarithms, the trigonometric and hyperbolic functions with
 * angle units, factorials and the rest (kcmath.h says what and why).
 *
 * THE SHAPE OF EVERY FUNCTION
 *   1. work out the value in temporaries (so r may alias an operand), at
 *      KC_PREC for a single LibBF call (already correctly rounded) or at
 *      GP = KC_PREC + KC_GUARD inside a formula;
 *   2. collect LibBF's status bits: a memory error becomes KC_E_MEMORY;
 *   3. fix_result(): round to KC_PREC, apply the cancellation rule to the
 *      smaller part, refuse NaN, infinity and |x| >= 1E10000, flush
 *      |x| < 1E-10000 to zero, never keep a negative zero.
 * Refusals set m->why to a sentence a person (or an agent) can act on.
 *
 * BRANCHES (the principal values of ISO C's complex functions):
 *   sqrt, ln, z^w     cut along the negative real axis; arg in (-pi, pi]
 *   asin, acos        cuts along the real axis outside [-1, 1]
 *   atan              cuts along the imaginary axis outside [-i, i]
 *   asinh, acosh, atanh  likewise (asinh(z) = ln(z + sqrt(z^2 + 1)) ...)
 * On a cut the value is the one the formula gives (for a real argument,
 * the one with the +0 imaginary part taken literally).
 */
#include "kcmath.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define GP (KC_PREC + KC_GUARD)
#define RND BF_RNDN

static bf_context_t ctx;
static bool ready;
static bf_t limit_hi, limit_lo;         /* 1E10000 and 1E-10000            */

static void *bf_realloc_fn(void *opaque, void *ptr, size_t size)
{
    (void)opaque;
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, size);
}

void kc_math_init(void)
{
    if (ready)
        return;
    bf_context_init(&ctx, bf_realloc_fn, NULL);
    bf_init(&ctx, &limit_hi);
    bf_init(&ctx, &limit_lo);
    bf_set_ui(&limit_hi, 10);
    bf_set_ui(&limit_lo, 10);
    /* 10^10000 and 10^-10000 exactly rounded: the edges of the range */
    bf_t e, t10;
    bf_init(&ctx, &e);
    bf_init(&ctx, &t10);
    bf_set_si(&e, KC_EXP10_LIMIT);
    bf_set(&t10, &limit_hi);
    bf_pow(&limit_hi, &t10, &e, KC_PREC, RND);
    bf_set_si(&e, -KC_EXP10_LIMIT);
    bf_set(&t10, &limit_lo);
    bf_pow(&limit_lo, &t10, &e, KC_PREC, RND);
    bf_delete(&e);
    bf_delete(&t10);
    ready = true;
}

void kc_math_end(void)
{
    if (!ready)
        return;
    bf_delete(&limit_hi);
    bf_delete(&limit_lo);
    bf_context_end(&ctx);
    ready = false;
}

bf_context_t *kc_bf(void)
{
    return &ctx;
}

void kc_num_init(kc_num *a)
{
    bf_init(&ctx, &a->re);
    bf_init(&ctx, &a->im);
}

void kc_num_free(kc_num *a)
{
    bf_delete(&a->re);
    bf_delete(&a->im);
}

void kc_zero(kc_num *r)
{
    bf_set_zero(&r->re, 0);
    bf_set_zero(&r->im, 0);
}

static enum kc_err status_err(int st)
{
    return (st & BF_ST_MEM_ERROR) ? KC_E_MEMORY : KC_OK;
}

enum kc_err kc_copy(kc_num *r, const kc_num *a)
{
    if (r == a)
        return KC_OK;
    int st = bf_set(&r->re, &a->re);
    st |= bf_set(&r->im, &a->im);
    return status_err(st);
}

enum kc_err kc_set_si(kc_num *r, int64_t v)
{
    int st = bf_set_si(&r->re, v);
    bf_set_zero(&r->im, 0);
    return status_err(st);
}

enum kc_err kc_set_double(kc_num *r, double v)
{
    if (!isfinite(v))
        return KC_E_MATH;
    int st = bf_set_float64(&r->re, v);
    bf_set_zero(&r->im, 0);
    return status_err(st);
}

bool kc_is_real(const kc_num *a)
{
    return bf_is_zero(&a->im);
}

bool kc_is_zero(const kc_num *a)
{
    return bf_is_zero(&a->re) && bf_is_zero(&a->im);
}

double kc_to_double(const kc_num *a)
{
    double d = 0;
    bf_get_float64(&a->re, &d, RND);
    return d;
}

/* ------------------------------------------------------- the result -- */

/* |x| >= 1E10000: refused. 0 < |x| < 1E-10000: zero. */
static enum kc_err range_part(struct kc_math *m, bf_t *x)
{
    if (bf_is_nan(x)) {
        m->why = "The result is undefined.";
        return KC_E_MATH;
    }
    if (!bf_is_finite(x) || bf_cmpu(x, &limit_hi) >= 0) {
        m->why = "The result is too large: the calculator's range is below 1E10000.";
        return KC_E_OVERFLOW;
    }
    if (bf_is_zero(x))
        bf_set_zero(x, 0);                      /* never a negative zero */
    else if (bf_cmpu(x, &limit_lo) < 0)
        bf_set_zero(x, 0);
    return KC_OK;
}

/* Round to KC_PREC, the cancellation rule between the parts, the range. */
static enum kc_err fix_result(struct kc_math *m, kc_num *r, int st)
{
    if (st & BF_ST_MEM_ERROR) {
        m->why = "There is not enough memory for this calculation.";
        return KC_E_MEMORY;
    }
    st = bf_round(&r->re, KC_PREC, RND);
    st |= bf_round(&r->im, KC_PREC, RND);
    if (st & BF_ST_MEM_ERROR) {
        m->why = "There is not enough memory for this calculation.";
        return KC_E_MEMORY;
    }
    enum kc_err e = range_part(m, &r->re);
    if (e == KC_OK)
        e = range_part(m, &r->im);
    if (e != KC_OK)
        return e;
    if (!bf_is_zero(&r->re) && !bf_is_zero(&r->im)) {
        if (r->re.expn < r->im.expn - KC_SNAP_BITS)
            bf_set_zero(&r->re, 0);
        else if (r->im.expn < r->re.expn - KC_SNAP_BITS)
            bf_set_zero(&r->im, 0);
    }
    return KC_OK;
}

enum kc_err kc_normalize(struct kc_math *m, kc_num *r)
{
    return fix_result(m, r, 0);
}

/* A sum a + b (already in s) is cancellation noise: zero. */
static void snap_sum(bf_t *s, const bf_t *a, const bf_t *b)
{
    if (bf_is_zero(s) || !bf_is_finite(s))
        return;
    slimb_t big = BF_EXP_ZERO;
    if (!bf_is_zero(a) && bf_is_finite(a))
        big = a->expn;
    if (!bf_is_zero(b) && bf_is_finite(b) && b->expn > big)
        big = b->expn;
    if (big != BF_EXP_ZERO && s->expn < big - KC_SNAP_BITS)
        bf_set_zero(s, 0);
}

/* A temporary pair of real numbers, freed by its owner. */
#define TMP(name) bf_t name; bf_init(&ctx, &name)

/* x rounded to KC_SNAP_BITS: the last bits' rounding noise removed, for
 * the questions "is it whole?", "which side of a half?" (0.1 x 25 is 2.5). */
static int denoise(bf_t *r, const bf_t *x)
{
    int st = bf_set(r, x);
    if (bf_is_finite(r) && !bf_is_zero(r))
        st |= bf_round(r, KC_SNAP_BITS, BF_RNDN);
    return st;
}

bool kc_is_int(const kc_num *a, int64_t *out, bool *fits)
{
    if (fits != NULL)
        *fits = false;
    if (!bf_is_zero(&a->im) || !bf_is_finite(&a->re))
        return false;
    TMP(x);
    denoise(&x, &a->re);
    bool whole = bf_is_zero(&x) || bf_get_exp_min(&x) >= 0;
    if (whole && out != NULL) {
        int64_t v = 0;
        int st = bf_get_int64(&v, &x, 0);
        *out = v;
        if (fits != NULL)
            *fits = st == 0;
    }
    bf_delete(&x);
    return whole;
}

/* ------------------------------------------------------ literals -- */

enum kc_err kc_set_literal(kc_num *r, const char *text, int radix)
{
    const char *end = NULL;
    bf_flags_t flags = RND | BF_ATOF_NO_NAN_INF | BF_ATOF_NO_HEX;
    int st;
    if (radix == 10) {
        st = bf_atof(&r->re, text, &end, 10, KC_PREC, flags);
    } else if (radix == 2 || radix == 8 || radix == 16) {
        /* whole numbers only: exact (infinite precision), then checked */
        st = bf_atof(&r->re, text, &end, radix, BF_PREC_INF, flags);
    } else {
        return KC_E_SYNTAX;
    }
    bf_set_zero(&r->im, 0);
    if (st & BF_ST_MEM_ERROR)
        return KC_E_MEMORY;
    if (end == NULL || *end != '\0' || bf_is_nan(&r->re))
        return KC_E_SYNTAX;
    if (!bf_is_finite(&r->re) || bf_cmpu(&r->re, &limit_hi) >= 0)
        return KC_E_OVERFLOW;
    if (radix != 10 && bf_round(&r->re, KC_PREC, RND) & BF_ST_MEM_ERROR)
        return KC_E_MEMORY;
    if (!bf_is_zero(&r->re) && bf_cmpu(&r->re, &limit_lo) < 0)
        bf_set_zero(&r->re, 0);
    return KC_OK;
}

/* ---------------------------------------------------- arithmetic -- */

static enum kc_err add_sub(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b,
                           bool subtract)
{
    TMP(re);
    TMP(im);
    int st;
    if (subtract) {
        st = bf_sub(&re, &a->re, &b->re, KC_PREC, RND);
        st |= bf_sub(&im, &a->im, &b->im, KC_PREC, RND);
    } else {
        st = bf_add(&re, &a->re, &b->re, KC_PREC, RND);
        st |= bf_add(&im, &a->im, &b->im, KC_PREC, RND);
    }
    snap_sum(&re, &a->re, &b->re);
    snap_sum(&im, &a->im, &b->im);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

enum kc_err kc_add(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    return add_sub(m, r, a, b, false);
}

enum kc_err kc_sub(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    return add_sub(m, r, a, b, true);
}

enum kc_err kc_neg(struct kc_math *m, kc_num *r, const kc_num *a)
{
    enum kc_err e = kc_copy(r, a);
    if (e != KC_OK)
        return e;
    bf_neg(&r->re);
    bf_neg(&r->im);
    return fix_result(m, r, 0);
}

/* (a + bi)(c + di) into re, im at precision p (no snapping, no range). */
static int cmul_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, const bf_t *c,
                    const bf_t *d, limb_t p)
{
    if (bf_is_zero(b) && bf_is_zero(d)) {
        bf_set_zero(im, 0);
        return bf_mul(re, a, c, p, RND);
    }
    TMP(ac);
    TMP(bd);
    TMP(ad);
    TMP(bc);
    int st = bf_mul(&ac, a, c, p, RND);
    st |= bf_mul(&bd, b, d, p, RND);
    st |= bf_mul(&ad, a, d, p, RND);
    st |= bf_mul(&bc, b, c, p, RND);
    st |= bf_sub(re, &ac, &bd, p, RND);
    snap_sum(re, &ac, &bd);
    st |= bf_add(im, &ad, &bc, p, RND);
    snap_sum(im, &ad, &bc);
    bf_delete(&ac);
    bf_delete(&bd);
    bf_delete(&ad);
    bf_delete(&bc);
    return st;
}

enum kc_err kc_mul(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    TMP(re);
    TMP(im);
    int st = cmul_raw(&re, &im, &a->re, &a->im, &b->re, &b->im,
                      kc_is_real(a) && kc_is_real(b) ? KC_PREC : GP);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

/* (a + bi) / (c + di) at precision p; c + di must not be zero. */
static int cdiv_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, const bf_t *c,
                    const bf_t *d, limb_t p)
{
    if (bf_is_zero(d)) {
        int st = bf_div(re, a, c, p, RND);
        st |= bf_div(im, b, c, p, RND);
        return st;
    }
    TMP(den);
    TMP(t);
    TMP(nre);
    TMP(nim);
    /* ((ac + bd) + (bc - ad) i) / (c^2 + d^2) */
    int st = cmul_raw(&nre, &nim, a, b, c, d, p);   /* ac - bd, ad + bc */
    /* conj: a(c) - b(-d) = ac + bd; b c + a(-d) = bc - ad */
    TMP(nd);
    bf_set(&nd, d);
    bf_neg(&nd);
    st |= cmul_raw(&nre, &nim, a, b, c, &nd, p);
    st |= bf_mul(&den, c, c, p, RND);
    st |= bf_mul(&t, d, d, p, RND);
    st |= bf_add(&den, &den, &t, p, RND);
    st |= bf_div(re, &nre, &den, p, RND);
    st |= bf_div(im, &nim, &den, p, RND);
    bf_delete(&den);
    bf_delete(&t);
    bf_delete(&nre);
    bf_delete(&nim);
    bf_delete(&nd);
    return st;
}

enum kc_err kc_div(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    if (kc_is_zero(b)) {
        m->why = "Division by zero.";
        return KC_E_DIVZERO;
    }
    TMP(re);
    TMP(im);
    int st = cdiv_raw(&re, &im, &a->re, &a->im, &b->re, &b->im,
                      kc_is_real(b) ? KC_PREC : GP);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

/* --------------------------------------------- internal real tools -- */

static int const_pi(bf_t *r, limb_t p)
{
    return bf_const_pi(r, p, RND);
}

/* |a + bi| at precision p. */
/* x = sqrt(x): LibBF's bf_sqrt needs its result apart from its operand. */
static int sqrt_in_place(bf_t *x, limb_t p)
{
    bf_t t;
    bf_init(kc_bf(), &t);
    int st = bf_sqrt(&t, x, p, BF_RNDN);
    st |= bf_set(x, &t);
    bf_delete(&t);
    return st;
}

static int hypot_raw(bf_t *r, const bf_t *a, const bf_t *b, limb_t p)
{
    if (bf_is_zero(b)) {
        int st = bf_set(r, a);
        r->sign = 0;
        return st;
    }
    if (bf_is_zero(a)) {
        int st = bf_set(r, b);
        r->sign = 0;
        return st;
    }
    TMP(t);
    TMP(u);
    int st = bf_mul(&u, a, a, p + 8, RND);
    st |= bf_mul(&t, b, b, p + 8, RND);
    st |= bf_add(&u, &u, &t, p + 8, RND);
    st |= bf_sqrt(r, &u, p, RND);          /* bf_sqrt can't work in place */
    bf_delete(&t);
    bf_delete(&u);
    return st;
}

/* arg(a + bi) in radians, at precision p ((-pi, pi]). */
static int atan2_raw(bf_t *r, const bf_t *b, const bf_t *a, limb_t p)
{
    return bf_atan2(r, b, a, p, RND);
}

/* Complex exp at precision p. */
static int cexp_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, limb_t p)
{
    if (bf_is_zero(b)) {
        bf_set_zero(im, 0);
        return bf_exp(re, a, p, RND);
    }
    TMP(ea);
    TMP(c);
    TMP(s);
    int st = bf_exp(&ea, a, p, RND);
    st |= bf_cos(&c, b, p, RND);
    st |= bf_sin(&s, b, p, RND);
    st |= bf_mul(re, &ea, &c, p, RND);
    st |= bf_mul(im, &ea, &s, p, RND);
    bf_delete(&ea);
    bf_delete(&c);
    bf_delete(&s);
    return st;
}

/* Complex principal log at precision p; a + bi must not be zero. */
static int clog_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, limb_t p)
{
    TMP(mag);
    int st = hypot_raw(&mag, a, b, p + 8);
    st |= bf_log(re, &mag, p, RND);
    if (bf_is_zero(b) && !a->sign)
        bf_set_zero(im, 0);
    else
        st |= atan2_raw(im, b, a, p);
    bf_delete(&mag);
    return st;
}

/* Complex principal square root at precision p. */
static int csqrt_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, limb_t p)
{
    if (bf_is_zero(b)) {
        if (!a->sign) {
            bf_set_zero(im, 0);
            return bf_sqrt(re, a, p, RND);
        }
        TMP(t);
        bf_set(&t, a);
        t.sign = 0;
        bf_set_zero(re, 0);
        int st = bf_sqrt(im, &t, p, RND);
        bf_delete(&t);
        return st;
    }
    /* t = sqrt((|z| + |a|) / 2); a >= 0: t + b/(2t) i; a < 0: |b|/(2t) +
     * sign(b) t i - no cancellation in either */
    TMP(mag);
    TMP(t);
    TMP(absa);
    int st = hypot_raw(&mag, a, b, p + 8);
    bf_set(&absa, a);
    absa.sign = 0;
    st |= bf_add(&t, &mag, &absa, p + 8, RND);
    st |= bf_mul_2exp(&t, -1, p + 8, RND);
    st |= sqrt_in_place(&t, p + 8);
    TMP(q);
    st |= bf_set(&q, &t);
    st |= bf_mul_2exp(&q, 1, p + 8, RND);           /* 2t */
    if (!a->sign) {
        st |= bf_set(re, &t);
        st |= bf_div(im, b, &q, p, RND);
    } else {
        TMP(absb);
        bf_set(&absb, b);
        absb.sign = 0;
        st |= bf_div(re, &absb, &q, p, RND);
        st |= bf_set(im, &t);
        im->sign = b->sign;
        bf_delete(&absb);
    }
    bf_delete(&mag);
    bf_delete(&t);
    bf_delete(&absa);
    bf_delete(&q);
    return st;
}

/* ------------------------------------------------- powers, roots -- */

static enum kc_err nonreal(struct kc_math *m, const char *why)
{
    m->why = why;
    return KC_E_NONREAL;
}

enum kc_err kc_sqrt(struct kc_math *m, kc_num *r, const kc_num *a)
{
    if (kc_is_real(a) && a->re.sign && !bf_is_zero(&a->re) && !m->complex_ok)
        return nonreal(m, "The square root of a negative number is not real. "
                          "Turn on CPLX for the complex value.");
    TMP(re);
    TMP(im);
    int st = csqrt_raw(&re, &im, &a->re, &a->im, kc_is_real(a) ? KC_PREC : GP);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

/* z^n for a whole n, |n| <= 4096, by squaring (exact where the numbers
 * allow: (1 + i)^2 is 2i). */
static int cpow_int_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, int64_t n,
                        limb_t p)
{
    bool invert = n < 0;
    uint64_t e = invert ? (uint64_t)(-n) : (uint64_t)n;
    TMP(xr);
    TMP(xi);
    TMP(tr);
    TMP(ti);
    int st = bf_set(&xr, a);
    st |= bf_set(&xi, b);
    bf_set_ui(re, 1);
    bf_set_zero(im, 0);
    while (e != 0) {
        if (e & 1) {
            st |= cmul_raw(&tr, &ti, re, im, &xr, &xi, p);
            bf_move(re, &tr);
            bf_move(im, &ti);
            bf_init(&ctx, &tr);
            bf_init(&ctx, &ti);
        }
        e >>= 1;
        if (e != 0) {
            st |= cmul_raw(&tr, &ti, &xr, &xi, &xr, &xi, p);
            bf_move(&xr, &tr);
            bf_move(&xi, &ti);
            bf_init(&ctx, &tr);
            bf_init(&ctx, &ti);
        }
    }
    if (invert) {
        TMP(one);
        TMP(zero);
        bf_set_ui(&one, 1);
        st |= bf_set(&xr, re);
        st |= bf_set(&xi, im);
        st |= cdiv_raw(re, im, &one, &zero, &xr, &xi, p);
        bf_delete(&one);
        bf_delete(&zero);
    }
    bf_delete(&xr);
    bf_delete(&xi);
    bf_delete(&tr);
    bf_delete(&ti);
    return st;
}

/* Is the real number a fraction p/q with an odd q <= 999? (x^(1/3) of a
 * negative x is real: the cube root.) Sets *num_odd: p is odd. */
static bool odd_denominator(const kc_num *y, bool *num_odd)
{
    int64_t p, q;
    if (!kc_rational(y, 999, &p, &q) || (q & 1) == 0)
        return false;
    *num_odd = (p & 1) != 0;
    return true;
}

enum kc_err kc_pow(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    TMP(re);
    TMP(im);
    int st = 0;
    enum kc_err err = KC_OK;
    int64_t n = 0;
    bool fits = false;
    bool b_int = kc_is_int(b, &n, &fits);
    if (kc_is_zero(a)) {
        if (kc_is_zero(b)) {
            m->why = "0 to the power 0 is undefined.";
            err = KC_E_MATH;
        } else if (!kc_is_real(b) || bf_is_zero(&b->re)) {
            m->why = "0 to an imaginary power is undefined.";
            err = KC_E_MATH;
        } else if (b->re.sign) {
            m->why = "0 to a negative power is a division by zero.";
            err = KC_E_DIVZERO;
        }
        /* else 0: re and im are zero already */
    } else if (kc_is_real(a) && kc_is_real(b)) {
        if (!a->re.sign || b_int) {
            st = bf_pow(&re, &a->re, &b->re, KC_PREC, RND);
            if (st & BF_ST_OVERFLOW) {
                m->why = "The result is too large: the calculator's range is below 1E10000.";
                err = KC_E_OVERFLOW;
            }
        } else {
            bool num_odd = false;
            if (!m->complex_ok && odd_denominator(b, &num_odd)) {
                /* the real root: (-8)^(1/3) = -2, (-8)^(2/3) = 4 */
                TMP(abs_a);
                bf_set(&abs_a, &a->re);
                abs_a.sign = 0;
                st = bf_pow(&re, &abs_a, &b->re, KC_PREC, RND);
                if (num_odd)
                    bf_neg(&re);
                bf_delete(&abs_a);
            } else if (!m->complex_ok) {
                err = nonreal(m, "A negative number to a fractional power is not real. "
                                 "Turn on CPLX for the complex value.");
            } else {
                goto general;
            }
        }
    } else if (b_int && fits && n >= -4096 && n <= 4096) {
        st = cpow_int_raw(&re, &im, &a->re, &a->im, n, GP);
    } else {
general:;
        /* exp(b ln a) */
        TMP(lr);
        TMP(li);
        TMP(pr);
        TMP(pi);
        st = clog_raw(&lr, &li, &a->re, &a->im, GP + 32);
        st |= cmul_raw(&pr, &pi, &lr, &li, &b->re, &b->im, GP + 32);
        /* the magnitude's exponent first: e^x with x >= 23027 overflows */
        if (bf_is_finite(&pr) && pr.expn > 20) {
            if (!pr.sign) {
                m->why = "The result is too large: the calculator's range is below 1E10000.";
                err = KC_E_OVERFLOW;
            } else {
                bf_set_zero(&pr, 0);
                bf_set_zero(&pi, 0);
                bf_set_ui(&re, 0);              /* e^(-huge): zero */
            }
        }
        if (err == KC_OK && !(bf_is_finite(&pr) && pr.expn > 20))
            st |= cexp_raw(&re, &im, &pr, &pi, GP);
        bf_delete(&lr);
        bf_delete(&li);
        bf_delete(&pr);
        bf_delete(&pi);
    }
    if (err == KC_OK) {
        bf_move(&r->re, &re);
        bf_move(&r->im, &im);
        err = fix_result(m, r, st);
    } else {
        bf_delete(&re);
        bf_delete(&im);
    }
    return err;
}

enum kc_err kc_root(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *x)
{
    if (!kc_is_real(n)) {
        m->why = "The degree of a root must be a real number.";
        return KC_E_ARGUMENT;
    }
    if (bf_is_zero(&n->re)) {
        m->why = "A 0th root is undefined.";
        return KC_E_MATH;
    }
    int64_t k = 0;
    bool fits = false;
    if (kc_is_int(n, &k, &fits) && fits && k == 2)
        return kc_sqrt(m, r, x);
    kc_num inv, one;
    kc_num_init(&inv);
    kc_num_init(&one);
    kc_set_si(&one, 1);
    enum kc_err e = kc_div(m, &inv, &one, n);
    if (e == KC_OK) {
        if (kc_is_real(x) && x->re.sign && fits && (k & 1) != 0) {
            /* an odd root of a negative number: the real one */
            kc_num ax;
            kc_num_init(&ax);
            e = kc_neg(m, &ax, x);
            if (e == KC_OK)
                e = kc_pow(m, r, &ax, &inv);
            if (e == KC_OK)
                e = kc_neg(m, r, r);
            kc_num_free(&ax);
        } else {
            e = kc_pow(m, r, x, &inv);
            if (e == KC_E_NONREAL)
                m->why = "An even root of a negative number is not real. "
                         "Turn on CPLX for the complex value.";
        }
    }
    kc_num_free(&inv);
    kc_num_free(&one);
    return e;
}

/* ---------------------------------------------------- logarithms -- */

enum kc_err kc_exp(struct kc_math *m, kc_num *r, const kc_num *a)
{
    if (bf_is_finite(&a->re) && a->re.expn > 20) {
        if (!a->re.sign) {
            m->why = "The result is too large: the calculator's range is below 1E10000.";
            return KC_E_OVERFLOW;
        }
        kc_zero(r);                             /* e^(-x) for x > 2^20 */
        return KC_OK;
    }
    TMP(re);
    TMP(im);
    int st = cexp_raw(&re, &im, &a->re, &a->im, kc_is_real(a) ? KC_PREC : GP);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

enum kc_err kc_ln(struct kc_math *m, kc_num *r, const kc_num *a)
{
    if (kc_is_zero(a)) {
        m->why = "The logarithm of 0 is undefined (it tends to minus infinity).";
        return KC_E_MATH;
    }
    if (kc_is_real(a) && a->re.sign && !m->complex_ok)
        return nonreal(m, "The logarithm of a negative number is not real. "
                          "Turn on CPLX for the complex value.");
    TMP(re);
    TMP(im);
    int st;
    if (kc_is_real(a) && !a->re.sign) {
        st = bf_log(&re, &a->re, KC_PREC, RND);
    } else {
        st = clog_raw(&re, &im, &a->re, &a->im, GP);
    }
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

/* ln(a) / ln(base) with the base's checks. */
static enum kc_err log_base(struct kc_math *m, kc_num *r, const kc_num *base, const kc_num *x)
{
    kc_num lb, lx;
    kc_num_init(&lb);
    kc_num_init(&lx);
    enum kc_err e = kc_ln(m, &lx, x);
    if (e == KC_OK) {
        e = kc_ln(m, &lb, base);
        if (e == KC_E_MATH)
            m->why = "A logarithm's base must not be 0.";
        else if (e == KC_E_NONREAL)
            m->why = "A logarithm with a negative base is not real. "
                     "Turn on CPLX for the complex value.";
    }
    if (e == KC_OK && kc_is_zero(&lb)) {
        m->why = "A logarithm's base must not be 1.";
        e = KC_E_DIVZERO;
    }
    if (e == KC_OK)
        e = kc_div(m, r, &lx, &lb);
    kc_num_free(&lb);
    kc_num_free(&lx);
    return e;
}

enum kc_err kc_log10(struct kc_math *m, kc_num *r, const kc_num *a)
{
    kc_num ten;
    kc_num_init(&ten);
    kc_set_si(&ten, 10);
    enum kc_err e = log_base(m, r, &ten, a);
    kc_num_free(&ten);
    return e;
}

enum kc_err kc_logb(struct kc_math *m, kc_num *r, const kc_num *b, const kc_num *x)
{
    return log_base(m, r, b, x);
}

/* -------------------------------------------------------- angles -- */

/* A full turn in the unit: 360, 2 pi or 400. */
static int full_turn(bf_t *r, enum kc_angle unit, limb_t p)
{
    if (unit == KC_DEG)
        return bf_set_ui(r, 360);
    if (unit == KC_GRAD)
        return bf_set_ui(r, 400);
    int st = const_pi(r, p);
    st |= bf_mul_2exp(r, 1, p, RND);
    return st;
}

/* x (in `from`) times full(to) / full(from), at precision p. */
static int convert_raw(bf_t *r, const bf_t *x, enum kc_angle from, enum kc_angle to, limb_t p)
{
    if (from == to)
        return bf_set(r, x);
    TMP(f);
    TMP(t);
    int st = full_turn(&f, from, p + 8);
    st |= full_turn(&t, to, p + 8);
    st |= bf_mul(r, x, &t, p + 8, RND);
    st |= bf_div(r, r, &f, p, RND);
    bf_delete(&f);
    bf_delete(&t);
    return st;
}

enum kc_err kc_rad_to_unit(enum kc_angle unit, kc_num *r, const kc_num *rad)
{
    TMP(t);
    int st = convert_raw(&t, &rad->re, KC_RAD, unit, KC_PREC);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return status_err(st);
}

enum kc_err kc_angle_from(struct kc_math *m, kc_num *r, const kc_num *a, enum kc_angle from)
{
    if (!kc_is_real(a)) {
        m->why = "An angle mark needs a real number.";
        return KC_E_ARGUMENT;
    }
    TMP(t);
    int st = convert_raw(&t, &a->re, from, m->angle, KC_PREC);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return fix_result(m, r, st);
}

enum kc_err kc_magnitude(kc_num *r, const kc_num *a)
{
    TMP(t);
    int st = hypot_raw(&t, &a->re, &a->im, KC_PREC);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return status_err(st);
}

enum kc_err kc_arg_rad(kc_num *r, const kc_num *a)
{
    TMP(t);
    int st = atan2_raw(&t, &a->im, &a->re, KC_PREC);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return status_err(st);
}

/* --------------------------------------------- trigonometry, real -- */

/* sin, cos or tan of a real angle in `unit`, into r (precision KC_PREC).
 * Returns the status; *pole for tan at an odd multiple of 90 degrees. */
static int trig_real(bf_t *r, enum kc_fn fn, const bf_t *x, enum kc_angle unit, bool *pole)
{
    *pole = false;
    int st = 0;
    TMP(rad);
    if (unit != KC_RAD) {
        /* reduce exactly to [0, full turn): the remainder of an exact
         * division is exact, so the quarter turns are recognised */
        TMP(full);
        TMP(t);
        full_turn(&full, unit, KC_PREC);
        st |= bf_rem(&t, x, &full, KC_PREC + 64, RND, BF_RNDD);
        /* asin(1) in degrees is 90 within the cancellation rule: so is
         * the angle (tan(asin(1)) is the pole, as on paper) */
        TMP(clean);
        st |= denoise(&clean, &t);
        bf_move(&t, &clean);
        TMP(quarter);
        bf_set(&quarter, &full);
        bf_mul_2exp(&quarter, -2, KC_PREC, RND);
        TMP(qr);
        TMP(qq);
        st |= bf_divrem(&qq, &qr, &t, &quarter, KC_PREC, RND, BF_RNDZ);
        if (bf_is_zero(&qr)) {
            int64_t k = 0;
            bf_get_int64(&k, &qq, 0);
            k &= 3;
            static const int sin_q[4] = { 0, 1, 0, -1 };
            static const int cos_q[4] = { 1, 0, -1, 0 };
            if (fn == KC_SIN)
                bf_set_si(r, sin_q[k]);
            else if (fn == KC_COS)
                bf_set_si(r, cos_q[k]);
            else if ((k & 1) != 0)
                *pole = true;
            else
                bf_set_zero(r, 0);
            bf_delete(&full);
            bf_delete(&t);
            bf_delete(&quarter);
            bf_delete(&qr);
            bf_delete(&qq);
            bf_delete(&rad);
            return st;
        }
        st |= convert_raw(&rad, &t, unit, KC_RAD, GP);
        bf_delete(&full);
        bf_delete(&t);
        bf_delete(&quarter);
        bf_delete(&qr);
        bf_delete(&qq);
    } else {
        st |= bf_set(&rad, x);
    }
    if (fn == KC_SIN)
        st |= bf_sin(r, &rad, KC_PREC, RND);
    else if (fn == KC_COS)
        st |= bf_cos(r, &rad, KC_PREC, RND);
    else {
        /* tan's pole in RAD: cos is cancellation noise */
        TMP(c);
        st |= bf_cos(&c, &rad, GP, RND);
        slimb_t ref = (!bf_is_zero(&rad) && rad.expn > 1) ? rad.expn : 1;
        if (bf_is_zero(&c) || c.expn < ref - KC_SNAP_BITS) {
            *pole = true;
        } else {
            st |= bf_tan(r, &rad, KC_PREC, RND);
        }
        bf_delete(&c);
    }
    /* sin(pi), tan(pi), cos(pi/2): noise below the argument's last bits
     * (sin and tan are compared with |x|, cos with max(1, |x|)) */
    if (!*pole && !bf_is_zero(r) && bf_is_finite(r)) {
        slimb_t ref;
        if (fn == KC_COS)
            ref = (!bf_is_zero(&rad) && rad.expn > 1) ? rad.expn : 1;
        else
            ref = bf_is_zero(&rad) ? BF_EXP_ZERO : rad.expn;
        if (ref != BF_EXP_ZERO && r->expn < ref - KC_SNAP_BITS)
            bf_set_zero(r, 0);
    }
    bf_delete(&rad);
    return st;
}

/* -------------------------------------------- trigonometry, complex -- */

/* sin(a + bi) = sin a cosh b + i cos a sinh b;
 * cos(a + bi) = cos a cosh b - i sin a sinh b (radians, precision p). */
static int csincos_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, bool cosine, limb_t p)
{
    TMP(sa);
    TMP(ca);
    TMP(eb);
    TMP(emb);
    TMP(ch);
    TMP(sh);
    int st = bf_sin(&sa, a, p, RND);
    st |= bf_cos(&ca, a, p, RND);
    st |= bf_exp(&eb, b, p + 8, RND);
    TMP(nb);
    bf_set(&nb, b);
    bf_neg(&nb);
    st |= bf_exp(&emb, &nb, p + 8, RND);
    st |= bf_add(&ch, &eb, &emb, p + 8, RND);
    st |= bf_mul_2exp(&ch, -1, p + 8, RND);
    /* sinh b with enough bits for a small b (the difference cancels) */
    limb_t ps = p + 8 + ((!bf_is_zero(b) && b->expn < 0) ? (limb_t)(-b->expn) : 0);
    if (ps > 4 * p)
        ps = 4 * p;
    if (ps != p + 8) {
        st |= bf_exp(&eb, b, ps, RND);
        st |= bf_exp(&emb, &nb, ps, RND);
    }
    st |= bf_sub(&sh, &eb, &emb, ps, RND);
    st |= bf_mul_2exp(&sh, -1, p + 8, RND);
    if (!cosine) {
        st |= bf_mul(re, &sa, &ch, p, RND);
        st |= bf_mul(im, &ca, &sh, p, RND);
    } else {
        st |= bf_mul(re, &ca, &ch, p, RND);
        st |= bf_mul(im, &sa, &sh, p, RND);
        bf_neg(im);
    }
    bf_delete(&sa);
    bf_delete(&ca);
    bf_delete(&eb);
    bf_delete(&emb);
    bf_delete(&ch);
    bf_delete(&sh);
    bf_delete(&nb);
    return st;
}

/* ------------------------------------------- hyperbolic, real -- */

/* Below 2^-KC_PREC, sinh x = asinh x = tanh x = atanh x = x to far more
 * than KC_PREC bits (the next term is x^3 / 6). */
static bool tiny(const bf_t *x)
{
    return bf_is_zero(x) || x->expn < -(slimb_t)KC_PREC;
}

/* The precision that keeps a difference near 1 + x exact for small x. */
static limb_t small_prec(const bf_t *x)
{
    limb_t extra = (!bf_is_zero(x) && x->expn < 0) ? (limb_t)(-x->expn) : 0;
    return GP + extra;
}

static int sinh_real(bf_t *r, const bf_t *x)
{
    if (tiny(x))
        return bf_set(r, x);
    limb_t p = small_prec(x);
    TMP(e);
    TMP(em);
    TMP(nx);
    bf_set(&nx, x);
    bf_neg(&nx);
    int st = bf_exp(&e, x, p, RND);
    st |= bf_exp(&em, &nx, p, RND);
    st |= bf_sub(r, &e, &em, p, RND);
    st |= bf_mul_2exp(r, -1, KC_PREC, RND);
    bf_delete(&e);
    bf_delete(&em);
    bf_delete(&nx);
    return st;
}

static int cosh_real(bf_t *r, const bf_t *x)
{
    TMP(e);
    TMP(em);
    TMP(nx);
    bf_set(&nx, x);
    bf_neg(&nx);
    int st = bf_exp(&e, x, GP, RND);
    st |= bf_exp(&em, &nx, GP, RND);
    st |= bf_add(r, &e, &em, GP, RND);
    st |= bf_mul_2exp(r, -1, KC_PREC, RND);
    bf_delete(&e);
    bf_delete(&em);
    bf_delete(&nx);
    return st;
}

static int tanh_real(bf_t *r, const bf_t *x)
{
    if (tiny(x))
        return bf_set(r, x);
    /* |x| > 100: tanh is +-1 to far more than KC_PREC bits */
    if (x->expn > 7) {
        bf_set_si(r, x->sign ? -1 : 1);
        return 0;
    }
    TMP(s);
    TMP(c);
    int st = sinh_real(&s, x);
    st |= cosh_real(&c, x);
    st |= bf_div(r, &s, &c, KC_PREC, RND);
    bf_delete(&s);
    bf_delete(&c);
    return st;
}

/* asinh x = sign(x) ln(|x| + sqrt(x^2 + 1)) (no cancellation for x < 0). */
static int asinh_real(bf_t *r, const bf_t *x)
{
    if (tiny(x))
        return bf_set(r, x);
    limb_t p = small_prec(x);
    TMP(ax);
    TMP(t);
    bf_set(&ax, x);
    ax.sign = 0;
    int st = bf_mul(&t, &ax, &ax, p, RND);
    st |= bf_add_si(&t, &t, 1, p, RND);
    st |= sqrt_in_place(&t, p);
    st |= bf_add(&t, &t, &ax, p, RND);
    st |= bf_log(r, &t, KC_PREC, RND);
    r->sign = x->sign;
    bf_delete(&ax);
    bf_delete(&t);
    return st;
}

/* acosh x = ln(x + sqrt(x^2 - 1)), x >= 1. */
static int acosh_real(bf_t *r, const bf_t *x)
{
    TMP(t);
    int st = bf_mul(&t, x, x, GP + 64, RND);
    st |= bf_add_si(&t, &t, -1, GP + 64, RND);
    st |= sqrt_in_place(&t, GP);
    st |= bf_add(&t, &t, x, GP, RND);
    st |= bf_log(r, &t, KC_PREC, RND);
    bf_delete(&t);
    return st;
}

/* atanh x = ln((1 + x) / (1 - x)) / 2, |x| < 1. */
static int atanh_real(bf_t *r, const bf_t *x)
{
    if (tiny(x))
        return bf_set(r, x);
    limb_t p = small_prec(x);
    TMP(a);
    TMP(b);
    int st = bf_add_si(&a, x, 1, p, RND);
    TMP(nx);
    bf_set(&nx, x);
    bf_neg(&nx);
    st |= bf_add_si(&b, &nx, 1, p, RND);
    st |= bf_div(&a, &a, &b, p, RND);
    st |= bf_log(r, &a, KC_PREC + 8, RND);
    st |= bf_mul_2exp(r, -1, KC_PREC, RND);
    bf_delete(&a);
    bf_delete(&b);
    bf_delete(&nx);
    return st;
}

/* ------------------------------------------ inverse functions, complex -- */

/* -i * (complex) = (im, -re). */
static void times_minus_i(bf_t *re, bf_t *im)
{
    bf_t t = *re;
    *re = *im;
    *im = t;
    bf_neg(im);
}

/* i * (complex) = (-im, re). */
static void times_i(bf_t *re, bf_t *im)
{
    bf_t t = *re;
    *re = *im;
    *im = t;
    bf_neg(re);
}

/* asin z = -i ln(iz + sqrt(1 - z^2)). */
static int casin_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, limb_t p)
{
    TMP(zr);
    TMP(zi);
    TMP(sr);
    TMP(si);
    int st = cmul_raw(&zr, &zi, a, b, a, b, p + 16);     /* z^2 */
    bf_neg(&zr);
    bf_neg(&zi);
    st |= bf_add_si(&zr, &zr, 1, p + 16, RND);           /* 1 - z^2 */
    st |= csqrt_raw(&sr, &si, &zr, &zi, p + 16);
    /* iz = (-b, a) */
    st |= bf_sub(&sr, &sr, b, p + 16, RND);
    st |= bf_add(&si, &si, a, p + 16, RND);
    st |= clog_raw(re, im, &sr, &si, p);
    times_minus_i(re, im);
    bf_delete(&zr);
    bf_delete(&zi);
    bf_delete(&sr);
    bf_delete(&si);
    return st;
}

/* atan z = (i/2) (ln(1 - iz) - ln(1 + iz)); z = +-i is a pole. */
static int catan_raw(bf_t *re, bf_t *im, const bf_t *a, const bf_t *b, limb_t p)
{
    /* iz = (-b, a); 1 - iz = (1 + b, -a); 1 + iz = (1 - b, a) */
    TMP(ur);
    TMP(ui);
    TMP(vr);
    TMP(vi);
    TMP(l1r);
    TMP(l1i);
    TMP(l2r);
    TMP(l2i);
    int st = bf_add_si(&ur, b, 1, p + 16, RND);
    bf_set(&ui, a);
    bf_neg(&ui);
    TMP(nb);
    bf_set(&nb, b);
    bf_neg(&nb);
    st |= bf_add_si(&vr, &nb, 1, p + 16, RND);
    bf_set(&vi, a);
    st |= clog_raw(&l1r, &l1i, &ur, &ui, p + 8);
    st |= clog_raw(&l2r, &l2i, &vr, &vi, p + 8);
    st |= bf_sub(re, &l1r, &l2r, p + 8, RND);
    st |= bf_sub(im, &l1i, &l2i, p + 8, RND);
    times_i(re, im);
    st |= bf_mul_2exp(re, -1, p, RND);
    st |= bf_mul_2exp(im, -1, p, RND);
    bf_delete(&ur);
    bf_delete(&ui);
    bf_delete(&vr);
    bf_delete(&vi);
    bf_delete(&l1r);
    bf_delete(&l1i);
    bf_delete(&l2r);
    bf_delete(&l2i);
    bf_delete(&nb);
    return st;
}

/* ------------------------------------------------- kc_fn itself -- */

static enum kc_err need_rad(struct kc_math *m)
{
    m->why = "A trigonometric function of a complex number works in RAD only: "
             "switch the angle unit to RAD.";
    return KC_E_ARGUMENT;
}

/* An angle so large that its last bit is worth more than 2^-66 (about
 * 1E-20) of a radian, degree or gradian: |x| beyond 2^190, about 1.5E57.
 * Its sine has fewer correct digits than the display shows, and past
 * 2^256 none at all (the stored number is a rounding of what was typed:
 * sin(1E100) was "0", and sin(1E9999°) gave -0.788 where the true
 * 280° gives -0.985). Refused, as a calculator refuses a too-large angle. */
#define KC_ANGLE_MAX_EXP (KC_PREC - 66)
static bool angle_too_large(struct kc_math *m, const bf_t *x)
{
    if (!bf_is_finite(x) || bf_is_zero(x) || x->expn <= KC_ANGLE_MAX_EXP)
        return false;
    m->why = "The angle is too large: beyond about 1E57, its 256 bits hold too few of its "
             "digits for a sine, cosine or tangent.";
    return true;
}

enum kc_err kc_fn(struct kc_math *m, kc_num *r, enum kc_fn fn, const kc_num *a)
{
    TMP(re);
    TMP(im);
    int st = 0;
    enum kc_err err = KC_OK;
    bool real = kc_is_real(a);
    const bf_t *x = &a->re;
    switch (fn) {
    case KC_SIN:
    case KC_COS:
    case KC_TAN:
        if (angle_too_large(m, x)) {
            err = KC_E_ARGUMENT;
        } else if (real) {
            bool pole = false;
            st = trig_real(&re, fn, x, m->angle, &pole);
            if (pole) {
                m->why = "tan is undefined at an odd multiple of 90 degrees "
                         "(pi/2 radians, 100 gradians).";
                err = KC_E_MATH;
            }
        } else if (m->angle != KC_RAD) {
            err = need_rad(m);
        } else if (fn != KC_TAN) {
            st = csincos_raw(&re, &im, &a->re, &a->im, fn == KC_COS, GP);
        } else {
            TMP(sr);
            TMP(si);
            TMP(cr);
            TMP(ci);
            st = csincos_raw(&sr, &si, &a->re, &a->im, false, GP + 16);
            st |= csincos_raw(&cr, &ci, &a->re, &a->im, true, GP + 16);
            if (bf_is_zero(&cr) && bf_is_zero(&ci)) {
                m->why = "tan is undefined here (a pole).";
                err = KC_E_MATH;
            } else {
                st |= cdiv_raw(&re, &im, &sr, &si, &cr, &ci, GP);
            }
            bf_delete(&sr);
            bf_delete(&si);
            bf_delete(&cr);
            bf_delete(&ci);
        }
        break;
    case KC_ASIN:
    case KC_ACOS: {
        bool inside = false;
        if (real) {
            TMP(one);
            bf_set_ui(&one, 1);
            inside = bf_cmpu(x, &one) <= 0;
            bf_delete(&one);
        }
        if (inside) {
            st = fn == KC_ASIN ? bf_asin(&re, x, GP, RND) : bf_acos(&re, x, GP, RND);
            st |= convert_raw(&re, &re, KC_RAD, m->angle, KC_PREC);
        } else if (real && !m->complex_ok) {
            err = nonreal(m, fn == KC_ASIN
                ? "asin(x) is real only for -1 <= x <= 1. Turn on CPLX for the complex value."
                : "acos(x) is real only for -1 <= x <= 1. Turn on CPLX for the complex value.");
        } else if (m->angle != KC_RAD) {
            err = need_rad(m);
        } else {
            st = casin_raw(&re, &im, &a->re, &a->im, GP);
            if (fn == KC_ACOS) {
                /* acos z = pi/2 - asin z */
                TMP(h);
                st |= const_pi(&h, GP);
                st |= bf_mul_2exp(&h, -1, GP, RND);
                st |= bf_sub(&re, &h, &re, GP, RND);
                bf_neg(&im);
                bf_delete(&h);
            }
        }
        break;
    }
    case KC_ATAN:
        if (real) {
            st = bf_atan(&re, x, GP, RND);
            st |= convert_raw(&re, &re, KC_RAD, m->angle, KC_PREC);
        } else if (m->angle != KC_RAD) {
            err = need_rad(m);
        } else if (bf_is_zero(&a->re)) {
            TMP(one);
            bf_set_ui(&one, 1);
            if (bf_cmpu(&a->im, &one) == 0) {
                m->why = "atan is infinite at i and -i.";
                err = KC_E_MATH;
            } else {
                st = catan_raw(&re, &im, &a->re, &a->im, GP);
            }
            bf_delete(&one);
        } else {
            st = catan_raw(&re, &im, &a->re, &a->im, GP);
        }
        break;
    case KC_SINH:
    case KC_COSH:
    case KC_TANH:
        if (real) {
            if (fn != KC_TANH && x->expn > 15 && bf_is_finite(x)) {
                m->why = "The result is too large: the calculator's range is below 1E10000.";
                err = KC_E_OVERFLOW;
            } else {
                st = fn == KC_SINH ? sinh_real(&re, x) : fn == KC_COSH ? cosh_real(&re, x)
                                                                    : tanh_real(&re, x);
            }
        } else {
            /* sinh z = -i sin(iz); cosh z = cos(iz); tanh z = -i tan(iz),
             * iz = (-b, a); the angle unit plays no part */
            TMP(zr);
            TMP(zi);
            bf_set(&zr, &a->im);
            bf_neg(&zr);
            bf_set(&zi, &a->re);
            if (fn == KC_COSH) {
                st = csincos_raw(&re, &im, &zr, &zi, true, GP);
            } else if (fn == KC_SINH) {
                st = csincos_raw(&re, &im, &zr, &zi, false, GP);
                times_minus_i(&re, &im);
            } else {
                TMP(sr);
                TMP(si);
                TMP(cr);
                TMP(ci);
                st = csincos_raw(&sr, &si, &zr, &zi, false, GP + 16);
                st |= csincos_raw(&cr, &ci, &zr, &zi, true, GP + 16);
                if (bf_is_zero(&cr) && bf_is_zero(&ci)) {
                    m->why = "tanh is undefined here (a pole).";
                    err = KC_E_MATH;
                } else {
                    st |= cdiv_raw(&re, &im, &sr, &si, &cr, &ci, GP);
                    times_minus_i(&re, &im);
                }
                bf_delete(&sr);
                bf_delete(&si);
                bf_delete(&cr);
                bf_delete(&ci);
            }
            bf_delete(&zr);
            bf_delete(&zi);
        }
        break;
    case KC_ASINH:
        if (real) {
            st = asinh_real(&re, x);
        } else {
            /* asinh z = -i asin(iz) */
            TMP(zr);
            TMP(zi);
            bf_set(&zr, &a->im);
            bf_neg(&zr);
            bf_set(&zi, &a->re);
            st = casin_raw(&re, &im, &zr, &zi, GP);
            times_minus_i(&re, &im);
            /* -i asin(iz) = -i (u + vi) = v - ui: times_minus_i did that on
             * the asin's value; asinh = that */
            bf_delete(&zr);
            bf_delete(&zi);
        }
        break;
    case KC_ACOSH: {
        bool ok = false;
        if (real) {
            TMP(one);
            bf_set_ui(&one, 1);
            ok = bf_cmp(x, &one) >= 0;
            bf_delete(&one);
        }
        if (ok) {
            st = acosh_real(&re, x);
        } else if (real && !m->complex_ok) {
            err = nonreal(m, "acosh(x) is real only for x >= 1. "
                             "Turn on CPLX for the complex value.");
        } else {
            /* acosh z = ln(z + sqrt(z + 1) sqrt(z - 1)) */
            TMP(pr);
            TMP(pi);
            TMP(qr);
            TMP(qi);
            TMP(sr);
            TMP(si);
            TMP(tr);
            TMP(ti);
            st = bf_add_si(&pr, &a->re, 1, GP + 16, RND);
            bf_set(&pi, &a->im);
            st |= bf_add_si(&qr, &a->re, -1, GP + 16, RND);
            bf_set(&qi, &a->im);
            st |= csqrt_raw(&sr, &si, &pr, &pi, GP + 16);
            st |= csqrt_raw(&tr, &ti, &qr, &qi, GP + 16);
            st |= cmul_raw(&pr, &pi, &sr, &si, &tr, &ti, GP + 16);
            st |= bf_add(&pr, &pr, &a->re, GP + 16, RND);
            st |= bf_add(&pi, &pi, &a->im, GP + 16, RND);
            st |= clog_raw(&re, &im, &pr, &pi, GP);
            bf_delete(&pr);
            bf_delete(&pi);
            bf_delete(&qr);
            bf_delete(&qi);
            bf_delete(&sr);
            bf_delete(&si);
            bf_delete(&tr);
            bf_delete(&ti);
        }
        break;
    }
    case KC_ATANH: {
        int c = 2;
        if (real) {
            TMP(one);
            bf_set_ui(&one, 1);
            c = bf_cmpu(x, &one);
            bf_delete(&one);
        }
        if (real && c < 0) {
            st = atanh_real(&re, x);
        } else if (real && c == 0) {
            m->why = "atanh is infinite at 1 and -1.";
            err = KC_E_MATH;
        } else if (real && !m->complex_ok) {
            err = nonreal(m, "atanh(x) is real only for -1 < x < 1. "
                             "Turn on CPLX for the complex value.");
        } else {
            /* atanh z = -i atan(iz) */
            TMP(zr);
            TMP(zi);
            bf_set(&zr, &a->im);
            bf_neg(&zr);
            bf_set(&zi, &a->re);
            st = catan_raw(&re, &im, &zr, &zi, GP);
            times_minus_i(&re, &im);
            bf_delete(&zr);
            bf_delete(&zi);
        }
        break;
    }
    }
    if (err == KC_OK) {
        bf_move(&r->re, &re);
        bf_move(&r->im, &im);
        err = fix_result(m, r, st);
    } else {
        bf_delete(&re);
        bf_delete(&im);
    }
    return err;
}

enum kc_err kc_polar(struct kc_math *m, kc_num *r, const kc_num *mag, const kc_num *angle)
{
    if (!kc_is_real(mag) || !kc_is_real(angle)) {
        m->why = "r∠θ needs a real magnitude and a real angle.";
        return KC_E_ARGUMENT;
    }
    if (angle_too_large(m, &angle->re))
        return KC_E_ARGUMENT;
    bool pole = false;
    TMP(c);
    TMP(s);
    int st = trig_real(&c, KC_COS, &angle->re, m->angle, &pole);
    st |= trig_real(&s, KC_SIN, &angle->re, m->angle, &pole);
    TMP(re);
    TMP(im);
    st |= bf_mul(&re, &mag->re, &c, KC_PREC, RND);
    st |= bf_mul(&im, &mag->re, &s, KC_PREC, RND);
    bf_delete(&c);
    bf_delete(&s);
    bf_move(&r->re, &re);
    bf_move(&r->im, &im);
    return fix_result(m, r, st);
}

/* ------------------------------------------ whole-number functions -- */

/* A whole number argument in [lo, hi], or a refusal with `why`. */
static enum kc_err whole_arg(struct kc_math *m, const kc_num *a, int64_t lo, int64_t hi,
                             int64_t *out, const char *why)
{
    bool fits = false;
    if (!kc_is_int(a, out, &fits) || !fits || *out < lo || *out > hi) {
        m->why = why;
        return KC_E_MATH;
    }
    return KC_OK;
}

static bool past_limit(const bf_t *x)
{
    return bf_is_finite(x) && bf_cmpu(x, &limit_hi) >= 0;
}

enum kc_err kc_factorial(struct kc_math *m, kc_num *r, const kc_num *a)
{
    int64_t n = 0;
    bool fits = false;
    if (kc_is_int(a, &n, &fits) && !a->re.sign && (!fits || n > KC_FACT_MAX)) {
        m->why = "n! for n above 3248 is beyond the calculator's range (1E10000).";
        return KC_E_OVERFLOW;
    }
    enum kc_err e = whole_arg(m, a, 0, KC_FACT_MAX, &n,
                              "n! needs a whole number from 0 to 3248.");
    if (e != KC_OK)
        return e;
    TMP(p);
    int st = bf_set_ui(&p, 1);
    for (int64_t i = 2; i <= n; i++)
        st |= bf_mul_ui(&p, &p, (uint64_t)i, KC_PREC, RND);
    m->work += n;
    bf_move(&r->re, &p);
    bf_set_zero(&r->im, 0);
    return fix_result(m, r, st);
}

#define COMB_MAX 1000000000000000LL         /* n of nCr and nPr: up to 1E15 */

static enum kc_err comb(struct kc_math *m, kc_num *r, const kc_num *nn, const kc_num *kk,
                        bool choose)
{
    int64_t n = 0, k = 0;
    const char *why = choose ? "nCr needs whole numbers with 0 <= r <= n <= 1E15."
                             : "nPr needs whole numbers with 0 <= r <= n <= 1E15.";
    enum kc_err e = whole_arg(m, nn, 0, COMB_MAX, &n, why);
    if (e == KC_OK)
        e = whole_arg(m, kk, 0, COMB_MAX, &k, why);
    if (e == KC_OK && k > n) {
        m->why = why;
        e = KC_E_MATH;
    }
    if (e != KC_OK)
        return e;
    if (choose && k > n - k)
        k = n - k;
    /* the running product stays below the final value (nCr: each step is
     * a binomial number itself), so passing the limit is an overflow and
     * the loop ends within ~17000 steps */
    TMP(p);
    int st = bf_set_ui(&p, 1);
    for (int64_t i = 1; i <= k; i++) {
        m->work += choose ? 2 : 1;
        st |= bf_mul_ui(&p, &p, (uint64_t)(n - k + i), KC_PREC + 32, RND);
        if (choose) {
            TMP(d);
            bf_set_ui(&d, (uint64_t)i);
            st |= bf_div(&p, &p, &d, KC_PREC + 32, RND);
            bf_delete(&d);
        }
        if ((st & BF_ST_MEM_ERROR) || past_limit(&p))
            break;
    }
    if (!(st & BF_ST_MEM_ERROR) && past_limit(&p)) {
        bf_delete(&p);
        m->why = "The result is too large: the calculator's range is below 1E10000.";
        return KC_E_OVERFLOW;
    }
    /* a whole number: the division's rounding taken out */
    if (p.expn <= (slimb_t)KC_PREC)
        st |= bf_rint(&p, BF_RNDN);
    bf_move(&r->re, &p);
    bf_set_zero(&r->im, 0);
    return fix_result(m, r, st);
}

enum kc_err kc_ncr(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *k)
{
    return comb(m, r, n, k, true);
}

enum kc_err kc_npr(struct kc_math *m, kc_num *r, const kc_num *n, const kc_num *k)
{
    return comb(m, r, n, k, false);
}

enum kc_err kc_mod(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b)
{
    if (!kc_is_real(a) || !kc_is_real(b)) {
        m->why = "mod works on real numbers.";
        return KC_E_ARGUMENT;
    }
    if (bf_is_zero(&b->re)) {
        m->why = "mod 0 is a division by zero.";
        return KC_E_DIVZERO;
    }
    /* as with a large angle: when a's last bit is worth more than 2^-66
     * of b, the remainder has fewer digits than are shown (1E9999 mod 7
     * gave 3, where 10^9999 mod 7 is 6) */
    if (bf_is_finite(&a->re) && !bf_is_zero(&a->re) && bf_is_finite(&b->re) &&
        a->re.expn - b->re.expn > (slimb_t)KC_ANGLE_MAX_EXP) {
        m->why = "The number is too large for this mod: a mod b needs a below about "
                 "1E57 times b, so its 256 bits keep the remainder's digits.";
        return KC_E_ARGUMENT;
    }
    TMP(x);
    TMP(y);
    int st = denoise(&x, &a->re);
    st |= denoise(&y, &b->re);
    TMP(t);
    st |= bf_rem(&t, &x, &y, KC_PREC, RND, BF_RNDD);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    bf_delete(&x);
    bf_delete(&y);
    return fix_result(m, r, st);
}

enum kc_err kc_abs(struct kc_math *m, kc_num *r, const kc_num *a)
{
    TMP(t);
    int st = hypot_raw(&t, &a->re, &a->im, KC_PREC);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return fix_result(m, r, st);
}

enum kc_err kc_part(struct kc_math *m, kc_num *r, enum kc_part part, const kc_num *a)
{
    TMP(re);
    TMP(im);
    int st = 0;
    enum kc_err err = KC_OK;
    switch (part) {
    case KC_RE:
        st = bf_set(&re, &a->re);
        break;
    case KC_IM:
        st = bf_set(&re, &a->im);
        break;
    case KC_CONJ:
        st = bf_set(&re, &a->re);
        st |= bf_set(&im, &a->im);
        bf_neg(&im);
        break;
    case KC_ARG:
        if (kc_is_zero(a)) {
            m->why = "The argument (angle) of 0 is undefined.";
            err = KC_E_MATH;
        } else {
            st = atan2_raw(&re, &a->im, &a->re, GP);
            st |= convert_raw(&re, &re, KC_RAD, m->angle, KC_PREC);
        }
        break;
    case KC_SIGN:
        if (kc_is_zero(a)) {
            /* sign(0) = 0 */
        } else if (kc_is_real(a)) {
            bf_set_si(&re, a->re.sign ? -1 : 1);
        } else {
            TMP(mag);
            st = hypot_raw(&mag, &a->re, &a->im, GP);
            st |= bf_div(&re, &a->re, &mag, KC_PREC, RND);
            st |= bf_div(&im, &a->im, &mag, KC_PREC, RND);
            bf_delete(&mag);
        }
        break;
    case KC_FLOOR:
    case KC_CEIL:
    case KC_ROUND:
    case KC_INT:
    case KC_FRAC: {
        if (!kc_is_real(a)) {
            m->why = "Rounding works on real numbers: use Re( ) or Im( ) first.";
            err = KC_E_ARGUMENT;
            break;
        }
        st = denoise(&re, &a->re);
        TMP(whole);
        st |= bf_set(&whole, &re);
        int mode = part == KC_FLOOR ? BF_RNDD : part == KC_CEIL ? BF_RNDU
                 : part == KC_ROUND ? BF_RNDNA : BF_RNDZ;
        st |= bf_rint(&whole, mode);
        if (part == KC_FRAC)
            st |= bf_sub(&re, &re, &whole, KC_PREC, RND);
        else
            st |= bf_set(&re, &whole);
        bf_delete(&whole);
        break;
    }
    }
    if (err == KC_OK) {
        bf_move(&r->re, &re);
        bf_move(&r->im, &im);
        err = fix_result(m, r, st);
    } else {
        bf_delete(&re);
        bf_delete(&im);
    }
    return err;
}

static uint64_t gcd_u64(uint64_t a, uint64_t b)
{
    while (b != 0) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

enum kc_err kc_gcd(struct kc_math *m, kc_num *r, const kc_num *a, const kc_num *b, bool lcm)
{
    int64_t x = 0, y = 0;
    const char *why = lcm ? "lcm works on whole numbers up to 9 223 372 036 854 775 807."
                          : "gcd works on whole numbers up to 9 223 372 036 854 775 807.";
    enum kc_err e = whole_arg(m, a, -INT64_MAX, INT64_MAX, &x, why);
    if (e == KC_OK)
        e = whole_arg(m, b, -INT64_MAX, INT64_MAX, &y, why);
    if (e != KC_OK)
        return e;
    uint64_t ux = x < 0 ? (uint64_t)(-x) : (uint64_t)x;
    uint64_t uy = y < 0 ? (uint64_t)(-y) : (uint64_t)y;
    uint64_t g = gcd_u64(ux, uy);
    if (!lcm) {
        TMP(t);
        int st = bf_set_ui(&t, g);
        bf_move(&r->re, &t);
        bf_set_zero(&r->im, 0);
        return fix_result(m, r, st);
    }
    if (ux == 0 || uy == 0)
        return kc_set_si(r, 0);
    /* lcm = x / g * y: exact in LibBF (whole numbers, infinite precision) */
    TMP(t);
    TMP(u);
    int st = bf_set_ui(&t, ux / g);
    st |= bf_set_ui(&u, uy);
    st |= bf_mul(&t, &t, &u, BF_PREC_INF, BF_RNDZ);
    bf_delete(&u);
    bf_move(&r->re, &t);
    bf_set_zero(&r->im, 0);
    return fix_result(m, r, st);
}

enum kc_err kc_compare(struct kc_math *m, const kc_num *a, const kc_num *b, int *out)
{
    if (!kc_is_real(a) || !kc_is_real(b)) {
        m->why = "Only real numbers can be compared.";
        return KC_E_ARGUMENT;
    }
    TMP(d);
    int st = bf_sub(&d, &a->re, &b->re, KC_PREC, RND);
    snap_sum(&d, &a->re, &b->re);
    *out = bf_is_zero(&d) ? 0 : d.sign ? -1 : 1;
    bf_delete(&d);
    if (st & BF_ST_MEM_ERROR) {
        m->why = "There is not enough memory for this calculation.";
        return KC_E_MEMORY;
    }
    return KC_OK;
}

/* ------------------------------------------------------ fractions -- */

bool kc_rational(const kc_num *a, int64_t max_den, int64_t *p_out, int64_t *q_out)
{
    if (!kc_is_real(a) || !bf_is_finite(&a->re) || max_den < 1)
        return false;
    if (bf_is_zero(&a->re)) {
        *p_out = 0;
        *q_out = 1;
        return true;
    }
    bool ok = false;
    TMP(x);
    TMP(fl);
    TMP(t);
    TMP(err);
    TMP(target);
    denoise(&target, &a->re);
    target.sign = 0;
    bf_set(&x, &target);
    /* continued fraction: h(n) = a(n) h(n-1) + h(n-2), likewise k */
    int64_t h1 = 1, h2 = 0, k1 = 0, k2 = 1;
    for (int step = 0; step < 64; step++) {
        bf_set(&fl, &x);
        bf_rint(&fl, BF_RNDD);
        int64_t an = 0;
        if (bf_get_int64(&an, &fl, 0) != 0 || an < 0)
            break;
        __int128 h = (__int128)an * h1 + h2;
        __int128 k = (__int128)an * k1 + k2;
        if (h > INT64_MAX || k > max_den)
            break;
        h2 = h1;
        h1 = (int64_t)h;
        k2 = k1;
        k1 = (int64_t)k;
        /* |target * k - h| <= 2^-KC_SNAP_BITS * target * k ? */
        bf_set_si(&t, k1);
        bf_mul(&err, &target, &t, KC_PREC + 64, RND);
        bf_set_si(&t, h1);
        bf_sub(&t, &err, &t, KC_PREC + 64, RND);
        if (bf_is_zero(&t) || t.expn < err.expn - (KC_SNAP_BITS - 8)) {
            ok = true;
            break;
        }
        bf_sub(&x, &x, &fl, KC_PREC + 64, RND);
        if (bf_is_zero(&x))
            break;
        bf_set_ui(&t, 1);
        bf_div(&x, &t, &x, KC_PREC + 64, RND);
    }
    if (ok) {
        *p_out = a->re.sign ? -h1 : h1;
        *q_out = k1;
    }
    bf_delete(&x);
    bf_delete(&fl);
    bf_delete(&t);
    bf_delete(&err);
    bf_delete(&target);
    return ok;
}

const char *kc_err_title(enum kc_err e)
{
    switch (e) {
    case KC_OK:           return "";
    case KC_E_SYNTAX:     return "Syntax error";
    case KC_E_MATH:       return "Math error";
    case KC_E_DIVZERO:    return "Division by zero";
    case KC_E_OVERFLOW:   return "Overflow";
    case KC_E_NONREAL:    return "Not a real number";
    case KC_E_ARGUMENT:   return "Argument error";
    case KC_E_MEMORY:     return "Out of memory";
    case KC_E_DEPTH:      return "Too deeply nested";
    case KC_E_TIME:       return "Took too long";
    case KC_E_NO_ROOT:    return "No root found";
    case KC_E_NOT_BUILT:  return "Not available yet";
    default:              return "Error";
    }
}
