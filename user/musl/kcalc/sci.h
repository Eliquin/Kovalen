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
    SO_CONVERSIONS, SO_OTHER, SO_SI, SO_COMPARE, SO_STAT, SO_TABLE,
};

enum sci_phase { SP_EDIT, SP_RESULT, SP_ERROR };

#define SCI_HISTORY_MAX  40
#define SCI_HIST_TEXT    KC_TEXT_MAX
#define SCI_STAT_MAX     200

/* STAT's statistics and regressions (stat.c has the formulas). */
enum sci_stat {
    STAT_N, STAT_MEAN_X, STAT_SUM_X, STAT_SUM_X2, STAT_SX, STAT_SIGMA_X,
    STAT_MIN_X, STAT_MAX_X,
    STAT_Q1_X, STAT_MEDIAN_X, STAT_Q3_X,    /* K1261: fx-991's Q1, med, Q3 of x */
    STAT_MEAN_Y, STAT_SUM_Y, STAT_SUM_Y2, STAT_SUM_XY, STAT_SY, STAT_SIGMA_Y,
    STAT_MIN_Y, STAT_MAX_Y,                 /* K1261 */
    STAT_A, STAT_B, STAT_C, STAT_R, STAT_R2,
    STAT_COUNT
};
enum sci_fit {
    FIT_LINEAR,                         /* y = a + bx                         */
    FIT_QUADRATIC,                      /* y = a + bx + cx²                   */
    FIT_LOG,                            /* y = a + b·ln x                     */
    FIT_EXP_E,                          /* y = a·e^(bx)                       */
    FIT_EXP_AB,                         /* y = a·b^x                          */
    FIT_POWER,                          /* y = a·x^b                          */
    FIT_INVERSE,                        /* y = a + b/x                        */
    FIT_COUNT
};

/* One line of the history both views share (K945; history.c). */
struct sci_history_entry {
    char expression[SCI_HIST_TEXT];     /* Scientific: plain, read back on
                                           recall; Basic: its expression line
                                           ("5 + 3 =")                        */
    char shown[SCI_HIST_TEXT];          /* how it looked                      */
    char result[KC_NUM_TEXT_MAX];       /* shown result                       */
    char value[KC_NUM_TEXT_MAX];        /* the result as a number in plain
                                           text: Scientific 20 digits ("" for
                                           True/False), Basic the exact double
                                           ("%.17g")                          */
    bool approximate;
    bool basic;                         /* made in the Basic view             */
};

/* TABLE (table.c): f(X) for X from start to end by step. */
#define SCI_TABLE_MAX    200            /* rows                               */
#define SCI_TABLE_FIELD  64             /* start, end and step as typed       */
#define SCI_TABLE_CELL   128

struct sci_table_row {
    char x[SCI_TABLE_CELL], fx[SCI_TABLE_CELL];             /* shown          */
    char x_plain[SCI_TABLE_CELL], fx_plain[SCI_TABLE_CELL]; /* Copy, insert   */
    bool error;                         /* fx is the refusal's title          */
    bool approximate;                   /* ≈: f(X) is numerical (∫, SOLVE ...) */
};

struct sci_table {
    struct kc_expr func;                /* f(X), copied when TABLE was pressed */
    char start[SCI_TABLE_FIELD], end[SCI_TABLE_FIELD], step[SCI_TABLE_FIELD];
    bool used;                          /* the fields hold the person's text  */
    struct sci_table_row rows[SCI_TABLE_MAX];
    int count;
    bool approximate;                   /* a row is ≈                         */
    const char *why;                    /* why there is no table, or why it
                                           stopped early; NULL: all rows     */
    char why_text[160];
    long steps;                         /* the evaluator's steps the table
                                           used: one calculation's budget
                                           (KC_STEPS_MAX), a step or so more
                                           where it ran out                  */
    uint32_t generation;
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
    /* Ctrl+Up/Down walking the history into the editor (K1263;
     * sci_history_walk): the line shown (-1: not walking), the history
     * and the expression as they were when it was put there (any other
     * change ends the walk), and the expression from before the walk,
     * given back by Ctrl+Down past the newest line */
    int walk_index;
    uint32_t walk_generation;
    struct kc_expr walk_shown, walk_draft;

    /* STAT (stat.c): x values or x, y pairs on 256-bit numbers, and the
     * statistics worked out after every change */
    kc_num stat_x[SCI_STAT_MAX], stat_y[SCI_STAT_MAX];
    int stat_count;
    bool stat_has_y;
    enum sci_fit stat_fit;              /* the regression chosen              */
    kc_num stat_value[STAT_COUNT];
    uint32_t stat_have;                 /* bit per enum sci_stat: in stat_value */
    const char *stat_value_why[STAT_COUNT]; /* why one isn't there (a sum
                                           beyond the range, sx of one value);
                                           NULL when it is, or doesn't apply */
    const char *stat_why;               /* why the regression can't be made   */
    uint32_t stat_generation;           /* a new one after every change       */

    struct sci_table table;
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

/* The history both views share (history.c; newest first, SCI_HISTORY_MAX
 * lines). Push: the "=" just worked out (sci_equals does it). Add a
 * Basic line: its expression line, its value and how it was shown.
 * Recall entry i into the editor: a Scientific line's expression, a Basic
 * line's value (as the Basic view showed it, 16 digits). */
void sci_history_push(struct sci *s);
void sci_history_add_basic(struct sci *s, const char *expression, double value,
                           const char *result);
void sci_recall(struct sci *s, int index);
/* Ctrl+Up (older true) and Ctrl+Down (K1263; Windows' Calculator walks
 * its history with the arrows, but kui's Up/Down move the keyboard focus):
 * the editor's expression becomes the next older or newer history line
 * (a Scientific line's expression, a Basic line's value, as sci_recall
 * reads them); Ctrl+Down past the newest line gives back what was being
 * typed before the walk began. Editing the expression, a new line or a
 * cleared history ends the walk (the next Ctrl+Up starts at the newest
 * line again). s->message says when there is nothing further. */
void sci_history_walk(struct sci *s, bool older);
/* A line as the meaning tree names it: "2*3 = 6" ("5 + 3 = 8" for a
 * Basic line), the expression with its result (audit 14: only the
 * result). */
void sci_history_entry_name(const struct sci_history_entry *e, char *out, size_t cap);
void sci_clear_history(struct sci *s);
/* The history's file (K946; app.c keeps it in the person's own settings
 * folder while "Keep history after closing" is on). To text: comments, the
 * magic line, then one line per entry ("S|B <tab> approx <tab> expression
 * <tab> result <tab> value"); 0 when cap is too small (never a cut file;
 * SCI_HISTORY_FILE_MAX always does). From text: the entries replace the
 * history; a damaged line is passed over, every value is checked (the
 * expression must read, the value must be a plain number, the text UTF-8
 * without control characters), at most SCI_HISTORY_MAX; the lines taken,
 * or -1 (and nothing changes) for text over SCI_HISTORY_FILE_MAX or
 * without the magic line. */
#define SCI_HISTORY_MAGIC    "kcalc-history 1"
#define SCI_HISTORY_FILE_MAX (128 * 1024)
size_t sci_history_to_text(const struct sci *s, char *out, size_t cap);
int    sci_history_from_text(struct sci *s, const char *text, size_t length);
/* Is text a plain number and nothing else (digits, point, EXP, signs, i)? */
bool   sci_plain_number(const char *text);

/* Can the Basic view take entry e (a real number its engine holds)? NULL,
 * or the reason in words; *value is the number when it can. */
const char *sci_history_basic_refusal(const struct sci_history_entry *e, double *value);

/* The expression's shown text with the caret's byte offset (edit only),
 * and the plain text (agents, the clipboard). */
size_t sci_expression(const struct sci *s, bool plain, char *out, size_t cap, size_t *caret);
/* Paste: plain or shown text into the editor at the cursor. False (and
 * nothing changes but s->message, which says why) if it isn't understood
 * or doesn't fit: all or nothing. */
bool sci_paste(struct sci *s, const char *text, size_t length);

/* The Delete key (K1263, as Windows' Calculator's CE/Delete): while
 * editing, delete the key after the cursor; after a result or an error,
 * clear the entry (the expression and its result: one entry here). */
void sci_delete(struct sci *s);

/* Home (end false) and End: the cursor to the expression's start or end;
 * after a result or an error, back to editing it as ◀ ▶ do. */
void sci_cursor_to(struct sci *s, bool end);

/* The line under the expression: a refusal (s->message), the error's
 * reason, or why the chosen way of showing can't be used; NULL for none. */
const char *sci_note(const struct sci *s);

/* What the display shows, in plain words for the meaning tree (docs/AI.md
 * 3.1: an agent reads the state the person sees). Describe: the
 * expression with the caret (‸) where the next key goes in while
 * editing, "expression = result" (~ for an estimate), or "expression:
 * error title. reason". Modes: "Modes: degrees, complex results, SHIFT
 * on, hyperbolic on, fixed 4 decimals, shown in binary, word size 32-bit,
 * memory M = 42, STAT 3 values." - the chips the person sees, in words.
 * The note is sci_note(). Both: the bytes written (always terminated, cut
 * at cap). The view gives each its own element, as the meaning tree
 * shows at most 200 bytes of a name (kui's contract, meaning.c). K1263:
 * sci_describe keeps within SCI_DESCRIBE_SHOWN bytes itself, so the part
 * that matters is never the part cut off: a long expression is shortened
 * with "…" around the caret while editing, and to its end before the
 * result or the error (which are kept whole); Copy gives it whole. */
#define SCI_DESCRIBE_SHOWN 200
size_t sci_describe(const struct sci *s, char *out, size_t cap);
size_t sci_modes_text(const struct sci *s, char *out, size_t cap);

/* A variable's value shown ('X', 'Y', 'M', 'A' for Ans). */
void sci_variable_text(const struct sci *s, char which, char *out, size_t cap);

/* STAT (stat.c). Add a value (x, or x and y when y != NULL; real numbers
 * only) or the result (pair: X as x and the result as y), remove entry i,
 * clear, choose the regression. Every change works the statistics out
 * again; sci_stat_value gives one (NULL when there aren't the data for it:
 * fewer than two values for sx, a regression whose rule the data break -
 * sci->stat_why says which). */
void sci_stat_init(struct sci *s);
void sci_stat_free(struct sci *s);
bool sci_stat_add(struct sci *s, const kc_num *x, const kc_num *y);
bool sci_stat_add_result(struct sci *s, bool pair);
void sci_stat_remove(struct sci *s, int index);
void sci_stat_clear(struct sci *s);
void sci_stat_set_fit(struct sci *s, enum sci_fit fit);
const kc_num *sci_stat_value(const struct sci *s, enum sci_stat which);
/* Why a statistic of the list is missing (NULL when it is there, when the
 * list is empty, or when it doesn't apply: y's for x values, and the
 * regression's a b c r R², whose reason is stat_why). */
const char *sci_stat_why(const struct sci *s, enum sci_stat which);
const char *sci_stat_name(enum sci_stat which);
/* "Quadratic" and "y = a + bx + cx²". */
const char *sci_fit_name(enum sci_fit fit);
const char *sci_fit_formula(enum sci_fit fit);

/* TABLE (table.c). Open: the expression becomes f(X) and the table is
 * made with the fields as they are (1 to 5 by 1 the first time); false,
 * with s->message, when there is no expression. Set a field (0 start,
 * 1 end, 2 step; cut at SCI_TABLE_FIELD - 1 bytes). Make: false when
 * there is no table or not every row (table.why says why). Text: the
 * table as tab-separated plain lines for the clipboard, whole lines only;
 * the bytes written. */
bool   sci_table_open(struct sci *s);
void   sci_table_set_text(struct sci *s, int which, const char *text, size_t length);
bool   sci_table_make(struct sci *s);
size_t sci_table_text(const struct sci *s, char *out, size_t cap);

/* Is there a real result now (STAT takes it)? */
bool sci_has_real_result(const struct sci *s);

#endif
