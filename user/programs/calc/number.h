/*
 * number.h - numbers for the calculator: exact decimal formatting and
 * parsing of doubles, and the few maths functions the calculator needs.
 *
 * WHY NOT JUST printf("%g")?
 * LearnOS has no C library with floating point formatting: the shared
 * printf (src/lib/format.c) only knows integers, strings and pointers, and
 * there is no libm at all. A calculator lives and dies by how it shows
 * numbers, so this module does it itself - and does it EXACTLY:
 *
 *   - A double is a binary fraction m * 2^e. Every such number has a
 *     finite, exact decimal expansion (because 2^-1 = 0.5, 2^-2 = 0.25 ...
 *     each end after finitely many digits). We compute that expansion with
 *     big integers (number.c), then round it ONCE, correctly, to the
 *     digits shown. Rounding a long double, or multiplying by 10 in a
 *     loop, would add its own errors on top.
 *   - Parsing ("0.1" -> the double closest to 0.1) is done the same way:
 *     with big integers, so the result is the correctly rounded double,
 *     including the hard cases (halfway between two doubles, numbers near
 *     the overflow limit, tiny "subnormal" numbers).
 *
 * WHAT THE DISPLAY LOOKS LIKE (calc_format)
 *   - At most CALC_DIGITS (16) significant digits, rounded half away from
 *     zero. That hides the binary noise people know from other languages:
 *     0.1 + 0.2 is the double 0.30000000000000004441..., shown as "0.3".
 *   - Plain notation ("1,234.5", "0.00012") while the number fits in 16
 *     digits; scientific ("1.2345e+20", "1e-20") when it doesn't.
 *   - Never "-0": a value that rounds to zero is shown as "0".
 *   - Optional thousands separators (",") in the integer part.
 */
#ifndef CALC_NUMBER_H
#define CALC_NUMBER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Significant digits shown and accepted from the keyboard (as Windows'
 * standard calculator). A double holds 15-17 of them; 16 never shows more
 * than the double really knows for the numbers people type. */
#define CALC_DIGITS 16

/* Big enough for any formatted number: sign, 16 digits, 15 separators,
 * point, exponent ("e-324"), NUL. Rounded up generously. */
#define CALC_NUMBER_MAX 64

/* Longest text calc_parse accepts (pasted text). Longer is refused: no
 * real number needs more, and it bounds the big integers (number.c). */
#define CALC_PARSE_MAX 256

/* calc_format flags. */
#define CALC_FORMAT_GROUP 0x1   /* thousands separators: 1,234,567 */

/*
 * Write v as the calculator shows it into out (always NUL-terminated if
 * capacity > 0; CALC_NUMBER_MAX is always enough). Returns the length.
 * Infinities and NaN (the engine never shows them - they become
 * "Overflow"/"Invalid input" first) are written as "Infinity"/"NaN".
 */
size_t calc_format(double v, char *out, size_t capacity, unsigned flags);

/*
 * Parse a number: optional spaces, an optional sign ('+', '-' or the
 * Unicode minus U+2212), digits with an optional '.', optional thousands
 * separators (',' between digit groups of the integer part), an optional
 * exponent (e/E, optional sign, digits), optional spaces. Nothing else.
 * At most CALC_PARSE_MAX bytes.
 *
 * Returns true and the correctly rounded double in *out (+-infinity if the
 * number is too big for a double, a signed zero if it is too small),
 * false if the text isn't a number.
 */
bool calc_parse(const char *text, size_t length, double *out);

/*
 * Decimal arithmetic: a op b ('+', '-', '*', '/') worked out on the
 * DECIMAL numbers the operands stand for - each operand is read as the
 * shortest decimal that is exactly that double (the double 0.1 stands
 * for 0.1) - and the exact result rounded to the nearest double. This is
 * what makes 0.7 + 0.1 give 0.8 rather than 0.7999999999999999, and
 * 4.35 x 100 give 435 rather than 434.99999999999994: the binary
 * approximation errors of the operands don't add up.
 *
 * Returns false if it can't (an operand is not finite, division by zero:
 * the caller handles those), else true with the result in *out, which may
 * be +-infinity if the result is too big for a double.
 */
bool calc_decimal_arith(double a, char op, double b, double *out);

/* How many significant digits v shows on the display (after rounding to
 * CALC_DIGITS; trailing zeros don't count): 1 for 0.3, 16 for 1/3.
 * 0 for zero and non-finite values. */
int calc_significant_digits(double v);

/* ------------------------------------------------------------- maths -- */
/*
 * IEEE 754 helpers, by looking at the bits (no libm in LearnOS):
 * a double is 1 sign bit, 11 exponent bits, 52 fraction bits. Exponent
 * bits all ones = infinity (fraction 0) or NaN (fraction != 0).
 */
bool   calc_is_finite(double v);
double calc_fabs(double v);

/* The square root, correctly rounded (the SSE2 sqrtsd instruction, which
 * IEEE 754 requires to be exact-then-rounded). NaN for v < 0, which the
 * engine checks before calling. sqrt(-0) is -0 by IEEE rules. */
double calc_sqrt(double v);

#endif
