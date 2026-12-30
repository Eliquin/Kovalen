/*
 * calc.h - the calculator ENGINE: what happens when a key is pressed.
 *
 * The engine knows nothing about windows, pixels or the keyboard: it gets
 * abstract keys (CALC_KEY_7, CALC_KEY_ADD, ...) and keeps two strings up
 * to date - the big DISPLAY line and the EXPRESSION line above it. The
 * window code (ui.c, main.c) draws them; the self-test (selftest.c) checks
 * them against the exact text a user must see. Keeping the two apart is
 * what makes the behaviour testable without a screen.
 *
 * THE RULES (those of the Windows "Standard" calculator)
 *   - Operators work left to right, as on a pocket calculator - there is
 *     no "multiplication first": 2 + 3 x 4 = gives 20 (2 + 3 is worked out
 *     when x is pressed).
 *   - Pressing another operator before typing the next number replaces
 *     the operator: 5 + x 2 = gives 10.
 *   - "=" without a second number uses the first one again: 5 + = gives
 *     10. Pressing "=" again repeats the last operation: 5 + 3 = = gives
 *     11. Typing a new number and "=" applies it too: 2 x 3 = then 4 =
 *     gives 12 (4 x 3).
 *   - % depends on the operator: with + or - it is a percentage OF the
 *     first number (200 + 5 % gives 10, so 200 + 5 % = is 210); with x or
 *     / it is just /100 (200 x 5 % = is 10); alone it gives 0.
 *   - 1/x, x^2, sqrt and +/- work on the number shown at once, and show
 *     what they did in the expression line: "5 + sqrt(9)".
 *   - CE clears the number being entered, C clears everything (but not
 *     the memory or the history), Backspace removes the last typed digit.
 *   - Errors ("Cannot divide by zero", "Invalid input", "Overflow",
 *     "Result is undefined" for 0 / 0) freeze the calculator: only C, CE,
 *     Backspace, digits and paste do something, and they start afresh.
 *   - Memory: MS stores, M+ / M- add / subtract, MR recalls, MC clears.
 *
 * NUMBERS are doubles (see number.h for the display rules). A result that
 * is not a finite double is an error. Binary noise is kept out of the
 * results, not just hidden by the display: 0.7 + 0.1 gives exactly the
 * double 0.8, and 0.1 + 0.2 - 0.3 gives exactly 0 (see apply() in
 * engine.c and calc_decimal_arith in number.h).
 *
 * Every function is total: any key in any state is safe, nothing can
 * overflow a buffer, and the engine never reads uninitialised memory.
 */
#ifndef CALC_CALC_H
#define CALC_CALC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "number.h"

enum calc_key {
    CALC_KEY_0, CALC_KEY_1, CALC_KEY_2, CALC_KEY_3, CALC_KEY_4,
    CALC_KEY_5, CALC_KEY_6, CALC_KEY_7, CALC_KEY_8, CALC_KEY_9,
    CALC_KEY_POINT,
    CALC_KEY_ADD, CALC_KEY_SUBTRACT, CALC_KEY_MULTIPLY, CALC_KEY_DIVIDE,
    CALC_KEY_EQUALS,
    CALC_KEY_PERCENT,
    CALC_KEY_RECIPROCAL,        /* 1/x */
    CALC_KEY_SQUARE,            /* x^2 */
    CALC_KEY_SQRT,
    CALC_KEY_NEGATE,            /* +/- */
    CALC_KEY_CLEAR_ENTRY,       /* CE  */
    CALC_KEY_CLEAR,             /* C   */
    CALC_KEY_BACKSPACE,
    CALC_KEY_MEMORY_CLEAR,      /* MC  */
    CALC_KEY_MEMORY_RECALL,     /* MR  */
    CALC_KEY_MEMORY_ADD,        /* M+  */
    CALC_KEY_MEMORY_SUBTRACT,   /* M-  */
    CALC_KEY_MEMORY_STORE,      /* MS  */
    CALC_KEY_COUNT
};

enum calc_op { CALC_OP_NONE, CALC_OP_ADD, CALC_OP_SUBTRACT, CALC_OP_MULTIPLY, CALC_OP_DIVIDE };

enum calc_error {
    CALC_OK,
    CALC_ERROR_DIVIDE_BY_ZERO,  /* "Cannot divide by zero"  */
    CALC_ERROR_UNDEFINED,       /* "Result is undefined" (0 / 0) */
    CALC_ERROR_INVALID,         /* "Invalid input" (sqrt of a negative) */
    CALC_ERROR_OVERFLOW,        /* "Overflow"               */
};

/* Text sizes. The display holds a number or an error message; the
 * expression line can grow with nested functions ("sqrt(sqrt(sqrt(...")
 * and is cut to the most recent part when it would not fit. */
#define CALC_DISPLAY_MAX     64
#define CALC_EXPRESSION_MAX  256
#define CALC_ENTRY_MAX       (CALC_DIGITS + 4)   /* "-" digits "." NUL */
#define CALC_HISTORY_MAX     20

struct calc_history_entry {
    char   expression[CALC_EXPRESSION_MAX];     /* "5 + 3 ="     */
    char   result[CALC_NUMBER_MAX];             /* "8"           */
    double value;
};

struct calc {
    /* --- the number being shown --- */
    double value;               /* its value (also while typing)            */
    bool   entering;            /* the user is typing it: `entry` is shown  */
    char   entry[CALC_ENTRY_MAX];   /* what was typed: "-12.50" (no commas) */
    /* Set once the second operand was given (typed, recalled, computed by
     * a function...). While an operator is pending and this is false, the
     * shown number is still the first operand: another operator replaces
     * the pending one, and "=" uses the first operand twice. */
    bool   operand_given;
    /* How the operand is written in the expression line when a function
     * was applied: "sqrt(9)". Empty: written as its value. */
    char   operand_text[CALC_EXPRESSION_MAX];

    /* --- the pending operation: left `op` (the number shown) --- */
    enum calc_op op;
    double left;

    /* --- after "=" --- */
    bool   after_equals;        /* the display shows a result of "="        */
    enum calc_op last_op;       /* for repeating "=": op and its operand    */
    double last_operand;

    enum calc_error error;

    /* --- memory --- */
    bool   has_memory;
    double memory;

    /* --- history: newest at [0] --- */
    struct calc_history_entry history[CALC_HISTORY_MAX];
    int    history_count;
    uint32_t history_serial;    /* +1 for every entry added (a program that
                                   keeps its own list sees new ones)        */

    /* --- what to show (kept up to date by every function below) --- */
    char   display[CALC_DISPLAY_MAX];
    char   expression[CALC_EXPRESSION_MAX];
};

/* A fresh calculator showing 0, no memory, no history. */
void calc_init(struct calc *c);

/* Press a key. Keys that do nothing in the current state are ignored. */
void calc_press(struct calc *c, enum calc_key key);

/* Would the key do anything now? (The window greys out the others:
 * operators during an error, MC/MR with nothing in memory...) */
bool calc_key_enabled(const struct calc *c, enum calc_key key);

/* The display text without thousands separators, for the clipboard
 * ("1234.5"). Empty (returns 0) while an error is shown. */
size_t calc_copy(const struct calc *c, char *out, size_t capacity);

/* Paste a number (calc_parse's syntax). Returns false - and changes
 * nothing - if the text isn't a number. */
bool calc_paste(struct calc *c, const char *text, size_t length);

/* Show history entry `index` (0 = newest) as the current result. */
void calc_recall_history(struct calc *c, int index);

/* The same for a value and expression kept elsewhere (KCalculator's one
 * history for both its views): shown as after "=", with the expression
 * line (cut to fit). A value that isn't finite changes nothing. */
void calc_recall(struct calc *c, double value, const char *expression);

/* Forget the history. */
void calc_clear_history(struct calc *c);

/* The message of an error ("" for CALC_OK). */
const char *calc_error_message(enum calc_error error);

#endif
