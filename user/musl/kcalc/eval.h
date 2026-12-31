/*
 * eval.h - KCalculator's parser and evaluator: a token list (expr.h) to a
 * tree, the tree to a number (kcmath.h) (docs/KCALCULATOR.md section 4).
 *
 * THE GRAMMAR, loosest first (a real parser - precedence climbing - not a
 * pocket calculator's left-to-right chain):
 *
 *   comparison   a = b, a ≠ b, a < b, a > b, a ≤ b, a ≥ b   (1 or 0)
 *   sum          a + b, a − b
 *   product      a × b, a ÷ b, a mod b
 *   polar        r ∠ θ
 *   implied      2π, 3(4 + 1), 2 sin(30), X Y: multiplication without a
 *                sign binds tighter than × and ÷ (1 ÷ 2π is 1 ÷ (2π))
 *   converted    x in→cm: a unit conversion takes the sign along
 *                (−40 °F→°C is −40)
 *   prefix       −x, +x, √x, ³√x                (−2² is −4; √2² is 2)
 *   power        a ^ b, n ˣ√ x                  (right to left: 2^3^2 = 2^9)
 *   postfix      x!, x%, x², x³, x⁻¹, x°, x′, x″, xʳ, xᵍ, SI prefixes;
 *                30°15′20″ is one angle
 *   primary      numbers (12.5E−3, 0x1F), π e i Ans X Y M Ran# ∞ constants,
 *                f(a, b, ...), ( ... )
 *
 * Closing parentheses may be left out at the end. Every refusal says where
 * (the token index, for the editor's cursor) and why.
 *
 * LIMITS: KC_NODES_MAX tree nodes, nesting KC_DEPTH_MAX deep, and a step
 * budget per evaluation (KC_STEPS_MAX) so that no calculation (a large Σ,
 * an integral of a wild function) can freeze the window: past it the
 * answer is "Took too long", never a hang.
 */
#ifndef KCALC_EVAL_H
#define KCALC_EVAL_H

#include "expr.h"
#include "kcmath.h"

#define KC_NODES_MAX 512
#define KC_DEPTH_MAX 64
#define KC_STEPS_MAX 400000
/* Costly functions count their loop rounds (kc_math.work); this many make
 * one step. Measured on the build machine: a step of sin(X) inside Σ takes
 * about 2.5 µs; a round of n! about 0.06 µs, so 16 rounds a step leaves
 * Σ(3000!, 1, 1E5) refused in under a second, not run for 18. */
#define KC_WORK_PER_STEP 16

/* What the evaluator reads: the modes, the variables and a random source. */
struct kc_env {
    struct kc_math m;
    kc_num ans, x, y, mem;
    uint64_t rng[4];                    /* xoshiro256** state for Ran#      */
    /* the step budget of the next evaluation: 0 means KC_STEPS_MAX; a
     * caller that shares one budget among several evaluations (TABLE) sets
     * what is left, so the whole stays within one calculation's time */
    long steps_max;
    /* filled by an evaluation */
    long steps;
    const kc_num *bound_x;              /* X inside ∫ Σ Π d/dx lim SOLVE    */
};

void kc_env_init(struct kc_env *env);
void kc_env_free(struct kc_env *env);
void kc_env_seed(struct kc_env *env, uint64_t seed);

/* The outcome of an evaluation. */
struct kc_result {
    enum kc_err err;
    int where;                          /* token index of a syntax error, else -1 */
    const char *why;                    /* the reason, for a person or an agent    */
    bool boolean;                       /* a comparison: the value is 1 or 0       */
    bool approximate;                   /* ∫ d/dx lim SOLVE: not exact to the
                                           digits shown (the view says ≈)         */
    double error;                       /* their estimated absolute error, or 0    */
};

/* Evaluate e into *value (initialised by the caller). */
struct kc_result kc_evaluate(struct kc_env *env, const struct kc_expr *e, kc_num *value);

/* Evaluate e with X set to x (TABLE, and the selftest). */
struct kc_result kc_evaluate_at(struct kc_env *env, const struct kc_expr *e, const kc_num *x,
                                kc_num *value);

/* The registered evaluator of constants and conversions (consts.c). */
struct kc_tables {
    int constants;
    enum kc_err (*constant)(struct kc_math *m, int index, kc_num *out);
    int conversions;
    enum kc_err (*convert)(struct kc_math *m, int index, const kc_num *in, kc_num *out);
};
void kc_eval_set_tables(const struct kc_tables *t);

#endif
