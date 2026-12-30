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
 * 1E10000) refuses that statistic with the reason, never a wrong number.
 *
 * COST. The statistics are worked out once after each change of the data
 * or of the regression (stat_update) and kept: the dialog draws what is
 * kept, so nothing is recomputed per frame.
 */
#include "sci.h"
#include <string.h>

/* The temporaries one update needs. */
enum {
    V_SUM_X, V_SUM_Y, V_SUM_X2, V_SUM_Y2, V_SUM_XY, V_MEAN_X, V_MEAN_Y, V_SSX, V_SSY,
    V_N, V_N1, V_T, V_U, V_W, V_MIN, V_MAX,
    V_COUNT
};

struct work {
    kc_num v[V_COUNT];
};

static void work_init(struct work *w)
{
    for (int i = 0; i < V_COUNT; i++)
        kc_num_init(&w->v[i]);
}

static void work_free(struct work *w)
{
    for (int i = 0; i < V_COUNT; i++)
        kc_num_free(&w->v[i]);
}

/* Keep a statistic: copy it into the table and mark it there. */
static void keep(struct sci *s, enum sci_stat which, const kc_num *v)
{
    if (kc_copy(&s->stat_value[which], v) == KC_OK)
        s->stat_have |= 1u << which;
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

/* Work every statistic out again and keep it (after any change). */
static void stat_update(struct sci *s)
{
    s->stat_have = 0;
    s->stat_why = NULL;
    s->stat_generation++;
    struct kc_math m = s->env.m;
    m.complex_ok = false;
    m.why = NULL;
    struct work w;
    work_init(&w);
    kc_num *v = w.v;
    enum kc_err e = KC_OK;
    int n = s->stat_count;
    TRY(kc_set_si(&v[V_N], n));
    keep(s, STAT_N, &v[V_N]);
    if (n == 0)
        goto out;
    for (int i = 0; i < n; i++) {
        const kc_num *x = &s->stat_x[i], *y = &s->stat_y[i];
        TRY(kc_add(&m, &v[V_SUM_X], &v[V_SUM_X], x));
        TRY(kc_mul(&m, &v[V_T], x, x));
        TRY(kc_add(&m, &v[V_SUM_X2], &v[V_SUM_X2], &v[V_T]));
        int c = 0;
        if (i == 0 || (kc_compare(&m, x, &v[V_MIN], &c) == KC_OK && c < 0))
            TRY(kc_copy(&v[V_MIN], x));
        if (i == 0 || (kc_compare(&m, x, &v[V_MAX], &c) == KC_OK && c > 0))
            TRY(kc_copy(&v[V_MAX], x));
        if (s->stat_has_y) {
            TRY(kc_add(&m, &v[V_SUM_Y], &v[V_SUM_Y], y));
            TRY(kc_mul(&m, &v[V_T], y, y));
            TRY(kc_add(&m, &v[V_SUM_Y2], &v[V_SUM_Y2], &v[V_T]));
            TRY(kc_mul(&m, &v[V_T], x, y));
            TRY(kc_add(&m, &v[V_SUM_XY], &v[V_SUM_XY], &v[V_T]));
        }
    }
    keep(s, STAT_SUM_X, &v[V_SUM_X]);
    keep(s, STAT_SUM_X2, &v[V_SUM_X2]);
    keep(s, STAT_MIN_X, &v[V_MIN]);
    keep(s, STAT_MAX_X, &v[V_MAX]);
    TRY(kc_div(&m, &v[V_MEAN_X], &v[V_SUM_X], &v[V_N]));
    keep(s, STAT_MEAN_X, &v[V_MEAN_X]);
    if (s->stat_has_y) {
        keep(s, STAT_SUM_Y, &v[V_SUM_Y]);
        keep(s, STAT_SUM_Y2, &v[V_SUM_Y2]);
        keep(s, STAT_SUM_XY, &v[V_SUM_XY]);
        TRY(kc_div(&m, &v[V_MEAN_Y], &v[V_SUM_Y], &v[V_N]));
        keep(s, STAT_MEAN_Y, &v[V_MEAN_Y]);
    }
    /* the second pass: squared deviations from the means */
    for (int i = 0; i < n; i++) {
        TRY(kc_sub(&m, &v[V_U], &s->stat_x[i], &v[V_MEAN_X]));
        TRY(kc_mul(&m, &v[V_U], &v[V_U], &v[V_U]));
        TRY(kc_add(&m, &v[V_SSX], &v[V_SSX], &v[V_U]));
        if (s->stat_has_y) {
            TRY(kc_sub(&m, &v[V_U], &s->stat_y[i], &v[V_MEAN_Y]));
            TRY(kc_mul(&m, &v[V_U], &v[V_U], &v[V_U]));
            TRY(kc_add(&m, &v[V_SSY], &v[V_SSY], &v[V_U]));
        }
    }
    /* σ = √(SS / n), s = √(SS / (n − 1)) */
    TRY(kc_div(&m, &v[V_W], &v[V_SSX], &v[V_N]));
    TRY(kc_sqrt(&m, &v[V_W], &v[V_W]));
    keep(s, STAT_SIGMA_X, &v[V_W]);
    if (s->stat_has_y) {
        TRY(kc_div(&m, &v[V_W], &v[V_SSY], &v[V_N]));
        TRY(kc_sqrt(&m, &v[V_W], &v[V_W]));
        keep(s, STAT_SIGMA_Y, &v[V_W]);
    }
    if (n >= 2) {
        TRY(kc_set_si(&v[V_N1], n - 1));
        TRY(kc_div(&m, &v[V_W], &v[V_SSX], &v[V_N1]));
        TRY(kc_sqrt(&m, &v[V_W], &v[V_W]));
        keep(s, STAT_SX, &v[V_W]);
        if (s->stat_has_y) {
            TRY(kc_div(&m, &v[V_W], &v[V_SSY], &v[V_N1]));
            TRY(kc_sqrt(&m, &v[V_W], &v[V_W]));
            keep(s, STAT_SY, &v[V_W]);
        }
    }
    if (!s->stat_has_y)
        goto out;
    /* the regression */
    s->stat_why = domain_problem(s, s->stat_fit);
    if (s->stat_why != NULL)
        goto out;
    if (n < 2) {
        s->stat_why = "A regression needs at least two points.";
        goto out;
    }
    e = s->stat_fit == FIT_QUADRATIC ? fit_quadratic(s, &m) : fit_line(s, &m, s->stat_fit);
out:
    if (e != KC_OK && s->stat_has_y && s->stat_why == NULL)
        s->stat_why = m.why != NULL ? m.why : kc_err_title(e);
    work_free(&w);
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

const char *sci_stat_name(enum sci_stat which)
{
    static const char *const names[STAT_COUNT] = {
        "n", "mean x", "\xCE\xA3x", "\xCE\xA3x\xC2\xB2", "sx", "\xCF\x83x", "min x",
        "max x", "mean y", "\xCE\xA3y", "\xCE\xA3y\xC2\xB2", "\xCE\xA3xy", "sy",
        "\xCF\x83y", "a", "b", "c", "r", "R\xC2\xB2",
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
