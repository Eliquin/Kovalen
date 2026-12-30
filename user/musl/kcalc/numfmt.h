/*
 * numfmt.h - how KCalculator's Scientific view writes a number: the
 * notations (Norm, Fix, Sci, Eng, chosen in FSE), and the other ways a
 * result can be shown - D°M′S, fractions (a b/c and d/c), recurring
 * decimals, BIN/OCT/DEC/HEX with a word size, complex numbers as a + bi
 * or r∠θ. docs/KCALCULATOR.md section 4 shows each with examples.
 *
 * Every function writes SHOWN text (UTF-8 with the true minus sign −,
 * ×10 and superscript exponents, digit groups) or PLAIN text (ASCII,
 * read back by kc_expr_from_text: "-1.5E-7", "3+1/4", "0b1010"), always
 * NUL-terminated and cut at the capacity. A way of showing that doesn't
 * fit the number (a fraction of an irrational number, BIN of 0.5) is not
 * faked: the function returns false with the reason, and the caller shows
 * the decimal form and says why.
 */
#ifndef KCALC_NUMFMT_H
#define KCALC_NUMFMT_H

#include "kcmath.h"

#define KC_NUM_TEXT_MAX 512             /* any formatted number fits         */

enum kc_notation { KC_NORM, KC_FIX, KC_SCI, KC_ENG };

struct kc_format {
    enum kc_notation notation;
    int digits;                         /* NORM: most significant digits shown
                                           (1-40, normally 20); FIX: decimals
                                           (0-15); SCI and ENG: significant
                                           digits (1-20)                      */
    bool group;                         /* digit groups of three: 1 234 567   */
};

enum kc_show {
    KC_SHOW_DECIMAL,                    /* the notation above                 */
    KC_SHOW_EXPONENT,                   /* x⇔E: always with ×10ⁿ (Sci)        */
    KC_SHOW_DMS,                        /* 117°13′5.52″                       */
    KC_SHOW_MIXED,                      /* a b/c: 3 1/4                       */
    KC_SHOW_IMPROPER,                   /* d/c:  13/4                         */
    KC_SHOW_RECURRING,                  /* 0.1(6): the repeating digits       */
    KC_SHOW_BASE,                       /* BIN, OCT, DEC, HEX                 */
    KC_SHOW_POLAR,                      /* r∠θ for a complex number           */
};

/* What a call needs besides the number. */
struct kc_view_opts {
    struct kc_format format;
    enum kc_show show;
    int base;                           /* KC_SHOW_BASE: 2, 8, 10 or 16       */
    int word_bits;                      /* KC_SHOW_BASE: 8, 16, 32 or 64      */
    enum kc_angle angle;                /* the unit of θ in r∠θ               */
};

/* The largest denominator a fraction may have, and the longest period a
 * recurring decimal is shown with. */
#define KC_FRACTION_MAX_DEN 1000000000LL
#define KC_PERIOD_MAX       60

/* Write v. Returns true, or false with *why set (out then holds the
 * decimal form, so there is always something to show). */
bool kc_format_num(const kc_num *v, const struct kc_view_opts *o, bool plain, char *out,
                   size_t capacity, const char **why);

/* One real number in a notation (the parts of the above). */
size_t kc_format_real(const bf_t *x, const struct kc_format *f, bool plain, char *out,
                      size_t capacity);

/* The defaults: Norm, 20 digits, grouped. */
struct kc_format kc_format_default(void);

#endif
