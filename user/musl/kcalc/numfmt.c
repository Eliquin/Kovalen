/*
 * numfmt.c - KCalculator's number formatting (numfmt.h says what each way
 * of showing does).
 *
 * The decimal digits come from LibBF's bf_ftoa, correctly rounded (half
 * away from zero, as calculators round) to the digits shown, in the form
 * "d.ddde±N"; everything after that - where the point goes, the digit
 * groups, ×10ⁿ, Eng's multiples of three - is laid out here from that
 * digit string and its exponent, so every notation rounds exactly once.
 */
#include "numfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINUS_SHOWN "\xE2\x88\x92"      /* − U+2212 */
#define DIGITS_MAX 48                   /* significant digits we ever ask for */

/* A bounded string builder: writes stop at capacity - 1, always ended. */
struct out {
    char *p;
    size_t cap, len;
};

static void put(struct out *o, const char *s)
{
    for (; *s != '\0'; s++) {
        if (o->len + 1 < o->cap)
            o->p[o->len] = *s;
        o->len++;
    }
    if (o->cap > 0)
        o->p[o->len < o->cap ? o->len : o->cap - 1] = '\0';
}

static void putc_(struct out *o, char c)
{
    char s[2] = { c, '\0' };
    put(o, s);
}

static size_t done(struct out *o)
{
    return o->len < o->cap ? o->len : (o->cap > 0 ? o->cap - 1 : 0);
}

struct kc_format kc_format_default(void)
{
    return (struct kc_format){ KC_NORM, KC_DIGITS_MAX, true };
}

/* The superscript of one ASCII digit or minus. */
static const char *superscript(char c)
{
    static const char *const digit[10] = {
        "\xE2\x81\xB0", "\xC2\xB9", "\xC2\xB2", "\xC2\xB3", "\xE2\x81\xB4",
        "\xE2\x81\xB5", "\xE2\x81\xB6", "\xE2\x81\xB7", "\xE2\x81\xB8", "\xE2\x81\xB9",
    };
    return c == '-' ? "\xE2\x81\xBB" : digit[c - '0'];
}

/* x as `count` significant digits (rounded half away from zero) and the
 * power of ten of the first: x = 0.d1d2d3... 10^(exp10 + 1). digits gets
 * '0'-'9' only, NUL-ended. False for a zero x (or no memory). */
static bool decimal_digits(const bf_t *x, int count, char *digits, long *exp10, bool *negative)
{
    if (count < 1)
        count = 1;
    if (count > DIGITS_MAX)
        count = DIGITS_MAX;
    *negative = x->sign != 0;
    if (bf_is_zero(x) || !bf_is_finite(x))
        return false;
    size_t len = 0;
    char *s = bf_ftoa(&len, x, 10, (limb_t)count,
                      BF_FTOA_FORMAT_FIXED | BF_FTOA_FORCE_EXP | BF_RNDNA);
    if (s == NULL)
        return false;
    /* "-d.ddddde±N" */
    const char *p = s;
    if (*p == '-')
        p++;
    int n = 0;
    for (; *p != '\0' && *p != 'e'; p++)
        if (*p >= '0' && *p <= '9' && n < DIGITS_MAX)
            digits[n++] = *p;
    digits[n] = '\0';
    *exp10 = *p == 'e' ? strtol(p + 1, NULL, 10) : 0;
    bf_free(kc_bf(), s);
    return n > 0;
}

/* Digits d[0..n) with the point after `point` of them (point may be <= 0
 * or > n: zeros are added), grouped in threes when asked. */
static void layout_plain(struct out *o, const char *d, int n, long point, bool group)
{
    if (point <= 0) {
        put(o, "0.");
        for (long i = 0; i < -point; i++) {
            if (group && i > 0 && i % 3 == 0)
                putc_(o, ' ');
            putc_(o, '0');
        }
        for (int i = 0; i < n; i++) {
            long at = -point + i;
            if (group && at > 0 && at % 3 == 0)
                putc_(o, ' ');
            putc_(o, d[i]);
        }
        return;
    }
    for (long i = 0; i < point; i++) {
        if (group && i > 0 && (point - i) % 3 == 0)
            putc_(o, ' ');
        putc_(o, i < n ? d[i] : '0');
    }
    if (point < n) {
        putc_(o, '.');
        for (long i = point; i < n; i++) {
            long at = i - point;
            if (group && at > 0 && at % 3 == 0)
                putc_(o, ' ');
            putc_(o, d[i]);
        }
    }
}

static void put_exponent(struct out *o, long e, bool plain)
{
    char text[24];
    snprintf(text, sizeof text, "%ld", e);
    if (plain) {
        putc_(o, 'E');
        put(o, text);
        return;
    }
    put(o, "\xC3\x97" "10");            /* ×10 */
    for (const char *p = text; *p != '\0'; p++)
        put(o, superscript(*p));
}

static int trim_zeros(char *d, int n, int keep)
{
    while (n > keep && d[n - 1] == '0')
        n--;
    d[n] = '\0';
    return n;
}

/* Fix: `decimals` digits after the point. */
static void format_fixed(struct out *o, const bf_t *x, int decimals, bool plain, bool group)
{
    char *s = bf_ftoa(NULL, x, 10, (limb_t)decimals, BF_FTOA_FORMAT_FRAC | BF_RNDNA);
    if (s == NULL) {
        put(o, "?");
        return;
    }
    const char *p = s;
    bool negative = *p == '-';
    if (negative)
        p++;
    bool all_zero = true;
    for (const char *q = p; *q != '\0'; q++)
        if (*q >= '1' && *q <= '9')
            all_zero = false;
    if (negative && !all_zero)
        put(o, plain ? "-" : MINUS_SHOWN);
    const char *dot = strchr(p, '.');
    char digits[DIGITS_MAX * 2 + 64];
    int n = 0;
    long point = dot != NULL ? (long)(dot - p) : (long)strlen(p);
    for (const char *q = p; *q != '\0' && n < (int)sizeof digits - 1; q++)
        if (*q != '.')
            digits[n++] = *q;
    digits[n] = '\0';
    layout_plain(o, digits, n, point, group && !plain);
    bf_free(kc_bf(), s);
}

size_t kc_format_real(const bf_t *x, const struct kc_format *f, bool plain, char *buf,
                      size_t capacity)
{
    struct out o = { buf, capacity, 0 };
    if (capacity > 0)
        buf[0] = '\0';
    if (!bf_is_finite(x)) {
        put(&o, "?");                   /* the engine never lets one out */
        return done(&o);
    }
    bool group = f->group && !plain;
    int digits_wanted = f->digits;
    char d[DIGITS_MAX + 2];
    long e = 0;
    bool negative = false;
    if (f->notation == KC_FIX) {
        int decimals = f->digits < 0 ? 0 : f->digits > 15 ? 15 : f->digits;
        /* fixed decimals while |x| < 2^66 (about 7E19); bigger: Sci */
        if (bf_is_zero(x) || x->expn <= 66) {
            format_fixed(&o, x, decimals, plain, group);
            return done(&o);
        }
        digits_wanted = KC_DIGITS_MAX;          /* too big: Norm's Sci */
    }
    if (bf_is_zero(x)) {
        if (f->notation == KC_SCI || f->notation == KC_ENG) {
            put(&o, "0");
            int n = f->digits < 1 ? 1 : f->digits;
            if (n > 1) {
                putc_(&o, '.');
                for (int i = 1; i < n; i++)
                    putc_(&o, '0');
            }
            put_exponent(&o, 0, plain);
        } else {
            put(&o, "0");
        }
        return done(&o);
    }
    if (!decimal_digits(x, digits_wanted, d, &e, &negative)) {
        put(&o, "?");
        return done(&o);
    }
    int n = (int)strlen(d);
    if (negative)
        put(&o, plain ? "-" : MINUS_SHOWN);
    enum kc_notation notation = f->notation == KC_FIX ? KC_NORM : f->notation;
    if (notation == KC_NORM) {
        n = trim_zeros(d, n, 1);
        /* plain notation from 1E-10 to below 1E20, as long as it shows
         * every digit */
        if (e >= -10 && e < 20 && e < digits_wanted) {
            layout_plain(&o, d, n, e + 1, group);
            return done(&o);
        }
        /* Norm's Sci keeps only the digits that matter */
        layout_plain(&o, d, n, 1, group);
        put_exponent(&o, e, plain);
        return done(&o);
    }
    if (notation == KC_SCI) {
        layout_plain(&o, d, n, 1, group);
        put_exponent(&o, e, plain);
        return done(&o);
    }
    /* Eng: the exponent a multiple of three, 1-3 digits before the point */
    long shift = ((e % 3) + 3) % 3;
    while (n < shift + 1 && n < DIGITS_MAX)
        d[n++] = '0';
    d[n] = '\0';
    layout_plain(&o, d, n, shift + 1, group);
    put_exponent(&o, e - shift, plain);
    return done(&o);
}

/* ------------------------------------------------- the other ways -- */

static void put_real(struct out *o, const bf_t *x, const struct kc_format *f, bool plain)
{
    char text[KC_NUM_TEXT_MAX];
    kc_format_real(x, f, plain, text, sizeof text);
    put(o, text);
}

/* a + bi, a − bi, bi, i, −i. */
static void put_complex(struct out *o, const kc_num *v, const struct kc_format *f, bool plain)
{
    bool has_re = !bf_is_zero(&v->re);
    if (has_re)
        put_real(o, &v->re, f, plain);
    bf_t im;
    bf_init(kc_bf(), &im);
    bf_set(&im, &v->im);
    bool negative = im.sign != 0;
    im.sign = 0;
    if (negative)
        put(o, plain ? "-" : MINUS_SHOWN);
    else if (has_re)
        put(o, "+");
    bf_t one;
    bf_init(kc_bf(), &one);
    bf_set_ui(&one, 1);
    if (bf_cmp_eq(&im, &one)) {
        put(o, "i");
    } else {
        put_real(o, &im, f, plain);
        /* "2E5i" would read back as 2E5 × i: right; "2×10⁵i" too */
        put(o, "i");
    }
    bf_delete(&im);
    bf_delete(&one);
}

static void put_int(struct out *o, int64_t v, bool plain, bool group)
{
    char text[32];
    snprintf(text, sizeof text, "%lld", (long long)(v < 0 ? -v : v));
    if (v < 0)
        put(o, plain ? "-" : MINUS_SHOWN);
    layout_plain(o, text, (int)strlen(text), (long)strlen(text), group && !plain);
}

/* D°M′S of the real x (taken as degrees, or hours). */
static bool put_dms(struct out *o, const kc_num *v, const struct kc_format *f, bool plain,
                    const char **why)
{
    double whole = kc_to_double(v);
    if (!(whole > -1e10 && whole < 1e10)) {
        *why = "D\xC2\xB0M\xE2\x80\xB2S shows numbers below 10 000 000 000.";
        return false;
    }
    bf_t a, t, sixty;
    bf_init(kc_bf(), &a);
    bf_init(kc_bf(), &t);
    bf_init(kc_bf(), &sixty);
    bf_set(&a, &v->re);
    bool negative = a.sign != 0;
    a.sign = 0;
    bf_set_ui(&sixty, 60);
    /* everything in seconds, rounded once to 10 decimals: carries done
     * by the integer parts */
    bf_mul(&a, &a, &sixty, KC_PREC, BF_RNDN);
    bf_mul(&a, &a, &sixty, KC_PREC, BF_RNDN);
    bf_set_ui(&t, 10000000000ull);
    bf_mul(&a, &a, &t, KC_PREC, BF_RNDN);
    bf_rint(&a, BF_RNDNA);
    char sec[64];
    /* split with bf: degrees = a div (3600E10) */
    bf_t q, r, div;
    bf_init(kc_bf(), &q);
    bf_init(kc_bf(), &r);
    bf_init(kc_bf(), &div);
    bf_set_ui(&div, 36000000000000ull);
    bf_divrem(&q, &r, &a, &div, KC_PREC, BF_RNDZ, BF_RNDZ);
    uint64_t degrees = 0, rest = 0;
    bf_get_uint64(&degrees, &q);
    bf_get_uint64(&rest, &r);
    uint64_t minutes = rest / 600000000000ull;
    uint64_t units = rest % 600000000000ull;   /* 1E-10 seconds */
    uint64_t seconds = units / 10000000000ull, frac = units % 10000000000ull;
    if (frac == 0) {
        snprintf(sec, sizeof sec, "%llu", (unsigned long long)seconds);
    } else {
        /* no more than the significant digits the format shows */
        char digits[16];
        snprintf(digits, sizeof digits, "%010llu", (unsigned long long)frac);
        int keep = 10;
        int used = snprintf(NULL, 0, "%llu%llu", (unsigned long long)degrees,
                            (unsigned long long)minutes) + (seconds >= 10 ? 2 : 1);
        int budget = (f->notation == KC_NORM ? f->digits : KC_DIGITS_MAX) - used;
        if (keep > budget)
            keep = budget > 0 ? budget : 0;
        digits[keep] = '\0';
        int n = (int)strlen(digits);
        while (n > 0 && digits[n - 1] == '0')
            digits[--n] = '\0';
        snprintf(sec, sizeof sec, "%llu%s%s", (unsigned long long)seconds, n > 0 ? "." : "",
                 digits);
    }
    char text[128];
    if (plain)
        snprintf(text, sizeof text, "%s%llu\xC2\xB0%llu\xE2\x80\xB2%s\xE2\x80\xB3",
                 negative ? "-" : "", (unsigned long long)degrees, (unsigned long long)minutes,
                 sec);
    else
        snprintf(text, sizeof text, "%s%llu\xC2\xB0%llu\xE2\x80\xB2%s\xE2\x80\xB3",
                 negative ? MINUS_SHOWN : "", (unsigned long long)degrees,
                 (unsigned long long)minutes, sec);
    put(o, text);
    bf_delete(&a);
    bf_delete(&t);
    bf_delete(&sixty);
    bf_delete(&q);
    bf_delete(&r);
    bf_delete(&div);
    return true;
}

static bool put_fraction(struct out *o, const kc_num *v, bool mixed, bool plain,
                         const char **why)
{
    int64_t p = 0, q = 1;
    if (!kc_rational(v, KC_FRACTION_MAX_DEN, &p, &q)) {
        *why = "The result is not a fraction with a denominator up to 1 000 000 000.";
        return false;
    }
    if (q == 1) {
        put_int(o, p, plain, true);
        return true;
    }
    char text[96];
    bool negative = p < 0;
    uint64_t ap = negative ? (uint64_t)0 - (uint64_t)p : (uint64_t)p;
    const char *minus = negative ? (plain ? "-" : MINUS_SHOWN) : "";
    if (mixed && !plain && ap > (uint64_t)q)
        snprintf(text, sizeof text, "%s%llu %llu/%llu", minus,
                 (unsigned long long)(ap / (uint64_t)q), (unsigned long long)(ap % (uint64_t)q),
                 (unsigned long long)q);
    else
        snprintf(text, sizeof text, "%s%llu/%llu", minus, (unsigned long long)ap,
                 (unsigned long long)q);
    put(o, text);
    return true;
}

/* The decimal expansion of p/q with its repeating part in parentheses. */
static bool put_recurring(struct out *o, const kc_num *v, const struct kc_format *f,
                          bool plain, const char **why)
{
    int64_t p = 0, q = 1;
    if (!kc_rational(v, KC_FRACTION_MAX_DEN, &p, &q)) {
        *why = "The result is not a fraction with a denominator up to 1 000 000 000, so it "
               "has no repeating decimals to show.";
        return false;
    }
    if (plain) {                         /* "0.1(6)" would read back wrong */
        return put_fraction(o, v, false, true, why);
    }
    bool negative = p < 0;
    uint64_t ap = negative ? (uint64_t)0 - (uint64_t)p : (uint64_t)p;
    uint64_t uq = (uint64_t)q;
    uint64_t whole = ap / uq, rem = ap % uq;
    enum { MAX_DIGITS = KC_PERIOD_MAX + 64 };
    uint64_t seen[MAX_DIGITS];
    char digits[MAX_DIGITS + 1];
    int n = 0, start = -1;
    while (rem != 0 && n < MAX_DIGITS) {
        for (int i = 0; i < n; i++)
            if (seen[i] == rem) {
                start = i;
                break;
            }
        if (start >= 0)
            break;
        seen[n] = rem;
        rem *= 10;                      /* rem < q <= 1E9: no overflow */
        digits[n++] = (char)('0' + rem / uq);
        rem %= uq;
    }
    if (rem != 0 && start < 0) {
        *why = "The repeating part of this decimal is longer than 60 digits.";
        return false;
    }
    if (start >= 0 && n - start > KC_PERIOD_MAX) {
        *why = "The repeating part of this decimal is longer than 60 digits.";
        return false;
    }
    if (negative)
        put(o, MINUS_SHOWN);
    char text[32];
    snprintf(text, sizeof text, "%llu", (unsigned long long)whole);
    layout_plain(o, text, (int)strlen(text), (long)strlen(text), f->group);
    if (n > 0) {
        putc_(o, '.');
        for (int i = 0; i < n; i++) {
            if (i == start)
                putc_(o, '(');
            putc_(o, digits[i]);
        }
        if (start >= 0)
            putc_(o, ')');
    }
    return true;
}

static bool put_base(struct out *o, const kc_num *v, int base, int bits, bool plain,
                     const char **why)
{
    if (base != 2 && base != 8 && base != 10 && base != 16)
        base = 10;
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64)
        bits = 64;
    int64_t i = 0;
    bool fits = false;
    if (!kc_is_int(v, &i, &fits)) {
        *why = base == 10 ? "DEC shows whole numbers." :
               "BIN, OCT and HEX show whole numbers.";
        return false;
    }
    uint64_t pattern;
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    if (fits) {
        /* -2^(bits-1) <= i <= 2^bits - 1 */
        if (bits < 64 && (i > (int64_t)mask || i < -(int64_t)(1ull << (bits - 1)))) {
            static char text[120];
            snprintf(text, sizeof text, "The number doesn't fit in a %d-bit word (choose a "
                     "larger word size in the menu).", bits);
            *why = text;
            return false;
        }
        pattern = (uint64_t)i & mask;
    } else {
        /* 2^63 <= v < 2^64 fits 64 bits unsigned */
        uint64_t u = 0;
        bf_t r;
        bf_init(kc_bf(), &r);
        bf_set(&r, &v->re);
        bf_rint(&r, BF_RNDN);
        int st = r.sign ? BF_ST_INVALID_OP : bf_get_uint64(&u, &r);
        bf_delete(&r);
        if (bits < 64 || st != 0) {
            static char text[120];
            snprintf(text, sizeof text, "The number doesn't fit in a %d-bit word%s.", bits,
                     bits < 64 ? " (choose a larger word size in the menu)" : "");
            *why = text;
            return false;
        }
        pattern = u;
    }
    char digits[72];
    int n = 0;
    if (base == 10) {
        if (fits) {
            put_int(o, i, plain, true);
        } else {
            snprintf(digits, sizeof digits, "%llu", (unsigned long long)pattern);
            layout_plain(o, digits, (int)strlen(digits), (long)strlen(digits), !plain);
        }
        return true;
    }
    int shift = base == 2 ? 1 : base == 8 ? 3 : 4;
    uint64_t x = pattern;
    do {
        digits[n++] = "0123456789ABCDEF"[x & (uint64_t)(base - 1)];
        x >>= shift;
    } while (x != 0 && n < 70);
    if (plain)
        put(o, base == 2 ? "0b" : base == 8 ? "0o" : "0x");
    int groups = base == 8 ? 3 : 4;
    for (int k = n - 1; k >= 0; k--) {
        putc_(o, digits[k]);
        if (!plain && k > 0 && k % groups == 0)
            putc_(o, ' ');
    }
    return true;
}

bool kc_format_num(const kc_num *v, const struct kc_view_opts *opts, bool plain, char *buf,
                   size_t capacity, const char **why)
{
    struct out o = { buf, capacity, 0 };
    if (capacity > 0)
        buf[0] = '\0';
    *why = NULL;
    struct kc_format f = opts->format;
    if (f.digits < 0)
        f.digits = 0;
    if (f.digits > 40)
        f.digits = 40;
    if (f.notation == KC_NORM && f.digits < 1)
        f.digits = 1;
    bool real = kc_is_real(v);
    enum kc_show show = opts->show;
    if (show == KC_SHOW_EXPONENT) {
        f.notation = KC_SCI;
        if (opts->format.notation != KC_SCI && opts->format.notation != KC_ENG)
            f.digits = KC_DIGITS_MAX;
        show = KC_SHOW_DECIMAL;
    }
    if (!real && show != KC_SHOW_DECIMAL && show != KC_SHOW_POLAR) {
        *why = "This way of showing works for real numbers only.";
        show = KC_SHOW_DECIMAL;
    }
    if (real && show == KC_SHOW_POLAR)
        show = KC_SHOW_DECIMAL;         /* a real number is its own r∠0 */
    bool ok = true;
    switch (show) {
    case KC_SHOW_DMS:
        ok = put_dms(&o, v, &f, plain, why);
        break;
    case KC_SHOW_MIXED:
    case KC_SHOW_IMPROPER:
        ok = put_fraction(&o, v, show == KC_SHOW_MIXED, plain, why);
        break;
    case KC_SHOW_RECURRING:
        ok = put_recurring(&o, v, &f, plain, why);
        break;
    case KC_SHOW_BASE:
        ok = put_base(&o, v, opts->base, opts->word_bits, plain, why);
        break;
    case KC_SHOW_POLAR: {
        kc_num mag, ang, rad;
        kc_num_init(&mag);
        kc_num_init(&ang);
        kc_num_init(&rad);
        kc_magnitude(&mag, v);
        kc_arg_rad(&rad, v);
        kc_rad_to_unit(opts->angle, &ang, &rad);
        put_real(&o, &mag.re, &f, plain);
        put(&o, "\xE2\x88\xA0");        /* ∠ */
        put_real(&o, &ang.re, &f, plain);
        if (!plain)
            put(&o, opts->angle == KC_DEG ? "\xC2\xB0" : opts->angle == KC_GRAD
                    ? "\xE1\xB5\x8D" : "\xCA\xB3");     /* ° ᵍ ʳ */
        kc_num_free(&mag);
        kc_num_free(&ang);
        kc_num_free(&rad);
        break;
    }
    default:
        break;
    }
    if (!ok) {
        o.len = 0;
        if (capacity > 0)
            buf[0] = '\0';
    }
    if (!ok || show == KC_SHOW_DECIMAL) {
        if (real)
            put_real(&o, &v->re, &f, plain);
        else
            put_complex(&o, v, &f, plain);
    }
    done(&o);
    return ok;
}
