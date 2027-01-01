/*
 * expr.h - the expression KCalculator's Scientific view edits: a list of
 * TOKENS with a cursor between them, as on a scientific pocket calculator
 * (docs/KCALCULATOR.md section 3).
 *
 * WHY TOKENS, NOT CHARACTERS
 * "sin(" is one key and one thing to delete: Backspace after it removes
 * the whole "sin(", the cursor steps over it in one press, and the parser
 * never has to guess whether "sin" was meant as s x i x n. Each token
 * knows how it is shown (UTF-8, with the signs Kovalen's fonts have) and
 * how it is written as plain text (the clipboard, history, an agent's
 * reading: "sqrt(2)*sin(45)"). Plain text read back (paste, an agent's
 * typing) becomes the same tokens: kc_expr_from_text().
 *
 * Everything here is total: a full list refuses one more token, the
 * cursor never leaves [0, count], and every index is checked.
 */
#ifndef KCALC_EXPR_H
#define KCALC_EXPR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KC_EXPR_MAX 240                 /* tokens in one expression          */
#define KC_TEXT_MAX 1024                /* its plain or shown text, bytes    */

enum kc_tok {
    T_NONE = 0,
    /* numbers: one token per character, so the cursor can edit inside */
    T_D0, T_D1, T_D2, T_D3, T_D4, T_D5, T_D6, T_D7, T_D8, T_D9,
    T_HA, T_HB, T_HC, T_HD, T_HE, T_HF,         /* hex digits after 0x      */
    T_POINT,
    T_EXP,                                      /* E: x10^ inside a number  */
    T_HEX, T_OCT, T_BIN,                        /* 0x 0o 0b prefixes        */
    /* operators */
    T_ADD, T_SUB, T_MUL, T_DIV, T_POW, T_ROOT,  /* ROOT: n x√ y             */
    T_MOD, T_POLAR,                             /* r ∠ θ                    */
    T_EQ, T_NE, T_LT, T_GT, T_LE, T_GE,
    T_NEG,                                      /* the +/- key's minus      */
    /* postfix */
    T_FACT, T_PERCENT, T_SQUARE, T_CUBE, T_INV,
    T_DEGMARK, T_MINMARK, T_SECMARK, T_RADMARK, T_GRADMARK,
    T_SI,                                       /* arg: enum kc_si          */
    /* values */
    T_PI, T_E, T_I, T_ANS, T_X, T_Y, T_M, T_RAN, T_INF,
    T_CONST,                                    /* arg: constant's index    */
    /* functions: each token includes its "(" */
    T_SIN, T_COS, T_TAN, T_ASIN, T_ACOS, T_ATAN,
    T_SINH, T_COSH, T_TANH, T_ASINH, T_ACOSH, T_ATANH,
    T_LN, T_LOG,                                /* log(x) or log(b, x)      */
    T_SQRT, T_CBRT, T_EXP10, T_EXPE, T_ABS,
    T_NCR, T_NPR,
    T_RE, T_IM, T_ARG, T_CONJ, T_FLOOR, T_CEIL, T_ROUND, T_INTP, T_FRACP, T_SIGN,
    T_GCD, T_LCM,
    T_INTEGRAL, T_DERIV, T_SUM, T_PROD, T_LIMIT, T_SOLVE,
    T_CONV,                                     /* arg: conversion's index  */
    /* structure */
    T_OPEN, T_CLOSE, T_COMMA,
    T_COUNT
};

/* SI prefixes (EXP SI): exa is left out, "E" is the exponent (5E18). */
enum kc_si {
    SI_QUETTA, SI_RONNA, SI_YOTTA, SI_ZETTA, SI_PETA, SI_TERA, SI_GIGA, SI_MEGA, SI_KILO,
    SI_MILLI, SI_MICRO, SI_NANO, SI_PICO, SI_FEMTO, SI_ATTO, SI_ZEPTO, SI_YOCTO, SI_RONTO,
    SI_QUECTO, SI_COUNT
};
extern const struct kc_si_info {
    const char *symbol;                 /* shown: "k", "µ"                    */
    const char *text;                   /* plain text: "k", "u"               */
    const char *name;                   /* "kilo"                             */
    int exponent;                       /* 3                                  */
} kc_si_table[SI_COUNT];

struct kc_token {
    uint16_t kind;                      /* enum kc_tok */
    uint16_t arg;
};

struct kc_expr {
    struct kc_token tok[KC_EXPR_MAX];
    int count;
    int cursor;                         /* 0..count: before tok[cursor] */
};

/* The kind of thing a token is, for the parser and the editor. */
enum kc_tok_class {
    TC_DIGIT, TC_NUMBER_PART, TC_PREFIX, TC_BINARY, TC_UNARY, TC_POSTFIX, TC_VALUE,
    TC_FUNCTION, TC_OPEN, TC_CLOSE, TC_COMMA, TC_NONE
};
enum kc_tok_class kc_tok_class(enum kc_tok k);

/* How a token is shown (UTF-8) and written as plain text. The plain forms
 * read back to the same token (kc_expr_from_text). For T_CONST, T_SI and
 * T_CONV the argument decides; names come from the tables the caller
 * registers (kc_expr_set_names). */
const char *kc_tok_shown(struct kc_token t);
const char *kc_tok_plain(struct kc_token t);
/* A token's name for a person or an agent ("sine", "the variable X"). */
const char *kc_tok_name(struct kc_token t);

/* The constants' and conversions' names (consts.c registers them). */
struct kc_names {
    int count;
    const char *(*shown)(int index);
    const char *(*plain)(int index);
};
void kc_expr_set_names(const struct kc_names *constants, const struct kc_names *conversions);

void kc_expr_clear(struct kc_expr *e);
/* Insert one token at the cursor (the cursor moves after it). False if
 * the list is full. */
bool kc_expr_insert(struct kc_expr *e, struct kc_token t);
/* Insert several (all or none). */
bool kc_expr_insert_n(struct kc_expr *e, const struct kc_token *t, int n);
/* Delete the token before the cursor. False if there is none. */
bool kc_expr_backspace(struct kc_expr *e);
/* Delete the token after the cursor (the Delete key; the cursor stays).
 * False if there is none. */
bool kc_expr_delete(struct kc_expr *e);
void kc_expr_left(struct kc_expr *e);
void kc_expr_right(struct kc_expr *e);

/* The text, shown or plain, into out (NUL-terminated; cut at capacity).
 * With caret_byte != NULL, the byte offset of the cursor in it. */
size_t kc_expr_text(const struct kc_expr *e, bool plain, char *out, size_t capacity,
                    size_t *caret_byte);
/* The shown text of tokens [from, to). */
size_t kc_expr_text_range(const struct kc_expr *e, int from, int to, bool plain, char *out,
                          size_t capacity);

/* Plain text to tokens (paste, an agent's typing, a history line): digits,
 * . E e + - * / ^ ! % ( ) , = < > <= >= != and the Unicode signs the view
 * shows (× ÷ − √ π ² ³ ⁻¹ ° ′ ″ ∠ ≤ ≥ ≠ ∞), names (sin( asin( sinh( ln(
 * log( sqrt( cbrt( abs( nCr( ... pi Ans X Y M Ran# and the constants'),
 * 0x 0o 0b numbers, spaces anywhere. False - and *e unchanged - if some
 * text is not understood; *bad_at then says the byte where. */
bool kc_expr_from_text(struct kc_expr *e, const char *text, size_t length, size_t *bad_at);

#endif
