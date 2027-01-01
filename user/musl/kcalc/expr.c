/*
 * expr.c - KCalculator's token list: what each token is, how it is shown
 * and written, editing with a cursor, and plain text read back into
 * tokens (expr.h says why tokens).
 */
#include "expr.h"
#include <string.h>

const struct kc_si_info kc_si_table[SI_COUNT] = {
    [SI_QUETTA] = { "Q", "Q", "quetta", 30 },  [SI_RONNA] = { "R", "R", "ronna", 27 },
    [SI_YOTTA] = { "Y", "Y", "yotta", 24 },    [SI_ZETTA] = { "Z", "Z", "zetta", 21 },
    [SI_PETA] = { "P", "P", "peta", 15 },      [SI_TERA] = { "T", "T", "tera", 12 },
    [SI_GIGA] = { "G", "G", "giga", 9 },       [SI_MEGA] = { "M", "M", "mega", 6 },
    [SI_KILO] = { "k", "k", "kilo", 3 },       [SI_MILLI] = { "m", "m", "milli", -3 },
    [SI_MICRO] = { "\xC2\xB5", "u", "micro", -6 },
    [SI_NANO] = { "n", "n", "nano", -9 },      [SI_PICO] = { "p", "p", "pico", -12 },
    [SI_FEMTO] = { "f", "f", "femto", -15 },   [SI_ATTO] = { "a", "a", "atto", -18 },
    [SI_ZEPTO] = { "z", "z", "zepto", -21 },   [SI_YOCTO] = { "y", "y", "yocto", -24 },
    [SI_RONTO] = { "r", "r", "ronto", -27 },   [SI_QUECTO] = { "q", "q", "quecto", -30 },
};

/* One row per token kind: shown, plain, name, class. */
static const struct {
    const char *shown, *plain, *name;
    uint8_t cls;
} info[T_COUNT] = {
    [T_NONE] = { "", "", "nothing", TC_NONE },
    [T_D0] = { "0", "0", "0", TC_DIGIT }, [T_D1] = { "1", "1", "1", TC_DIGIT },
    [T_D2] = { "2", "2", "2", TC_DIGIT }, [T_D3] = { "3", "3", "3", TC_DIGIT },
    [T_D4] = { "4", "4", "4", TC_DIGIT }, [T_D5] = { "5", "5", "5", TC_DIGIT },
    [T_D6] = { "6", "6", "6", TC_DIGIT }, [T_D7] = { "7", "7", "7", TC_DIGIT },
    [T_D8] = { "8", "8", "8", TC_DIGIT }, [T_D9] = { "9", "9", "9", TC_DIGIT },
    [T_HA] = { "A", "A", "hex digit A", TC_DIGIT }, [T_HB] = { "B", "B", "hex digit B", TC_DIGIT },
    [T_HC] = { "C", "C", "hex digit C", TC_DIGIT }, [T_HD] = { "D", "D", "hex digit D", TC_DIGIT },
    [T_HE] = { "E", "E", "hex digit E", TC_DIGIT }, [T_HF] = { "F", "F", "hex digit F", TC_DIGIT },
    [T_POINT] = { ".", ".", "decimal point", TC_NUMBER_PART },
    [T_EXP] = { "E", "E", "times ten to the power", TC_NUMBER_PART },
    [T_HEX] = { "0x", "0x", "hexadecimal number", TC_PREFIX },
    [T_OCT] = { "0o", "0o", "octal number", TC_PREFIX },
    [T_BIN] = { "0b", "0b", "binary number", TC_PREFIX },
    [T_ADD] = { "+", "+", "plus", TC_BINARY },
    [T_SUB] = { "\xE2\x88\x92", "-", "minus", TC_BINARY },
    [T_MUL] = { "\xC3\x97", "*", "times", TC_BINARY },
    [T_DIV] = { "\xC3\xB7", "/", "divided by", TC_BINARY },
    [T_POW] = { "^", "^", "to the power", TC_BINARY },
    [T_ROOT] = { "\xCB\xA3\xE2\x88\x9A", " xroot ", "root (degree first)", TC_BINARY },
    [T_MOD] = { " mod ", " mod ", "modulo", TC_BINARY },
    [T_POLAR] = { "\xE2\x88\xA0", "\xE2\x88\xA0", "at the angle (polar form)", TC_BINARY },
    [T_EQ] = { "=", "=", "equals", TC_BINARY },
    [T_NE] = { "\xE2\x89\xA0", "!=", "is not equal to", TC_BINARY },
    [T_LT] = { "<", "<", "is less than", TC_BINARY },
    [T_GT] = { ">", ">", "is greater than", TC_BINARY },
    [T_LE] = { "\xE2\x89\xA4", "<=", "is less than or equal to", TC_BINARY },
    [T_GE] = { "\xE2\x89\xA5", ">=", "is greater than or equal to", TC_BINARY },
    [T_NEG] = { "\xE2\x88\x92", "-", "negative", TC_UNARY },
    [T_FACT] = { "!", "!", "factorial", TC_POSTFIX },
    [T_PERCENT] = { "%", "%", "percent", TC_POSTFIX },
    /* plain text keeps the marks: "^2" would read back as a power, and
     * "30²15′" as "30^215'" (found by tools/fuzz/kcalc) */
    [T_SQUARE] = { "\xC2\xB2", "\xC2\xB2", "squared", TC_POSTFIX },
    [T_CUBE] = { "\xC2\xB3", "\xC2\xB3", "cubed", TC_POSTFIX },
    [T_INV] = { "\xE2\x81\xBB\xC2\xB9", "\xE2\x81\xBB\xC2\xB9", "reciprocal", TC_POSTFIX },
    [T_DEGMARK] = { "\xC2\xB0", "\xC2\xB0", "degrees", TC_POSTFIX },
    [T_MINMARK] = { "\xE2\x80\xB2", "'", "minutes", TC_POSTFIX },
    [T_SECMARK] = { "\xE2\x80\xB3", "\"", "seconds", TC_POSTFIX },
    [T_RADMARK] = { "\xCA\xB3", "_rad", "radians", TC_POSTFIX },
    [T_GRADMARK] = { "\xE1\xB5\x8D", "_grad", "gradians", TC_POSTFIX },
    [T_SI] = { "", "", "SI prefix", TC_POSTFIX },
    [T_PI] = { "\xCF\x80", "pi", "pi", TC_VALUE },
    [T_E] = { "e", "e", "Euler's number e", TC_VALUE },
    [T_I] = { "i", "i", "the imaginary unit i", TC_VALUE },
    [T_ANS] = { "Ans", "Ans", "the last answer", TC_VALUE },
    [T_X] = { "X", "X", "the variable X", TC_VALUE },
    [T_Y] = { "Y", "Y", "the variable Y", TC_VALUE },
    [T_M] = { "M", "M", "the memory M", TC_VALUE },
    [T_RAN] = { "Ran#", "Ran#", "a random number from 0 to 1", TC_VALUE },
    [T_INF] = { "\xE2\x88\x9E", "inf", "infinity (a bound)", TC_VALUE },
    [T_CONST] = { "", "", "a physical constant", TC_VALUE },
    [T_SIN] = { "sin(", "sin(", "sine", TC_FUNCTION },
    [T_COS] = { "cos(", "cos(", "cosine", TC_FUNCTION },
    [T_TAN] = { "tan(", "tan(", "tangent", TC_FUNCTION },
    [T_ASIN] = { "sin\xE2\x81\xBB\xC2\xB9(", "asin(", "inverse sine", TC_FUNCTION },
    [T_ACOS] = { "cos\xE2\x81\xBB\xC2\xB9(", "acos(", "inverse cosine", TC_FUNCTION },
    [T_ATAN] = { "tan\xE2\x81\xBB\xC2\xB9(", "atan(", "inverse tangent", TC_FUNCTION },
    [T_SINH] = { "sinh(", "sinh(", "hyperbolic sine", TC_FUNCTION },
    [T_COSH] = { "cosh(", "cosh(", "hyperbolic cosine", TC_FUNCTION },
    [T_TANH] = { "tanh(", "tanh(", "hyperbolic tangent", TC_FUNCTION },
    [T_ASINH] = { "sinh\xE2\x81\xBB\xC2\xB9(", "asinh(", "inverse hyperbolic sine", TC_FUNCTION },
    [T_ACOSH] = { "cosh\xE2\x81\xBB\xC2\xB9(", "acosh(", "inverse hyperbolic cosine", TC_FUNCTION },
    [T_ATANH] = { "tanh\xE2\x81\xBB\xC2\xB9(", "atanh(", "inverse hyperbolic tangent", TC_FUNCTION },
    [T_LN] = { "ln(", "ln(", "natural logarithm", TC_FUNCTION },
    [T_LOG] = { "log(", "log(", "logarithm (base 10, or log(base, x))", TC_FUNCTION },
    [T_SQRT] = { "\xE2\x88\x9A", "sqrt", "square root", TC_UNARY },
    [T_CBRT] = { "\xC2\xB3\xE2\x88\x9A", "cbrt", "cube root", TC_UNARY },
    [T_EXP10] = { "10^(", "10^(", "ten to the power", TC_FUNCTION },
    [T_EXPE] = { "e^(", "exp(", "e to the power", TC_FUNCTION },
    [T_ABS] = { "abs(", "abs(", "absolute value", TC_FUNCTION },
    [T_NCR] = { "nCr(", "nCr(", "combinations", TC_FUNCTION },
    [T_NPR] = { "nPr(", "nPr(", "permutations", TC_FUNCTION },
    [T_RE] = { "Re(", "Re(", "real part", TC_FUNCTION },
    [T_IM] = { "Im(", "Im(", "imaginary part", TC_FUNCTION },
    [T_ARG] = { "arg(", "arg(", "argument (angle)", TC_FUNCTION },
    [T_CONJ] = { "conj(", "conj(", "complex conjugate", TC_FUNCTION },
    [T_FLOOR] = { "floor(", "floor(", "round down", TC_FUNCTION },
    [T_CEIL] = { "ceil(", "ceil(", "round up", TC_FUNCTION },
    [T_ROUND] = { "round(", "round(", "round to the nearest whole number", TC_FUNCTION },
    [T_INTP] = { "int(", "int(", "whole part", TC_FUNCTION },
    [T_FRACP] = { "frac(", "frac(", "fractional part", TC_FUNCTION },
    [T_SIGN] = { "sign(", "sign(", "sign", TC_FUNCTION },
    [T_GCD] = { "gcd(", "gcd(", "greatest common divisor", TC_FUNCTION },
    [T_LCM] = { "lcm(", "lcm(", "least common multiple", TC_FUNCTION },
    [T_INTEGRAL] = { "\xE2\x88\xAB(", "integral(", "integral", TC_FUNCTION },
    [T_DERIV] = { "d/dx(", "deriv(", "derivative", TC_FUNCTION },
    [T_SUM] = { "\xCE\xA3(", "sum(", "sum", TC_FUNCTION },
    [T_PROD] = { "\xCE\xA0(", "prod(", "product", TC_FUNCTION },
    [T_LIMIT] = { "lim(", "lim(", "limit", TC_FUNCTION },
    [T_SOLVE] = { "SOLVE(", "solve(", "solve for X", TC_FUNCTION },
    [T_CONV] = { "", "", "unit conversion", TC_POSTFIX },
    [T_OPEN] = { "(", "(", "open parenthesis", TC_OPEN },
    [T_CLOSE] = { ")", ")", "close parenthesis", TC_CLOSE },
    [T_COMMA] = { ",", ",", "comma (next argument)", TC_COMMA },
};

static struct kc_names constant_names, conversion_names;

void kc_expr_set_names(const struct kc_names *constants, const struct kc_names *conversions)
{
    if (constants != NULL)
        constant_names = *constants;
    if (conversions != NULL)
        conversion_names = *conversions;
}

enum kc_tok_class kc_tok_class(enum kc_tok k)
{
    return (unsigned)k < T_COUNT ? (enum kc_tok_class)info[k].cls : TC_NONE;
}

static const char *named(const struct kc_names *n, int index, bool plain)
{
    if (index < 0 || index >= n->count || (plain ? n->plain : n->shown) == NULL)
        return "?";
    const char *s = plain ? n->plain(index) : n->shown(index);
    return s != NULL ? s : "?";
}

const char *kc_tok_shown(struct kc_token t)
{
    if (t.kind == T_SI)
        return t.arg < SI_COUNT ? kc_si_table[t.arg].symbol : "?";
    if (t.kind == T_CONST)
        return named(&constant_names, t.arg, false);
    if (t.kind == T_CONV)
        return named(&conversion_names, t.arg, false);
    return t.kind < T_COUNT ? info[t.kind].shown : "?";
}

const char *kc_tok_plain(struct kc_token t)
{
    if (t.kind == T_SI) {
        /* "_k": the underscore keeps a prefix apart from a variable */
        static char buffer[8];
        if (t.arg >= SI_COUNT)
            return "?";
        buffer[0] = '_';
        strncpy(buffer + 1, kc_si_table[t.arg].text, sizeof buffer - 2);
        buffer[sizeof buffer - 1] = '\0';
        return buffer;
    }
    if (t.kind == T_CONST)
        return named(&constant_names, t.arg, true);
    if (t.kind == T_CONV)
        return named(&conversion_names, t.arg, true);
    return t.kind < T_COUNT ? info[t.kind].plain : "?";
}

const char *kc_tok_name(struct kc_token t)
{
    if (t.kind == T_SI)
        return t.arg < SI_COUNT ? kc_si_table[t.arg].name : "SI prefix";
    return t.kind < T_COUNT ? info[t.kind].name : "?";
}

/* ------------------------------------------------------- editing -- */

void kc_expr_clear(struct kc_expr *e)
{
    e->count = 0;
    e->cursor = 0;
}

static void clamp_cursor(struct kc_expr *e)
{
    if (e->count < 0 || e->count > KC_EXPR_MAX)
        e->count = 0;
    if (e->cursor < 0)
        e->cursor = 0;
    if (e->cursor > e->count)
        e->cursor = e->count;
}

bool kc_expr_insert_n(struct kc_expr *e, const struct kc_token *t, int n)
{
    clamp_cursor(e);
    if (n < 0 || n > KC_EXPR_MAX - e->count)
        return false;
    for (int i = 0; i < n; i++)
        if (t[i].kind == T_NONE || t[i].kind >= T_COUNT)
            return false;
    memmove(&e->tok[e->cursor + n], &e->tok[e->cursor],
            (size_t)(e->count - e->cursor) * sizeof e->tok[0]);
    memcpy(&e->tok[e->cursor], t, (size_t)n * sizeof t[0]);
    e->count += n;
    e->cursor += n;
    return true;
}

bool kc_expr_insert(struct kc_expr *e, struct kc_token t)
{
    return kc_expr_insert_n(e, &t, 1);
}

bool kc_expr_backspace(struct kc_expr *e)
{
    clamp_cursor(e);
    if (e->cursor == 0)
        return false;
    memmove(&e->tok[e->cursor - 1], &e->tok[e->cursor],
            (size_t)(e->count - e->cursor) * sizeof e->tok[0]);
    e->count--;
    e->cursor--;
    return true;
}

bool kc_expr_delete(struct kc_expr *e)
{
    clamp_cursor(e);
    if (e->cursor >= e->count)
        return false;
    memmove(&e->tok[e->cursor], &e->tok[e->cursor + 1],
            (size_t)(e->count - e->cursor - 1) * sizeof e->tok[0]);
    e->count--;
    return true;
}

void kc_expr_left(struct kc_expr *e)
{
    clamp_cursor(e);
    if (e->cursor > 0)
        e->cursor--;
}

void kc_expr_right(struct kc_expr *e)
{
    clamp_cursor(e);
    if (e->cursor < e->count)
        e->cursor++;
}

/* ---------------------------------------------------------- text -- */

/* An empty argument slot (right after "f(" or "," and right before ","
 * or ")") is shown as a box. */
#define SLOT "\xE2\x96\xA1"

static bool opens_slot(const struct kc_token *t)
{
    return t->kind == T_COMMA || kc_tok_class(t->kind) == TC_FUNCTION;
}

static bool closes_slot(const struct kc_token *t)
{
    return t->kind == T_COMMA || t->kind == T_CLOSE;
}

struct out {
    char *p;
    size_t cap, len;
};

static void put(struct out *o, const char *s)
{
    for (; *s != '\0'; s++) {
        if (o->cap > 0 && o->len + 1 < o->cap)
            o->p[o->len] = *s;
        o->len++;
    }
    if (o->cap > 0)
        o->p[o->len < o->cap ? o->len : o->cap - 1] = '\0';
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool is_ascii_letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Plain text: a space between two tokens whose letters would run into one
 * word ("sqrt X", "Ans X", "#c e"), so that the text reads back as the
 * same tokens. */
/* Plain text keeps two words apart with a space ("pi e", not "pie"), but
 * never the digits of a hexadecimal number: "0xFF" reads back as one
 * number, "0x F F" would not (found by tools/fuzz/kcalc). */
static void put_plain(struct out *o, struct kc_token prev, struct kc_token t)
{
    const char *s = kc_tok_plain(t);
    bool hex_digit = t.kind >= T_HA && t.kind <= T_HF;
    /* a 0x, 0o or 0b prefix after a digit or a letter starts a number of
     * its own: "0xFF 0b1", not "0xFF0b1" (one hex number) */
    if ((t.kind == T_HEX || t.kind == T_OCT || t.kind == T_BIN) && o->len > 0 &&
        prev.kind != T_EXP && prev.kind != T_SUB &&     /* "1E0x1" reads as it was */
        o->len < o->cap && (is_digit(o->p[o->len - 1]) || is_ascii_letter(o->p[o->len - 1]) ||
                            o->p[o->len - 1] == '.'))
        put(o, " ");
    /* e, ^ and ( typed apart: "e^ (", as "e^(" reads back as the one key eˣ */
    if (t.kind == T_OPEN && prev.kind == T_POW && o->len >= 2 && o->len < o->cap &&
        o->p[o->len - 1] == '^' && o->p[o->len - 2] == 'e')
        put(o, " ");
    /* the constant e after a digit: "2 e+1", or it would read back as 2E+1 */
    if (t.kind == T_E && o->len > 0 && o->len < o->cap &&
        (is_digit(o->p[o->len - 1]) || o->p[o->len - 1] == '.'))
        put(o, " ");
    if (!hex_digit && o->len > 0 && o->cap > 0 && o->len < o->cap && is_ascii_letter(o->p[o->len - 1]) &&
        (is_ascii_letter(s[0]) || s[0] == '#'))
        put(o, " ");
    put(o, s);
}

size_t kc_expr_text_range(const struct kc_expr *e, int from, int to, bool plain, char *out,
                          size_t capacity)
{
    struct out o = { out, capacity, 0 };
    if (capacity > 0)
        out[0] = '\0';
    if (from < 0)
        from = 0;
    if (to > e->count)
        to = e->count;
    for (int i = from; i < to; i++) {
        if (plain)
            put_plain(&o, i > 0 ? e->tok[i - 1] : (struct kc_token){ T_NONE, 0 }, e->tok[i]);
        else
            put(&o, kc_tok_shown(e->tok[i]));
        if (!plain && opens_slot(&e->tok[i]) && i + 1 < to && closes_slot(&e->tok[i + 1]))
            put(&o, SLOT);
    }
    return o.len < capacity ? o.len : (capacity > 0 ? capacity - 1 : 0);
}

size_t kc_expr_text(const struct kc_expr *e, bool plain, char *out, size_t capacity,
                    size_t *caret_byte)
{
    struct out o = { out, capacity, 0 };
    if (capacity > 0)
        out[0] = '\0';
    size_t caret = 0;
    int count = e->count >= 0 && e->count <= KC_EXPR_MAX ? e->count : 0;
    for (int i = 0; i < count; i++) {
        if (i == e->cursor)
            caret = o.len;
        if (plain)
            put_plain(&o, i > 0 ? e->tok[i - 1] : (struct kc_token){ T_NONE, 0 }, e->tok[i]);
        else
            put(&o, kc_tok_shown(e->tok[i]));
        if (!plain && opens_slot(&e->tok[i]) &&
            (i + 1 == count ? false : closes_slot(&e->tok[i + 1])))
            put(&o, SLOT);
    }
    if (e->cursor >= count)
        caret = o.len;
    size_t len = o.len < capacity ? o.len : (capacity > 0 ? capacity - 1 : 0);
    if (caret_byte != NULL)
        *caret_byte = caret < len ? caret : len;
    return len;
}

/* ---------------------------------------------------- from text -- */

/* Words and signs, matched longest first. A word made of letters must not
 * be followed by a letter ("sinx" is not "sin" then "x"... it is refused,
 * except the function words, which carry their own "("). */
static const struct {
    const char *text;
    uint16_t kind;
} words[] = {
    /* plain function forms (with "(") */
    { "asinh(", T_ASINH }, { "acosh(", T_ACOSH }, { "atanh(", T_ATANH },
    { "sinh(", T_SINH }, { "cosh(", T_COSH }, { "tanh(", T_TANH },
    { "asin(", T_ASIN }, { "acos(", T_ACOS }, { "atan(", T_ATAN },
    { "sin(", T_SIN }, { "cos(", T_COS }, { "tan(", T_TAN },
    { "ln(", T_LN }, { "log(", T_LOG }, { "exp(", T_EXPE }, { "abs(", T_ABS },
    { "nCr(", T_NCR }, { "nPr(", T_NPR }, { "Re(", T_RE }, { "Im(", T_IM },
    { "arg(", T_ARG }, { "conj(", T_CONJ }, { "floor(", T_FLOOR }, { "ceil(", T_CEIL },
    { "round(", T_ROUND }, { "int(", T_INTP }, { "frac(", T_FRACP }, { "sign(", T_SIGN },
    { "gcd(", T_GCD }, { "lcm(", T_LCM }, { "integral(", T_INTEGRAL }, { "deriv(", T_DERIV },
    { "sum(", T_SUM }, { "prod(", T_PROD }, { "lim(", T_LIMIT }, { "solve(", T_SOLVE },
    { "SOLVE(", T_SOLVE },
    /* shown function forms */
    { "sinh\xE2\x81\xBB\xC2\xB9(", T_ASINH }, { "cosh\xE2\x81\xBB\xC2\xB9(", T_ACOSH },
    { "tanh\xE2\x81\xBB\xC2\xB9(", T_ATANH }, { "sin\xE2\x81\xBB\xC2\xB9(", T_ASIN },
    { "cos\xE2\x81\xBB\xC2\xB9(", T_ACOS }, { "tan\xE2\x81\xBB\xC2\xB9(", T_ATAN },
    { "10^(", T_EXP10 }, { "e^(", T_EXPE }, { "\xE2\x88\xAB(", T_INTEGRAL },
    { "d/dx(", T_DERIV }, { "\xCE\xA3(", T_SUM }, { "\xCE\xA0(", T_PROD },
    /* prefix operators */
    { "sqrt", T_SQRT }, { "cbrt", T_CBRT }, { "\xC2\xB3\xE2\x88\x9A", T_CBRT },
    { "\xE2\x88\x9A", T_SQRT },
    /* operators and marks */
    { " xroot ", T_ROOT }, { "xroot", T_ROOT }, { "\xCB\xA3\xE2\x88\x9A", T_ROOT },
    { "mod", T_MOD }, { "\xE2\x88\xA0", T_POLAR },
    { "<=", T_LE }, { ">=", T_GE }, { "!=", T_NE }, { "\xE2\x89\xA4", T_LE },
    { "\xE2\x89\xA5", T_GE }, { "\xE2\x89\xA0", T_NE }, { "=", T_EQ }, { "<", T_LT },
    { ">", T_GT },
    { "+", T_ADD }, { "-", T_SUB }, { "\xE2\x88\x92", T_SUB }, { "*", T_MUL },
    { "\xC3\x97", T_MUL }, { "/", T_DIV }, { "\xC3\xB7", T_DIV }, { "^", T_POW },
    { "!", T_FACT }, { "%", T_PERCENT }, { "\xC2\xB2", T_SQUARE }, { "\xC2\xB3", T_CUBE },
    { "\xE2\x81\xBB\xC2\xB9", T_INV }, { "\xC2\xB0", T_DEGMARK },
    { "\xE2\x80\xB2", T_MINMARK }, { "'", T_MINMARK }, { "\xE2\x80\xB3", T_SECMARK },
    { "\"", T_SECMARK }, { "_rad", T_RADMARK }, { "\xCA\xB3", T_RADMARK },
    { "_grad", T_GRADMARK }, { "\xE1\xB5\x8D", T_GRADMARK },
    /* values */
    { "pi", T_PI }, { "\xCF\x80", T_PI }, { "Ans", T_ANS }, { "Ran#", T_RAN },
    { "inf", T_INF }, { "\xE2\x88\x9E", T_INF }, { "X", T_X }, { "x", T_X }, { "Y", T_Y },
    { "y", T_Y }, { "M", T_M }, { "e", T_E }, { "i", T_I },
    { "(", T_OPEN }, { ")", T_CLOSE }, { ",", T_COMMA },
};

static bool is_letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool push(struct kc_expr *e, uint16_t kind, uint16_t arg)
{
    if (e->count >= KC_EXPR_MAX)
        return false;
    e->tok[e->count++] = (struct kc_token){ kind, arg };
    return true;
}

/* Does a name of `names` start here? Longest wins; its length or 0. */
static size_t match_names(const struct kc_names *n, const char *s, size_t left, int *index)
{
    size_t best = 0;
    for (int i = 0; i < n->count && n->plain != NULL; i++) {
        const char *forms[2] = { n->plain(i), n->shown != NULL ? n->shown(i) : NULL };
        for (int f = 0; f < 2; f++) {
            const char *w = forms[f];
            if (w == NULL || w[0] == '\0')
                continue;
            size_t len = strlen(w);
            if (len > best && len <= left && memcmp(s, w, len) == 0) {
                best = len;
                *index = i;
            }
        }
    }
    return best;
}

bool kc_expr_from_text(struct kc_expr *out, const char *s, size_t length, size_t *bad_at)
{
    struct kc_expr e;                   /* built aside: *out changes only on success */
    kc_expr_clear(&e);
    size_t i = 0;
    while (i < length) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            i++;
            continue;
        }
        if (c == '\0')
            break;
        /* 0x 0o 0b numbers: the prefix and then their digits */
        if (c == '0' && i + 1 < length &&
            (s[i + 1] == 'x' || s[i + 1] == 'o' || s[i + 1] == 'b')) {
            int radix = s[i + 1] == 'x' ? 16 : s[i + 1] == 'o' ? 8 : 2;
            size_t j = i + 2;
            if (j < length && hex_value(s[j]) >= 0 && hex_value(s[j]) < radix) {
                if (!push(&e, radix == 16 ? T_HEX : radix == 8 ? T_OCT : T_BIN, 0))
                    goto bad;
                while (j < length && hex_value(s[j]) >= 0 && hex_value(s[j]) < radix) {
                    int v = hex_value(s[j]);
                    if (!push(&e, (uint16_t)(v < 10 ? T_D0 + v : T_HA + (v - 10)), 0))
                        goto bad;
                    j++;
                }
                i = j;
                continue;
            }
        }
        if (is_digit(c)) {
            if (!push(&e, (uint16_t)(T_D0 + (c - '0')), 0))
                goto bad;
            i++;
            continue;
        }
        if (c == '.') {
            if (!push(&e, T_POINT, 0))
                goto bad;
            i++;
            continue;
        }
        /* E or e right after a number's digit (no space between), then
         * [+-]digit: exponent. "1 e+2" is 1 times e, plus 2. */
        if ((c == 'E' || c == 'e') && e.count > 0 && i > 0 && (is_digit(s[i - 1]) || s[i - 1] == '.') &&
            (kc_tok_class(e.tok[e.count - 1].kind) == TC_DIGIT ||
             e.tok[e.count - 1].kind == T_POINT)) {
            size_t j = i + 1;
            if (j < length && (s[j] == '+' || s[j] == '-'))
                j++;
            if (j < length && is_digit(s[j])) {
                if (!push(&e, T_EXP, 0))
                    goto bad;
                if (s[i + 1] == '-' && !push(&e, T_SUB, 0))
                    goto bad;
                i += (s[i + 1] == '+' || s[i + 1] == '-') ? 2 : 1;
                continue;
            }
        }
        /* SI prefixes: "_k" */
        if (c == '_' && i + 1 < length) {
            bool found = false;
            for (int k = 0; k < SI_COUNT && !found; k++) {
                size_t len = strlen(kc_si_table[k].text);
                if (i + 1 + len <= length && memcmp(s + i + 1, kc_si_table[k].text, len) == 0 &&
                    (i + 1 + len == length || !is_letter(s[i + 1 + len]))) {
                    if (!push(&e, T_SI, (uint16_t)k))
                        goto bad;
                    i += 1 + len;
                    found = true;
                }
            }
            if (found)
                continue;
        }
        /* the longest word, sign, constant or conversion */
        size_t best = 0;
        uint16_t kind = T_NONE, arg = 0;
        for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
            size_t len = strlen(words[w].text);
            if (len > best && len <= length - i && memcmp(s + i, words[w].text, len) == 0) {
                best = len;
                kind = words[w].kind;
            }
        }
        int index = 0;
        size_t len = match_names(&constant_names, s + i, length - i, &index);
        if (len > best) {
            best = len;
            kind = T_CONST;
            arg = (uint16_t)index;
        }
        len = match_names(&conversion_names, s + i, length - i, &index);
        if (len > best) {
            best = len;
            kind = T_CONV;
            arg = (uint16_t)index;
        }
        if (best == 0)
            goto bad;
        /* a word of letters runs into another letter: not this word */
        if (is_letter(s[i + best - 1]) && i + best < length && is_letter(s[i + best]) &&
            kind != T_CONST && kind != T_CONV)
            goto bad;
        if (!push(&e, kind, arg))
            goto bad;
        i += best;
    }
    e.cursor = e.count;
    *out = e;
    return true;
bad:
    if (bad_at != NULL)
        *bad_at = i;
    return false;
}
