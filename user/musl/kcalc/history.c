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
 * the newest ("=" again) is not added twice. */
static void push(struct sci *s, const struct sci_history_entry *entry)
{
    if (s->history_count > 0 && s->history[0].basic == entry->basic &&
        strcmp(s->history[0].expression, entry->expression) == 0 &&
        strcmp(s->history[0].result, entry->result) == 0)
        return;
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

void sci_clear_history(struct sci *s)
{
    s->history_count = 0;
    s->history_generation++;
}
