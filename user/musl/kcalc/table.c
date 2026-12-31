/*
 * table.c - TABLE (SHIFT SOLVE; sci.h): f(X) worked out for X from a
 * start to an end by a step, as the table mode of a scientific pocket
 * calculator (K948).
 *
 * THE FUNCTION is the expression in the display when TABLE is pressed
 * (copied: editing the display afterwards doesn't change the table). X in
 * it is the table's X; ∫ Σ Π d/dx lim and SOLVE inside it bind their own
 * X as everywhere else (eval.c). Start, end and step are typed as text and
 * read as expressions ("π/4" works), each of which must give a real
 * number.
 *
 * LIMITS, each refused in words before anything is worked out:
 *   - at most SCI_TABLE_MAX (200) rows: (end − start) / step + 1, counted
 *     on the 256-bit numbers (0 to 1 by 0.1 is 11 rows, not 10 or 12:
 *     a quotient within the cancellation rule of a whole number is that
 *     number);
 *   - a step of 0, or one that goes away from the end, makes no table;
 *   - the whole table shares ONE calculation's step budget
 *     (SCI_TABLE_STEPS = KC_STEPS_MAX): each row is evaluated with what
 *     is left (kc_env.steps_max), so a slow f(X) (an integral per row)
 *     stops the table where the budget ran out, with the rows done and the
 *     reason, and the window is never held longer than one "=" can hold it
 *     (audit 14, R4-L8: before, the check came between rows and a table
 *     could take about three calculations' time). Evaluation runs on the
 *     window's thread; a cancellable worker is PLAN.md K1262.
 * A row whose f(X) is refused (log of a negative X) shows the refusal's
 * title in its place; the rest of the table goes on.
 *
 * X is start + i·step for row i (not a running sum), so the last X is
 * the end exactly, without rounding errors piling up.
 */
#include "sci.h"
#include <stdio.h>
#include <string.h>

/* The whole table's work: one calculation's. */
#define SCI_TABLE_STEPS ((long)KC_STEPS_MAX)

/* A value of start, end or step from its text. */
static bool read_bound(struct sci *s, const char *what, const char *text, kc_num *out)
{
    struct sci_table *t = &s->table;
    struct kc_expr e;
    size_t bad = 0;
    if (text[0] == '\0') {
        snprintf(t->why_text, sizeof t->why_text, "Type a number for %s.", what);
        return false;
    }
    if (!kc_expr_from_text(&e, text, strlen(text), &bad) || e.count == 0) {
        snprintf(t->why_text, sizeof t->why_text, "%c%s isn't a number KCalculator reads.",
                 what[0] - 'a' + 'A', what + 1);
        return false;
    }
    struct kc_result r = kc_evaluate(&s->env, &e, out);
    if (r.err != KC_OK) {
        snprintf(t->why_text, sizeof t->why_text, "%c%s: %s", what[0] - 'a' + 'A', what + 1,
                 r.why != NULL ? r.why : kc_err_title(r.err));
        return false;
    }
    if (!kc_is_real(out) || r.boolean) {
        snprintf(t->why_text, sizeof t->why_text, "%c%s must be a real number.",
                 what[0] - 'a' + 'A', what + 1);
        return false;
    }
    return true;
}

/* One value in a cell: shown (the person's format, 12 digits at most, as
 * the column is narrow) or plain (20 digits, read back by Paste). */
static void cell(const struct sci *s, const kc_num *v, bool plain, char *out, size_t cap)
{
    struct kc_view_opts o = { s->format, KC_SHOW_DECIMAL, 10, s->word_bits, s->env.m.angle };
    if (plain)
        o.format = (struct kc_format){ KC_NORM, KC_DIGITS_MAX, false };
    else if (o.format.notation != KC_FIX && o.format.digits > 12)
        o.format.digits = 12;
    char text[KC_NUM_TEXT_MAX];
    const char *why = NULL;
    kc_format_num(v, &o, plain, text, sizeof text, &why);
    if (strlen(text) >= cap) {
        o.format = (struct kc_format){ KC_SCI, 8, false };
        kc_format_num(v, &o, plain, text, sizeof text, &why);
    }
    snprintf(out, cap, "%s", text);
}

bool sci_table_open(struct sci *s)
{
    struct sci_table *t = &s->table;
    if (s->expr.count == 0) {
        s->message = "TABLE works out the expression for each X: type f(X) first.";
        return false;
    }
    t->func = s->expr;
    t->func.cursor = t->func.count;
    if (!t->used) {
        snprintf(t->start, sizeof t->start, "1");
        snprintf(t->end, sizeof t->end, "5");
        snprintf(t->step, sizeof t->step, "1");
        t->used = true;
    }
    s->message = NULL;
    sci_table_make(s);
    return true;
}

void sci_table_set_text(struct sci *s, int which, const char *text, size_t length)
{
    struct sci_table *t = &s->table;
    char *to = which == 0 ? t->start : which == 1 ? t->end : which == 2 ? t->step : NULL;
    if (to == NULL)
        return;
    if (text == NULL)
        length = 0;
    if (length >= SCI_TABLE_FIELD)
        length = SCI_TABLE_FIELD - 1;
    if (length > 0)
        memcpy(to, text, length);
    to[length] = '\0';
}

bool sci_table_make(struct sci *s)
{
    struct sci_table *t = &s->table;
    t->count = 0;
    t->why = NULL;
    t->why_text[0] = '\0';
    t->approximate = false;
    t->steps = 0;
    t->generation++;
    enum { START, END, STEP, Q, R, X, V, CNT };
    kc_num n[CNT];
    for (int i = 0; i < CNT; i++)
        kc_num_init(&n[i]);
    struct kc_math *m = &s->env.m;
    bool ok = false;
    int rows = 0;
    if (!read_bound(s, "start", t->start, &n[START]) || !read_bound(s, "end", t->end, &n[END]) ||
        !read_bound(s, "step", t->step, &n[STEP]))
        goto out;
    if (kc_is_zero(&n[STEP])) {
        snprintf(t->why_text, sizeof t->why_text, "The step can't be 0.");
        goto out;
    }
    /* how many steps from start to end: q = (end − start) / step */
    enum kc_err e = kc_sub(m, &n[Q], &n[END], &n[START]);
    if (e == KC_OK)
        e = kc_div(m, &n[Q], &n[Q], &n[STEP]);
    if (e != KC_OK) {
        snprintf(t->why_text, sizeof t->why_text, "The table's size can't be worked out: %s",
                 m->why != NULL ? m->why : kc_err_title(e));
        goto out;
    }
    kc_num zero;
    kc_num_init(&zero);
    int sign = 0;
    e = kc_compare(m, &n[Q], &zero, &sign);
    kc_num_free(&zero);
    if (e != KC_OK || sign < 0) {
        snprintf(t->why_text, sizeof t->why_text,
                 "The step goes away from the end: give it the other sign.");
        goto out;
    }
    /* a quotient that is a whole number within the cancellation rule is
     * that number (0 to 1 by 0.1); otherwise the last row is the last X
     * before the end */
    e = kc_part(m, &n[R], KC_ROUND, &n[Q]);
    int same = 1;
    if (e == KC_OK)
        e = kc_compare(m, &n[Q], &n[R], &same);
    if (e == KC_OK && same != 0)
        e = kc_part(m, &n[R], KC_FLOOR, &n[Q]);
    int64_t steps = 0;
    bool fits = false;
    if (e != KC_OK || !kc_is_int(&n[R], &steps, &fits) || !fits || steps < 0 ||
        steps > SCI_TABLE_MAX - 1) {
        if (e == KC_OK && fits && steps > 0 && steps < 1000000000)
            snprintf(t->why_text, sizeof t->why_text,
                     "That is %lld rows; a table has %d at most: make the step larger.",
                     (long long)steps + 1, SCI_TABLE_MAX);
        else
            snprintf(t->why_text, sizeof t->why_text,
                     "That is more than %d rows: make the step larger.", SCI_TABLE_MAX);
        goto out;
    }
    rows = (int)steps + 1;
    for (int i = 0; i < rows; i++) {
        struct sci_table_row *row = &t->rows[i];
        if (t->steps >= SCI_TABLE_STEPS) {
            snprintf(t->why_text, sizeof t->why_text,
                     "The table stopped after %d rows: f(X) takes too long to work out.", i);
            break;
        }
        kc_num k;
        kc_num_init(&k);
        e = kc_set_si(&k, i);
        if (e == KC_OK)
            e = kc_mul(m, &n[X], &k, &n[STEP]);
        if (e == KC_OK)
            e = kc_add(m, &n[X], &n[X], &n[START]);
        kc_num_free(&k);
        if (e != KC_OK) {
            snprintf(t->why_text, sizeof t->why_text, "The table stopped after %d rows: X: %s",
                     i, m->why != NULL ? m->why : kc_err_title(e));
            break;
        }
        cell(s, &n[X], false, row->x, sizeof row->x);
        cell(s, &n[X], true, row->x_plain, sizeof row->x_plain);
        s->env.steps_max = SCI_TABLE_STEPS - t->steps;      /* what is left */
        struct kc_result r = kc_evaluate_at(&s->env, &t->func, &n[X], &n[V]);
        s->env.steps_max = 0;
        t->steps += s->env.steps;       /* what it really took (a refused row
                                           ends a step or so past its part) */
        if (r.err == KC_E_TIME) {
            /* the shared budget ran out inside this row: the table stops
             * here, the rows done kept (a row's own refusal is another
             * error and the table goes on) */
            snprintf(t->why_text, sizeof t->why_text,
                     "The table stopped after %d rows: f(X) takes too long to work out.", i);
            break;
        }
        row->approximate = r.approximate;
        row->error = r.err != KC_OK;
        if (row->error) {
            snprintf(row->fx, sizeof row->fx, "%s", kc_err_title(r.err));
            row->fx_plain[0] = '\0';
            if (r.err == KC_E_SYNTAX) {
                /* the function itself can't be read: no row will do better */
                snprintf(t->why_text, sizeof t->why_text, "f(X): %s",
                         r.why != NULL ? r.why : kc_err_title(r.err));
                t->count = 0;
                goto out;
            }
        } else if (r.boolean) {
            bool truth = !kc_is_zero(&n[V]);
            snprintf(row->fx, sizeof row->fx, "%s", truth ? "True" : "False");
            snprintf(row->fx_plain, sizeof row->fx_plain, "%s", truth ? "1" : "0");
        } else {
            cell(s, &n[V], false, row->fx, sizeof row->fx);
            cell(s, &n[V], true, row->fx_plain, sizeof row->fx_plain);
        }
        t->approximate |= r.approximate;
        t->count = i + 1;
    }
    ok = t->count == rows;
out:
    if (t->why_text[0] != '\0')
        t->why = t->why_text;
    for (int i = 0; i < CNT; i++)
        kc_num_free(&n[i]);
    return ok;
}

size_t sci_table_text(const struct sci *s, char *out, size_t cap)
{
    const struct sci_table *t = &s->table;
    if (cap == 0)
        return 0;
    size_t used = 0;
    out[0] = '\0';
    char func[KC_TEXT_MAX];
    kc_expr_text(&t->func, true, func, sizeof func, NULL);
    int w = snprintf(out, cap, "X\t%s\n", func);
    if (w < 0 || (size_t)w >= cap) {
        out[0] = '\0';
        return 0;
    }
    used = (size_t)w;
    for (int i = 0; i < t->count; i++) {
        const struct sci_table_row *row = &t->rows[i];
        w = snprintf(out + used, cap - used, "%s\t%s\n", row->x_plain,
                     row->error ? row->fx : row->fx_plain);
        if (w < 0 || (size_t)w >= cap - used) {
            out[used] = '\0';           /* only whole lines */
            break;
        }
        used += (size_t)w;
    }
    return used;
}
