/*
 * sci.h - the Scientific view's machine: what each key does, the modes,
 * the result and how it is shown, memory and variables, the history. It
 * knows nothing about windows (sciview.c draws it, selftest.c and the host
 * tests drive it), so every key's behaviour can be tested without a
 * screen. docs/KCALCULATOR.md section 3 is the person's description.
 *
 * THE FLOW is a scientific pocket calculator's: keys build an expression
 * (expr.h) with a cursor; "=" works it out; the expression stays on top
 * and the result below. After a result, an operator continues from Ans
 * ("× 2" is "Ans × 2"), a number or function starts afresh, and ◀ ▶ or
 * Backspace go back to editing the same expression. An error says what
 * and why; ◀ ▶ then put the cursor where the parser stopped.
 *
 * SHIFT gives every key its second meaning (the small label above it) for
 * one press. hyp makes the next sin, cos, tan (or their inverses)
 * hyperbolic.
 *
 * Some keys open things only a window has (menus, panels, dialogs): the
 * press returns what to open (enum sci_open) and the view opens it.
 */
#ifndef KCALC_SCI_H
#define KCALC_SCI_H

#include "eval.h"
#include "numfmt.h"

enum sci_key {
    /* the top row */
    SK_SHIFT, SK_MENU, SK_LEFT, SK_RIGHT, SK_BACK, SK_AC,
    /* the scientific block, row by row */
    SK_DRG, SK_XE, SK_MTRX, SK_SUM, SK_INTEGRAL, SK_SOLVE,
    SK_PI, SK_SIN, SK_COS, SK_TAN, SK_I, SK_E,
    SK_INV, SK_SQUARE, SK_SQRT, SK_POW, SK_LOG, SK_LN,
    SK_DMS, SK_FRAC, SK_X, SK_XYM, SK_MR, SK_STO,
    /* the number pad */
    SK_7, SK_8, SK_9, SK_OPEN, SK_CLOSE,
    SK_4, SK_5, SK_6, SK_MUL, SK_DIV,
    SK_1, SK_2, SK_3, SK_ADD, SK_SUB,
    SK_0, SK_POINT, SK_NEG, SK_EXP, SK_EQUALS,
    SK_COUNT
};

/* What a press asks the window to open. */
enum sci_open {
    SO_NONE, SO_MENU, SO_DRG_MARKS, SO_FORMAT, SO_VARIABLES, SO_HISTORY, SO_CONSTANTS,
    SO_CONVERSIONS, SO_OTHER, SO_SI, SO_COMPARE, SO_STAT,
};

enum sci_phase { SP_EDIT, SP_RESULT, SP_ERROR };

#define SCI_HISTORY_MAX  40
#define SCI_HIST_TEXT    KC_TEXT_MAX
#define SCI_STAT_MAX     200

struct sci_history_entry {
    char expression[SCI_HIST_TEXT];     /* plain: read back on recall        */
    char shown[SCI_HIST_TEXT];          /* how it looked                      */
    char result[KC_NUM_TEXT_MAX];       /* shown result                       */
    bool approximate;
};

struct sci {
    struct kc_env env;
    struct kc_expr expr;
    enum sci_phase phase;
    bool shift, hyp;

    /* the result of the last "=" */
    kc_num result;
    bool has_result;                    /* result holds a value               */
    bool boolean;                       /* a comparison: True or False        */
    bool approximate;                   /* ≈: calculus, an estimate           */
    double error_estimate;
    struct kc_result last;              /* err, where, why                    */

    /* how results are shown */
    struct kc_format format;
    enum kc_show show;
    int base, word_bits;
    const char *show_why;               /* why `show` couldn't be used        */
    char result_text[KC_NUM_TEXT_MAX];  /* shown                              */
    char result_plain[KC_NUM_TEXT_MAX]; /* the clipboard's                    */
    const char *message;                /* a refusal shown under the result   */

    struct sci_history_entry history[SCI_HISTORY_MAX];   /* newest at [0] */
    int history_count;
    uint32_t history_generation;

    /* STAT: data pairs (y is used for regression when has_y) */
    double stat_x[SCI_STAT_MAX], stat_y[SCI_STAT_MAX];
    int stat_count;
    bool stat_has_y;
};

/* Set up (call kc_math_init and consts_install first) / give back. */
void sci_init(struct sci *s);
void sci_end(struct sci *s);

/* Press a key (SHIFT and hyp as they stand). Returns what to open. */
enum sci_open sci_press(struct sci *s, enum sci_key key);

/* Insert tokens at the cursor as a key would (menus: a constant, an SI
 * prefix, a conversion, a function from OTHER, a comparison). After a
 * result, an operator-like token continues from Ans. */
void sci_insert(struct sci *s, const struct kc_token *t, int n);
/* Insert a function template: kind's "(" with commas for its arguments
 * (log(□, □)), the cursor in the first slot. */
void sci_insert_template(struct sci *s, enum kc_tok kind, int slots);

/* "=": evaluate, show, record in the history. */
void sci_equals(struct sci *s);
/* Show the result another way (D°M′S, a b/c, BIN ...): recomputes the
 * text; evaluates first if the expression was being edited. */
void sci_set_show(struct sci *s, enum kc_show show, int base);
void sci_set_format(struct sci *s, struct kc_format f);
void sci_set_word_bits(struct sci *s, int bits);
void sci_set_angle(struct sci *s, enum kc_angle a);
void sci_set_complex(struct sci *s, bool on);

/* Store the result (evaluating first when editing) in X, Y or M; add to
 * or subtract from M. target: 'X', 'Y', 'M', '+', '-'. */
bool sci_store(struct sci *s, char target);
/* Clear X, Y, M (and Ans) to 0. */
void sci_clear_variables(struct sci *s);

/* Recall history entry i into the editor. */
void sci_recall(struct sci *s, int index);
void sci_clear_history(struct sci *s);

/* The expression's shown text with the caret's byte offset (edit only),
 * and the plain text (agents, the clipboard). */
size_t sci_expression(const struct sci *s, bool plain, char *out, size_t cap, size_t *caret);
/* Paste: plain or shown text into the editor at the cursor. False (and
 * nothing changes) if it isn't understood. */
bool sci_paste(struct sci *s, const char *text, size_t length);

/* A variable's value shown ('X', 'Y', 'M', 'A' for Ans). */
void sci_variable_text(const struct sci *s, char which, char *out, size_t cap);

/* STAT: add the result (x, or x and y when y != NULL), remove entry i,
 * clear. The statistics (n, mean, sums, standard deviations, the
 * regression y = a + bx and r) as numbers; false when there aren't
 * enough data for that statistic. */
enum sci_stat {
    STAT_N, STAT_MEAN_X, STAT_SUM_X, STAT_SUM_X2, STAT_SX, STAT_SIGMA_X,
    STAT_MIN_X, STAT_MAX_X,
    STAT_MEAN_Y, STAT_SUM_Y, STAT_SUM_Y2, STAT_SUM_XY, STAT_SY, STAT_SIGMA_Y,
    STAT_A, STAT_B, STAT_R,
    STAT_COUNT
};
bool sci_stat_add(struct sci *s, double x, const double *y);
void sci_stat_remove(struct sci *s, int index);
void sci_stat_clear(struct sci *s);
bool sci_stat_value(const struct sci *s, enum sci_stat which, double *out);
const char *sci_stat_name(enum sci_stat which);

/* The current result as a double, for STAT (false if none or complex). */
bool sci_result_double(const struct sci *s, double *out);

#endif
