/*
 * consts.c - the constants and conversions of consts.h, and how each value
 * is made.
 *
 * A constant is a decimal literal, or a formula over the exact ones
 * (computed each time it is used: a few LibBF operations, far below what a
 * person notices, and nothing cached to go stale). Wien's b needs the root
 * of x = 5 (1 - e^-x), written out to 90 digits (wien_root).
 */
#include "consts.h"
#include <string.h>

enum formula {
    F_LITERAL, F_HBAR, F_R, F_F, F_SIGMA, F_VM, F_PHI0, F_G0, F_KJ, F_RK, F_WIEN,
};

static const struct {
    struct kc_constant_info info;
    enum formula formula;
    const char *value;                  /* F_LITERAL */
} constants[] = {
    { { "c", "#c", "speed of light in vacuum", "m s\xE2\x81\xBB\xC2\xB9", "exact" },
      F_LITERAL, "299792458" },
    { { "h", "#h", "Planck constant", "J Hz\xE2\x81\xBB\xC2\xB9", "exact" },
      F_LITERAL, "6.62607015e-34" },
    { { "\xC4\xA7", "#hbar", "reduced Planck constant", "J s", "exact" }, F_HBAR, NULL },
    { { "qe", "#qe", "elementary charge", "C", "exact" }, F_LITERAL,
      "1.602176634e-19" },
    { { "k", "#k", "Boltzmann constant", "J K\xE2\x81\xBB\xC2\xB9", "exact" }, F_LITERAL,
      "1.380649e-23" },
    { { "NA", "#NA", "Avogadro constant", "mol\xE2\x81\xBB\xC2\xB9", "exact" },
      F_LITERAL, "6.02214076e23" },
    { { "R", "#R", "molar gas constant", "J mol\xE2\x81\xBB\xC2\xB9 K\xE2\x81\xBB\xC2\xB9",
        "exact" }, F_R, NULL },
    { { "F", "#F", "Faraday constant", "C mol\xE2\x81\xBB\xC2\xB9", "exact" }, F_F, NULL },
    { { "G", "#G", "Newtonian constant of gravitation",
        "m\xC2\xB3 kg\xE2\x81\xBB\xC2\xB9 s\xE2\x81\xBB\xC2\xB2", "0.000 15E-11" }, F_LITERAL,
      "6.67430e-11" },
    { { "g\xE2\x82\x80", "#g", "standard acceleration of gravity", "m s\xE2\x81\xBB\xC2\xB2",
        "exact" }, F_LITERAL, "9.80665" },
    { { "atm", "#atm", "standard atmosphere", "Pa", "exact" }, F_LITERAL, "101325" },
    { { "me", "#me", "electron mass", "kg", "0.000 000 0028E-31" }, F_LITERAL,
      "9.1093837139e-31" },
    { { "mp", "#mp", "proton mass", "kg", "0.000 000 000 52E-27" }, F_LITERAL,
      "1.67262192595e-27" },
    { { "mn", "#mn", "neutron mass", "kg", "0.000 000 000 85E-27" }, F_LITERAL,
      "1.67492750056e-27" },
    { { "m\xCE\xBC", "#mmu", "muon mass", "kg", "0.000 000 042E-28" }, F_LITERAL,
      "1.883531627e-28" },
    { { "mu", "#mu", "atomic mass constant", "kg", "0.000 000 000 52E-27" },
      F_LITERAL, "1.66053906892e-27" },
    { { "\xCE\xB5\xE2\x82\x80", "#eps", "vacuum electric permittivity", "F m\xE2\x81\xBB\xC2\xB9",
        "0.000 000 0014E-12" }, F_LITERAL, "8.8541878188e-12" },
    { { "\xCE\xBC\xE2\x82\x80", "#mag", "vacuum magnetic permeability", "N A\xE2\x81\xBB\xC2\xB2",
        "0.000 000 000 20E-6" }, F_LITERAL, "1.25663706127e-6" },
    { { "\xCE\xB1", "#alpha", "fine-structure constant", "", "0.000 000 0011E-3" }, F_LITERAL,
      "7.2973525643e-3" },
    { { "R\xE2\x88\x9E", "#Ryd", "Rydberg constant", "m\xE2\x81\xBB\xC2\xB9", "0.000 012" },
      F_LITERAL, "10973731.568157" },
    { { "a\xE2\x82\x80", "#bohr", "Bohr radius", "m", "0.000 000 000 82E-11" }, F_LITERAL,
      "5.29177210544e-11" },
    { { "re", "#re", "classical electron radius", "m", "0.000 000 0013E-15" },
      F_LITERAL, "2.8179403205e-15" },
    { { "\xCE\xBC" "B", "#muB", "Bohr magneton", "J T\xE2\x81\xBB\xC2\xB9",
        "0.000 000 0029E-24" }, F_LITERAL, "9.2740100657e-24" },
    { { "\xCE\xBC" "N", "#muN", "nuclear magneton", "J T\xE2\x81\xBB\xC2\xB9",
        "0.000 000 0016E-27" }, F_LITERAL, "5.0507837393e-27" },
    { { "\xCF\x83", "#sigma", "Stefan-Boltzmann constant",
        "W m\xE2\x81\xBB\xC2\xB2 K\xE2\x81\xBB\xE2\x81\xB4", "exact" }, F_SIGMA, NULL },
    { { "Vm", "#Vm", "molar volume of ideal gas (273.15 K, 101.325 kPa)",
        "m\xC2\xB3 mol\xE2\x81\xBB\xC2\xB9", "exact" }, F_VM, NULL },
    { { "\xCE\xA6\xE2\x82\x80", "#flux", "magnetic flux quantum", "Wb", "exact" }, F_PHI0, NULL },
    { { "G\xE2\x82\x80", "#cond", "conductance quantum", "S", "exact" }, F_G0, NULL },
    { { "KJ", "#KJ", "Josephson constant", "Hz V\xE2\x81\xBB\xC2\xB9", "exact" },
      F_KJ, NULL },
    { { "RK", "#RK", "von Klitzing constant", "\xCE\xA9", "exact" }, F_RK, NULL },
    { { "b", "#wien", "Wien wavelength displacement law constant", "m K", "exact" }, F_WIEN,
      NULL },
};
#define CONSTANTS (int)(sizeof constants / sizeof constants[0])

/* The exact literals the formulas use. */
#define LIT_H  "6.62607015e-34"
#define LIT_QE "1.602176634e-19"
#define LIT_K  "1.380649e-23"
#define LIT_NA "6.02214076e23"
#define LIT_C  "299792458"

enum conv_kind { C_FACTOR, C_C_TO_F, C_F_TO_C, C_C_TO_K, C_K_TO_C, C_F_TO_K, C_K_TO_F };

/* A factor as a product of exact decimals over another: a/b. */
static const struct {
    struct kc_conversion_info info;
    enum conv_kind kind;
    const char *num[4], *den[4];
} conversions[] = {
#define PAIR(group, a, ap, an, b, bp, bn, n1, n2, n3, d1, d2, d3)                        \
    { { a "\xE2\x86\x92" b, "[" ap ">" bp "]", an " to " bn, group }, C_FACTOR,          \
      { n1, n2, n3, NULL }, { d1, d2, d3, NULL } },                                        \
    { { b "\xE2\x86\x92" a, "[" bp ">" ap "]", bn " to " an, group }, C_FACTOR,          \
      { d1, d2, d3, NULL }, { n1, n2, n3, NULL } }
    PAIR("Length", "in", "in", "inches", "cm", "cm", "centimetres", "2.54", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Length", "ft", "ft", "feet", "m", "m", "metres", "0.3048", NULL, NULL, NULL, NULL,
         NULL),
    PAIR("Length", "yd", "yd", "yards", "m", "m", "metres", "0.9144", NULL, NULL, NULL, NULL,
         NULL),
    PAIR("Length", "mile", "mile", "miles", "km", "km", "kilometres", "1.609344", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Length", "nmi", "nmi", "nautical miles", "km", "km", "kilometres", "1.852", NULL,
         NULL, NULL, NULL, NULL),
    PAIR("Area", "acre", "acre", "acres", "m\xC2\xB2", "m2", "square metres", "4046.8564224",
         NULL, NULL, NULL, NULL, NULL),
    PAIR("Area", "ha", "ha", "hectares", "acre", "acre", "acres", "10000", NULL, NULL,
         "4046.8564224", NULL, NULL),
    PAIR("Volume", "gal(US)", "galUS", "US gallons", "L", "L", "litres", "3.785411784", NULL,
         NULL, NULL, NULL, NULL),
    PAIR("Volume", "gal(UK)", "galUK", "imperial gallons", "L", "L", "litres", "4.54609", NULL,
         NULL, NULL, NULL, NULL),
    PAIR("Volume", "fl oz", "floz", "US fluid ounces", "mL", "mL", "millilitres",
         "29.5735295625", NULL, NULL, NULL, NULL, NULL),
    PAIR("Mass", "oz", "oz", "ounces", "g", "g", "grams", "28.349523125", NULL, NULL, NULL,
         NULL, NULL),
    PAIR("Mass", "lb", "lb", "pounds", "kg", "kg", "kilograms", "0.45359237", NULL, NULL, NULL,
         NULL, NULL),
    PAIR("Speed", "km/h", "kmh", "kilometres per hour", "m/s", "ms", "metres per second", "1",
         NULL, NULL, "3.6", NULL, NULL),
    PAIR("Speed", "mph", "mph", "miles per hour", "km/h", "kmh", "kilometres per hour",
         "1.609344", NULL, NULL, NULL, NULL, NULL),
    PAIR("Speed", "kn", "kn", "knots", "km/h", "kmh", "kilometres per hour", "1.852", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Pressure", "atm", "atm", "atmospheres", "kPa", "kPa", "kilopascals", "101.325", NULL,
         NULL, NULL, NULL, NULL),
    PAIR("Pressure", "mmHg", "mmHg", "millimetres of mercury", "Pa", "Pa", "pascals",
         "133.322387415", NULL, NULL, NULL, NULL, NULL),
    /* psi = 1 lbf / in² = 0.45359237 kg x 9.80665 m/s² / (0.0254 m)²; x 0.001: kPa */
    PAIR("Pressure", "psi", "psi", "pounds per square inch", "kPa", "kPa", "kilopascals",
         "0.45359237", "9.80665", "0.001", "0.0254", "0.0254", NULL),
    PAIR("Pressure", "bar", "bar", "bars", "kPa", "kPa", "kilopascals", "100", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Energy", "kcal", "kcal", "kilocalories", "kJ", "kJ", "kilojoules", "4.184", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Energy", "kWh", "kWh", "kilowatt-hours", "MJ", "MJ", "megajoules", "3.6", NULL, NULL,
         NULL, NULL, NULL),
    PAIR("Energy", "eV", "eV", "electronvolts", "J", "J", "joules", LIT_QE, NULL, NULL, NULL,
         NULL, NULL),
    /* the mechanical horsepower: 550 ft lbf/s = 550 x (0.3048 x 0.45359237 =
     * 0.138254954376, exactly) x 9.80665 W */
    PAIR("Power", "hp", "hp", "horsepower", "kW", "kW", "kilowatts", "550",
         "0.138254954376", "9.80665", "1000", NULL, NULL),
#undef PAIR
    { { "\xC2\xB0" "C\xE2\x86\x92\xC2\xB0" "F", "[C>F]", "degrees Celsius to degrees Fahrenheit",
        "Temperature" }, C_C_TO_F, { NULL }, { NULL } },
    { { "\xC2\xB0" "F\xE2\x86\x92\xC2\xB0" "C", "[F>C]", "degrees Fahrenheit to degrees Celsius",
        "Temperature" }, C_F_TO_C, { NULL }, { NULL } },
    { { "\xC2\xB0" "C\xE2\x86\x92K", "[C>K]", "degrees Celsius to kelvins", "Temperature" },
      C_C_TO_K, { NULL }, { NULL } },
    { { "K\xE2\x86\x92\xC2\xB0" "C", "[K>C]", "kelvins to degrees Celsius", "Temperature" },
      C_K_TO_C, { NULL }, { NULL } },
    { { "\xC2\xB0" "F\xE2\x86\x92K", "[F>K]", "degrees Fahrenheit to kelvins", "Temperature" },
      C_F_TO_K, { NULL }, { NULL } },
    { { "K\xE2\x86\x92\xC2\xB0" "F", "[K>F]", "kelvins to degrees Fahrenheit", "Temperature" },
      C_K_TO_F, { NULL }, { NULL } },
};
#define CONVERSIONS (int)(sizeof conversions / sizeof conversions[0])

int consts_count(void)
{
    return CONSTANTS;
}

const struct kc_constant_info *consts_info(int index)
{
    return index >= 0 && index < CONSTANTS ? &constants[index].info : NULL;
}

int conversions_count(void)
{
    return CONVERSIONS;
}

const struct kc_conversion_info *conversions_info(int index)
{
    return index >= 0 && index < CONVERSIONS ? &conversions[index].info : NULL;
}

/* ------------------------------------------------------ the values -- */

static enum kc_err lit(kc_num *r, const char *text)
{
    return kc_set_literal(r, text, 10);
}

/* r = product of the literals in a[] (NULL-ended, up to n). */
static enum kc_err product(struct kc_math *m, kc_num *r, const char *const *a, int n)
{
    kc_set_si(r, 1);
    kc_num t;
    kc_num_init(&t);
    enum kc_err e = KC_OK;
    for (int i = 0; i < n && a[i] != NULL && e == KC_OK; i++) {
        e = lit(&t, a[i]);
        if (e == KC_OK)
            e = kc_mul(m, r, r, &t);
    }
    kc_num_free(&t);
    return e;
}

/* x = 5 (1 - e^-x): Newton on f(x) = x - 5 + 5 e^-x from 5. */
/* The root of x = 5 (1 - e^-x), for Wien's b, to 90 digits (more than the
 * 77 that 256 bits hold). Newton's method at 110 digits (Python's decimal:
 * x -= (x - 5 + 5e^-x) / (1 - 5e^-x) from 5, 60 rounds), the same as the
 * published 4.965114231744276303698759131322893944055...; the host test
 * checks b = hc / (k x) against CODATA's 2.897771955...E-3 m K. A literal,
 * not Newton's method at each use: that cost 90 µs a time, and Σ(b, 1, n)
 * ran for over a second inside its step budget (tools/fuzz/kcalc). */
static const char wien_root[] =
    "4.96511423174427630369875913132289394405558498679725097281444614478046398795745297223827045";

enum kc_err consts_value(struct kc_math *m, int index, kc_num *out)
{
    if (index < 0 || index >= CONSTANTS) {
        m->why = "Unknown constant.";
        return KC_E_SYNTAX;
    }
    if (constants[index].formula == F_LITERAL)
        return lit(out, constants[index].value);
    kc_num a, b, c;
    kc_num_init(&a);
    kc_num_init(&b);
    kc_num_init(&c);
    enum kc_err e = KC_OK;
    switch (constants[index].formula) {
    case F_HBAR:                        /* h / 2π */
        e = lit(&a, LIT_H);
        bf_const_pi(&b.re, KC_PREC, BF_RNDN);
        bf_mul_2exp(&b.re, 1, KC_PREC, BF_RNDN);
        if (e == KC_OK)
            e = kc_div(m, out, &a, &b);
        break;
    case F_R:                           /* N_A k */
    case F_F:                           /* N_A e */
        e = lit(&a, LIT_NA);
        if (e == KC_OK)
            e = lit(&b, constants[index].formula == F_R ? LIT_K : LIT_QE);
        if (e == KC_OK)
            e = kc_mul(m, out, &a, &b);
        break;
    case F_SIGMA: {                     /* 2 π⁵ k⁴ / (15 h³ c²) */
        bf_const_pi(&a.re, KC_PREC, BF_RNDN);
        kc_set_si(&b, 5);
        e = kc_pow(m, &a, &a, &b);              /* π⁵ */
        if (e == KC_OK)
            e = lit(&c, LIT_K);
        kc_set_si(&b, 4);
        if (e == KC_OK)
            e = kc_pow(m, &c, &c, &b);          /* k⁴ */
        if (e == KC_OK)
            e = kc_mul(m, &a, &a, &c);
        kc_set_si(&b, 2);
        if (e == KC_OK)
            e = kc_mul(m, &a, &a, &b);          /* numerator */
        if (e == KC_OK)
            e = lit(&c, LIT_H);
        kc_set_si(&b, 3);
        if (e == KC_OK)
            e = kc_pow(m, &c, &c, &b);          /* h³ */
        if (e == KC_OK)
            e = kc_div(m, &a, &a, &c);
        if (e == KC_OK)
            e = lit(&c, LIT_C);
        if (e == KC_OK)
            e = kc_mul(m, &c, &c, &c);          /* c² */
        if (e == KC_OK)
            e = kc_div(m, &a, &a, &c);
        kc_set_si(&b, 15);
        if (e == KC_OK)
            e = kc_div(m, out, &a, &b);
        break;
    }
    case F_VM:                          /* R T / p, T = 273.15 K, p = 101 325 Pa */
        e = lit(&a, LIT_NA);
        if (e == KC_OK)
            e = lit(&b, LIT_K);
        if (e == KC_OK)
            e = kc_mul(m, &a, &a, &b);
        if (e == KC_OK)
            e = lit(&b, "273.15");
        if (e == KC_OK)
            e = kc_mul(m, &a, &a, &b);
        if (e == KC_OK)
            e = lit(&b, "101325");
        if (e == KC_OK)
            e = kc_div(m, out, &a, &b);
        break;
    case F_PHI0:                        /* h / 2e */
    case F_KJ:                          /* 2e / h */
        e = lit(&a, LIT_H);
        if (e == KC_OK)
            e = lit(&b, LIT_QE);
        kc_set_si(&c, 2);
        if (e == KC_OK)
            e = kc_mul(m, &b, &b, &c);
        if (e == KC_OK)
            e = constants[index].formula == F_PHI0 ? kc_div(m, out, &a, &b)
                                                   : kc_div(m, out, &b, &a);
        break;
    case F_G0:                          /* 2e² / h */
    case F_RK:                          /* h / e² */
        e = lit(&a, LIT_H);
        if (e == KC_OK)
            e = lit(&b, LIT_QE);
        if (e == KC_OK)
            e = kc_mul(m, &b, &b, &b);
        if (e == KC_OK && constants[index].formula == F_G0) {
            kc_set_si(&c, 2);
            e = kc_mul(m, &b, &b, &c);
            if (e == KC_OK)
                e = kc_div(m, out, &b, &a);
        } else if (e == KC_OK) {
            e = kc_div(m, out, &a, &b);
        }
        break;
    case F_WIEN:                        /* h c / (k x) */
        /* its 90-digit literal and the divisions cost about as much as
         * eight plain steps (7 µs): charged, so Σ(b, 1, n) is refused in
         * well under a second, not after three (tools/fuzz/kcalc) */
        m->work += 8 * KC_WORK_PER_STEP;
        e = lit(&c, wien_root);
        if (e == KC_OK)
            e = lit(&a, LIT_H);
        if (e == KC_OK)
            e = lit(&b, LIT_C);
        if (e == KC_OK)
            e = kc_mul(m, &a, &a, &b);
        if (e == KC_OK)
            e = lit(&b, LIT_K);
        if (e == KC_OK)
            e = kc_mul(m, &b, &b, &c);
        if (e == KC_OK)
            e = kc_div(m, out, &a, &b);
        break;
    default:
        m->why = "Unknown constant.";
        e = KC_E_SYNTAX;
        break;
    }
    kc_num_free(&a);
    kc_num_free(&b);
    kc_num_free(&c);
    return e;
}

/* (x + add1) * num / den + add2, in exact steps. */
static enum kc_err affine(struct kc_math *m, kc_num *out, const kc_num *x, const char *add1,
                          int num, int den, const char *add2)
{
    kc_num t, a;
    kc_num_init(&t);
    kc_num_init(&a);
    enum kc_err e = kc_copy(&t, x);
    if (e == KC_OK && add1 != NULL) {
        e = lit(&a, add1);
        if (e == KC_OK)
            e = kc_add(m, &t, &t, &a);
    }
    if (e == KC_OK && num != den) {
        kc_set_si(&a, num);
        e = kc_mul(m, &t, &t, &a);
        kc_set_si(&a, den);
        if (e == KC_OK)
            e = kc_div(m, &t, &t, &a);
    }
    if (e == KC_OK && add2 != NULL) {
        e = lit(&a, add2);
        if (e == KC_OK)
            e = kc_add(m, &t, &t, &a);
    }
    if (e == KC_OK)
        e = kc_copy(out, &t);
    kc_num_free(&t);
    kc_num_free(&a);
    return e;
}

enum kc_err conversions_apply(struct kc_math *m, int index, const kc_num *in, kc_num *out)
{
    if (index < 0 || index >= CONVERSIONS) {
        m->why = "Unknown conversion.";
        return KC_E_SYNTAX;
    }
    enum conv_kind kind = conversions[index].kind;
    if (kind != C_FACTOR) {
        if (!kc_is_real(in)) {
            m->why = "Temperature conversions take real numbers.";
            return KC_E_ARGUMENT;
        }
        /* nothing is colder than absolute zero: a temperature below it is
         * refused in words, not converted to a number that means nothing
         * (audit 14) */
        bool celsius = kind == C_C_TO_F || kind == C_C_TO_K;
        bool fahrenheit = kind == C_F_TO_C || kind == C_F_TO_K;
        kc_num zero;
        kc_num_init(&zero);
        enum kc_err e = celsius ? lit(&zero, "-273.15")
                      : fahrenheit ? lit(&zero, "-459.67") : KC_OK;
        int below = 0;
        if (e == KC_OK)
            e = kc_compare(m, in, &zero, &below);
        kc_num_free(&zero);
        if (e != KC_OK)
            return e;
        if (below < 0) {
            m->why = celsius ? "That is below absolute zero (\xE2\x88\x92" "273.15 \xC2\xB0" "C)."
                   : fahrenheit ? "That is below absolute zero (\xE2\x88\x92" "459.67 \xC2\xB0" "F)."
                                : "That is below absolute zero (0 K).";
            return KC_E_ARGUMENT;
        }
        switch (kind) {
        case C_C_TO_F: return affine(m, out, in, NULL, 9, 5, "32");
        case C_F_TO_C: return affine(m, out, in, "-32", 5, 9, NULL);
        case C_C_TO_K: return affine(m, out, in, "273.15", 1, 1, NULL);
        case C_K_TO_C: return affine(m, out, in, "-273.15", 1, 1, NULL);
        case C_F_TO_K: return affine(m, out, in, "-32", 5, 9, "273.15");
        case C_K_TO_F: return affine(m, out, in, "-273.15", 9, 5, "32");
        default: break;
        }
    }
    kc_num num, den;
    kc_num_init(&num);
    kc_num_init(&den);
    enum kc_err e = product(m, &num, conversions[index].num, 4);
    if (e == KC_OK)
        e = product(m, &den, conversions[index].den, 4);
    if (e == KC_OK)
        e = kc_mul(m, out, in, &num);
    if (e == KC_OK)
        e = kc_div(m, out, out, &den);
    kc_num_free(&num);
    kc_num_free(&den);
    return e;
}

/* ----------------------------------------------------- registration -- */

static const char *constant_shown(int i)
{
    return i >= 0 && i < CONSTANTS ? constants[i].info.shown : NULL;
}

static const char *constant_plain(int i)
{
    return i >= 0 && i < CONSTANTS ? constants[i].info.plain : NULL;
}

static const char *conversion_shown(int i)
{
    return i >= 0 && i < CONVERSIONS ? conversions[i].info.shown : NULL;
}

static const char *conversion_plain(int i)
{
    return i >= 0 && i < CONVERSIONS ? conversions[i].info.plain : NULL;
}

void consts_install(void)
{
    static const struct kc_names c = { CONSTANTS, constant_shown, constant_plain };
    static const struct kc_names v = { CONVERSIONS, conversion_shown, conversion_plain };
    kc_expr_set_names(&c, &v);
    static const struct kc_tables t = { CONSTANTS, consts_value, CONVERSIONS,
                                        conversions_apply };
    kc_eval_set_tables(&t);
}
