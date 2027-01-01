/*
 * stat.c - STAT, the Scientific view's statistics (sci.h): a list of x
 * values or x, y pairs, the one-variable statistics and seven regressions,
 * all worked out on KCalculator's 256-bit numbers (kcmath.h), as the rest
 * of the calculator is (K941; before it STAT used doubles, about 15
 * digits).
 *
 * THE REGRESSIONS are the ones Casio's scientific calculators offer
 * (fx-991 class), by least squares:
 *
 *   linear          y = a + bx
 *   quadratic       y = a + bx + cx²
 *   logarithmic     y = a + b·ln x          (every x > 0)
 *   e exponential   y = a·e^(bx)            (every y > 0)
 *   ab exponential  y = a·b^x               (every y > 0)
 *   power           y = a·x^b               (every x > 0, every y > 0)
 *   inverse         y = a + b/x             (no x = 0)
 *
 * The five after the quadratic are the line fitted to transformed data
 * (ln x, ln y or 1/x), as those calculators do, so r is the correlation of
 * the transformed data and the a and b of the exponential and power fits
 * come from e^(intercept) and e^(slope). The quadratic solves its 2 x 2
 * normal equations on x centred on its mean (no huge Σx⁴ beside small
 * terms), and gives R² (1 − residual / total) instead of r.
 *
 * PRECISION. Means first, then the sums of squared deviations from them
 * (two passes): at 256 bits nothing cancels that a person can type, so
 * data far from zero (1E9 + small spreads) keep their digits. Every sum
 * and product is kcmath's, so a value that leaves the range (|x| ≥
 * 1E10000) refuses that statistic with the reason (sci_stat_why), never a
 * wrong number, and only that one: each statistic is worked out on its
 * own (stat_update).
 *
 * MEDIAN AND QUARTILES (K1261) of the x values, as Casio's fx-991 class
 * gives them: the values sorted; the median the middle one (or the mean of
 * the two middle ones); Q1 and Q3 the medians of the lower and the upper
 * half, the median itself in neither half when n is odd. One value has no
 * halves: its quartiles are refused with the reason. min y and max y are
 * given for pairs, beside min x and max x.
 *
 * COST. The statistics are worked out once after each change of the data
 * or of the regression (stat_update) and kept: the dialog draws what is
 * kept, so nothing is recomputed per frame.
 */
#include "sci.h"
#include <string.h>

/* Keep a statistic: copy it into the table and mark it there; a copy
 * that can't be made (no memory) leaves the statistic out with why. */
static void keep(struct sci *s, enum sci_stat which, const kc_num *v)
{
    if (kc_copy(&s->stat_value[which], v) == KC_OK)
        s->stat_have |= 1u << which;
    else
        s->stat_value_why[which] = kc_err_title(KC_E_MEMORY);
}

#define TRY(call) do { if ((e = (call)) != KC_OK) goto out; } while (0)

/* --------------------------------------------------- the line fits -- */

/* x and y of point i as the fit sees them (ln x, ln y, 1/x). */
static enum kc_err transformed(struct kc_math *m, enum sci_fit fit, const kc_num *x,
                               const kc_num *y, kc_num *tx, kc_num *ty)
{
    enum kc_err e;
    if (fit == FIT_LOG || fit == FIT_POWER)
        e = kc_ln(m, tx, x);
    else if (fit == FIT_INVERSE) {
        kc_num one;
        kc_num_init(&one);
        kc_set_si(&one, 1);
        e = kc_div(m, tx, &one, x);
        kc_num_free(&one);
    } else
        e = kc_copy(tx, x);
    if (e != KC_OK)
        return e;
    if (fit == FIT_EXP_E || fit == FIT_EXP_AB || fit == FIT_POWER)
        return kc_ln(m, ty, y);
    return kc_copy(ty, y);
}

/* The reason a fit can't take these data, or NULL. Said before anything
 * is worked out, in words: which values break which rule. */
static const char *domain_problem(const struct sci *s, enum sci_fit fit)
{
    struct kc_math m = s->env.m;
    kc_num zero;
    kc_num_init(&zero);
    const char *why = NULL;
    for (int i = 0; i < s->stat_count && why == NULL; i++) {
        int cx = 0, cy = 0;
        if (kc_compare(&m, &s->stat_x[i], &zero, &cx) != KC_OK ||
            kc_compare(&m, &s->stat_y[i], &zero, &cy) != KC_OK)
            why = "Only real numbers go into STAT.";
        else if ((fit == FIT_LOG || fit == FIT_POWER) && cx <= 0)
            why = fit == FIT_LOG ? "Logarithmic regression takes ln x: every x must be above 0."
                                 : "Power regression takes ln x and ln y: every x and y must be "
                                   "above 0.";
        else if ((fit == FIT_EXP_E || fit == FIT_EXP_AB || fit == FIT_POWER) && cy <= 0)
            why = fit == FIT_POWER ? "Power regression takes ln x and ln y: every x and y must be "
                                     "above 0."
                                   : "Exponential regression takes ln y: every y must be above 0.";
        else if (fit == FIT_INVERSE && cx == 0)
            why = "Inverse regression takes 1/x: no x may be 0.";
    }
    kc_num_free(&zero);
    return why;
}

/* The fits that are a line through transformed data. */
static enum kc_err fit_line(struct sci *s, struct kc_math *m, enum sci_fit fit)
{
    enum { X, Y, MX, MY, SXX, SYY, SXY, DX, DY, T, N, B, A, R, CNT };
    kc_num v[CNT];
    for (int i = 0; i < CNT; i++)
        kc_num_init(&v[i]);
    enum kc_err e = KC_OK;
    int n = s->stat_count;
    TRY(kc_set_si(&v[N], n));
    for (int i = 0; i < n; i++) {
        TRY(transformed(m, fit, &s->stat_x[i], &s->stat_y[i], &v[X], &v[Y]));
        TRY(kc_add(m, &v[MX], &v[MX], &v[X]));
        TRY(kc_add(m, &v[MY], &v[MY], &v[Y]));
    }
    TRY(kc_div(m, &v[MX], &v[MX], &v[N]));
    TRY(kc_div(m, &v[MY], &v[MY], &v[N]));
    for (int i = 0; i < n; i++) {
        TRY(transformed(m, fit, &s->stat_x[i], &s->stat_y[i], &v[X], &v[Y]));
        TRY(kc_sub(m, &v[DX], &v[X], &v[MX]));
        TRY(kc_sub(m, &v[DY], &v[Y], &v[MY]));
        TRY(kc_mul(m, &v[T], &v[DX], &v[DX]));
        TRY(kc_add(m, &v[SXX], &v[SXX], &v[T]));
        TRY(kc_mul(m, &v[T], &v[DY], &v[DY]));
        TRY(kc_add(m, &v[SYY], &v[SYY], &v[T]));
        TRY(kc_mul(m, &v[T], &v[DX], &v[DY]));
        TRY(kc_add(m, &v[SXY], &v[SXY], &v[T]));
    }
    if (kc_is_zero(&v[SXX])) {
        s->stat_why = "The fit needs at least two different x values.";
        goto out;
    }
    TRY(kc_div(m, &v[B], &v[SXY], &v[SXX]));
    TRY(kc_mul(m, &v[T], &v[B], &v[MX]));
    TRY(kc_sub(m, &v[A], &v[MY], &v[T]));
    /* back from the line to the fit's own a and b */
    if (fit == FIT_EXP_E || fit == FIT_EXP_AB || fit == FIT_POWER)
        TRY(kc_exp(m, &v[A], &v[A]));
    if (fit == FIT_EXP_AB)
        TRY(kc_exp(m, &v[B], &v[B]));
    keep(s, STAT_A, &v[A]);
    keep(s, STAT_B, &v[B]);
    /* r of the (transformed) data; none when every y is the same */
    if (!kc_is_zero(&v[SYY])) {
        TRY(kc_mul(m, &v[T], &v[SXX], &v[SYY]));
        TRY(kc_sqrt(m, &v[T], &v[T]));
        TRY(kc_div(m, &v[R], &v[SXY], &v[T]));
        keep(s, STAT_R, &v[R]);
        TRY(kc_mul(m, &v[R], &v[R], &v[R]));
        keep(s, STAT_R2, &v[R]);
    }
out:
    for (int i = 0; i < CNT; i++)
        kc_num_free(&v[i]);
    return e;
}

/* y = a + bx + cx², on u = x − mean x: y = α + βu + γv with v = u² −
 * mean u², whose normal equations are
 *     [Suu Suv] [β]   [Suy]
 *     [Suv Svv] [γ] = [Svy]
 * (every sum of products of deviations), and α = mean y − γ·mean u².
 * Then back to x: a = α − β·mx + γ·mx², b = β − 2γ·mx, c = γ. */
static enum kc_err fit_quadratic(struct sci *s, struct kc_math *m)
{
    enum { MX, MY, MU2, U, V, DY, SUU, SUV, SVV, SUY, SVY, SYY, T, T2, N, DET, BETA, GAMMA,
           ALPHA, A, B, CNT };
    kc_num v[CNT];
    for (int i = 0; i < CNT; i++)
        kc_num_init(&v[i]);
    enum kc_err e = KC_OK;
    int n = s->stat_count;
    if (n < 3) {
        s->stat_why = "Quadratic regression needs at least three points.";
        goto out;
    }
    TRY(kc_set_si(&v[N], n));
    for (int i = 0; i < n; i++) {
        TRY(kc_add(m, &v[MX], &v[MX], &s->stat_x[i]));
        TRY(kc_add(m, &v[MY], &v[MY], &s->stat_y[i]));
    }
    TRY(kc_div(m, &v[MX], &v[MX], &v[N]));
    TRY(kc_div(m, &v[MY], &v[MY], &v[N]));
    for (int i = 0; i < n; i++) {
        TRY(kc_sub(m, &v[U], &s->stat_x[i], &v[MX]));
        TRY(kc_mul(m, &v[T], &v[U], &v[U]));
        TRY(kc_add(m, &v[MU2], &v[MU2], &v[T]));
    }
    TRY(kc_div(m, &v[MU2], &v[MU2], &v[N]));
    for (int i = 0; i < n; i++) {
        TRY(kc_sub(m, &v[U], &s->stat_x[i], &v[MX]));
        TRY(kc_mul(m, &v[V], &v[U], &v[U]));
        TRY(kc_sub(m, &v[V], &v[V], &v[MU2]));
        TRY(kc_sub(m, &v[DY], &s->stat_y[i], &v[MY]));
        TRY(kc_mul(m, &v[T], &v[U], &v[U]));
        TRY(kc_add(m, &v[SUU], &v[SUU], &v[T]));
        TRY(kc_mul(m, &v[T], &v[U], &v[V]));
        TRY(kc_add(m, &v[SUV], &v[SUV], &v[T]));
        TRY(kc_mul(m, &v[T], &v[V], &v[V]));
        TRY(kc_add(m, &v[SVV], &v[SVV], &v[T]));
        TRY(kc_mul(m, &v[T], &v[U], &v[DY]));
        TRY(kc_add(m, &v[SUY], &v[SUY], &v[T]));
        TRY(kc_mul(m, &v[T], &v[V], &v[DY]));
        TRY(kc_add(m, &v[SVY], &v[SVY], &v[T]));
        TRY(kc_mul(m, &v[T], &v[DY], &v[DY]));
        TRY(kc_add(m, &v[SYY], &v[SYY], &v[T]));
    }
    TRY(kc_mul(m, &v[T], &v[SUU], &v[SVV]));
    TRY(kc_mul(m, &v[T2], &v[SUV], &v[SUV]));
    TRY(kc_sub(m, &v[DET], &v[T], &v[T2]));
    if (kc_is_zero(&v[DET])) {
        s->stat_why = "Quadratic regression needs at least three different x values.";
        goto out;
    }
    TRY(kc_mul(m, &v[T], &v[SUY], &v[SVV]));
    TRY(kc_mul(m, &v[T2], &v[SVY], &v[SUV]));
    TRY(kc_sub(m, &v[BETA], &v[T], &v[T2]));
    TRY(kc_div(m, &v[BETA], &v[BETA], &v[DET]));
    TRY(kc_mul(m, &v[T], &v[SVY], &v[SUU]));
    TRY(kc_mul(m, &v[T2], &v[SUY], &v[SUV]));
    TRY(kc_sub(m, &v[GAMMA], &v[T], &v[T2]));
    TRY(kc_div(m, &v[GAMMA], &v[GAMMA], &v[DET]));
    TRY(kc_mul(m, &v[T], &v[GAMMA], &v[MU2]));
    TRY(kc_sub(m, &v[ALPHA], &v[MY], &v[T]));
    /* a = α − β·mx + γ·mx² */
    TRY(kc_mul(m, &v[T], &v[BETA], &v[MX]));
    TRY(kc_sub(m, &v[A], &v[ALPHA], &v[T]));
    TRY(kc_mul(m, &v[T], &v[MX], &v[MX]));
    TRY(kc_mul(m, &v[T], &v[T], &v[GAMMA]));
    TRY(kc_add(m, &v[A], &v[A], &v[T]));
    /* b = β − 2γ·mx */
    TRY(kc_mul(m, &v[T], &v[GAMMA], &v[MX]));
    TRY(kc_add(m, &v[T], &v[T], &v[T]));
    TRY(kc_sub(m, &v[B], &v[BETA], &v[T]));
    keep(s, STAT_A, &v[A]);
    keep(s, STAT_B, &v[B]);
    keep(s, STAT_C, &v[GAMMA]);
    /* R² = (β·Suy + γ·Svy) / Syy: the part of the spread the curve explains */
    if (!kc_is_zero(&v[SYY])) {
        TRY(kc_mul(m, &v[T], &v[BETA], &v[SUY]));
        TRY(kc_mul(m, &v[T2], &v[GAMMA], &v[SVY]));
        TRY(kc_add(m, &v[T], &v[T], &v[T2]));
        TRY(kc_div(m, &v[T], &v[T], &v[SYY]));
        keep(s, STAT_R2, &v[T]);
    }
out:
    for (int i = 0; i < CNT; i++)
        kc_num_free(&v[i]);
    return e;
}

/* ------------------------------------------------------- the update -- */

/* EACH STATISTIC ON ITS OWN (audit 14, M5): one that leaves the range
 * (Σx² of 1E5001 is 1E10002) is left out with its own reason, and every
 * other is still worked out - the mean and the deviations never need Σx²,
 * and neither ever leaves the range when the data don't (|mean| and σ are
 * at most the largest |value|), so they are always given. */

enum term { TERM_X, TERM_X2, TERM_Y, TERM_Y2, TERM_XY };

/* Σ of one term over the data into sum (t: a temporary). */
static enum kc_err sum_of(const struct sci *s, struct kc_math *m, enum term term, kc_num *sum,
                          kc_num *t)
{
    kc_zero(sum);
    enum kc_err e = KC_OK;
    for (int i = 0; i < s->stat_count && e == KC_OK; i++) {
        const kc_num *x = &s->stat_x[i], *y = &s->stat_y[i];
        switch (term) {
        case TERM_X:  e = kc_add(m, sum, sum, x); continue;
        case TERM_Y:  e = kc_add(m, sum, sum, y); continue;
        case TERM_X2: e = kc_mul(m, t, x, x); break;
        case TERM_Y2: e = kc_mul(m, t, y, y); break;
        case TERM_XY: e = kc_mul(m, t, x, y); break;
        }
        if (e == KC_OK)
            e = kc_add(m, sum, sum, t);
    }
    return e;
}

/* One Σ statistic kept, or left out with why. */
static void keep_sum(struct sci *s, struct kc_math *m, enum sci_stat which, enum term term,
                     kc_num *sum, kc_num *t)
{
    m->why = NULL;
    enum kc_err e = sum_of(s, m, term, sum, t);
    if (e == KC_OK)
        keep(s, which, sum);
    else
        s->stat_value_why[which] = m->why != NULL ? m->why : kc_err_title(e);
}

/* The mean of x (or y): Σ / n, or, when Σ leaves the range, Σ (v / n),
 * whose every part and whole stay inside it. */
static enum kc_err mean_of(const struct sci *s, struct kc_math *m, bool y, const kc_num *n,
                           kc_num *mean, kc_num *t)
{
    const kc_num *v = y ? s->stat_y : s->stat_x;
    enum kc_err e = sum_of(s, m, y ? TERM_Y : TERM_X, mean, t);
    if (e == KC_OK)
        return kc_div(m, mean, mean, n);
    if (e == KC_E_MEMORY)
        return e;
    kc_zero(mean);
    e = KC_OK;
    for (int i = 0; i < s->stat_count && e == KC_OK; i++) {
        e = kc_div(m, t, &v[i], n);
        if (e == KC_OK)
            e = kc_add(m, mean, mean, t);
    }
    return e;
}

/* √(Σ (v − mean)² / d): σ with d = n, s with d = n − 1. When the squares
 * leave the range the values are first scaled by the largest |v| (S):
 * then every deviation is at most 2 and the answer, S·√(Σ (v/S − mean/S)²
 * / d), at most S. w: three temporaries. */
static enum kc_err deviation(const struct sci *s, struct kc_math *m, bool y, const kc_num *mean,
                             const kc_num *d, kc_num *out, kc_num *w)
{
    const kc_num *v = y ? s->stat_y : s->stat_x;
    kc_num *ss = &w[0], *u = &w[1], *scale = &w[2];
    enum kc_err e = KC_OK;
    bool scaled = false;
    for (int pass = 0; pass < 2; pass++) {
        kc_zero(ss);
        e = KC_OK;
        if (scaled) {
            /* S = max |v| (never 0 here: all-zero data have SS = 0) */
            kc_zero(scale);
            for (int i = 0; i < s->stat_count && e == KC_OK; i++) {
                int c = 0;
                e = kc_abs(m, u, &v[i]);
                if (e == KC_OK)
                    e = kc_compare(m, u, scale, &c);
                if (e == KC_OK && c > 0)
                    e = kc_copy(scale, u);
            }
            if (e == KC_OK && kc_is_zero(scale)) {
                kc_zero(out);
                return KC_OK;
            }
        }
        kc_num mu;                      /* the mean as the values are: scaled */
        kc_num_init(&mu);
        if (e == KC_OK)
            e = scaled ? kc_div(m, &mu, mean, scale) : kc_copy(&mu, mean);
        for (int i = 0; i < s->stat_count && e == KC_OK; i++) {
            e = scaled ? kc_div(m, u, &v[i], scale) : kc_copy(u, &v[i]);
            if (e == KC_OK)
                e = kc_sub(m, u, u, &mu);
            if (e == KC_OK)
                e = kc_mul(m, u, u, u);
            if (e == KC_OK)
                e = kc_add(m, ss, ss, u);
        }
        kc_num_free(&mu);
        if (e == KC_OK)
            e = kc_div(m, ss, ss, d);
        if (e == KC_OK)
            e = kc_sqrt(m, out, ss);
        if (e == KC_OK && scaled)
            e = kc_mul(m, out, out, scale);
        if (e != KC_OK && e != KC_E_MEMORY && !scaled) {
            scaled = true;              /* the squares left the range */
            continue;
        }
        break;
    }
    return e;
}

/* The median of the sorted values v[order[from]] .. v[order[from + k - 1]]
 * (k >= 1) into out: the middle one, or the mean of the two middle ones
 * worked out as a/2 + b/2 (never beyond the range when a and b aren't). */
static enum kc_err median_of(struct kc_math *m, const kc_num *v, const int *order, int from,
                             int k, kc_num *out, kc_num *t)
{
    if (k % 2 == 1)
        return kc_copy(out, &v[order[from + k / 2]]);
    kc_num two;
    kc_num_init(&two);
    enum kc_err e = kc_set_si(&two, 2);
    if (e == KC_OK)
        e = kc_div(m, out, &v[order[from + k / 2 - 1]], &two);
    if (e == KC_OK)
        e = kc_div(m, t, &v[order[from + k / 2]], &two);
    if (e == KC_OK)
        e = kc_add(m, out, out, t);
    kc_num_free(&two);
    return e;
}

/* Q1, the median and Q3 of the x values (K1261). */
static void keep_quartiles(struct sci *s, struct kc_math *m, kc_num *out, kc_num *t)
{
    int n = s->stat_count;
    static int order[SCI_STAT_MAX];
    /* insertion sort of the indexes: at most 200 values, once per change */
    for (int i = 0; i < n; i++) {
        int j = i;
        while (j > 0) {
            int c = 0;
            if (kc_compare(m, &s->stat_x[order[j - 1]], &s->stat_x[i], &c) != KC_OK || c <= 0)
                break;
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }
    static const enum sci_stat which[3] = { STAT_Q1_X, STAT_MEDIAN_X, STAT_Q3_X };
    int half = n / 2;                   /* each half; the middle one left out when odd */
    int from[3] = { 0, 0, n - half }, count[3] = { half, n, half };
    for (int q = 0; q < 3; q++) {
        if (count[q] == 0) {
            s->stat_value_why[which[q]] = "Quartiles need at least two values.";
            continue;
        }
        m->why = NULL;
        enum kc_err e = median_of(m, s->stat_x, order, from[q], count[q], out, t);
        if (e == KC_OK)
            keep(s, which[q], out);
        else
            s->stat_value_why[which[q]] = m->why != NULL ? m->why : kc_err_title(e);
    }
}

/* Work every statistic out again and keep it (after any change). */
static void stat_update(struct sci *s)
{
    s->stat_have = 0;
    s->stat_why = NULL;
    for (int i = 0; i < STAT_COUNT; i++)
        s->stat_value_why[i] = NULL;
    s->stat_generation++;
    struct kc_math m = s->env.m;
    m.complex_ok = false;
    m.why = NULL;
    enum { N, N1, SUM, T, MEAN, DEV, W0, W1, W2, CNT };
    kc_num v[CNT];
    for (int i = 0; i < CNT; i++)
        kc_num_init(&v[i]);
    enum kc_err e = KC_OK;
    int n = s->stat_count;
    if (kc_set_si(&v[N], n) != KC_OK) {
        s->stat_value_why[STAT_N] = kc_err_title(KC_E_MEMORY);
        goto out;
    }
    keep(s, STAT_N, &v[N]);
    if (n == 0)
        goto out;
    keep_sum(s, &m, STAT_SUM_X, TERM_X, &v[SUM], &v[T]);
    keep_sum(s, &m, STAT_SUM_X2, TERM_X2, &v[SUM], &v[T]);
    /* min and max: comparisons and copies, nothing that leaves the range */
    {
        int lo = 0, hi = 0;
        for (int i = 1; i < n; i++) {
            int c = 0;
            if (kc_compare(&m, &s->stat_x[i], &s->stat_x[lo], &c) == KC_OK && c < 0)
                lo = i;
            if (kc_compare(&m, &s->stat_x[i], &s->stat_x[hi], &c) == KC_OK && c > 0)
                hi = i;
        }
        keep(s, STAT_MIN_X, &s->stat_x[lo]);
        keep(s, STAT_MAX_X, &s->stat_x[hi]);
        if (s->stat_has_y) {
            lo = hi = 0;
            for (int i = 1; i < n; i++) {
                int c = 0;
                if (kc_compare(&m, &s->stat_y[i], &s->stat_y[lo], &c) == KC_OK && c < 0)
                    lo = i;
                if (kc_compare(&m, &s->stat_y[i], &s->stat_y[hi], &c) == KC_OK && c > 0)
                    hi = i;
            }
            keep(s, STAT_MIN_Y, &s->stat_y[lo]);
            keep(s, STAT_MAX_Y, &s->stat_y[hi]);
        }
    }
    keep_quartiles(s, &m, &v[SUM], &v[T]);
    bool have_n1 = n >= 2 && kc_set_si(&v[N1], n - 1) == KC_OK;
    for (int axis = 0; axis < (s->stat_has_y ? 2 : 1); axis++) {
        bool y = axis == 1;
        enum sci_stat mean_s = y ? STAT_MEAN_Y : STAT_MEAN_X;
        enum sci_stat sigma_s = y ? STAT_SIGMA_Y : STAT_SIGMA_X;
        enum sci_stat sample_s = y ? STAT_SY : STAT_SX;
        if (y) {
            keep_sum(s, &m, STAT_SUM_Y, TERM_Y, &v[SUM], &v[T]);
            keep_sum(s, &m, STAT_SUM_Y2, TERM_Y2, &v[SUM], &v[T]);
            keep_sum(s, &m, STAT_SUM_XY, TERM_XY, &v[SUM], &v[T]);
        }
        m.why = NULL;
        e = mean_of(s, &m, y, &v[N], &v[MEAN], &v[T]);
        if (e != KC_OK) {
            const char *why = m.why != NULL ? m.why : kc_err_title(e);
            s->stat_value_why[mean_s] = s->stat_value_why[sigma_s] = why;
            s->stat_value_why[sample_s] = why;
            continue;
        }
        keep(s, mean_s, &v[MEAN]);
        /* σ = √(SS / n), s = √(SS / (n − 1)) */
        m.why = NULL;
        e = deviation(s, &m, y, &v[MEAN], &v[N], &v[DEV], &v[W0]);
        if (e == KC_OK)
            keep(s, sigma_s, &v[DEV]);
        else
            s->stat_value_why[sigma_s] = m.why != NULL ? m.why : kc_err_title(e);
        if (n < 2 || !have_n1) {
            s->stat_value_why[sample_s] = n >= 2 ? kc_err_title(KC_E_MEMORY)
                                        : y ? "sy needs at least two values."
                                            : "sx needs at least two values.";
            continue;
        }
        m.why = NULL;
        e = deviation(s, &m, y, &v[MEAN], &v[N1], &v[DEV], &v[W0]);
        if (e == KC_OK)
            keep(s, sample_s, &v[DEV]);
        else
            s->stat_value_why[sample_s] = m.why != NULL ? m.why : kc_err_title(e);
    }
    e = KC_OK;
    if (!s->stat_has_y)
        goto out;
    /* the regression, on its own sums (fit_line, fit_quadratic) */
    s->stat_why = domain_problem(s, s->stat_fit);
    if (s->stat_why != NULL)
        goto out;
    if (n < 2) {
        s->stat_why = "A regression needs at least two points.";
        goto out;
    }
    m.why = NULL;
    e = s->stat_fit == FIT_QUADRATIC ? fit_quadratic(s, &m) : fit_line(s, &m, s->stat_fit);
    if (e != KC_OK && s->stat_why == NULL)
        s->stat_why = m.why != NULL ? m.why : kc_err_title(e);
out:
    for (int i = 0; i < CNT; i++)
        kc_num_free(&v[i]);
}

/* ----------------------------------------------------------- the list -- */

void sci_stat_init(struct sci *s)
{
    for (int i = 0; i < SCI_STAT_MAX; i++) {
        kc_num_init(&s->stat_x[i]);
        kc_num_init(&s->stat_y[i]);
    }
    for (int i = 0; i < STAT_COUNT; i++)
        kc_num_init(&s->stat_value[i]);
    s->stat_count = 0;
    s->stat_has_y = false;
    s->stat_fit = FIT_LINEAR;
    stat_update(s);
}

void sci_stat_free(struct sci *s)
{
    for (int i = 0; i < SCI_STAT_MAX; i++) {
        kc_num_free(&s->stat_x[i]);
        kc_num_free(&s->stat_y[i]);
    }
    for (int i = 0; i < STAT_COUNT; i++)
        kc_num_free(&s->stat_value[i]);
}

bool sci_stat_add(struct sci *s, const kc_num *x, const kc_num *y)
{
    if (s->stat_count < 0 || s->stat_count >= SCI_STAT_MAX) {
        s->message = "STAT holds 200 values at most.";
        return false;
    }
    if (x == NULL || !kc_is_real(x) || (y != NULL && !kc_is_real(y))) {
        s->message = "Only real numbers go into STAT.";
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
    int i = s->stat_count;
    if (kc_copy(&s->stat_x[i], x) != KC_OK) {
        s->message = kc_err_title(KC_E_MEMORY);
        return false;
    }
    if (y != NULL) {
        if (kc_copy(&s->stat_y[i], y) != KC_OK) {
            s->message = kc_err_title(KC_E_MEMORY);
            return false;
        }
    } else {
        kc_zero(&s->stat_y[i]);
    }
    if (s->stat_count == 0)
        s->stat_has_y = y != NULL;
    s->stat_count++;
    stat_update(s);
    return true;
}

void sci_stat_remove(struct sci *s, int index)
{
    if (index < 0 || index >= s->stat_count)
        return;
    /* the numbers move by swapping their bf_t: no copies, no allocations */
    for (int i = index; i + 1 < s->stat_count; i++) {
        kc_num t = s->stat_x[i];
        s->stat_x[i] = s->stat_x[i + 1];
        s->stat_x[i + 1] = t;
        t = s->stat_y[i];
        s->stat_y[i] = s->stat_y[i + 1];
        s->stat_y[i + 1] = t;
    }
    s->stat_count--;
    if (s->stat_count == 0)
        s->stat_has_y = false;
    stat_update(s);
}

void sci_stat_clear(struct sci *s)
{
    s->stat_count = 0;
    s->stat_has_y = false;
    stat_update(s);
}

void sci_stat_set_fit(struct sci *s, enum sci_fit fit)
{
    if ((unsigned)fit >= FIT_COUNT)
        return;
    s->stat_fit = fit;
    stat_update(s);
}

const kc_num *sci_stat_value(const struct sci *s, enum sci_stat which)
{
    if ((unsigned)which >= STAT_COUNT || !(s->stat_have & (1u << which)))
        return NULL;
    return &s->stat_value[which];
}

const char *sci_stat_why(const struct sci *s, enum sci_stat which)
{
    if ((unsigned)which >= STAT_COUNT || (s->stat_have & (1u << which)))
        return NULL;
    return s->stat_value_why[which];
}

const char *sci_stat_name(enum sci_stat which)
{
    static const char *const names[STAT_COUNT] = {
        "n", "mean x", "\xCE\xA3x", "\xCE\xA3x\xC2\xB2", "sx", "\xCF\x83x", "min x",
        "max x", "Q1 x", "median x", "Q3 x", "mean y", "\xCE\xA3y", "\xCE\xA3y\xC2\xB2",
        "\xCE\xA3xy", "sy", "\xCF\x83y", "min y", "max y", "a", "b", "c", "r", "R\xC2\xB2",
    };
    return (unsigned)which < STAT_COUNT ? names[which] : "?";
}

const char *sci_fit_name(enum sci_fit fit)
{
    static const char *const names[FIT_COUNT] = {
        "Linear", "Quadratic", "Logarithmic", "e exponential", "ab exponential", "Power",
        "Inverse",
    };
    return (unsigned)fit < FIT_COUNT ? names[fit] : "?";
}

const char *sci_fit_formula(enum sci_fit fit)
{
    static const char *const formulas[FIT_COUNT] = {
        "y = a + bx", "y = a + bx + cx\xC2\xB2", "y = a + b\xC2\xB7ln x",
        "y = a\xC2\xB7" "e^(bx)", "y = a\xC2\xB7" "b^x", "y = a\xC2\xB7x^b", "y = a + b/x",
    };
    return (unsigned)fit < FIT_COUNT ? formulas[fit] : "?";
}

bool sci_stat_add_result(struct sci *s, bool pair)
{
    if (!sci_has_real_result(s)) {
        s->message = "Work a real number out first: STAT takes the result shown.";
        return false;
    }
    return sci_stat_add(s, pair ? &s->env.x : &s->result, pair ? &s->result : NULL);
}
