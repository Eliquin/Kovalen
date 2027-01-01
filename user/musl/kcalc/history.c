/*
 * history.c - the one history KCalculator's two views share (K945; sci.h).
 *
 * The Scientific view's "=" and the Basic view's "=" both add a line here,
 * newest first, at most SCI_HISTORY_MAX. Each view shows every line and
 * recalls it as it can:
 *
 *   - Scientific recalls a Scientific line's expression (to edit and work
 *     out again) and a Basic line's value, as the Basic view showed it (16
 *     digits): a Basic expression line ("2 + 3 × 4 =") is worked left to
 *     right like a pocket calculator, so reading it as an expression would
 *     give another answer (14, not 20).
 *   - Basic recalls a Basic line as its own history did (the exact double,
 *     the line above the display) and a Scientific line's value when its
 *     engine can hold it: a real number of at most a double's range. A
 *     complex result, True or False, or a number beyond 1.8E308 can't be
 *     used there; the view shows the line greyed with the reason
 *     (sci_history_basic_refusal), never a wrong number.
 *
 * Nothing here trusts a line's text: every value is read back and checked
 * before it is used (the history can also come from a file, K946).
 */
#include "sci.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Put a line at the top (the oldest falls off the end). A line the same as
 * the newest ("=" again) is not added twice: the same expression with the
 * same value - not the same shown text, which a new number format or word
 * size changes (audit 14: "=" again after FIX added a second line of the
 * same calculation). True/False have no value: their shown result
 * decides. */
static void push(struct sci *s, const struct sci_history_entry *entry)
{
    struct sci_history_entry *top = &s->history[0];
    if (s->history_count > 0 && top->basic == entry->basic &&
        strcmp(top->expression, entry->expression) == 0 &&
        (entry->value[0] != '\0' ? strcmp(top->value, entry->value) == 0
                                 : strcmp(top->result, entry->result) == 0)) {
        /* the same line: it keeps the way it is shown now (a new number
         * format, word size), as sci_set_show does */
        if (strcmp(top->result, entry->result) != 0) {
            memcpy(top->result, entry->result, sizeof top->result);
            s->history_generation++;
        }
        return;
    }
    int keep = s->history_count < SCI_HISTORY_MAX ? s->history_count : SCI_HISTORY_MAX - 1;
    memmove(&s->history[1], &s->history[0], (size_t)keep * sizeof s->history[0]);
    s->history[0] = *entry;
    s->history_count = keep + 1;
    s->history_generation++;
}

void sci_history_push(struct sci *s)
{
    static struct sci_history_entry entry;      /* 3 KB: not on the stack */
    memset(&entry, 0, sizeof entry);
    kc_expr_text(&s->expr, true, entry.expression, sizeof entry.expression, NULL);
    kc_expr_text(&s->expr, false, entry.shown, sizeof entry.shown, NULL);
    snprintf(entry.result, sizeof entry.result, "%s", s->result_text);
    if (!s->boolean) {
        struct kc_view_opts o = { { KC_NORM, KC_DIGITS_MAX, false }, KC_SHOW_DECIMAL, 10, 64,
                                  s->env.m.angle };
        const char *why = NULL;
        if (!kc_format_num(&s->result, &o, true, entry.value, sizeof entry.value, &why))
            entry.value[0] = '\0';
    }
    entry.approximate = s->approximate;
    entry.basic = false;
    push(s, &entry);
}

void sci_history_entry_name(const struct sci_history_entry *e, char *out, size_t cap)
{
    if (cap == 0)
        return;
    if (e->basic)
        snprintf(out, cap, "%s %s", e->shown, e->result);     /* "5 + 3 =" has its = */
    else
        snprintf(out, cap, "%s %s %s", e->expression, e->approximate ? "~" : "=", e->result);
}

void sci_history_add_basic(struct sci *s, const char *expression, double value,
                           const char *result)
{
    if (expression == NULL || result == NULL || !isfinite(value))
        return;
    static struct sci_history_entry entry;
    memset(&entry, 0, sizeof entry);
    snprintf(entry.expression, sizeof entry.expression, "%s", expression);
    snprintf(entry.shown, sizeof entry.shown, "%s", expression);
    snprintf(entry.result, sizeof entry.result, "%s", result);
    snprintf(entry.value, sizeof entry.value, "%.17g", value);
    entry.basic = true;
    push(s, &entry);
}

/* A plain decimal number ("-1.5E-7", "12", "0.3") as a finite double:
 * only those characters, the whole text, nothing strtod alone would also
 * take (inf, nan, hex, spaces). */
static bool plain_double(const char *text, double *out)
{
    if (text == NULL || text[0] == '\0' || strlen(text) > 64)
        return false;
    for (const char *p = text; *p != '\0'; p++)
        if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '-' ||
              *p == '+'))
            return false;
    char *end = NULL;
    double v = strtod(text, &end);
    if (end == NULL || *end != '\0' || !isfinite(v))
        return false;
    *out = v;
    return true;
}

const char *sci_history_basic_refusal(const struct sci_history_entry *e, double *value)
{
    double v = 0;
    if (e->value[0] == '\0')
        return "True or False can't be used in the Basic view.";
    if (!plain_double(e->value, &v)) {
        if (strchr(e->value, 'i') != NULL)
            return "A complex number can't be used in the Basic view.";
        return "This number is too large for the Basic view.";
    }
    if (value != NULL)
        *value = v;
    return NULL;
}

void sci_recall(struct sci *s, int index)
{
    if (index < 0 || index >= s->history_count)
        return;
    const struct sci_history_entry *e = &s->history[index];
    if (e->basic) {
        /* the value as the Basic view showed it: 16 significant digits */
        double v = 0;
        kc_num n;
        kc_num_init(&n);
        char text[KC_NUM_TEXT_MAX];
        struct kc_view_opts o = { { KC_NORM, 16, false }, KC_SHOW_DECIMAL, 10, 64,
                                  s->env.m.angle };
        const char *why = NULL;
        bool ok = plain_double(e->value, &v) && kc_set_double(&n, v) == KC_OK &&
                  kc_format_num(&n, &o, true, text, sizeof text, &why);
        kc_num_free(&n);
        if (!ok || !sci_paste(s, text, strlen(text)))
            s->message = "This history line can't be read back.";
        return;
    }
    struct kc_expr ex;
    size_t bad = 0;
    if (!kc_expr_from_text(&ex, e->expression, strlen(e->expression), &bad)) {
        s->message = "This history line can't be read back.";
        return;
    }
    s->expr = ex;
    s->phase = SP_EDIT;
    s->message = NULL;
    s->has_result = false;
    s->show_why = NULL;
    s->result_text[0] = s->result_plain[0] = '\0';
}

/* Is the editor's expression the one a walk step put there (the tokens;
 * the cursor may have moved)? */
static bool walk_still_shown(const struct sci *s)
{
    if (s->walk_index < 0 || s->walk_index >= s->history_count || s->phase != SP_EDIT ||
        s->walk_generation != s->history_generation || s->expr.count != s->walk_shown.count)
        return false;
    for (int i = 0; i < s->expr.count; i++)
        if (s->expr.tok[i].kind != s->walk_shown.tok[i].kind ||
            s->expr.tok[i].arg != s->walk_shown.tok[i].arg)
            return false;
    return true;
}

void sci_history_walk(struct sci *s, bool older)
{
    s->shift = false;
    if (!walk_still_shown(s))
        s->walk_index = -1;             /* edited, a new line: start again */
    int to;
    if (older) {
        if (s->history_count == 0) {
            s->message = "The history is empty.";
            return;
        }
        if (s->walk_index + 1 >= s->history_count) {
            s->message = "That is the oldest line of the history.";
            return;
        }
        to = s->walk_index + 1;
    } else {
        if (s->walk_index < 0) {
            s->message = s->history_count == 0 ? "The history is empty."
                                               : "Ctrl+Up walks back through the history.";
            return;
        }
        to = s->walk_index - 1;
    }
    if (s->walk_index < 0)
        s->walk_draft = s->expr;        /* what was being typed */
    if (to < 0) {
        /* past the newest line: what was being typed before the walk */
        s->expr = s->walk_draft;
        s->expr.cursor = s->expr.count;
        s->phase = SP_EDIT;
        s->message = NULL;
        s->walk_index = -1;
        return;
    }
    kc_expr_clear(&s->expr);
    s->phase = SP_EDIT;
    s->message = NULL;
    /* a line that can't be read back leaves the editor empty with
     * sci_recall's reason; the walk still stands on it, so the next step
     * goes past it */
    sci_recall(s, to);
    s->walk_index = to;
    s->walk_generation = s->history_generation;
    s->walk_shown = s->expr;
}

void sci_clear_history(struct sci *s)
{
    s->history_count = 0;
    s->history_generation++;
}

/* ------------------------------------------------- the file (K946) -- */

/* Is text a number and nothing else, in the plain form Copy writes
 * ("-1.5E-7", "2+3i", "0.3")? Digits, the point, EXP, signs, i and
 * brackets only: never a variable, a function or a constant, so a file
 * someone edited can't make KCalculator compute anything at start. */
bool sci_plain_number(const char *text)
{
    if (text == NULL || text[0] == '\0' || strlen(text) >= KC_NUM_TEXT_MAX)
        return false;
    struct kc_expr e;
    size_t bad = 0;
    if (!kc_expr_from_text(&e, text, strlen(text), &bad) || e.count == 0)
        return false;
    for (int i = 0; i < e.count; i++) {
        enum kc_tok k = e.tok[i].kind;
        if (!(kc_tok_class(k) == TC_DIGIT || kc_tok_class(k) == TC_NUMBER_PART ||
              k == T_ADD || k == T_SUB || k == T_MUL || k == T_I || k == T_NEG ||
              k == T_OPEN || k == T_CLOSE))
            return false;
    }
    return true;
}

/* Text a line may hold: UTF-8 without control characters (no tab, no
 * line break: the file's separators), shorter than cap. */
static bool clean_text(const char *p, size_t n, size_t cap)
{
    if (n >= cap)
        return false;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20 || c == 0x7F)
            return false;
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                   : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (len == 0 || i + len > n)
            return false;
        uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1Fu) : len == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (size_t k = 1; k < len; k++) {
            unsigned char d = (unsigned char)p[i + k];
            if ((d & 0xC0) != 0x80)
                return false;
            cp = cp << 6 | (d & 0x3Fu);
        }
        /* no overlong forms, no surrogates, nothing past U+10FFFF */
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF || (cp >= 0x80 && cp < 0xA0))
            return false;
        i += len;
    }
    return true;
}

static const char history_header[] =
    "# KCalculator's history, newest first (kept while \"Keep history after closing\"\n"
    "# is on; Clear history or turning it off removes this file).\n"
    SCI_HISTORY_MAGIC "\n";

size_t sci_history_to_text(const struct sci *s, char *out, size_t cap)
{
    size_t used = 0;
    int w = snprintf(out, cap, "%s", history_header);
    if (w < 0 || (size_t)w >= cap)
        return 0;
    used = (size_t)w;
    for (int i = 0; i < s->history_count; i++) {
        const struct sci_history_entry *e = &s->history[i];
        /* a line that wouldn't read back as it is is left out, not bent */
        if (!clean_text(e->expression, strlen(e->expression), SCI_HIST_TEXT) ||
            !clean_text(e->result, strlen(e->result), KC_NUM_TEXT_MAX) ||
            !clean_text(e->value, strlen(e->value), KC_NUM_TEXT_MAX))
            continue;
        w = snprintf(out + used, cap - used, "%c\t%d\t%s\t%s\t%s\n", e->basic ? 'B' : 'S',
                     e->approximate ? 1 : 0, e->expression, e->result, e->value);
        if (w < 0 || (size_t)w >= cap - used)
            return 0;                   /* too small: never a cut file */
        used += (size_t)w;
    }
    return used;
}

/* One line of the file into e; false if anything in it is wrong. */
static bool read_line(const char *p, size_t n, struct sci_history_entry *e)
{
    const char *field[5];
    size_t len[5];
    int count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || p[i] == '\t') {
            if (count == 5)
                return false;           /* more fields than a line has */
            field[count] = p + start;
            len[count] = i - start;
            count++;
            start = i + 1;
        }
    }
    if (count != 5 || len[0] != 1 || (field[0][0] != 'S' && field[0][0] != 'B') ||
        len[1] != 1 || (field[1][0] != '0' && field[1][0] != '1'))
        return false;
    memset(e, 0, sizeof *e);
    e->basic = field[0][0] == 'B';
    e->approximate = field[1][0] == '1';
    if (!clean_text(field[2], len[2], e->basic ? 256 : SCI_HIST_TEXT) || len[2] == 0 ||
        !clean_text(field[3], len[3], KC_NUM_TEXT_MAX) || len[3] == 0 ||
        !clean_text(field[4], len[4], KC_NUM_TEXT_MAX))
        return false;
    memcpy(e->expression, field[2], len[2]);
    memcpy(e->result, field[3], len[3]);
    memcpy(e->value, field[4], len[4]);
    if (e->basic) {
        double v = 0;
        if (e->approximate || !plain_double(e->value, &v))
            return false;
        memcpy(e->shown, e->expression, len[2]);
        return true;
    }
    /* Scientific: the expression must read; what was shown is made from
     * it again (not taken from the file), and the value is a number */
    struct kc_expr ex;
    size_t bad = 0;
    if (!kc_expr_from_text(&ex, e->expression, len[2], &bad) || ex.count == 0)
        return false;
    kc_expr_text(&ex, false, e->shown, sizeof e->shown, NULL);
    return e->value[0] == '\0' || sci_plain_number(e->value);
}

int sci_history_from_text(struct sci *s, const char *text, size_t length)
{
    if (text == NULL || length > SCI_HISTORY_FILE_MAX)
        return -1;
    static struct sci_history_entry taken[SCI_HISTORY_MAX];
    int count = 0;
    bool header = false;
    size_t i = 0;
    while (i < length && count < SCI_HISTORY_MAX) {
        size_t end = i;
        while (end < length && text[end] != '\n')
            end++;
        size_t n = end - i;
        const char *line = text + i;
        i = end + 1;
        if (n == 0 || line[0] == '#')
            continue;
        if (!header) {
            if (n != sizeof SCI_HISTORY_MAGIC - 1 || memcmp(line, SCI_HISTORY_MAGIC, n) != 0)
                return -1;              /* not our file, or another version */
            header = true;
            continue;
        }
        if (read_line(line, n, &taken[count]))
            count++;                    /* a damaged line is passed over */
    }
    if (!header)
        return -1;
    memcpy(s->history, taken, (size_t)count * sizeof taken[0]);
    s->history_count = count;
    s->history_generation++;
    return count;
}
