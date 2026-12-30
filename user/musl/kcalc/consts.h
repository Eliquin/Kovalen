/*
 * consts.h - KCalculator's physical constants (CNST) and unit conversions
 * (CONV).
 *
 * THE CONSTANTS are CODATA 2022, the adjustment NIST published in May
 * 2024 (physics.nist.gov/constants; values checked against its "allascii"
 * table, 29 December 2026). Since the 2019 SI, c, h, e, k, N_A and the
 * standard values (g₀, atm) are exact; constants made from them (ħ, R, F,
 * σ, Φ₀, G₀, K_J, R_K, V_m, b) are worked out here to the calculator's full
 * precision, not copied as the table's truncated "1.054 571 817..." The
 * measured ones carry the table's digits; their standard uncertainty is
 * listed in docs/KCALCULATOR.md and shown in the CNST menu.
 *
 * THE CONVERSIONS use the exact definitions (1 in = 2.54 cm, 1 lb =
 * 0.453 592 37 kg, 1 US gallon = 231 in³, 1 cal = 4.184 J ...), so a
 * conversion and its way back give the number again. Temperatures are
 * offsets as well as factors (°C, °F, K).
 *
 * consts_install() registers both tables with the parser (expr.h) and
 * the evaluator (eval.h).
 */
#ifndef KCALC_CONSTS_H
#define KCALC_CONSTS_H

#include "eval.h"

struct kc_constant_info {
    const char *shown;                  /* "ħ", "ε₀"                           */
    const char *plain;                  /* "#hbar": read back by the parser    */
    const char *name;                   /* "reduced Planck constant"           */
    const char *unit;                   /* "J s"                               */
    const char *uncertainty;            /* "exact" or "0.000 000 0028E-31"     */
};

struct kc_conversion_info {
    const char *shown;                  /* "in→cm"                             */
    const char *plain;                  /* "[in>cm]"                           */
    const char *name;                   /* "inches to centimetres"             */
    const char *group;                  /* "Length"                            */
};

int consts_count(void);
const struct kc_constant_info *consts_info(int index);
int conversions_count(void);
const struct kc_conversion_info *conversions_info(int index);

/* The value of constant `index` (KC_PREC bits). */
enum kc_err consts_value(struct kc_math *m, int index, kc_num *out);
/* Convert `in` with conversion `index`. */
enum kc_err conversions_apply(struct kc_math *m, int index, const kc_num *in, kc_num *out);

/* Register both tables with expr.c and eval.c (once, at the start). */
void consts_install(void);

#endif
