/*
 * number.c - exact decimal <-> double conversion for the calculator, and
 * its maths helpers. See number.h for what and why.
 *
 * THE IDEA: BIG INTEGERS
 * A finite double is m * 2^e, with m an integer below 2^53 and e between
 * -1074 and 971. Both directions of conversion become integer problems:
 *
 *   double -> decimal: if e >= 0 the value IS the integer m << e. If
 *     e < 0, then m * 2^e = m * 5^-e / 10^-e: the integer m * 5^-e,
 *     with the decimal point moved -e places to the left. Either way we
 *     get an exact integer whose decimal digits we print. The biggest is
 *     m * 5^1074 (the smallest subnormal), about 2550 bits / 767 digits.
 *
 *   decimal -> double: "D times 10^k" with D the digits as an integer,
 *     i.e. the fraction (D * 5^k) / 1 or D / 5^-k, times 2^k. A binary long
 *     division of the two big integers gives a 64-bit quotient; the
 *     remainder says whether anything was cut off (the "sticky" bit);
 *     then the quotient is rounded to the 53 bits of a double.
 *
 *   decimal ARITHMETIC (calc_decimal_arith): each operand is turned into
 *     the shortest decimal that reads back as the same double (0.1, not
 *     0.1000000000000000055511151231257827), the operation is done on
 *     those decimals exactly, with big integers, and the exact result is
 *     rounded to the nearest double once. So 0.7 + 0.1 is the double
 *     nearest to 0.8 - not 0.7999999999999999, which is what adding the
 *     two binary approximations gives.
 *
 * Rounding to 53 bits uses round-half-to-even, the IEEE 754 default, so
 * the result is the same double a correct C library's strtod gives.
 *
 * The big integers live on the stack in fixed arrays (struct big): no
 * malloc, so nothing can fail at run time. Every operation checks the
 * capacity anyway and marks the number "overflowed" instead of writing
 * past the end; the callers treat that as an error. With the input limits
 * (CALC_PARSE_MAX, the double range) it never happens - the biggest number
 * needs about 2600 of the 5120 bits.
 */
#include "learnos.h"
#include "number.h"

/* ======================================================== big integers == */

#define BIG_LIMBS 160               /* 32-bit pieces: 5120 bits */

struct big {
    uint32_t limb[BIG_LIMBS];       /* least significant first            */
    int      n;                     /* limbs used; limb[n-1] != 0, or n=0 */
    bool     overflow;              /* an operation didn't fit (see above) */
};

static void big_set_u64(struct big *b, uint64_t v)
{
    b->overflow = false;
    b->n = 0;
    while (v != 0) {
        b->limb[b->n++] = (uint32_t)v;
        v >>= 32;
    }
}

static bool big_is_zero(const struct big *b)
{
    return b->n == 0;
}

/* b = b * m + add (m, add < 2^32). */
static void big_mul_add_small(struct big *b, uint32_t m, uint32_t add)
{
    uint64_t carry = add;
    for (int i = 0; i < b->n; i++) {
        uint64_t t = (uint64_t)b->limb[i] * m + carry;
        b->limb[i] = (uint32_t)t;
        carry = t >> 32;
    }
    if (carry != 0) {
        if (b->n == BIG_LIMBS) {
            b->overflow = true;
            return;
        }
        b->limb[b->n++] = (uint32_t)carry;
    }
}

/* b *= 5^e. 5^13 = 1220703125 is the largest power of 5 below 2^32. */
static void big_mul_pow5(struct big *b, unsigned e)
{
    static const uint32_t pow5[14] = {
        1u, 5u, 25u, 125u, 625u, 3125u, 15625u, 78125u, 390625u, 1953125u,
        9765625u, 48828125u, 244140625u, 1220703125u,
    };
    while (e >= 13 && !b->overflow) {
        big_mul_add_small(b, pow5[13], 0);
        e -= 13;
    }
    if (e > 0)
        big_mul_add_small(b, pow5[e], 0);
}

/* b <<= bits. */
static void big_shl(struct big *b, unsigned bits)
{
    if (b->n == 0)
        return;
    unsigned whole = bits / 32, part = bits % 32;
    /* Room for the shifted limbs plus one carry limb. */
    if ((unsigned)b->n + whole + 1 > BIG_LIMBS) {
        b->overflow = true;
        return;
    }
    int n = b->n;
    if (part == 0) {
        for (int i = n - 1; i >= 0; i--)
            b->limb[i + (int)whole] = b->limb[i];
    } else {
        b->limb[n + (int)whole] = b->limb[n - 1] >> (32 - part);
        for (int i = n - 1; i > 0; i--)
            b->limb[i + (int)whole] = b->limb[i] << part | b->limb[i - 1] >> (32 - part);
        b->limb[whole] = b->limb[0] << part;
        n++;
    }
    for (unsigned i = 0; i < whole; i++)
        b->limb[i] = 0;
    b->n = n + (int)whole;
    while (b->n > 0 && b->limb[b->n - 1] == 0)
        b->n--;
}

/* b >>= 1. */
static void big_shr1(struct big *b)
{
    for (int i = 0; i < b->n; i++)
        b->limb[i] = b->limb[i] >> 1 | (i + 1 < b->n ? b->limb[i + 1] << 31 : 0);
    while (b->n > 0 && b->limb[b->n - 1] == 0)
        b->n--;
}

/* Number of significant bits (0 for zero). */
static unsigned big_bit_length(const struct big *b)
{
    if (b->n == 0)
        return 0;
    return (unsigned)(b->n - 1) * 32 + (32 - (unsigned)__builtin_clz(b->limb[b->n - 1]));
}

/* -1, 0, 1 as a <, ==, > b. */
static int big_compare(const struct big *a, const struct big *b)
{
    if (a->n != b->n)
        return a->n < b->n ? -1 : 1;
    for (int i = a->n - 1; i >= 0; i--)
        if (a->limb[i] != b->limb[i])
            return a->limb[i] < b->limb[i] ? -1 : 1;
    return 0;
}

/* a -= b; requires a >= b. */
static void big_subtract(struct big *a, const struct big *b)
{
    int64_t borrow = 0;
    for (int i = 0; i < a->n; i++) {
        int64_t t = (int64_t)a->limb[i] - (i < b->n ? (int64_t)b->limb[i] : 0) - borrow;
        borrow = t < 0;
        a->limb[i] = (uint32_t)(t + (borrow ? (int64_t)1 << 32 : 0));
    }
    while (a->n > 0 && a->limb[a->n - 1] == 0)
        a->n--;
}

/* b /= d; returns the remainder. */
static uint32_t big_divmod_small(struct big *b, uint32_t d)
{
    uint64_t rem = 0;
    for (int i = b->n - 1; i >= 0; i--) {
        uint64_t cur = rem << 32 | b->limb[i];
        b->limb[i] = (uint32_t)(cur / d);
        rem = cur % d;
    }
    while (b->n > 0 && b->limb[b->n - 1] == 0)
        b->n--;
    return (uint32_t)rem;
}

/* ====================================================== double -> text == */

/* The bits of a double, and back (memcpy is how C says "same bits"). */
static uint64_t bits_of(double v)
{
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    return u;
}

static double double_of(uint64_t u)
{
    double v;
    memcpy(&v, &u, sizeof v);
    return v;
}

bool calc_is_finite(double v)
{
    return (bits_of(v) >> 52 & 0x7FF) != 0x7FF;
}

double calc_fabs(double v)
{
    return double_of(bits_of(v) & ~(1ull << 63));
}

double calc_sqrt(double v)
{
    double r;
    __asm__ ("sqrtsd %1, %0" : "=x"(r) : "x"(v));
    return r;
}

/* Every decimal digit of a positive finite double: 800 is more than the
 * 767 the smallest subnormal needs. */
#define EXACT_DIGITS_MAX 800

/*
 * The exact decimal expansion of a (positive, finite, non-zero):
 * digits[0..n) without leading or trailing zeros, the value being
 * d0.d1d2... * 10^(*exponent) (scientific notation: *exponent is the
 * power of ten of the first digit). Returns n, 0 on failure.
 */
static size_t exact_digits(double a, char *digits, int *exponent)
{
    uint64_t u = bits_of(a);
    uint64_t fraction = u & ((1ull << 52) - 1);
    int biased = (int)(u >> 52 & 0x7FF);
    uint64_t m;
    int e;
    if (biased == 0) {              /* subnormal: no hidden 1 bit */
        m = fraction;
        e = -1074;
    } else {
        m = fraction | 1ull << 52;
        e = biased - 1075;
    }
    if (m == 0)
        return 0;
    /* Smaller numbers, same value: drop trailing zero bits. */
    int tz = __builtin_ctzll(m);
    m >>= tz;
    e += tz;

    struct big n;
    big_set_u64(&n, m);
    int point = 0;                  /* value = n * 10^point */
    if (e >= 0) {
        big_shl(&n, (unsigned)e);
    } else {
        big_mul_pow5(&n, (unsigned)-e);
        point = e;
    }
    if (n.overflow)
        return 0;

    /* Peel off 9 digits at a time (the remainder of / 10^9), least
     * significant first, then write them out most significant first. */
    uint32_t chunks[EXACT_DIGITS_MAX / 9 + 2];
    size_t count = 0;
    while (!big_is_zero(&n)) {
        if (count == sizeof chunks / sizeof chunks[0])
            return 0;
        chunks[count++] = big_divmod_small(&n, 1000000000u);
    }
    size_t length = 0;
    for (size_t i = count; i-- > 0;) {
        char piece[9];
        uint32_t c = chunks[i];
        for (int d = 8; d >= 0; d--) {
            piece[d] = (char)('0' + c % 10);
            c /= 10;
        }
        int start = 0;
        if (i == count - 1)         /* no leading zeros in the top chunk */
            while (start < 8 && piece[start] == '0')
                start++;
        for (int d = start; d < 9; d++) {
            if (length == EXACT_DIGITS_MAX)
                return 0;
            digits[length++] = piece[d];
        }
    }
    /* Trailing zeros carry no information: move them into the exponent. */
    while (length > 1 && digits[length - 1] == '0') {
        length--;
        point++;
    }
    *exponent = (int)length - 1 + point;
    return length;
}

/*
 * Round digits[0..n) (value d0.d1... * 10^exponent) to at most `keep`
 * significant digits, half away from zero, into out. Updates *exponent
 * when rounding carries (9.99 -> 10.0) and returns the number of digits,
 * trailing zeros removed (always >= 1).
 */
static size_t round_digits(const char *digits, size_t n, size_t keep, char *out, int *exponent)
{
    if (keep < 1)
        keep = 1;
    size_t k = n < keep ? n : keep;
    memcpy(out, digits, k);
    if (n > keep && digits[keep] >= '5') {
        /* Exactly "5000..." is a tie: half away from zero rounds it up
         * too, so the rest of the digits don't matter. */
        size_t i = k;
        while (i > 0 && out[i - 1] == '9') {
            out[i - 1] = '0';
            i--;
        }
        if (i == 0) {               /* 999.. -> 1000.. */
            out[0] = '1';
            for (size_t j = 1; j < k; j++)
                out[j] = '0';
            (*exponent)++;
        } else {
            out[i - 1]++;
        }
    }
    while (k > 1 && out[k - 1] == '0')
        k--;
    return k;
}

/* A small output buffer that never overflows (it just stops). */
struct out {
    char  *text;
    size_t capacity, length;
};

static void put(struct out *o, char c)
{
    if (o->length + 1 < o->capacity)
        o->text[o->length] = c;
    o->length++;
}

/* Plain notation for d0.d1... * 10^exponent (k digits). */
static void write_plain(struct out *o, const char *d, size_t k, int exponent, bool group)
{
    if (exponent < 0) {
        put(o, '0');
        put(o, '.');
        for (int i = 0; i < -exponent - 1; i++)
            put(o, '0');
        for (size_t i = 0; i < k; i++)
            put(o, d[i]);
        return;
    }
    size_t int_digits = (size_t)exponent + 1;
    for (size_t i = 0; i < int_digits; i++) {
        put(o, i < k ? d[i] : '0');
        size_t left = int_digits - 1 - i;    /* digits still to come */
        if (group && left > 0 && left % 3 == 0)
            put(o, ',');
    }
    if (k > int_digits) {
        put(o, '.');
        for (size_t i = int_digits; i < k; i++)
            put(o, d[i]);
    }
}

/* Scientific notation: d0[.d1...]e+X. */
static void write_scientific(struct out *o, const char *d, size_t k, int exponent)
{
    put(o, d[0]);
    if (k > 1) {
        put(o, '.');
        for (size_t i = 1; i < k; i++)
            put(o, d[i]);
    }
    put(o, 'e');
    put(o, exponent < 0 ? '-' : '+');
    unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
    char tmp[8];
    int t = 0;
    do {
        tmp[t++] = (char)('0' + e % 10);
        e /= 10;
    } while (e != 0 && t < 8);
    while (t > 0)
        put(o, tmp[--t]);
}

static size_t finish(struct out *o)
{
    if (o->capacity > 0)
        o->text[o->length < o->capacity ? o->length : o->capacity - 1] = '\0';
    return o->length < o->capacity ? o->length : (o->capacity > 0 ? o->capacity - 1 : 0);
}

size_t calc_format(double v, char *text, size_t capacity, unsigned flags)
{
    struct out o = { text, capacity, 0 };
    bool group = (flags & CALC_FORMAT_GROUP) != 0;
    uint64_t u = bits_of(v);
    bool negative = (u >> 63) != 0;

    if (!calc_is_finite(v)) {
        const char *s = (u & ((1ull << 52) - 1)) != 0 ? "NaN" : negative ? "-Infinity"
                                                                         : "Infinity";
        while (*s)
            put(&o, *s++);
        return finish(&o);
    }
    if (v == 0) {                   /* +0 and -0 alike: never "-0" */
        put(&o, '0');
        return finish(&o);
    }

    char full[EXACT_DIGITS_MAX];
    int full_exponent;
    size_t n = exact_digits(calc_fabs(v), full, &full_exponent);
    if (n == 0) {                   /* can't happen (see the top) */
        put(&o, '?');
        return finish(&o);
    }
    if (negative)
        put(&o, '-');

    /* First: the CALC_DIGITS significant digits the display can hold. */
    char r[CALC_DIGITS + 1];
    int e = full_exponent;
    size_t k = round_digits(full, n, CALC_DIGITS, r, &e);

    if (e >= CALC_DIGITS) {
        /* 10^16 and up: the integer part alone needs more digits than
         * the display has. */
        write_scientific(&o, r, k, e);
    } else if (e >= 0) {
        write_plain(&o, r, k, e, group);
    } else if (-e - 1 + (int)k <= CALC_DIGITS) {
        /* A small number whose rounded digits fit in 16 decimal places
         * exactly ("0.000001", "0.0125"): show it as it is. */
        write_plain(&o, r, k, e, group);
    } else if (e >= -3) {
        /* 0.001 <= |v| < 1 with more digits than fit: round to 16 decimal
         * places instead, keeping plain notation (1/700 =
         * 0.0014285714285714), like the Windows calculator. Rounded from
         * the EXACT digits again, so there is no double rounding. */
        e = full_exponent;
        k = round_digits(full, n, (size_t)(CALC_DIGITS + full_exponent + 1), r, &e);
        write_plain(&o, r, k, e, group);
    } else {
        write_scientific(&o, r, k, e);
    }
    return finish(&o);
}

/* =========================================== exact values -> double == */

/*
 * The double nearest to q * 2^e2 (q != 0), where `sticky` says the true
 * value is a little MORE than that (bits below q that were cut off).
 * Rounds half to even; handles overflow (infinity) and subnormals.
 */
static double make_double(uint64_t q, int e2, bool sticky, bool negative)
{
    uint64_t sign = negative ? 1ull << 63 : 0;
    int lz = __builtin_clzll(q);
    q <<= lz;                       /* now 2^63 <= q < 2^64 */
    e2 -= lz;
    int e = e2 + 63;                /* value in [2^e, 2^(e+1)) */
    if (e > 1023)
        return double_of(sign | 0x7FFull << 52);

    /* How many low bits of q don't fit in the result: 11 for a normal
     * number (64 - 53), more for a subnormal one. */
    int shift = e >= -1022 ? 11 : 11 + (-1022 - e);
    uint64_t kept;
    bool up;
    if (shift > 64) {
        return double_of(sign);     /* below half the smallest subnormal */
    } else if (shift == 64) {
        kept = 0;
        uint64_t half = 1ull << 63;
        up = q > half || (q == half && sticky);
    } else {
        kept = q >> shift;
        uint64_t rem = q & ((1ull << shift) - 1), half = 1ull << (shift - 1);
        up = rem > half || (rem == half && (sticky || (kept & 1)));
    }
    kept += up;

    if (e >= -1022) {
        if (kept == 1ull << 53) {   /* rounded up to the next power of 2 */
            kept >>= 1;
            e++;
            if (e > 1023)
                return double_of(sign | 0x7FFull << 52);
        }
        return double_of(sign | (uint64_t)(e + 1023) << 52 | (kept & ((1ull << 52) - 1)));
    }
    /* Subnormal: exponent field 0, the bits are the fraction. If rounding
     * reached 2^52, those same bits are exactly the smallest normal. */
    return double_of(sign | kept);
}

/*
 * The double nearest to num / den * 2^e2 (den != 0). num and den are
 * used up. False only if a big integer overflowed (never, see the top).
 *
 * Long division with a quotient of 63-64 bits: scale num by 2^s (or den
 * by 2^-s) so that bitlen(num) = 63 + bitlen(den); then q = num / den
 * satisfies 2^62 < q < 2^64 - enough bits for 53 plus rounding, and the
 * remainder tells whether anything was cut off (the sticky bit).
 */
static bool rational_to_double(struct big *num, struct big *den, int e2, bool negative,
                               double *out)
{
    if (big_is_zero(num)) {
        *out = negative ? -0.0 : 0.0;
        return true;
    }
    int s = 63 + (int)big_bit_length(den) - (int)big_bit_length(num);
    if (s >= 0)
        big_shl(num, (unsigned)s);
    else
        big_shl(den, (unsigned)-s);
    /* Bit by bit, from bit 63 down: subtract den << bit if it fits. */
    big_shl(den, 63);
    if (num->overflow || den->overflow)
        return false;
    uint64_t q = 0;
    for (int bit = 63; bit >= 0; bit--) {
        if (big_compare(num, den) >= 0) {
            big_subtract(num, den);
            q |= 1ull << bit;
        }
        big_shr1(den);
    }
    *out = make_double(q, e2 - s, !big_is_zero(num), negative);
    return true;
}

/*
 * The double nearest to n * 10^e10. n is used up. Numbers far outside the
 * double range are decided from their size alone (cheap, and it keeps
 * the big integers small): log10(n) is about bitlen * 0.30103.
 */
static bool decimal_to_double(struct big *n, long e10, bool negative, double *out)
{
    double zero = negative ? -0.0 : 0.0;
    double infinity = double_of((negative ? 1ull << 63 : 0) | 0x7FFull << 52);
    unsigned bits = big_bit_length(n);
    if (bits == 0) {
        *out = zero;
        return true;
    }
    /* n >= 2^(bits-1) >= 10^((bits-1) * 0.30102): under-estimated. */
    if ((long)((uint64_t)(bits - 1) * 30102 / 100000) + e10 > 309) {
        *out = infinity;            /* >= 1e310 */
        return true;
    }
    /* n < 2^bits <= 10^ceil(bits * 0.30103): over-estimated. */
    if ((long)(((uint64_t)bits * 30103 + 99999) / 100000) + e10 < -324) {
        *out = zero;                /* < 1e-324: under half the smallest subnormal */
        return true;
    }
    /* 10^e = 5^e * 2^e: the 5s go into the big integers, the 2s into the
     * binary exponent. */
    struct big den;
    big_set_u64(&den, 1);
    if (e10 >= 0)
        big_mul_pow5(n, (unsigned)e10);
    else
        big_mul_pow5(&den, (unsigned)-e10);
    if (n->overflow || den.overflow)
        return false;
    return rational_to_double(n, &den, (int)e10, negative, out);
}

/* A big integer from decimal digit characters (9 at a time). */
static void big_from_digits(struct big *b, const char *digits, size_t n)
{
    big_set_u64(b, 0);
    for (size_t j = 0; j < n;) {
        uint32_t chunk = 0, scale = 1;
        for (int c = 0; c < 9 && j < n; c++, j++) {
            chunk = chunk * 10 + (uint32_t)(digits[j] - '0');
            scale *= 10;
        }
        big_mul_add_small(b, scale, chunk);
    }
}

/* ====================================================== text -> double == */

/* Skip spaces and tabs. */
/* Blanks around a pasted number: spaces, tabs and line ends (a line
 * copied from Notepad brings its newline along). */
static size_t skip_blanks(const char *t, size_t i, size_t n)
{
    while (i < n && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
        i++;
    return i;
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

bool calc_parse(const char *text, size_t length, double *out)
{
    if (text == NULL || out == NULL || length > CALC_PARSE_MAX)
        return false;
    size_t i = skip_blanks(text, 0, length);

    bool negative = false;
    if (i < length && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        i++;
    } else if (i + 2 < length && (uint8_t)text[i] == 0xE2 && (uint8_t)text[i + 1] == 0x88 &&
               (uint8_t)text[i + 2] == 0x92) {
        negative = true;            /* U+2212 MINUS SIGN, as we display it */
        i += 3;
    }

    /* The significant digits, as characters (at most `length` of them). */
    char digits[CALC_PARSE_MAX];
    size_t nd = 0;
    long fraction_digits = 0;       /* how many digits came after the point */
    bool any_digit = false;

    /* Integer part, maybe with thousands separators: "1,234,567". The
     * first group has 1-3 digits, every later one exactly 3. */
    size_t group_length = 0;
    bool grouped = false;
    while (i < length && (is_digit(text[i]) || text[i] == ',')) {
        if (text[i] == ',') {
            if (group_length == 0 || group_length > 3 || (grouped && group_length != 3))
                return false;
            grouped = true;
            group_length = 0;
        } else {
            any_digit = true;
            group_length++;
            if (nd > 0 || text[i] != '0')
                digits[nd++] = text[i];
        }
        i++;
    }
    if (grouped && group_length != 3)
        return false;

    if (i < length && text[i] == '.') {
        i++;
        while (i < length && is_digit(text[i])) {
            any_digit = true;
            if (nd > 0 || text[i] != '0')
                digits[nd++] = text[i];
            fraction_digits++;      /* leading zeros count too: 0.05 */
            i++;
        }
    }
    if (!any_digit)
        return false;

    /* Exponent. Saturated: 1e999999999 is just "too big". */
    long exponent = 0;
    if (i < length && (text[i] == 'e' || text[i] == 'E')) {
        i++;
        bool exp_negative = false;
        if (i < length && (text[i] == '+' || text[i] == '-')) {
            exp_negative = text[i] == '-';
            i++;
        }
        if (i >= length || !is_digit(text[i]))
            return false;
        while (i < length && is_digit(text[i])) {
            if (exponent < 100000)
                exponent = exponent * 10 + (text[i] - '0');
            i++;
        }
        if (exp_negative)
            exponent = -exponent;
    }
    i = skip_blanks(text, i, length);
    if (i != length)
        return false;

    /* value = digits * 10^k; trailing zeros only make the integer bigger. */
    long k = exponent - fraction_digits;
    while (nd > 0 && digits[nd - 1] == '0') {
        nd--;
        k++;
    }
    struct big d;
    big_from_digits(&d, digits, nd);
    return decimal_to_double(&d, k, negative, out);
}

/* ================================================ decimal arithmetic == */

/* A decimal number: (-1)^negative * n * 10^exponent. */
struct decimal {
    struct big n;
    long       exponent;
    bool       negative;
};

/*
 * The SHORTEST decimal that reads back as exactly v: the number the user
 * typed (0.1 for the double 0.1000000000000000055...), or for a computed
 * value the fewest digits that identify it (never more than 17, which
 * always suffice for a double).
 */
static bool shortest_decimal(double v, struct decimal *out)
{
    out->negative = (bits_of(v) >> 63) != 0;
    out->exponent = 0;
    big_set_u64(&out->n, 0);
    if (v == 0)
        return true;
    double a = calc_fabs(v);
    char full[EXACT_DIGITS_MAX];
    int full_exponent;
    size_t n = exact_digits(a, full, &full_exponent);
    if (n == 0)
        return false;
    for (size_t keep = 1; keep <= 17; keep++) {
        char r[17];
        int e = full_exponent;
        size_t k = round_digits(full, n, keep, r, &e);
        struct big b;
        double back;
        big_from_digits(&b, r, k);
        if (!decimal_to_double(&b, (long)e - (long)(k - 1), false, &back))
            return false;
        if (back == a) {
            big_from_digits(&out->n, r, k);
            out->exponent = (long)e - (long)(k - 1);
            return true;
        }
    }
    return false;                   /* can't happen: 17 digits always work */
}

/* a += b. */
static void big_add(struct big *a, const struct big *b)
{
    uint64_t carry = 0;
    int n = a->n > b->n ? a->n : b->n;
    for (int i = 0; i < n; i++) {
        uint64_t t = (uint64_t)(i < a->n ? a->limb[i] : 0) + (i < b->n ? b->limb[i] : 0) + carry;
        a->limb[i] = (uint32_t)t;
        carry = t >> 32;
    }
    a->n = n;
    if (carry != 0) {
        if (n == BIG_LIMBS) {
            a->overflow = true;
            return;
        }
        a->limb[a->n++] = (uint32_t)carry;
    }
}

/* out = a * b (out must not be a or b). */
static void big_multiply(struct big *out, const struct big *a, const struct big *b)
{
    big_set_u64(out, 0);
    if (a->n == 0 || b->n == 0)
        return;
    if (a->n + b->n > BIG_LIMBS) {
        out->overflow = true;
        return;
    }
    for (int i = 0; i < a->n + b->n; i++)
        out->limb[i] = 0;
    for (int i = 0; i < a->n; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < b->n; j++) {
            uint64_t t = (uint64_t)a->limb[i] * b->limb[j] + out->limb[i + j] + carry;
            out->limb[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        out->limb[i + b->n] = (uint32_t)carry;
    }
    out->n = a->n + b->n;
    while (out->n > 0 && out->limb[out->n - 1] == 0)
        out->n--;
}

/* b *= 10^e. */
static void big_mul_pow10(struct big *b, unsigned e)
{
    big_mul_pow5(b, e);
    big_shl(b, e);
}

bool calc_decimal_arith(double a, char op, double b, double *out)
{
    if (!calc_is_finite(a) || !calc_is_finite(b))
        return false;
    struct decimal x, y;
    if (!shortest_decimal(a, &x) || !shortest_decimal(b, &y))
        return false;

    switch (op) {
    case '+':
    case '-': {
        if (op == '-')
            y.negative = !y.negative;
        /* Line the decimal points up: both at the smaller exponent. */
        long e = x.exponent < y.exponent ? x.exponent : y.exponent;
        big_mul_pow10(&x.n, (unsigned)(x.exponent - e));
        big_mul_pow10(&y.n, (unsigned)(y.exponent - e));
        if (x.n.overflow || y.n.overflow)
            return false;
        bool negative;
        if (x.negative == y.negative) {
            big_add(&x.n, &y.n);
            negative = x.negative;
        } else if (big_compare(&x.n, &y.n) >= 0) {
            big_subtract(&x.n, &y.n);
            negative = x.negative;
        } else {
            big_subtract(&y.n, &x.n);
            x.n = y.n;
            negative = y.negative;
        }
        if (x.n.overflow)
            return false;
        if (big_is_zero(&x.n)) {
            *out = 0.0;             /* an exact zero: x - x */
            return true;
        }
        return decimal_to_double(&x.n, e, negative, out);
    }
    case '*': {
        struct big product;
        big_multiply(&product, &x.n, &y.n);
        if (product.overflow)
            return false;
        return decimal_to_double(&product, x.exponent + y.exponent, x.negative != y.negative,
                                 out);
    }
    case '/': {
        if (big_is_zero(&y.n))
            return false;           /* the caller reports division by zero */
        /* x / y = (xn / yn) * 10^(xe - ye) = (xn * 5^k / yn) * 2^k for
         * k >= 0, or xn / (yn * 5^-k) * 2^k for k < 0. */
        long k = x.exponent - y.exponent;
        if (k >= 0)
            big_mul_pow5(&x.n, (unsigned)k);
        else
            big_mul_pow5(&y.n, (unsigned)-k);
        if (x.n.overflow || y.n.overflow)
            return false;
        return rational_to_double(&x.n, &y.n, (int)k, x.negative != y.negative, out);
    }
    default:
        return false;
    }
}

int calc_significant_digits(double v)
{
    if (v == 0 || !calc_is_finite(v))
        return 0;
    char full[EXACT_DIGITS_MAX], r[CALC_DIGITS + 1];
    int e;
    size_t n = exact_digits(calc_fabs(v), full, &e);
    if (n == 0)
        return 0;
    return (int)round_digits(full, n, CALC_DIGITS, r, &e);
}
