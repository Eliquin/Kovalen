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

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool ready;
    if (!ready) {
        kc_math_init();
        consts_install();
        kc_env_init(&env);
        ready = true;
    }
    if (size == 0)
        return 0;
    uint8_t mode = data[0];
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
