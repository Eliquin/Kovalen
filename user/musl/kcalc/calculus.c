/*
 * calculus.c - KCalculator's numerical calculus (calculus.h says what).
 *
 * ∫  TANH-SINH QUADRATURE (Takahasi and Mori, 1974): the interval is
 *    mapped to (-1, 1) and t = tanh(π/2 sinh u) makes the integrand fall
 *    off double exponentially at the ends, so the trapezoid rule in u
 *    converges very fast for analytic integrands - and copes with
 *    singularities at the ends (∫ 1/√x from 0 to 1) and, after a change of
 *    variable, with infinite bounds. Each level halves the step; the error
 *    is estimated from the last differences (quadratic convergence:
 *    d1²/d2), and the points next to the ends are worked out from 1 - t,
 *    not t, so nothing cancels there. A node whose X rounds to the bound
 *    itself is left out (its weight is far below what is shown).
 *
 * d/dx  central differences D(h) = (f(a + h) - f(a - h)) / 2h for six
 *    halving steps, extrapolated to h = 0 by Richardson (Neville's
 *    tableau in h²). The one-sided slopes are compared first: a corner
 *    (|X| at 0) is refused, not answered with 0.
 *
 * lim  f at a ± δ for shrinking δ (or at growing X for ∞), extrapolated to
 *    δ = 0 (Richardson in √δ, which covers series in δ and in √δ). Both sides must agree; a side where f is
 *    undefined (√X left of 0) is left out, as in a textbook's limit within
 *    the domain. Values that don't settle are refused.
 *
 * SOLVE  inside a bracket: regula falsi with the Illinois change (secant
 *    steps that can't stall at one end) and a bisection step whenever a
 *    step gains too little. Without a bracket, one is searched for around
 *    the guess (steps growing by 1.6 on both sides); with no sign change
 *    anywhere (a double root: X² = 0), Newton's method with a numerical
 *    derivative is tried from the guess, and its answer is kept only if f
 *    really vanishes there. A sign change without a root (1/X at 0) is
 *    refused.
 *
 * Every function value comes from the evaluator, whose step budget stops
 * a run that would take too long (KC_E_TIME).
 */
#include "calculus.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define RND BF_RNDN
#define WP (KC_PREC + 32)

/* A sentence with numbers in it, for a refusal (kept until the next). */
static char why_text[200];

/* ---------------------------------------------------- small tools -- */

static double to_d(const bf_t *x)
{
    double d = 0;
    bf_get_float64(x, &d, RND);
    return d;
}

/* |a| as a double (complex: the magnitude), for error estimates. */
static double mag_d(const kc_num *a)
{
    double re = to_d(&a->re), im = to_d(&a->im);
    return sqrt(re * re + im * im);
}

/* |a - b| as a double. */
static double diff_d(struct kc_math *m, const kc_num *a, const kc_num *b)
{
    kc_num d;
    kc_num_init(&d);
    double r = 0;
    /* kc_sub's cancellation rule would hide the small difference: work on
     * the parts directly */
    bf_sub(&d.re, &a->re, &b->re, WP, RND);
    bf_sub(&d.im, &a->im, &b->im, WP, RND);
    r = mag_d(&d);
    kc_num_free(&d);
    (void)m;
    return r;
}

/* ---------------------------------------------------- ∫ tanh-sinh -- */

/* What the interval is, after its change of variable. */
enum shape { FINITE, UPPER_INF, LOWER_INF, BOTH_INF };

struct quad {
    struct kc_math *m;
    kc_fx f;
    void *user;
    enum shape shape;
    bf_t a, b, half;                    /* bounds; (b - a) / 2 */
    kc_num x, fx, term;
};

/* f at the node t (with cm = 1 - t, cp = 1 + t, both > 0) times dx/dt,
 * added to sum times w. A node at a bound is left out. */
static enum kc_err add_node(struct quad *q, const bf_t *t, const bf_t *cm, const bf_t *cp,
                            const bf_t *w, kc_num *sum)
{
    bf_t *x = &q->x.re;
    bf_set_zero(&q->x.im, 0);
    bf_t dxdt;
    bf_init(kc_bf(), &dxdt);
    int st = 0;
    switch (q->shape) {
    case FINITE:
        /* x = a + half cp near a, b - half cm near b: no cancellation */
        if (t->sign) {
            st |= bf_mul(x, &q->half, cp, WP, RND);
            st |= bf_add(x, x, &q->a, WP, RND);
        } else {
            st |= bf_mul(x, &q->half, cm, WP, RND);
            st |= bf_sub(x, &q->b, x, WP, RND);
        }
        st |= bf_set(&dxdt, &q->half);
        if (bf_cmp_eq(x, &q->a) || bf_cmp_eq(x, &q->b)) {
            bf_delete(&dxdt);
            return KC_OK;
        }
        break;
    case UPPER_INF:                     /* x = a + cp / cm, dx/dt = 2 / cm² */
    case LOWER_INF: {                   /* x = b - cp / cm                  */
        st |= bf_div(x, cp, cm, WP, RND);
        if (q->shape == UPPER_INF)
            st |= bf_add(x, &q->a, x, WP, RND);
        else
            st |= bf_sub(x, &q->b, x, WP, RND);
        st |= bf_mul(&dxdt, cm, cm, WP, RND);
        bf_t two;
        bf_init(kc_bf(), &two);
        bf_set_ui(&two, 2);
        st |= bf_div(&dxdt, &two, &dxdt, WP, RND);
        bf_delete(&two);
        if (bf_cmp_eq(x, q->shape == UPPER_INF ? &q->a : &q->b)) {
            bf_delete(&dxdt);
            return KC_OK;
        }
        break;
    }
    case BOTH_INF: {                    /* x = t / (cm cp), dx/dt = (1 + t²) / (cm cp)² */
        bf_t p, num;
        bf_init(kc_bf(), &p);
        bf_init(kc_bf(), &num);
        st |= bf_mul(&p, cm, cp, WP, RND);
        st |= bf_div(x, t, &p, WP, RND);
        st |= bf_mul(&num, t, t, WP, RND);
        st |= bf_add_si(&num, &num, 1, WP, RND);
        st |= bf_mul(&p, &p, &p, WP, RND);
        st |= bf_div(&dxdt, &num, &p, WP, RND);
        bf_delete(&p);
        bf_delete(&num);
        break;
    }
    }
    if (st & BF_ST_MEM_ERROR) {
        bf_delete(&dxdt);
        q->m->why = "There is not enough memory for this calculation.";
        return KC_E_MEMORY;
    }
    if (!bf_is_finite(x)) {             /* x left the numbers: weight nil */
        bf_delete(&dxdt);
        return KC_OK;
    }
    enum kc_err e = q->f(q->user, &q->x, &q->fx);
    if (e == KC_OK) {
        /* term = f(x) * dxdt * w (no cancellation rule: parts of a sum) */
        bf_t s;
        bf_init(kc_bf(), &s);
        st = bf_mul(&s, &dxdt, w, WP, RND);
        st |= bf_mul(&q->term.re, &q->fx.re, &s, WP, RND);
        st |= bf_mul(&q->term.im, &q->fx.im, &s, WP, RND);
        st |= bf_add(&sum->re, &sum->re, &q->term.re, WP, RND);
        st |= bf_add(&sum->im, &sum->im, &q->term.im, WP, RND);
        bf_delete(&s);
        if (st & BF_ST_MEM_ERROR) {
            q->m->why = "There is not enough memory for this calculation.";
            e = KC_E_MEMORY;
        }
    }
    bf_delete(&dxdt);
    return e;
}

/* The trapezoid sum over u = k h for the k of this level (all k at level
 * 0, the odd ones after), added to sum (unscaled by h). */
static enum kc_err quad_level(struct quad *q, int level, kc_num *sum)
{
    bf_context_t *c = kc_bf();
    bf_t h, u, kh, s, ch, t, cm, cp, w, e2, halfpi, tmp;
    bf_t *all[] = { &h, &u, &kh, &s, &ch, &t, &cm, &cp, &w, &e2, &halfpi, &tmp };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
        bf_init(c, all[i]);
    bf_const_pi(&halfpi, WP, RND);
    bf_mul_2exp(&halfpi, -1, WP, RND);
    bf_set_ui(&h, 1);
    bf_mul_2exp(&h, -level, WP, RND);
    enum kc_err err = KC_OK;
    int step = level == 0 ? 1 : 2;
    /* u up to 4.5: beyond it the weights are below 2^-280 */
    int kmax = (int)(4.5 * (double)(1 << level));
    for (int k = level == 0 ? 0 : 1; k <= kmax && err == KC_OK; k += step) {
        bf_set_si(&kh, k);
        bf_mul(&kh, &kh, &h, WP, RND);
        /* s = sinh(kh), ch = cosh(kh) */
        bf_exp(&tmp, &kh, WP, RND);
        bf_t inv;
        bf_init(c, &inv);
        bf_set_ui(&inv, 1);
        bf_div(&inv, &inv, &tmp, WP, RND);
        bf_sub(&s, &tmp, &inv, WP, RND);
        bf_mul_2exp(&s, -1, WP, RND);
        bf_add(&ch, &tmp, &inv, WP, RND);
        bf_mul_2exp(&ch, -1, WP, RND);
        bf_delete(&inv);
        /* u = π/2 sinh(kh); t = tanh u; 1 - t = 2 / (e^(2u) + 1) */
        bf_mul(&u, &halfpi, &s, WP, RND);
        bf_set(&tmp, &u);
        bf_mul_2exp(&tmp, 1, WP, RND);
        bf_exp(&e2, &tmp, WP, RND);             /* e^(2u) */
        bf_add_si(&tmp, &e2, 1, WP, RND);
        bf_set_ui(&cm, 2);
        bf_div(&cm, &cm, &tmp, WP, RND);        /* 1 - t */
        bf_set_ui(&t, 1);
        bf_sub(&t, &t, &cm, WP, RND);           /* t */
        bf_set_ui(&cp, 2);
        bf_sub(&cp, &cp, &cm, WP, RND);         /* 1 + t */
        /* w = π/2 cosh(kh) / cosh²(u); cosh u = (e^u + e^-u) / 2, and
         * 1 / cosh²u = 4 e^(2u) / (e^(2u) + 1)² */
        bf_add_si(&tmp, &e2, 1, WP, RND);
        bf_mul(&tmp, &tmp, &tmp, WP, RND);
        bf_mul_2exp(&e2, 2, WP, RND);
        bf_div(&w, &e2, &tmp, WP, RND);
        bf_mul(&w, &w, &ch, WP, RND);
        bf_mul(&w, &w, &halfpi, WP, RND);
        if (bf_is_zero(&cm))
            break;                              /* t = 1 to WP bits: done */
        err = add_node(q, &t, &cm, &cp, &w, sum);
        if (err == KC_OK && k != 0) {
            bf_neg(&t);
            err = add_node(q, &t, &cp, &cm, &w, sum);
        }
    }
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
        bf_delete(all[i]);
    return err;
}

enum kc_err kc_integrate(struct kc_math *m, kc_fx f, void *user, struct kc_bound a,
                         struct kc_bound b, kc_num *out, struct kc_calc_out *info)
{
    info->approximate = false;
    info->error = 0;
    bool negate = false;
    /* order the bounds: ∫ from b to a = -∫ from a to b */
    int ai = a.inf, bi = b.inf;
    int order;
    if (ai != 0 || bi != 0)
        order = ai == bi ? 0 : (ai == 1 || bi == -1) ? 1 : -1;
    else
        order = bf_cmp(&a.value->re, &b.value->re);
    if (order == 0) {
        kc_zero(out);                   /* an empty interval */
        return KC_OK;
    }
    if (order > 0) {
        struct kc_bound t = a;
        a = b;
        b = t;
        negate = true;
    }
    struct quad q;
    memset(&q, 0, sizeof q);
    q.m = m;
    q.f = f;
    q.user = user;
    bf_init(kc_bf(), &q.a);
    bf_init(kc_bf(), &q.b);
    bf_init(kc_bf(), &q.half);
    kc_num_init(&q.x);
    kc_num_init(&q.fx);
    kc_num_init(&q.term);
    if (a.inf == 0)
        bf_set(&q.a, &a.value->re);
    if (b.inf == 0)
        bf_set(&q.b, &b.value->re);
    q.shape = a.inf == 0 && b.inf == 0 ? FINITE : a.inf == 0 ? UPPER_INF
            : b.inf == 0 ? LOWER_INF : BOTH_INF;
    if (q.shape == FINITE) {
        bf_sub(&q.half, &q.b, &q.a, WP, RND);
        bf_mul_2exp(&q.half, -1, WP, RND);
    }
    kc_num sum, prev, prev2;
    kc_num_init(&sum);
    kc_num_init(&prev);
    kc_num_init(&prev2);
    enum kc_err err = KC_OK;
    double d1 = INFINITY, d2 = INFINITY, est = INFINITY;
    const int max_level = 8;
    for (int level = 0; level <= max_level && err == KC_OK; level++) {
        err = quad_level(&q, level, &sum);
        if (err != KC_OK)
            break;
        /* the estimate: sum * h */
        kc_num cur;
        kc_num_init(&cur);
        bf_set(&cur.re, &sum.re);
        bf_set(&cur.im, &sum.im);
        bf_mul_2exp(&cur.re, -level, WP, RND);
        bf_mul_2exp(&cur.im, -level, WP, RND);
        if (level > 0) {
            d2 = d1;
            d1 = diff_d(m, &cur, &prev);
            if (level >= 2 && d1 == 0)
                est = 0;
            else if (level >= 2 && d2 > d1 && d2 > 0)
                est = d1 * d1 / d2;     /* quadratic convergence */
            else
                est = d1;
        }
        kc_copy(&prev2, &prev);
        kc_copy(&prev, &cur);
        kc_num_free(&cur);
        double scale = mag_d(&prev);
        if (level >= 3 && est <= 1e-30 * (scale > 1e-300 ? scale : 1e-300))
            break;
    }
    if (err == KC_OK) {
        double scale = mag_d(&prev);
        double floor_abs = 1e-300;
        /* a convergent integral settles to far better than 1E-10 by level
         * 8; a divergent one (∫ 1/X from 0) keeps growing by about the same
         * amount per level */
        if (!isfinite(est) || est > 1e-10 * (scale > floor_abs ? scale : floor_abs) + 1e-60) {
            m->why = "The integral does not settle to a value: it may diverge, or the "
                     "function may oscillate too much (try smaller intervals).";
            err = KC_E_MATH;
        } else {
            err = kc_copy(out, &prev);
            if (err == KC_OK && negate)
                err = kc_neg(m, out, out);
            if (err == KC_OK)
                err = kc_normalize(m, out);
            info->error = est;
            info->approximate = est > 5e-21 * scale;
        }
    }
    kc_num_free(&sum);
    kc_num_free(&prev);
    kc_num_free(&prev2);
    kc_num_free(&q.x);
    kc_num_free(&q.fx);
    kc_num_free(&q.term);
    bf_delete(&q.a);
    bf_delete(&q.b);
    bf_delete(&q.half);
    return err;
}

/* ------------------------------------------------------ Neville -- */

/* Extrapolate the values v[0..n) taken at h[i] (each h[i+1] = h[i] /
 * ratio) to h = 0, the series in h^power (Richardson's tableau, in place).
 * The result in out; *est = |T(n-1, n-1) - T(n-2, n-2)|, the change the
 * last value made to the answer. */
static enum kc_err neville(struct kc_math *m, kc_num *v, int n, double ratio, int power,
                           kc_num *out, double *est)
{
    /* Richardson: T(i, j) = T(i, j-1) + (T(i, j-1) - T(i-1, j-1)) / (r^(p j) - 1) */
    enum kc_err e = KC_OK;
    kc_num diff, f;
    kc_num_init(&diff);
    kc_num_init(&f);
    for (int j = 1; j < n && e == KC_OK; j++) {
        double factor = pow(ratio, (double)(power * j)) - 1.0;
        /* exact divisor: ratio is 2 here, so factor is 2^(pj) - 1 */
        int64_t fi = (int64_t)llround(factor);
        for (int i = n - 1; i >= j && e == KC_OK; i--) {
            bf_sub(&diff.re, &v[i].re, &v[i - 1].re, WP, RND);
            bf_sub(&diff.im, &v[i].im, &v[i - 1].im, WP, RND);
            kc_set_si(&f, fi);
            bf_div(&diff.re, &diff.re, &f.re, WP, RND);
            bf_div(&diff.im, &diff.im, &f.re, WP, RND);
            bf_add(&v[i].re, &v[i].re, &diff.re, WP, RND);
            bf_add(&v[i].im, &v[i].im, &diff.im, WP, RND);
        }
    }
    *est = n >= 2 ? diff_d(m, &v[n - 1], &v[n - 2]) : INFINITY;
    e = kc_copy(out, &v[n - 1]);
    kc_num_free(&diff);
    kc_num_free(&f);
    return e;
}

/* ------------------------------------------------------- d/dx -- */

#define DERIV_STEPS 6

enum kc_err kc_derivative(struct kc_math *m, kc_fx f, void *user, const kc_num *at,
                          kc_num *out, struct kc_calc_out *info)
{
    info->approximate = false;
    info->error = 0;
    double scale = fabs(to_d(&at->re));
    if (scale < 1)
        scale = 1;
    kc_num v[DERIV_STEPS], x, fp, fm, f0, h;
    for (int i = 0; i < DERIV_STEPS; i++)
        kc_num_init(&v[i]);
    kc_num_init(&x);
    kc_num_init(&fp);
    kc_num_init(&fm);
    kc_num_init(&f0);
    kc_num_init(&h);
    enum kc_err e = f(user, at, &f0);
    if (e == KC_E_MATH || e == KC_E_DIVZERO || e == KC_E_NONREAL) {
        m->why = "d/dx: the function is undefined at that point.";
        e = KC_E_MATH;
    }
    /* the one-sided slopes, with a small step: a corner is refused */
    if (e == KC_OK) {
        kc_set_double(&h, ldexp(scale, -40));
        bf_add(&x.re, &at->re, &h.re, WP, RND);
        bf_set_zero(&x.im, 0);
        e = f(user, &x, &fp);
        if (e == KC_OK) {
            bf_sub(&x.re, &at->re, &h.re, WP, RND);
            e = f(user, &x, &fm);
        }
        if (e == KC_E_MATH || e == KC_E_DIVZERO || e == KC_E_NONREAL) {
            m->why = "d/dx: the function is undefined next to that point.";
            e = KC_E_MATH;
        }
        if (e == KC_OK) {
            /* right = (f+ - f0) / h, left = (f0 - f-) / h */
            double hd = ldexp(scale, -40);
            kc_num r, l;
            kc_num_init(&r);
            kc_num_init(&l);
            bf_sub(&r.re, &fp.re, &f0.re, WP, RND);
            bf_sub(&r.im, &fp.im, &f0.im, WP, RND);
            bf_sub(&l.re, &f0.re, &fm.re, WP, RND);
            bf_sub(&l.im, &f0.im, &fm.im, WP, RND);
            double right = mag_d(&r) / hd, left = mag_d(&l) / hd;
            double gap = diff_d(m, &r, &l) / hd;
            double big = right > left ? right : left;
            kc_num_free(&r);
            kc_num_free(&l);
            if (gap > 1e-6 * (big > 1 ? big : 1)) {
                m->why = "d/dx: the function has no derivative there - its slopes from "
                         "the left and from the right differ.";
                e = KC_E_MATH;
            }
        }
    }
    for (int i = 0; i < DERIV_STEPS && e == KC_OK; i++) {
        kc_set_double(&h, ldexp(scale, -16 - i));
        bf_add(&x.re, &at->re, &h.re, WP, RND);
        bf_set_zero(&x.im, 0);
        e = f(user, &x, &fp);
        if (e == KC_OK) {
            bf_sub(&x.re, &at->re, &h.re, WP, RND);
            e = f(user, &x, &fm);
        }
        if (e == KC_OK) {
            bf_sub(&v[i].re, &fp.re, &fm.re, WP, RND);
            bf_sub(&v[i].im, &fp.im, &fm.im, WP, RND);
            bf_mul_2exp(&h.re, 1, WP, RND);
            bf_div(&v[i].re, &v[i].re, &h.re, WP, RND);
            bf_div(&v[i].im, &v[i].im, &h.re, WP, RND);
        }
    }
    if (e == KC_OK) {
        double est = 0;
        e = neville(m, v, DERIV_STEPS, 2.0, 2, out, &est);
        if (e == KC_OK)
            e = kc_normalize(m, out);
        double size = mag_d(out);
        info->error = est;
        info->approximate = est > 5e-21 * (size > 1e-300 ? size : 1e-300);
        if (e == KC_OK && est > 1e-6 * (size > 1 ? size : 1)) {
            m->why = "d/dx: the derivative does not settle (the function changes too "
                     "fast there).";
            e = KC_E_MATH;
        }
    }
    for (int i = 0; i < DERIV_STEPS; i++)
        kc_num_free(&v[i]);
    kc_num_free(&x);
    kc_num_free(&fp);
    kc_num_free(&fm);
    kc_num_free(&f0);
    kc_num_free(&h);
    return e;
}

/* -------------------------------------------------------- lim -- */

#define LIMIT_STEPS 8

/* One side: f at a + sign δ_i (δ_i = scale 2^(-10 - 4i)), or at X =
 * sign 2^(10 + 4i) for ∞, extrapolated to δ = 0 (or 1/X = 0). */
static enum kc_err limit_side(struct kc_math *m, kc_fx f, void *user, struct kc_bound at,
                              int sign, kc_num *out, double *est)
{
    double scale = at.inf != 0 ? 1 : fabs(to_d(&at.value->re));
    if (scale < 1)
        scale = 1;
    kc_num v[LIMIT_STEPS], x;
    for (int i = 0; i < LIMIT_STEPS; i++)
        kc_num_init(&v[i]);
    kc_num_init(&x);
    enum kc_err e = KC_OK;
    for (int i = 0; i < LIMIT_STEPS && e == KC_OK; i++) {
        if (at.inf != 0) {
            bf_set_si(&x.re, at.inf);
            bf_mul_2exp(&x.re, 10 + 4 * i, WP, RND);
        } else {
            bf_set_float64(&x.re, sign * ldexp(scale, -10 - 4 * i));
            bf_add(&x.re, &at.value->re, &x.re, WP, RND);
        }
        bf_set_zero(&x.im, 0);
        e = f(user, &x, &v[i]);
    }
    /* in t = √δ (ratio 4): a series in δ is one in t too, and √X-like
     * behaviour (lim √X at 0) is extrapolated as well */
    if (e == KC_OK)
        e = neville(m, v, LIMIT_STEPS, 4.0, 1, out, est);
    for (int i = 0; i < LIMIT_STEPS; i++)
        kc_num_free(&v[i]);
    kc_num_free(&x);
    return e;
}

static bool undefined(enum kc_err e)
{
    return e == KC_E_MATH || e == KC_E_DIVZERO || e == KC_E_NONREAL || e == KC_E_OVERFLOW;
}

enum kc_err kc_limit(struct kc_math *m, kc_fx f, void *user, struct kc_bound at, kc_num *out,
                     struct kc_calc_out *info)
{
    info->approximate = false;
    info->error = 0;
    kc_num left, right;
    kc_num_init(&left);
    kc_num_init(&right);
    double el = 0, er = 0;
    enum kc_err e;
    if (at.inf != 0) {
        e = limit_side(m, f, user, at, 1, out, &er);
        el = er;
        if (undefined(e)) {
            m->why = "lim: the function is undefined for large X (or grows past the "
                     "calculator's range: the limit may be infinite).";
            e = KC_E_MATH;
        }
    } else {
        enum kc_err e1 = limit_side(m, f, user, at, -1, &left, &el);
        enum kc_err e2 = limit_side(m, f, user, at, 1, &right, &er);
        if (e1 == KC_OK && e2 == KC_OK) {
            double gap = diff_d(m, &left, &right);
            double size = mag_d(&right) > mag_d(&left) ? mag_d(&right) : mag_d(&left);
            if (gap > 1e-9 * (size > 1 ? size : 1) + el + er) {
                snprintf(why_text, sizeof why_text,
                         "lim: the limits from the left (%.10g) and from the right (%.10g) "
                         "differ, so there is no limit.", to_d(&left.re), to_d(&right.re));
                m->why = why_text;
                e = KC_E_MATH;
            } else {
                e = kc_copy(out, &right);
            }
        } else if (e1 == KC_OK && undefined(e2)) {
            e = kc_copy(out, &left);
        } else if (e2 == KC_OK && undefined(e1)) {
            e = kc_copy(out, &right);
        } else if (undefined(e1) && undefined(e2)) {
            m->why = "lim: the function is undefined on both sides of that point (or grows "
                     "past the calculator's range: the limit may be infinite).";
            e = KC_E_MATH;
        } else {
            e = e1 != KC_OK ? e1 : e2;
        }
    }
    if (e == KC_OK) {
        double est = el > er ? el : er;
        double size = mag_d(out);
        if (est > 1e-6 * (size > 1 ? size : 1)) {
            m->why = "lim: the values don't settle, so no limit could be found (it may not "
                     "exist).";
            e = KC_E_MATH;
        } else {
            e = kc_normalize(m, out);
            info->error = est;
            info->approximate = est > 5e-21 * (size > 1e-300 ? size : 1e-300);
        }
    }
    kc_num_free(&left);
    kc_num_free(&right);
    return e;
}

/* ------------------------------------------------------ SOLVE -- */

/* f(x) as a real number, or a refusal. */
static enum kc_err real_f(struct kc_math *m, kc_fx f, void *user, const kc_num *x, kc_num *y)
{
    enum kc_err e = f(user, x, y);
    if (e == KC_OK && !kc_is_real(y)) {
        m->why = "SOLVE looks for real roots, and the function is not real there.";
        e = KC_E_ARGUMENT;
    }
    return e;
}

static int sign_of(const kc_num *y)
{
    return bf_is_zero(&y->re) ? 0 : y->re.sign ? -1 : 1;
}

/* Illinois regula falsi with bisection steps in [lo, hi], f(lo) f(hi) < 0. */
static enum kc_err bracket_solve(struct kc_math *m, kc_fx f, void *user, kc_num *lo,
                                 kc_num *flo, kc_num *hi, kc_num *fhi, kc_num *out,
                                 struct kc_calc_out *info)
{
    kc_num x, fx, w, t;
    kc_num_init(&x);
    kc_num_init(&fx);
    kc_num_init(&w);
    kc_num_init(&t);
    double start_f = fabs(to_d(&flo->re)) < fabs(to_d(&fhi->re)) ? fabs(to_d(&flo->re))
                                                                : fabs(to_d(&fhi->re));
    enum kc_err e = KC_OK;
    int side = 0;                       /* which end stayed last time */
    double last_width = INFINITY;
    bool found = false;
    for (int it = 0; it < 400 && e == KC_OK; it++) {
        /* width = hi - lo */
        bf_sub(&w.re, &hi->re, &lo->re, WP, RND);
        double width = fabs(to_d(&w.re));
        double size = fmax(fabs(to_d(&lo->re)), fabs(to_d(&hi->re)));
        if (width <= ldexp(fmax(size, 1e-300), -200) || width == 0) {
            found = true;
            break;
        }
        bool bisect = width > 0.5 * last_width;
        last_width = width;
        if (!bisect) {
            /* x = hi - fhi (hi - lo) / (fhi - flo) */
            bf_sub(&t.re, &fhi->re, &flo->re, WP, RND);
            bf_mul(&x.re, &fhi->re, &w.re, WP, RND);
            bf_div(&x.re, &x.re, &t.re, WP, RND);
            bf_sub(&x.re, &hi->re, &x.re, WP, RND);
            /* outside (lo, hi) by rounding: bisect */
            if (bf_cmp(&x.re, &lo->re) <= 0 || bf_cmp(&x.re, &hi->re) >= 0)
                bisect = true;
        }
        if (bisect) {
            bf_add(&x.re, &lo->re, &hi->re, WP, RND);
            bf_mul_2exp(&x.re, -1, WP, RND);
        }
        bf_set_zero(&x.im, 0);
        e = real_f(m, f, user, &x, &fx);
        if (undefined(e)) {
            snprintf(why_text, sizeof why_text,
                     "SOLVE: the function changes sign near X = %.10g but is undefined "
                     "there (a pole), so there is no root.", to_d(&x.re));
            m->why = why_text;
            e = KC_E_NO_ROOT;
        }
        if (e != KC_OK)
            break;
        int s = sign_of(&fx);
        if (s == 0) {
            kc_copy(lo, &x);
            kc_copy(hi, &x);
            found = true;
            break;
        }
        if (s == sign_of(flo)) {
            kc_copy(lo, &x);
            kc_copy(flo, &fx);
            if (side == -1)
                bf_mul_2exp(&fhi->re, -1, WP, RND);     /* Illinois */
            side = -1;
        } else {
            kc_copy(hi, &x);
            kc_copy(fhi, &fx);
            if (side == 1)
                bf_mul_2exp(&flo->re, -1, WP, RND);
            side = 1;
        }
    }
    if (e == KC_OK && !found) {
        m->why = "SOLVE did not converge within 400 steps.";
        e = KC_E_NO_ROOT;
    }
    if (e == KC_OK) {
        bf_add(&x.re, &lo->re, &hi->re, WP, RND);
        bf_mul_2exp(&x.re, -1, WP, RND);
        bf_set_zero(&x.im, 0);
        e = real_f(m, f, user, &x, &fx);
        if (e == KC_OK && fabs(to_d(&fx.re)) > fmax(start_f, 1e-300) &&
            fabs(to_d(&fx.re)) > 1e-12) {
            snprintf(why_text, sizeof why_text,
                     "SOLVE: the function changes sign near X = %.10g but has no root "
                     "there (a pole or a jump).", to_d(&x.re));
            m->why = why_text;
            e = KC_E_NO_ROOT;
        }
        if (e == KC_OK) {
            e = kc_copy(out, &x);
            bf_sub(&w.re, &hi->re, &lo->re, WP, RND);
            info->error = fabs(to_d(&w.re)) / 2;
            double size = mag_d(out);
            info->approximate = info->error > 5e-21 * (size > 1e-300 ? size : 1e-300);
        }
    }
    kc_num_free(&x);
    kc_num_free(&fx);
    kc_num_free(&w);
    kc_num_free(&t);
    return e;
}

/* Newton from the guess with f' by a central difference: for roots
 * without a sign change. KC_OK only if f really vanishes at the end. */
static enum kc_err newton_solve(struct kc_math *m, kc_fx f, void *user, const kc_num *guess,
                                kc_num *out, struct kc_calc_out *info)
{
    kc_num x, fx, fp, fm, xh, d;
    kc_num_init(&x);
    kc_num_init(&fx);
    kc_num_init(&fp);
    kc_num_init(&fm);
    kc_num_init(&xh);
    kc_num_init(&d);
    kc_copy(&x, guess);
    enum kc_err e = KC_OK;
    bool done = false;
    double fscale = 0;
    for (int it = 0; it < 200 && e == KC_OK && !done; it++) {
        e = real_f(m, f, user, &x, &fx);
        if (e != KC_OK)
            break;
        double fxd = fabs(to_d(&fx.re));
        if (it == 0)
            fscale = fxd;
        if (bf_is_zero(&fx.re)) {
            done = true;
            break;
        }
        double size = fabs(to_d(&x.re));
        double h = ldexp(size > 1 ? size : 1, -60);
        kc_set_double(&d, h);
        bf_add(&xh.re, &x.re, &d.re, WP, RND);
        bf_set_zero(&xh.im, 0);
        e = real_f(m, f, user, &xh, &fp);
        if (e == KC_OK) {
            bf_sub(&xh.re, &x.re, &d.re, WP, RND);
            e = real_f(m, f, user, &xh, &fm);
        }
        if (e != KC_OK)
            break;
        /* step = fx * 2h / (fp - fm) */
        bf_sub(&fp.re, &fp.re, &fm.re, WP, RND);
        if (bf_is_zero(&fp.re))
            break;                      /* flat: Newton can't go on */
        bf_mul_2exp(&d.re, 1, WP, RND);
        bf_mul(&d.re, &d.re, &fx.re, WP, RND);
        bf_div(&d.re, &d.re, &fp.re, WP, RND);
        bf_sub(&x.re, &x.re, &d.re, WP, RND);
        if (!bf_is_finite(&x.re))
            break;
        double step = fabs(to_d(&d.re));
        if (step <= ldexp(fmax(fabs(to_d(&x.re)), 1e-300), -180))
            done = true;
    }
    if (e == KC_OK) {
        e = real_f(m, f, user, &x, &fx);
        /* a root only if f is tiny there compared with where it started */
        if (e == KC_OK &&
            !(bf_is_zero(&fx.re) || fabs(to_d(&fx.re)) <= 1e-40 * fmax(fscale, 1))) {
            m->why = "SOLVE found no root: the function doesn't change sign near the guess "
                     "and doesn't reach zero (give another guess, or two bounds).";
            e = KC_E_NO_ROOT;
        }
        if (e == KC_OK) {
            /* Newton creeps up on a double root linearly and stops short of
             * it: a rounder X nearby (to 2^-100 of the guess's size) where f
             * is no larger is the better answer (X² = 0 gives 0, not 6E-61) */
            double scale = fmax(fabs(to_d(&guess->re)), 1);
            kc_num r, fr;
            kc_num_init(&r);
            kc_num_init(&fr);
            kc_set_double(&d, ldexp(scale, -100));
            bf_div(&r.re, &x.re, &d.re, WP, BF_RNDN);
            bf_rint(&r.re, BF_RNDN);
            bf_mul(&r.re, &r.re, &d.re, WP, BF_RNDN);
            if (real_f(m, f, user, &r, &fr) == KC_OK &&
                bf_cmpu(&fr.re, &fx.re) <= 0)
                kc_copy(&x, &r);
            m->why = NULL;
            kc_num_free(&r);
            kc_num_free(&fr);
            e = kc_copy(out, &x);
            /* a double root is found to about half the digits */
            info->error = ldexp(fmax(fabs(to_d(&x.re)), 1e-30), -100);
            info->approximate = true;
        }
    }
    kc_num_free(&x);
    kc_num_free(&fx);
    kc_num_free(&fp);
    kc_num_free(&fm);
    kc_num_free(&xh);
    kc_num_free(&d);
    return e;
}

enum kc_err kc_solve(struct kc_math *m, kc_fx f, void *user, const kc_num *guess,
                     const kc_num *lo_in, const kc_num *hi_in, bool has_bracket, kc_num *out,
                     struct kc_calc_out *info)
{
    info->approximate = false;
    info->error = 0;
    kc_num lo, hi, flo, fhi;
    kc_num_init(&lo);
    kc_num_init(&hi);
    kc_num_init(&flo);
    kc_num_init(&fhi);
    enum kc_err e = KC_OK;
    bool bracketed = false;
    if (has_bracket) {
        kc_copy(&lo, lo_in);
        kc_copy(&hi, hi_in);
        if (bf_cmp(&lo.re, &hi.re) > 0) {
            kc_num t = lo;
            lo = hi;
            hi = t;
        }
        e = real_f(m, f, user, &lo, &flo);
        if (e == KC_OK)
            e = real_f(m, f, user, &hi, &fhi);
        if (e == KC_OK) {
            if (sign_of(&flo) == 0) {
                e = kc_copy(out, &lo);
                goto done;
            }
            if (sign_of(&fhi) == 0) {
                e = kc_copy(out, &hi);
                goto done;
            }
            if (sign_of(&flo) == sign_of(&fhi)) {
                m->why = "SOLVE needs the function to have opposite signs at the two bounds.";
                e = KC_E_NO_ROOT;
            } else {
                bracketed = true;
            }
        }
    } else {
        /* search outward from the guess for a sign change */
        kc_num x, fx, prev_x, prev_f;
        kc_num_init(&x);
        kc_num_init(&fx);
        kc_num_init(&prev_x);
        kc_num_init(&prev_f);
        kc_copy(&x, guess);
        e = real_f(m, f, user, &x, &fx);
        if (e == KC_OK && sign_of(&fx) == 0) {
            e = kc_copy(out, &x);
            kc_num_free(&x);
            kc_num_free(&fx);
            kc_num_free(&prev_x);
            kc_num_free(&prev_f);
            goto done;
        }
        double g = to_d(&guess->re);
        double step = 0.1 * fmax(fabs(g), 1);
        for (int side = 0; side < 2 && e == KC_OK && !bracketed; side++) {
            kc_copy(&prev_x, guess);
            kc_copy(&prev_f, &fx);
            double d = step;
            for (int k = 0; k < 80 && !bracketed; k++, d *= 1.6) {
                if (!isfinite(g + d) || fabs(d) > 1e30)
                    break;
                kc_set_double(&x, side == 0 ? g + d : g - d);
                enum kc_err e2 = real_f(m, f, user, &x, &fx);
                if (e2 == KC_E_TIME || e2 == KC_E_MEMORY) {
                    e = e2;
                    break;
                }
                if (e2 != KC_OK)
                    continue;           /* undefined here: look further */
                if (sign_of(&fx) == 0) {
                    e = kc_copy(out, &x);
                    kc_num_free(&x);
                    kc_num_free(&fx);
                    kc_num_free(&prev_x);
                    kc_num_free(&prev_f);
                    goto done;
                }
                if (sign_of(&fx) != sign_of(&prev_f) && sign_of(&prev_f) != 0) {
                    if (side == 0) {
                        kc_copy(&lo, &prev_x);
                        kc_copy(&flo, &prev_f);
                        kc_copy(&hi, &x);
                        kc_copy(&fhi, &fx);
                    } else {
                        kc_copy(&lo, &x);
                        kc_copy(&flo, &fx);
                        kc_copy(&hi, &prev_x);
                        kc_copy(&fhi, &prev_f);
                    }
                    bracketed = true;
                }
                kc_copy(&prev_x, &x);
                kc_copy(&prev_f, &fx);
            }
            /* back to f(guess) for the other side */
            kc_copy(&x, guess);
            if (!bracketed && e == KC_OK)
                e = real_f(m, f, user, &x, &fx);
        }
        kc_num_free(&x);
        kc_num_free(&fx);
        kc_num_free(&prev_x);
        kc_num_free(&prev_f);
        if (e == KC_OK && !bracketed) {
            e = newton_solve(m, f, user, guess, out, info);
            goto done;
        }
    }
    if (e == KC_OK && bracketed)
        e = bracket_solve(m, f, user, &lo, &flo, &hi, &fhi, out, info);
done:
    kc_num_free(&lo);
    kc_num_free(&hi);
    kc_num_free(&flo);
    kc_num_free(&fhi);
    return e;
}
