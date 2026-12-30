/*
 * engine.c - the calculator's state machine (see calc.h for the rules).
 *
 * HOW THE STATE WORKS
 * A pocket calculator is simpler than it looks. At any moment there is:
 *
 *   - the number shown (value), maybe still being typed (entering/entry);
 *   - maybe a pending operation: "left op" waiting for its right side;
 *   - whether the shown number already IS that right side
 *     (operand_given), or still just the left one repeated - the
 *     difference between "5 + x" (change the operator) and "5 + 3 x"
 *     (work out 5 + 3, then multiply);
 *   - after "=": the operation to repeat (last_op, last_operand).
 *
 * Each key is a small function that moves between those states. After
 * every key, refresh() writes the two strings the window shows, so the
 * window code never has to know any of this.
 *
 * The expression line is BUILT from the state ("5 + √(9)") while an
 * operation is being entered, and FROZEN as text after "=" ("5 + 3 =") or
 * an error ("1 ÷ 0 ="), because then it describes something finished.
 */
#include "kovalen.h"
#include "calc.h"

/* The operator signs, as UTF-8 (the fonts have ×, ÷ and the real minus
 * sign U+2212, which is wider than a hyphen and lines up with +). */
static const char *const op_signs[] = {
    [CALC_OP_NONE] = "", [CALC_OP_ADD] = "+", [CALC_OP_SUBTRACT] = "\xE2\x88\x92",
    [CALC_OP_MULTIPLY] = "\xC3\x97", [CALC_OP_DIVIDE] = "\xC3\xB7",
};

/* An operand written with functions ("√(sqr(3))") may use at most this
 * much of the expression line; nesting deeper falls back to the plain
 * value. That keeps every expression we build below CALC_EXPRESSION_MAX:
 * a number (CALC_NUMBER_MAX) + sign + this + " =" fits with room spare. */
#define OPERAND_TEXT_MAX (CALC_EXPRESSION_MAX - CALC_NUMBER_MAX - 16)

const char *calc_error_message(enum calc_error error)
{
    switch (error) {
    case CALC_ERROR_DIVIDE_BY_ZERO: return "Cannot divide by zero";
    case CALC_ERROR_UNDEFINED:      return "Result is undefined";
    case CALC_ERROR_INVALID:        return "Invalid input";
    case CALC_ERROR_OVERFLOW:       return "Overflow";
    case CALC_OK:                   break;
    }
    return "";
}

/* ------------------------------------------------------------ strings -- */

/* Append text to buf (capacity cap), never overflowing, always ending in
 * NUL. Callers size their buffers so nothing is ever cut (see
 * OPERAND_TEXT_MAX); cutting would at worst shorten the text. */
static void append(char *buf, size_t cap, const char *text)
{
    size_t length = strnlen(buf, cap);
    while (*text != '\0' && length + 1 < cap)
        buf[length++] = *text++;
    if (length < cap)
        buf[length] = '\0';
}

/* A number as the expression line writes it: like the display. */
static void format_number(double v, char out[CALC_NUMBER_MAX])
{
    calc_format(v, out, CALC_NUMBER_MAX, CALC_FORMAT_GROUP);
}

/* How the shown number appears in the expression line: the function
 * text if one was applied to it, else its value. */
static void operand_repr(const struct calc *c, char *out, size_t cap)
{
    if (c->operand_given && c->operand_text[0] != '\0') {
        strlcpy(out, c->operand_text, cap);
    } else {
        char number[CALC_NUMBER_MAX];
        format_number(c->value, number);
        strlcpy(out, number, cap);
    }
}

/* The typed entry with thousands separators: "-1234.50" -> "-1,234.50".
 * The fraction is shown as typed (trailing zeros included), so the user
 * sees exactly what they typed. */
static void format_entry(const char *entry, char *out, size_t cap)
{
    size_t o = 0;
    const char *p = entry;
    if (*p == '-' && o + 1 < cap)
        out[o++] = *p++;
    size_t int_digits = 0;
    while (p[int_digits] >= '0' && p[int_digits] <= '9')
        int_digits++;
    for (size_t i = 0; i < int_digits && o + 1 < cap; i++) {
        out[o++] = p[i];
        size_t left = int_digits - 1 - i;
        if (left > 0 && left % 3 == 0 && o + 1 < cap)
            out[o++] = ',';
    }
    for (p += int_digits; *p != '\0' && o + 1 < cap; p++)
        out[o++] = *p;
    if (cap > 0)
        out[o < cap ? o : cap - 1] = '\0';
}

/* ------------------------------------------------------------- refresh -- */

/* Write display[] and (unless frozen) expression[] from the state. */
static void refresh(struct calc *c)
{
    if (c->error != CALC_OK) {
        strlcpy(c->display, calc_error_message(c->error), sizeof c->display);
        return;                     /* the expression was frozen by set_error */
    }
    if (c->entering)
        format_entry(c->entry, c->display, sizeof c->display);
    else
        calc_format(c->value, c->display, sizeof c->display, CALC_FORMAT_GROUP);

    if (c->after_equals)
        return;                     /* frozen at "=" (or cleared by Backspace) */
    c->expression[0] = '\0';
    if (c->op != CALC_OP_NONE) {
        char left[CALC_NUMBER_MAX];
        format_number(c->left, left);
        append(c->expression, sizeof c->expression, left);
        append(c->expression, sizeof c->expression, " ");
        append(c->expression, sizeof c->expression, op_signs[c->op]);
    }
    if (c->operand_given && c->operand_text[0] != '\0') {
        if (c->expression[0] != '\0')
            append(c->expression, sizeof c->expression, " ");
        append(c->expression, sizeof c->expression, c->operand_text);
    }
}

/* ------------------------------------------------------------ helpers -- */

/* Never keep a negative zero: it would show as "-0" or make 1/x give
 * -infinity. (-0.0 == 0 is true in C, so this catches both zeros.) */
static double no_negative_zero(double v)
{
    return v == 0 ? 0.0 : v;
}

/* Everything back to "0" - except the memory and the history. */
static void reset(struct calc *c)
{
    c->value = 0;
    c->entering = false;
    strlcpy(c->entry, "0", sizeof c->entry);
    c->operand_given = false;
    c->operand_text[0] = '\0';
    c->op = CALC_OP_NONE;
    c->left = 0;
    c->after_equals = false;
    c->last_op = CALC_OP_NONE;
    c->last_operand = 0;
    c->error = CALC_OK;
    c->expression[0] = '\0';
}

/* Go into the error state: the message replaces the number, the
 * expression line keeps `expression` (what was being worked out). */
static void set_error(struct calc *c, enum calc_error error, const char *expression)
{
    char saved[CALC_EXPRESSION_MAX];
    strlcpy(saved, expression, sizeof saved);   /* may point into *c */
    reset(c);
    c->error = error;
    strlcpy(c->expression, saved, sizeof c->expression);
}

/*
 * left op right, or an error in *error.
 *
 * AVOIDING BINARY NOISE
 * Doubles are binary fractions: 0.7 and 0.1 are stored slightly off, and
 * adding the stored values gives 0.79999999999999993 - shown as
 * 0.7999999999999999, although the user typed 0.7 + 0.1. So every
 * operation is ALSO worked out exactly on the decimal numbers the
 * operands stand for (calc_decimal_arith, number.c), giving 0.8.
 *
 * Which of the two results to keep? Both are within a few units of the
 * 16th digit of the true answer; the one that shows FEWER digits is the
 * one a person expects. That matters both ways: 0.7 + 0.1 needs the
 * decimal result (0.8), while 1 / 3 x 3 needs the binary one - the
 * decimal reading of 1/3 is 0.3333333333333333, times 3 is
 * 0.9999999999999999, but the binary product rounds to exactly 1, the
 * true answer. On a tie the decimal result wins (0.1 + 0.2: both show
 * "0.3", but only the decimal one IS the double 0.3, so that subtracting
 * 0.3 afterwards gives exactly 0).
 */
static double apply(double left, enum calc_op op, double right, enum calc_error *error)
{
    double binary;
    char sign;
    *error = CALC_OK;
    switch (op) {
    case CALC_OP_ADD:      binary = left + right; sign = '+'; break;
    case CALC_OP_SUBTRACT: binary = left - right; sign = '-'; break;
    case CALC_OP_MULTIPLY: binary = left * right; sign = '*'; break;
    case CALC_OP_DIVIDE:
        if (right == 0) {
            *error = left == 0 ? CALC_ERROR_UNDEFINED : CALC_ERROR_DIVIDE_BY_ZERO;
            return 0;
        }
        binary = left / right;
        sign = '/';
        break;
    case CALC_OP_NONE:
    default:
        return no_negative_zero(right);
    }
    double decimal, r = binary;
    if (calc_decimal_arith(left, sign, right, &decimal) && calc_is_finite(decimal) &&
        (!calc_is_finite(binary) ||
         calc_significant_digits(decimal) <= calc_significant_digits(binary)))
        r = decimal;
    if (!calc_is_finite(r)) {
        *error = CALC_ERROR_OVERFLOW;
        return 0;
    }
    return no_negative_zero(r);
}

/* The number of digits in an entry, not counting a lone leading "0"
 * before the point ("0.25" has 2): what the 16-digit limit counts. */
static size_t entry_digits(const char *entry)
{
    const char *p = entry[0] == '-' ? entry + 1 : entry;
    size_t n = 0;
    for (const char *q = p; *q != '\0'; q++)
        if (*q >= '0' && *q <= '9')
            n++;
    if (p[0] == '0')
        n--;
    return n;
}

/* The entry's value (an entry is always a valid number). */
static void entry_changed(struct calc *c)
{
    double v = 0;
    if (!calc_parse(c->entry, strlen(c->entry), &v))
        v = 0;                      /* can't happen: we build entries */
    c->value = no_negative_zero(v);
}

/* Start typing a new number (a digit or the point was pressed). */
static void begin_entry(struct calc *c)
{
    if (c->entering)
        return;
    if (c->after_equals) {
        /* A new calculation; "=" will still repeat the last operation
         * with this number (2 x 3 = 4 = gives 12). */
        c->after_equals = false;
    }
    c->entering = true;
    strlcpy(c->entry, "0", sizeof c->entry);
    c->operand_given = true;
    c->operand_text[0] = '\0';
}

/* The shown number becomes a finished operand with this value: no longer
 * editable (the next digit starts a new number). */
static void set_operand(struct calc *c, double v, const char *text)
{
    c->value = no_negative_zero(v);
    c->entering = false;
    c->operand_given = true;
    strlcpy(c->operand_text, text != NULL ? text : "", sizeof c->operand_text);
    c->after_equals = false;
}

/* ---------------------------------------------------------------- keys -- */

static void press_digit(struct calc *c, int digit)
{
    if (c->error != CALC_OK)
        reset(c);
    begin_entry(c);
    if (entry_digits(c->entry) >= CALC_DIGITS)
        return;                     /* full: like a real calculator, ignore */
    size_t length = strlen(c->entry);
    if (strcmp(c->entry, "0") == 0 || strcmp(c->entry, "-0") == 0) {
        c->entry[length - 1] = (char)('0' + digit);     /* no leading zeros */
    } else if (length + 1 < sizeof c->entry) {
        c->entry[length] = (char)('0' + digit);
        c->entry[length + 1] = '\0';
    }
    entry_changed(c);
}

static void press_point(struct calc *c)
{
    begin_entry(c);
    size_t length = strlen(c->entry);
    if (strchr(c->entry, '.') != NULL || length + 1 >= sizeof c->entry)
        return;
    c->entry[length] = '.';
    c->entry[length + 1] = '\0';
}

static void press_backspace(struct calc *c)
{
    if (c->error != CALC_OK) {
        reset(c);
        return;
    }
    if (c->entering) {
        size_t length = strlen(c->entry);
        if (length > 0)
            c->entry[--length] = '\0';
        if (length == 0 || strcmp(c->entry, "-") == 0) {
            strlcpy(c->entry, "0", sizeof c->entry);
        }
        entry_changed(c);
        /* "-0.5" minus its 5 is "-0.": a negative zero; drop the sign. */
        if (c->entry[0] == '-' && c->value == 0)
            memmove(c->entry, c->entry + 1, strlen(c->entry));
        return;
    }
    if (c->after_equals)
        c->expression[0] = '\0';    /* the result stays; its sum goes */
}

static void press_clear_entry(struct calc *c)
{
    if (c->error != CALC_OK || c->after_equals) {
        reset(c);
        return;
    }
    /* The operand becomes 0 (so "5 x CE =" is 5 x 0); typing goes on
     * from there. */
    c->entering = true;
    strlcpy(c->entry, "0", sizeof c->entry);
    c->value = 0;
    c->operand_given = true;
    c->operand_text[0] = '\0';
}

static void press_negate(struct calc *c)
{
    if (c->entering) {
        /* While typing, just flip the sign of the entry - but never make
         * a "-0" (there is no such number to show). */
        if (c->value == 0)
            return;
        if (c->entry[0] == '-')
            memmove(c->entry, c->entry + 1, strlen(c->entry));
        else {
            memmove(c->entry + 1, c->entry, strlen(c->entry) + 1);
            c->entry[0] = '-';
        }
        entry_changed(c);
        return;
    }
    /* On a result or operand: a function, shown as negate(x). */
    char repr[CALC_EXPRESSION_MAX], text[CALC_EXPRESSION_MAX];
    operand_repr(c, repr, sizeof repr);
    if (strlen(repr) + 8 > OPERAND_TEXT_MAX)
        format_number(c->value, repr);
    strlcpy(text, "negate(", sizeof text);
    append(text, sizeof text, repr);
    append(text, sizeof text, ")");
    set_operand(c, -c->value, text);
}

/* 1/x, x² and √x. */
static void press_function(struct calc *c, enum calc_key key)
{
    double x = c->value, r = 0;
    enum calc_error error = CALC_OK;
    const char *name;
    switch (key) {
    case CALC_KEY_RECIPROCAL:
        name = "1/(";
        if (x == 0)
            error = CALC_ERROR_DIVIDE_BY_ZERO;
        else
            r = apply(1, CALC_OP_DIVIDE, x, &error);
        break;
    case CALC_KEY_SQUARE:
        name = "sqr(";
        r = apply(x, CALC_OP_MULTIPLY, x, &error);
        break;
    case CALC_KEY_SQRT:
    default:
        name = "\xE2\x88\x9A(";     /* "√(" - the window draws the √ */
        if (x < 0)
            error = CALC_ERROR_INVALID;
        else
            r = calc_sqrt(x);
        break;
    }
    /* apply() reports overflow: sqr(1e200), 1/(5e-324). */

    char repr[CALC_EXPRESSION_MAX], text[CALC_EXPRESSION_MAX];
    operand_repr(c, repr, sizeof repr);
    if (strlen(repr) + strlen(name) + 1 > OPERAND_TEXT_MAX)
        format_number(x, repr);         /* nested too deep: use the value */
    strlcpy(text, name, sizeof text);
    append(text, sizeof text, repr);
    append(text, sizeof text, ")");

    if (error != CALC_OK) {
        /* The expression line shows what failed: "5 + 1/(0)". */
        char expression[CALC_EXPRESSION_MAX] = "";
        if (c->op != CALC_OP_NONE) {
            char left[CALC_NUMBER_MAX];
            format_number(c->left, left);
            append(expression, sizeof expression, left);
            append(expression, sizeof expression, " ");
            append(expression, sizeof expression, op_signs[c->op]);
            append(expression, sizeof expression, " ");
        }
        append(expression, sizeof expression, text);
        set_error(c, error, expression);
        return;
    }
    set_operand(c, r, text);
}

static void press_percent(struct calc *c)
{
    double x = c->value, r = 0;
    enum calc_error error = CALC_OK;
    switch (c->op) {
    case CALC_OP_ADD:
    case CALC_OP_SUBTRACT:
        /* 200 + 5 % : 5 % of 200 = 10 */
        r = apply(c->left, CALC_OP_MULTIPLY, x, &error);
        if (error == CALC_OK)
            r = apply(r, CALC_OP_DIVIDE, 100, &error);
        break;
    case CALC_OP_MULTIPLY:
    case CALC_OP_DIVIDE:
        r = apply(x, CALC_OP_DIVIDE, 100, &error);     /* 200 x 5 % : x 0.05 */
        break;
    case CALC_OP_NONE:
    default:
        r = 0;                      /* a percentage of nothing */
        break;
    }
    if (error != CALC_OK) {         /* only Overflow is possible */
        set_error(c, error, c->expression);
        return;
    }
    /* Shown in the expression line as the resulting number. */
    char text[CALC_NUMBER_MAX];
    format_number(r, text);
    set_operand(c, r, text);
}

static void press_operator(struct calc *c, enum calc_op op)
{
    if (c->op != CALC_OP_NONE && !c->operand_given) {
        c->op = op;                 /* "5 + x": changed your mind */
        return;
    }
    if (c->op != CALC_OP_NONE) {
        /* "5 + 3 x": work out 5 + 3 first - left to right. */
        enum calc_error error;
        double r = apply(c->left, c->op, c->value, &error);
        if (error != CALC_OK) {
            char expression[CALC_EXPRESSION_MAX] = "", left[CALC_NUMBER_MAX];
            char repr[CALC_EXPRESSION_MAX];
            format_number(c->left, left);
            operand_repr(c, repr, sizeof repr);
            append(expression, sizeof expression, left);
            append(expression, sizeof expression, " ");
            append(expression, sizeof expression, op_signs[c->op]);
            append(expression, sizeof expression, " ");
            append(expression, sizeof expression, repr);
            append(expression, sizeof expression, " ");
            append(expression, sizeof expression, op_signs[op]);
            set_error(c, error, expression);
            return;
        }
        c->left = r;
    } else {
        c->left = c->value;
    }
    c->op = op;
    c->value = c->left;             /* the running result is shown */
    c->entering = false;
    c->operand_given = false;
    c->operand_text[0] = '\0';
    c->after_equals = false;
}

static void add_history(struct calc *c, const char *expression, double value)
{
    int keep = c->history_count < CALC_HISTORY_MAX ? c->history_count : CALC_HISTORY_MAX - 1;
    memmove(&c->history[1], &c->history[0], (size_t)keep * sizeof c->history[0]);
    struct calc_history_entry *e = &c->history[0];
    strlcpy(e->expression, expression, sizeof e->expression);
    calc_format(value, e->result, sizeof e->result, CALC_FORMAT_GROUP);
    e->value = value;
    c->history_count = keep + 1;
    c->history_serial++;
}

static void press_equals(struct calc *c)
{
    char expression[CALC_EXPRESSION_MAX] = "";
    char a[CALC_EXPRESSION_MAX], b[CALC_EXPRESSION_MAX];
    enum calc_op op;
    double left, right;
    bool worth_remembering = true;

    if (c->op != CALC_OP_NONE) {
        /* "5 + 3 =", or "5 + =" (the left side again). */
        op = c->op;
        left = c->left;
        right = c->value;
        format_number(left, a);
        operand_repr(c, b, sizeof b);
    } else if (c->last_op != CALC_OP_NONE) {
        /* "=" again (or a new number and "="): repeat the last one. */
        op = c->last_op;
        left = c->value;
        right = c->last_operand;
        operand_repr(c, a, sizeof a);
        format_number(right, b);
    } else {
        /* Nothing to do: "5 =" just shows "5 =". Worth a history entry
         * only if a function was applied ("√(9) ="). */
        op = CALC_OP_NONE;
        left = right = c->value;
        operand_repr(c, a, sizeof a);
        b[0] = '\0';
        worth_remembering = c->operand_given && c->operand_text[0] != '\0';
    }
    append(expression, sizeof expression, a);
    if (op != CALC_OP_NONE) {
        append(expression, sizeof expression, " ");
        append(expression, sizeof expression, op_signs[op]);
        append(expression, sizeof expression, " ");
        append(expression, sizeof expression, b);
    }
    append(expression, sizeof expression, " =");

    enum calc_error error;
    double r = apply(left, op, right, &error);
    if (error != CALC_OK) {
        set_error(c, error, expression);
        return;
    }
    if (op != CALC_OP_NONE) {
        c->last_op = op;
        c->last_operand = right;
    }
    c->op = CALC_OP_NONE;
    c->value = r;
    c->entering = false;
    c->operand_given = false;
    c->operand_text[0] = '\0';
    c->after_equals = true;
    strlcpy(c->expression, expression, sizeof c->expression);
    if (worth_remembering)
        add_history(c, expression, r);
}

static void press_memory(struct calc *c, enum calc_key key)
{
    switch (key) {
    case CALC_KEY_MEMORY_CLEAR:
        c->has_memory = false;
        c->memory = 0;
        return;
    case CALC_KEY_MEMORY_RECALL:
        set_operand(c, c->memory, NULL);
        return;
    case CALC_KEY_MEMORY_STORE:
        c->memory = c->value;
        c->has_memory = true;
        c->entering = false;        /* the next digit starts a new number */
        return;
    case CALC_KEY_MEMORY_ADD:
    case CALC_KEY_MEMORY_SUBTRACT:
    default: {
        enum calc_error error;
        double m = apply(c->has_memory ? c->memory : 0,
                         key == CALC_KEY_MEMORY_ADD ? CALC_OP_ADD : CALC_OP_SUBTRACT, c->value,
                         &error);
        if (error != CALC_OK) {
            set_error(c, error, c->expression);     /* the memory is kept */
            return;
        }
        c->memory = m;
        c->has_memory = true;
        c->entering = false;
        return;
    }
    }
}

/* ----------------------------------------------------------------- API -- */

void calc_init(struct calc *c)
{
    memset(c, 0, sizeof *c);
    reset(c);
    refresh(c);
}

bool calc_key_enabled(const struct calc *c, enum calc_key key)
{
    if ((unsigned)key >= CALC_KEY_COUNT)
        return false;
    if (c->error != CALC_OK)
        return key <= CALC_KEY_9 || key == CALC_KEY_CLEAR || key == CALC_KEY_CLEAR_ENTRY ||
               key == CALC_KEY_BACKSPACE;
    if (key == CALC_KEY_MEMORY_CLEAR || key == CALC_KEY_MEMORY_RECALL)
        return c->has_memory;
    return true;
}

void calc_press(struct calc *c, enum calc_key key)
{
    if (!calc_key_enabled(c, key))
        return;
    switch (key) {
    case CALC_KEY_0: case CALC_KEY_1: case CALC_KEY_2: case CALC_KEY_3: case CALC_KEY_4:
    case CALC_KEY_5: case CALC_KEY_6: case CALC_KEY_7: case CALC_KEY_8: case CALC_KEY_9:
        press_digit(c, (int)(key - CALC_KEY_0));
        break;
    case CALC_KEY_POINT:          press_point(c); break;
    case CALC_KEY_ADD:            press_operator(c, CALC_OP_ADD); break;
    case CALC_KEY_SUBTRACT:       press_operator(c, CALC_OP_SUBTRACT); break;
    case CALC_KEY_MULTIPLY:       press_operator(c, CALC_OP_MULTIPLY); break;
    case CALC_KEY_DIVIDE:         press_operator(c, CALC_OP_DIVIDE); break;
    case CALC_KEY_EQUALS:         press_equals(c); break;
    case CALC_KEY_PERCENT:        press_percent(c); break;
    case CALC_KEY_RECIPROCAL:
    case CALC_KEY_SQUARE:
    case CALC_KEY_SQRT:           press_function(c, key); break;
    case CALC_KEY_NEGATE:         press_negate(c); break;
    case CALC_KEY_CLEAR_ENTRY:    press_clear_entry(c); break;
    case CALC_KEY_CLEAR:          reset(c); break;
    case CALC_KEY_BACKSPACE:      press_backspace(c); break;
    case CALC_KEY_MEMORY_CLEAR:
    case CALC_KEY_MEMORY_RECALL:
    case CALC_KEY_MEMORY_ADD:
    case CALC_KEY_MEMORY_SUBTRACT:
    case CALC_KEY_MEMORY_STORE:   press_memory(c, key); break;
    case CALC_KEY_COUNT:
    default:
        break;
    }
    refresh(c);
}

size_t calc_copy(const struct calc *c, char *out, size_t capacity)
{
    if (capacity == 0)
        return 0;
    out[0] = '\0';
    if (c->error != CALC_OK)
        return 0;
    size_t o = 0;
    for (const char *p = c->display; *p != '\0' && o + 1 < capacity; p++)
        if (*p != ',')
            out[o++] = *p;
    if (o > 0 && out[o - 1] == '.')     /* "12." while typing: copy "12" */
        o--;
    out[o] = '\0';
    return o;
}

bool calc_paste(struct calc *c, const char *text, size_t length)
{
    double v;
    if (!calc_parse(text, length, &v))
        return false;
    if (c->error != CALC_OK)
        reset(c);
    if (!calc_is_finite(v)) {
        set_error(c, CALC_ERROR_OVERFLOW, c->expression);
        refresh(c);
        return true;
    }
    v = no_negative_zero(v);
    set_operand(c, v, NULL);
    /* If the number reads back exactly as up to 16 plain digits, it
     * becomes an entry the user can keep editing (Backspace, more
     * digits); otherwise it is a finished value like a result. */
    char plain[CALC_NUMBER_MAX];
    size_t n = calc_format(v, plain, sizeof plain, 0);
    double back;
    if (n < sizeof c->entry && strchr(plain, 'e') == NULL && entry_digits(plain) <= CALC_DIGITS &&
        calc_parse(plain, n, &back) && back == v) {
        strlcpy(c->entry, plain, sizeof c->entry);
        c->entering = true;
    }
    refresh(c);
    return true;
}

void calc_recall_history(struct calc *c, int index)
{
    if (index < 0 || index >= c->history_count)
        return;
    /* Copy first: reset() doesn't touch the history, but be explicit. */
    struct calc_history_entry e = c->history[index];
    calc_recall(c, e.value, e.expression);
}

void calc_recall(struct calc *c, double value, const char *expression)
{
    if (!calc_is_finite(value))
        return;
    char line[CALC_EXPRESSION_MAX];
    strlcpy(line, expression != NULL ? expression : "", sizeof line);
    reset(c);
    c->value = no_negative_zero(value);
    c->after_equals = true;
    strlcpy(c->expression, line, sizeof c->expression);
    refresh(c);
}

void calc_clear_history(struct calc *c)
{
    c->history_count = 0;
}
