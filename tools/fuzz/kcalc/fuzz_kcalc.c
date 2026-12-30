/*
 * fuzz_kcalc.c - KCalculator's reader, evaluator and formatter
 * (user/musl/kcalc: expr, eval, calculus, kcmath, numfmt, consts) with
 * hostile input. Expressions arrive as text from the clipboard (Paste)
 * and from agents (the window's typed keys and kui_act), and as tokens
 * from the keys, so both ways in are fuzzed:
 *
 *   first byte even: the rest is text, read with kc_expr_from_text
 *   first byte odd:  the rest is pairs (kind, arg) and edit commands,
 *                    put through the editor as the keys do
 *
 * With the first byte's top bit set, the Scientific machine's parts that
 * read outside data instead (sci.h), picked by bits 1-2:
 *
 *   0  the history file (K946, from the person's settings folder, which
 *      someone may have edited): every line taken must write back to the
 *      very same lines, and each recalls without harm
 *   1  TABLE (K948): "f(X)\0start\0end\0step", made; at most 200 rows,
 *      within its step budget, the text of whole lines
 *   2  STAT (K941): the bytes as (x, y) pairs of small numbers with a
 *      scale, every regression worked out
 *
 * The first byte's other bits pick degrees or radians, complex results
 * and the display form. Whatever the bytes: nothing reads or writes
 * outside its buffer (AddressSanitizer, UBSan), every evaluation ends
 * within its step budget with a result or one of the known refusals and
 * a reason, the editor's cursor stays inside the expression, text that
 * was read writes back to text that reads to the very same tokens (what
 * the history and Copy rely on), and every result formats in every form
 * and its plain text reads back as an expression.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "eval.h"
#include "numfmt.h"
#include "consts.h"
#include "sci.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static struct kc_env env;

static void check_value(const kc_num *v, int angle)
{
    static const enum kc_show shows[] = {
        KC_SHOW_DECIMAL, KC_SHOW_EXPONENT, KC_SHOW_DMS, KC_SHOW_MIXED, KC_SHOW_IMPROPER,
        KC_SHOW_RECURRING, KC_SHOW_BASE, KC_SHOW_POLAR,
    };
    char text[KC_NUM_TEXT_MAX];
    for (size_t i = 0; i < sizeof shows / sizeof shows[0]; i++) {
        for (int plain = 0; plain < 2; plain++) {
            struct kc_view_opts o = { kc_format_default(), shows[i], i & 1 ? 2 : 16, 64, angle };
            const char *why = NULL;
            memset(text, 0x55, sizeof text);
            bool ok = kc_format_num(v, &o, plain, text, sizeof text, &why);
            MUST(memchr(text, '\0', sizeof text) != NULL);
            MUST(ok || why != NULL);
        }
    }
    /* The plain decimal form is what Copy and the saved variables hold:
     * it must read back as an expression. */
    struct kc_view_opts o = { { KC_NORM, 40, false }, KC_SHOW_DECIMAL, 10, 64, angle };
    const char *why = NULL;
    if (kc_format_num(v, &o, true, text, sizeof text, &why)) {
        struct kc_expr back;
        size_t bad = 0;
        MUST(kc_expr_from_text(&back, text, strlen(text), &bad));
    }
}

static void check_expr(const struct kc_expr *e, int angle)
{
    MUST(e->count >= 0 && e->count <= KC_EXPR_MAX && e->cursor >= 0 && e->cursor <= e->count);
    char shown[KC_TEXT_MAX];
    kc_expr_text(e, false, shown, sizeof shown, NULL);
    MUST(memchr(shown, '\0', sizeof shown) != NULL);
    kc_num v;
    kc_num_init(&v);
    struct kc_result r = kc_evaluate(&env, e, &v);
    MUST(r.err >= KC_OK && r.err <= KC_E_NOT_BUILT);
    MUST(r.err == KC_OK || r.why != NULL);
    MUST(env.steps <= KC_STEPS_MAX + 64);
    if (r.err == KC_OK)
        check_value(&v, angle);
    kc_num_free(&v);
}

static struct sci sci, back;
static char text_out[SCI_HISTORY_FILE_MAX];

static void fuzz_history(const char *text, size_t n)
{
    int taken = sci_history_from_text(&sci, text, n);
    MUST(taken >= -1 && taken <= SCI_HISTORY_MAX);
    MUST(sci.history_count >= 0 && sci.history_count <= SCI_HISTORY_MAX);
    if (taken < 0)
        return;
    MUST(taken == sci.history_count);
    size_t len = sci_history_to_text(&sci, text_out, sizeof text_out);
    MUST(len > 0 && len < sizeof text_out);
    MUST(sci_history_from_text(&back, text_out, len) == taken);
    for (int i = 0; i < taken; i++) {
        const struct sci_history_entry *a = &sci.history[i], *b = &back.history[i];
        MUST(a->basic == b->basic && a->approximate == b->approximate);
        MUST(strcmp(a->expression, b->expression) == 0 && strcmp(a->shown, b->shown) == 0);
        MUST(strcmp(a->result, b->result) == 0 && strcmp(a->value, b->value) == 0);
        double v = 0;
        const char *why = sci_history_basic_refusal(a, &v);
        MUST(why == NULL || why[0] != '\0');
    }
    for (int i = 0; i < taken; i++) {
        sci_recall(&sci, i);
        check_expr(&sci.expr, env.m.angle);
    }
}

static void fuzz_table(const char *text, size_t n)
{
    /* four fields split at NUL bytes; a missing one is empty */
    const char *field[4] = { "", "", "", "" };
    size_t len[4] = { 0, 0, 0, 0 };
    size_t start = 0;
    int f = 0;
    for (size_t i = 0; i <= n && f < 4; i++) {
        if (i == n || text[i] == '\0') {
            field[f] = text + start;
            len[f] = i - start;
            f++;
            start = i + 1;
        }
    }
    sci_press(&sci, SK_AC);
    size_t bad = 0;
    struct kc_expr e;
    if (!kc_expr_from_text(&e, field[0], len[0], &bad))
        return;
    sci.expr = e;
    if (!sci_table_open(&sci)) {
        MUST(sci.message != NULL);
        return;
    }
    for (int k = 0; k < 3; k++)
        sci_table_set_text(&sci, k, field[k + 1], len[k + 1]);
    bool made = sci_table_make(&sci);
    MUST(sci.table.count >= 0 && sci.table.count <= SCI_TABLE_MAX);
    MUST(made || (sci.table.why != NULL && sci.table.why[0] != '\0'));
    if (made) {
        size_t out = sci_table_text(&sci, text_out, sizeof text_out);
        MUST(out < sizeof text_out && (out == 0 || text_out[out - 1] == '\n'));
        for (int r = 0; r < sci.table.count; r++)
            MUST(memchr(sci.table.rows[r].fx, '\0', sizeof sci.table.rows[r].fx) != NULL);
    }
}

static void fuzz_stat(const uint8_t *data, size_t n)
{
    sci_stat_clear(&sci);
    kc_num x, y;
    kc_num_init(&x);
    kc_num_init(&y);
    /* 4 bytes a pair: x and y as signed bytes, then a power of ten each */
    for (size_t i = 0; i + 3 < n; i += 4) {
        double vx = (int8_t)data[i], vy = (int8_t)data[i + 1];
        int ex = (int8_t)data[i + 2] % 40, ey = (int8_t)data[i + 3] % 40;
        for (; ex > 0; ex--) vx *= 10;
        for (; ex < 0; ex++) vx /= 10;
        for (; ey > 0; ey--) vy *= 10;
        for (; ey < 0; ey++) vy /= 10;
        MUST(kc_set_double(&x, vx) == KC_OK && kc_set_double(&y, vy) == KC_OK);
        if (!sci_stat_add(&sci, &x, (data[0] & 1) ? NULL : &y))
            break;                      /* the list is full: refused */
    }
    MUST(sci.stat_count >= 0 && sci.stat_count <= SCI_STAT_MAX);
    for (int fit = 0; fit < FIT_COUNT; fit++) {
        sci_stat_set_fit(&sci, (enum sci_fit)fit);
        for (int w = 0; w < STAT_COUNT; w++) {
            const kc_num *v = sci_stat_value(&sci, (enum sci_stat)w);
            if (v != NULL)
                check_value(v, KC_DEG);
        }
    }
    kc_num_free(&x);
    kc_num_free(&y);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool ready;
    if (!ready) {
        kc_math_init();
        consts_install();
        kc_env_init(&env);
        sci_init(&sci);
        sci_init(&back);
        ready = true;
    }
    if (size == 0)
        return 0;
    uint8_t mode = data[0];
    if (mode & 0x80) {
        size_t n = size - 1;
        char *copy = malloc(n > 0 ? n : 1);     /* exact size: one past is seen */
        MUST(copy != NULL);
        memcpy(copy, data + 1, n);
        sci_set_complex(&sci, (mode & 0x40) != 0);
        switch ((mode >> 1) & 3) {
        case 0: fuzz_history(copy, n); break;
        case 1: fuzz_table(copy, n); break;
        default: fuzz_stat(data + 1, n); break;
        }
        free(copy);
        return 0;
    }
    env.m.angle = (mode >> 1) % 3 == 0 ? KC_DEG : (mode >> 1) % 3 == 1 ? KC_RAD : KC_GRAD;
    env.m.complex_ok = (mode & 0x40) != 0;
    kc_env_seed(&env, 1);
    struct kc_expr e;
    if ((mode & 1) == 0) {
        /* text: an exact-size copy, so one byte past it is seen */
        size_t n = size - 1;
        char *copy = malloc(n > 0 ? n : 1);
        MUST(copy != NULL);
        memcpy(copy, data + 1, n);
        size_t bad = 0;
        if (kc_expr_from_text(&e, copy, n, &bad)) {
            char plain[KC_TEXT_MAX];
            kc_expr_text(&e, true, plain, sizeof plain, NULL);
            struct kc_expr again;
            MUST(kc_expr_from_text(&again, plain, strlen(plain), &bad));
            MUST(again.count == e.count);
            for (int i = 0; i < e.count; i++)
                MUST(again.tok[i].kind == e.tok[i].kind && again.tok[i].arg == e.tok[i].arg);
            check_expr(&e, env.m.angle);
        } else {
            MUST(bad <= n);
        }
        free(copy);
        return 0;
    }
    /* tokens and edits, as the keys give them */
    kc_expr_clear(&e);
    for (size_t i = 1; i + 1 < size; i += 2) {
        uint8_t kind = data[i], arg = data[i + 1];
        if (kind == 0xFF) {
            if (arg % 4 == 0)
                kc_expr_backspace(&e);
            else if (arg % 4 == 1)
                kc_expr_left(&e);
            else if (arg % 4 == 2)
                kc_expr_right(&e);
            else
                e.cursor = arg;         /* a stale cursor: the editor clamps it */
            continue;
        }
        struct kc_token t = { kind, arg };
        bool ok = kc_expr_insert(&e, t);
        MUST(!ok || (kind != T_NONE && kind < T_COUNT));
    }
    if (e.cursor < 0 || e.cursor > e.count)
        kc_expr_left(&e);               /* clamps, as every editor call does */
    check_expr(&e, env.m.angle);
    return 0;
}
