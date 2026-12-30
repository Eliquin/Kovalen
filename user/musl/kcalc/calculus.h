/*
 * calculus.h - KCalculator's numerical calculus: ∫ (tanh-sinh quadrature),
 * d/dx (central differences with Richardson extrapolation), lim (two-sided
 * extrapolation), SOLVE (Brent's method on a bracket, found from a guess
 * when none is given) (docs/KCALCULATOR.md section 6).
 *
 * Each takes the function as a callback - the evaluator's subtree with X
 * bound - and answers with the value AND how sure it is: an error
 * estimate, and `approximate` when the estimate is above what the display
 * shows (the view then says "≈", not "="). When the method can't give an
 * answer it refuses with a reason (no sign change found, the sides of a
 * limit differ, the integral doesn't settle), never a made-up number.
 */
#ifndef KCALC_CALCULUS_H
#define KCALC_CALCULUS_H

#include "kcmath.h"

typedef enum kc_err (*kc_fx)(void *user, const kc_num *x, kc_num *out);

struct kc_calc_out {
    bool approximate;                   /* the error estimate is visible     */
    double error;                       /* estimated absolute error          */
};

/* A bound: a number or +-infinity (inf = 1 or -1). */
struct kc_bound {
    const kc_num *value;
    int inf;
};

enum kc_err kc_integrate(struct kc_math *m, kc_fx f, void *user, struct kc_bound a,
                         struct kc_bound b, kc_num *out, struct kc_calc_out *info);
enum kc_err kc_derivative(struct kc_math *m, kc_fx f, void *user, const kc_num *at,
                          kc_num *out, struct kc_calc_out *info);
enum kc_err kc_limit(struct kc_math *m, kc_fx f, void *user, struct kc_bound at,
                     kc_num *out, struct kc_calc_out *info);
/* A root of f: in [lo, hi] when both are given (has_bracket), else near
 * guess (0 when none). */
enum kc_err kc_solve(struct kc_math *m, kc_fx f, void *user, const kc_num *guess,
                     const kc_num *lo, const kc_num *hi, bool has_bracket, kc_num *out,
                     struct kc_calc_out *info);

#endif
