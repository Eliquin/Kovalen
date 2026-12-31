/*
 * eval.c - KCalculator's parser (precedence climbing over the token list)
 * and evaluator (a walk of the tree on complex LibBF numbers). eval.h has
 * the grammar and the limits.
 *
 * The parser builds the whole tree first, so a syntax error anywhere is
 * found before anything is computed, and ∫ Σ Π d/dx lim SOLVE can walk
 * their function's subtree many times without parsing it again.
 */
#include "eval.h"
#include "calculus.h"
#include <string.h>

enum node_op { N_LIT, N_VALUE, N_INF, N_BIN, N_IMPLIED, N_UNARY, N_POST, N_DMS, N_FUNC };

struct node {
    uint8_t op;
    uint16_t kind;                      /* the token's kind                     */
    uint16_t arg;                       /* T_CONST, T_SI, T_CONV: its index     */
    int16_t pos;                        /* the token, for errors                */
    int16_t kid[3];
    uint8_t kids;
    int16_t lit;                        /* N_LIT: index into lits               */
};

struct parse {
    const struct kc_expr *e;
    int pos, depth;
    struct node nodes[KC_NODES_MAX];
    int count;
    kc_num lits[KC_NODES_MAX];
    int lit_count;
    enum kc_err err;
    int where;
    const char *why;
};

static struct kc_tables tables;

void kc_eval_set_tables(const struct kc_tables *t)
{
    if (t != NULL)
        tables = *t;
}

/* ------------------------------------------------------ the parser -- */

static int fail(struct parse *p, enum kc_err err, int where, const char *why)
{
    if (p->err == KC_OK) {
        p->err = err;
        p->where = where;
        p->why = why;
    }
    return -1;
}

static int peek(const struct parse *p)
{
    return p->pos < p->e->count ? p->e->tok[p->pos].kind : T_NONE;
}

static int new_node(struct parse *p, enum node_op op, int kind, int pos)
{
    if (p->count >= KC_NODES_MAX)
        return fail(p, KC_E_DEPTH, pos, "The expression is too long to work out.");
    struct node *n = &p->nodes[p->count];
    memset(n, 0, sizeof *n);
    n->op = (uint8_t)op;
    n->kind = (uint16_t)kind;
    n->pos = (int16_t)pos;
    n->kid[0] = n->kid[1] = n->kid[2] = -1;
    return p->count++;
}

static int binary(struct parse *p, enum node_op op, int kind, int pos, int a, int b)
{
    if (a < 0 || b < 0)
        return -1;
    int n = new_node(p, op, kind, pos);
    if (n >= 0) {
        p->nodes[n].kid[0] = (int16_t)a;
        p->nodes[n].kid[1] = (int16_t)b;
        p->nodes[n].kids = 2;
    }
    return n;
}

static int unary(struct parse *p, enum node_op op, int kind, int pos, int a)
{
    if (a < 0)
        return -1;
    int n = new_node(p, op, kind, pos);
    if (n >= 0) {
        p->nodes[n].kid[0] = (int16_t)a;
        p->nodes[n].kids = 1;
    }
    return n;
}

static int parse_expr(struct parse *p);
static int parse_prefix(struct parse *p);

static bool enter(struct parse *p)
{
    if (++p->depth > KC_DEPTH_MAX) {
        fail(p, KC_E_DEPTH, p->pos, "The expression is nested too deeply (more than 64 levels).");
        return false;
    }
    return true;
}

/* A number literal from the token at p->pos: digits, point, E, sign. */
static int parse_number(struct parse *p)
{
    char text[256];
    size_t len = 0;
    int start = p->pos;
    int radix = 10;
    int k = peek(p);
    if (k == T_HEX || k == T_OCT || k == T_BIN) {
        radix = k == T_HEX ? 16 : k == T_OCT ? 8 : 2;
        p->pos++;
        while (kc_tok_class(peek(p)) == TC_DIGIT) {
            int d = peek(p);
            int v = d <= T_D9 ? d - T_D0 : d - T_HA + 10;
            if (v >= radix)
                return fail(p, KC_E_SYNTAX, p->pos, radix == 8
                            ? "An octal number has only the digits 0 to 7."
                            : "A binary number has only the digits 0 and 1.");
            if (len + 1 >= sizeof text)
                return fail(p, KC_E_SYNTAX, p->pos, "The number is too long.");
            text[len++] = (char)(v < 10 ? '0' + v : 'A' + v - 10);
            p->pos++;
        }
        if (len == 0)
            return fail(p, KC_E_SYNTAX, p->pos, "The number has no digits after its prefix.");
        if (peek(p) == T_POINT || peek(p) == T_EXP)
            return fail(p, KC_E_SYNTAX, p->pos,
                        "Hexadecimal, octal and binary numbers are whole numbers.");
    } else {
        bool point = false, exp = false, digits = false, exp_digits = false;
        for (;;) {
            k = peek(p);
            char c;
            if (k >= T_D0 && k <= T_D9) {
                c = (char)('0' + (k - T_D0));
                if (exp)
                    exp_digits = true;
                else
                    digits = true;
            } else if (k >= T_HA && k <= T_HF) {
                return fail(p, KC_E_SYNTAX, p->pos,
                            "The digits A to F belong to hexadecimal numbers (0x...).");
            } else if (k == T_POINT && !point && !exp) {
                c = '.';
                point = true;
            } else if (k == T_POINT) {
                return fail(p, KC_E_SYNTAX, p->pos, "A number has one decimal point at most.");
            } else if (k == T_EXP && !exp) {
                if (!digits)
                    return fail(p, KC_E_SYNTAX, p->pos, "E needs a number before it (2E3).");
                c = 'e';
                exp = true;
                /* the exponent's sign */
                if (len + 2 >= sizeof text)
                    return fail(p, KC_E_SYNTAX, p->pos, "The number is too long.");
                text[len++] = c;
                p->pos++;
                int s = peek(p);
                if (s == T_SUB || s == T_NEG || s == T_ADD) {
                    text[len++] = s == T_ADD ? '+' : '-';
                    p->pos++;
                }
                continue;
            } else if (k == T_EXP) {
                return fail(p, KC_E_SYNTAX, p->pos, "A number has one E at most.");
            } else {
                break;
            }
            if (len + 1 >= sizeof text)
                return fail(p, KC_E_SYNTAX, p->pos, "The number is too long.");
            text[len++] = c;
            p->pos++;
        }
        if (!digits)
            return fail(p, KC_E_SYNTAX, start, "A decimal point needs digits.");
        if (exp && !exp_digits)
            return fail(p, KC_E_SYNTAX, p->pos, "E needs a power of ten after it (2E3).");
    }
    text[len] = '\0';
    if (p->lit_count >= KC_NODES_MAX)
        return fail(p, KC_E_DEPTH, start, "The expression is too long to work out.");
    kc_num *v = &p->lits[p->lit_count];
    kc_num_init(v);
    p->lit_count++;
    enum kc_err e = kc_set_literal(v, text, radix);
    if (e == KC_E_OVERFLOW)
        return fail(p, e, start, "The number is too large: the calculator's range is below 1E10000.");
    if (e != KC_OK)
        return fail(p, e, start, e == KC_E_MEMORY ? "There is not enough memory." : "The number can't be read.");
    int n = new_node(p, N_LIT, T_D0, start);
    if (n >= 0)
        p->nodes[n].lit = (int16_t)(p->lit_count - 1);
    return n;
}

static int arity_min(int kind)
{
    switch (kind) {
    case T_NCR: case T_NPR: case T_GCD: case T_LCM: case T_DERIV: case T_LIMIT:
        return 2;
    case T_INTEGRAL: case T_SUM: case T_PROD:
        return 3;
    default:
        return 1;
    }
}

static int arity_max(int kind)
{
    switch (kind) {
    case T_LOG:
        return 2;
    case T_SOLVE:
        return 3;
    default:
        return arity_min(kind);
    }
}

static const char *arity_why(int kind)
{
    switch (kind) {
    case T_LOG:      return "log takes one argument, or two: log(base, x).";
    case T_NCR:      return "nCr takes two arguments: nCr(n, r).";
    case T_NPR:      return "nPr takes two arguments: nPr(n, r).";
    case T_GCD:      return "gcd takes two arguments.";
    case T_LCM:      return "lcm takes two arguments.";
    case T_DERIV:    return "d/dx takes two arguments: d/dx(f(X), at).";
    case T_LIMIT:    return "lim takes two arguments: lim(f(X), X approaches).";
    case T_INTEGRAL: return "∫ takes three arguments: ∫(f(X), from, to).";
    case T_SUM:      return "Σ takes three arguments: Σ(f(X), from, to).";
    case T_PROD:     return "Π takes three arguments: Π(f(X), from, to).";
    case T_SOLVE:    return "SOLVE takes one to three arguments: SOLVE(equation), "
                            "SOLVE(equation, guess) or SOLVE(equation, low, high).";
    default:         return "This function takes one argument.";
    }
}

static int parse_function(struct parse *p)
{
    int kind = peek(p);
    int start = p->pos;
    p->pos++;
    int n = new_node(p, N_FUNC, kind, start);
    if (n < 0)
        return -1;
    int count = 0;
    for (;;) {
        int k = peek(p);
        if (k == T_COMMA || k == T_CLOSE || k == T_NONE)
            return fail(p, KC_E_SYNTAX, p->pos, k == T_NONE && count == 0
                        ? "The function needs its argument." : "An argument is missing here.");
        int a = parse_expr(p);
        if (a < 0)
            return -1;
        if (count >= 3)
            return fail(p, KC_E_SYNTAX, start, arity_why(kind));
        p->nodes[n].kid[count++] = (int16_t)a;
        if (peek(p) == T_COMMA) {
            p->pos++;
            continue;
        }
        if (peek(p) == T_CLOSE)
            p->pos++;
        else if (peek(p) != T_NONE)
            return fail(p, KC_E_SYNTAX, p->pos, "A ) or a comma is missing here.");
        break;
    }
    p->nodes[n].kids = (uint8_t)count;
    if (count < arity_min(kind) || count > arity_max(kind))
        return fail(p, KC_E_SYNTAX, start, arity_why(kind));
    return n;
}

static int parse_primary(struct parse *p)
{
    int k = peek(p);
    enum kc_tok_class c = kc_tok_class(k);
    if (c == TC_DIGIT || c == TC_PREFIX || k == T_POINT)
        return parse_number(p);
    if (c == TC_VALUE) {
        int n = new_node(p, k == T_INF ? N_INF : N_VALUE, k, p->pos);
        if (n >= 0)
            p->nodes[n].arg = p->e->tok[p->pos].arg;
        p->pos++;
        return n;
    }
    if (c == TC_FUNCTION)
        return parse_function(p);
    if (k == T_OPEN) {
        int start = p->pos;
        p->pos++;
        if (peek(p) == T_CLOSE)
            return fail(p, KC_E_SYNTAX, p->pos, "Empty parentheses.");
        int n = parse_expr(p);
        if (n < 0)
            return -1;
        if (peek(p) == T_CLOSE)
            p->pos++;
        else if (peek(p) != T_NONE)
            return fail(p, KC_E_SYNTAX, p->pos, peek(p) == T_COMMA
                        ? "A comma belongs inside a function's parentheses."
                        : "A ) or an operator is missing here.");
        (void)start;
        return n;
    }
    if (k == T_NONE)
        return fail(p, KC_E_SYNTAX, p->pos, "Something is missing at the end.");
    if (k == T_CLOSE)
        return fail(p, KC_E_SYNTAX, p->pos, "A ) without its (.");
    if (k == T_EXP)
        return fail(p, KC_E_SYNTAX, p->pos, "E needs a number before it (2E3).");
    return fail(p, KC_E_SYNTAX, p->pos, "A number is missing before this.");
}

/* After "d°": "m′" and then "s″" make one angle (30°15′20″). */
static bool number_then(const struct parse *p, int mark)
{
    int i = p->pos;
    bool digits = false;
    while (i < p->e->count) {
        int k = p->e->tok[i].kind;
        if ((k >= T_D0 && k <= T_D9) || k == T_POINT)
            digits = true;
        else
            break;
        i++;
    }
    return digits && i < p->e->count && p->e->tok[i].kind == mark;
}

static int parse_postfix(struct parse *p)
{
    int n = parse_primary(p);
    while (n >= 0) {
        int k = peek(p);
        if (kc_tok_class(k) != TC_POSTFIX || k == T_CONV)
            break;                      /* conversions: parse_converted */
        int pos = p->pos;
        p->pos++;
        if (k == T_DEGMARK || k == T_MINMARK) {
            /* d° [m′] [s″] or m′ [s″]: one angle */
            int d = k == T_DEGMARK ? n : -1;
            int mi = k == T_MINMARK ? n : -1, s = -1;
            if (k == T_DEGMARK && number_then(p, T_MINMARK)) {
                mi = parse_number(p);
                p->pos++;
            }
            if (number_then(p, T_SECMARK)) {
                s = parse_number(p);
                p->pos++;
            }
            if (p->err != KC_OK)
                return -1;
            int m = new_node(p, N_DMS, T_DEGMARK, pos);
            if (m < 0)
                return -1;
            p->nodes[m].kid[0] = (int16_t)d;
            p->nodes[m].kid[1] = (int16_t)mi;
            p->nodes[m].kid[2] = (int16_t)s;
            p->nodes[m].kids = 3;
            n = m;
            continue;
        }
        if (k == T_SECMARK) {
            int m = new_node(p, N_DMS, T_DEGMARK, pos);
            if (m < 0)
                return -1;
            p->nodes[m].kid[2] = (int16_t)n;
            p->nodes[m].kids = 3;
            n = m;
            continue;
        }
        int m = unary(p, N_POST, k, pos, n);
        if (m >= 0)
            p->nodes[m].arg = p->e->tok[pos].arg;
        n = m;
    }
    return n;
}

static int parse_power(struct parse *p)
{
    int base = parse_postfix(p);
    int k = peek(p);
    if (base >= 0 && (k == T_POW || k == T_ROOT)) {
        int pos = p->pos;
        p->pos++;
        if (!enter(p))
            return -1;
        int exponent = parse_prefix(p);         /* right to left; 2^-1 */
        p->depth--;
        return binary(p, N_BIN, k, pos, base, exponent);
    }
    return base;
}

static int parse_prefix(struct parse *p)
{
    int k = peek(p);
    if (k == T_SUB || k == T_NEG || k == T_ADD || k == T_SQRT || k == T_CBRT) {
        int pos = p->pos;
        p->pos++;
        if (!enter(p))
            return -1;
        int a = parse_prefix(p);
        p->depth--;
        return unary(p, N_UNARY, k == T_NEG ? T_SUB : k, pos, a);
    }
    return parse_power(p);
}

/* Can this token start an operand of an implied multiplication? */
static bool starts_operand(int k)
{
    enum kc_tok_class c = kc_tok_class(k);
    return c == TC_DIGIT || c == TC_PREFIX || c == TC_VALUE || c == TC_FUNCTION ||
           k == T_OPEN || k == T_POINT || k == T_SQRT || k == T_CBRT || k == T_NEG;
}

/* A signed operand and the conversions after it: they take the sign
 * along (-40 °F→°C is -40, not -(40 °F→°C)). */
static int parse_converted(struct parse *p)
{
    int a = parse_prefix(p);
    while (a >= 0 && peek(p) == T_CONV) {
        int m = unary(p, N_POST, T_CONV, p->pos, a);
        if (m >= 0)
            p->nodes[m].arg = p->e->tok[p->pos].arg;
        p->pos++;
        a = m;
    }
    return a;
}

static int parse_implied(struct parse *p)
{
    int a = parse_converted(p);
    while (a >= 0 && starts_operand(peek(p))) {
        int pos = p->pos;
        int b = parse_converted(p);
        a = binary(p, N_IMPLIED, T_MUL, pos, a, b);
    }
    return a;
}

static int parse_polar(struct parse *p)
{
    int a = parse_implied(p);
    if (a >= 0 && peek(p) == T_POLAR) {
        int pos = p->pos;
        p->pos++;
        int b = parse_implied(p);
        a = binary(p, N_BIN, T_POLAR, pos, a, b);
    }
    return a;
}

static int parse_product(struct parse *p)
{
    int a = parse_polar(p);
    for (int k = peek(p); a >= 0 && (k == T_MUL || k == T_DIV || k == T_MOD); k = peek(p)) {
        int pos = p->pos;
        p->pos++;
        a = binary(p, N_BIN, k, pos, a, parse_polar(p));
    }
    return a;
}

static int parse_sum(struct parse *p)
{
    int a = parse_product(p);
    for (int k = peek(p); a >= 0 && (k == T_ADD || k == T_SUB); k = peek(p)) {
        int pos = p->pos;
        p->pos++;
        a = binary(p, N_BIN, k, pos, a, parse_product(p));
    }
    return a;
}

static bool is_comparison(int k)
{
    return k == T_EQ || k == T_NE || k == T_LT || k == T_GT || k == T_LE || k == T_GE;
}

static int parse_expr(struct parse *p)
{
    if (!enter(p))
        return -1;
    int a = parse_sum(p);
    for (int k = peek(p); a >= 0 && is_comparison(k); k = peek(p)) {
        int pos = p->pos;
        p->pos++;
        a = binary(p, N_BIN, k, pos, a, parse_sum(p));
    }
    p->depth--;
    return a;
}

static int parse_all(struct parse *p, const struct kc_expr *e)
{
    p->e = e;
    p->pos = p->depth = p->count = p->lit_count = 0;
    p->err = KC_OK;
    p->where = -1;
    p->why = NULL;
    if (e->count <= 0)
        return fail(p, KC_E_SYNTAX, 0, "There is nothing to work out.");
    int root = parse_expr(p);
    if (root >= 0 && p->pos < e->count) {
        int k = peek(p);
        return fail(p, KC_E_SYNTAX, p->pos, k == T_CLOSE ? "A ) without its (."
                    : k == T_COMMA ? "A comma belongs inside a function's parentheses."
                    : "An operator is missing here.");
    }
    return root;
}

static void parse_free(struct parse *p)
{
    for (int i = 0; i < p->lit_count; i++)
        kc_num_free(&p->lits[i]);
    p->lit_count = 0;
}

/* --------------------------------------------------------- random -- */

static uint64_t rotl(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

/* xoshiro256** (Blackman and Vigna, public domain), seeded by splitmix64. */
static uint64_t next_random(uint64_t *s)
{
    uint64_t result = rotl(s[1] * 5, 7) * 9;
    uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rotl(s[3], 45);
    return result;
}

void kc_env_seed(struct kc_env *env, uint64_t seed)
{
    for (int i = 0; i < 4; i++) {
        uint64_t z = (seed += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        env->rng[i] = z ^ (z >> 31);
    }
}

void kc_env_init(struct kc_env *env)
{
    memset(env, 0, sizeof *env);
    env->m.angle = KC_DEG;
    kc_num_init(&env->ans);
    kc_num_init(&env->x);
    kc_num_init(&env->y);
    kc_num_init(&env->mem);
    kc_env_seed(env, 0x4B43616C63ull);
}

void kc_env_free(struct kc_env *env)
{
    kc_num_free(&env->ans);
    kc_num_free(&env->x);
    kc_num_free(&env->y);
    kc_num_free(&env->mem);
}

/* ------------------------------------------------------ evaluation -- */

struct run {
    struct parse *p;
    struct kc_env *env;
    struct kc_result *res;
};

static enum kc_err eval_node(struct run *r, int n, kc_num *out);

static enum kc_err refuse(struct run *r, enum kc_err e, const char *why)
{
    r->env->m.why = why;
    return e;
}

/* The callback for calculus: node `n` with X bound to x. */
struct bound_fn {
    struct run *r;
    int node;
    bool difference;                    /* SOLVE of "a = b": a - b */
};

static enum kc_err bound_eval(void *user, const kc_num *x, kc_num *out)
{
    struct bound_fn *b = user;
    const kc_num *saved = b->r->env->bound_x;
    b->r->env->bound_x = x;
    enum kc_err e;
    if (b->difference) {
        const struct node *nd = &b->r->p->nodes[b->node];
        kc_num rhs;
        kc_num_init(&rhs);
        e = eval_node(b->r, nd->kid[0], out);
        if (e == KC_OK)
            e = eval_node(b->r, nd->kid[1], &rhs);
        if (e == KC_OK)
            e = kc_sub(&b->r->env->m, out, out, &rhs);
        kc_num_free(&rhs);
    } else {
        e = eval_node(b->r, b->node, out);
    }
    b->r->env->bound_x = saved;
    return e;
}

/* A bound of ∫ or lim: ∞, -∞ or a value. */
static enum kc_err eval_bound(struct run *r, int n, kc_num *store, struct kc_bound *b)
{
    const struct node *nd = &r->p->nodes[n];
    b->value = store;
    b->inf = 0;
    if (nd->op == N_INF) {
        b->inf = 1;
        return KC_OK;
    }
    if (nd->op == N_UNARY && (nd->kind == T_SUB || nd->kind == T_ADD) &&
        r->p->nodes[nd->kid[0]].op == N_INF) {
        b->inf = nd->kind == T_SUB ? -1 : 1;
        return KC_OK;
    }
    enum kc_err e = eval_node(r, n, store);
    if (e == KC_OK && !kc_is_real(store))
        e = refuse(r, KC_E_ARGUMENT, "A bound must be a real number.");
    return e;
}

static void note_calc(struct run *r, const struct kc_calc_out *info)
{
    if (info->approximate)
        r->res->approximate = true;
    if (info->error > r->res->error)
        r->res->error = info->error;
}

static enum kc_err eval_calculus(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_math *m = &r->env->m;
    struct bound_fn fn = { r, nd->kid[0], false };
    struct kc_calc_out info = { false, 0 };
    kc_num a, b;
    kc_num_init(&a);
    kc_num_init(&b);
    enum kc_err e = KC_OK;
    switch (nd->kind) {
    case T_INTEGRAL: {
        struct kc_bound lo, hi;
        e = eval_bound(r, nd->kid[1], &a, &lo);
        if (e == KC_OK)
            e = eval_bound(r, nd->kid[2], &b, &hi);
        if (e == KC_OK)
            e = kc_integrate(m, bound_eval, &fn, lo, hi, out, &info);
        break;
    }
    case T_DERIV:
        e = eval_node(r, nd->kid[1], &a);
        if (e == KC_OK && !kc_is_real(&a))
            e = refuse(r, KC_E_ARGUMENT, "d/dx works at a real point.");
        if (e == KC_OK)
            e = kc_derivative(m, bound_eval, &fn, &a, out, &info);
        break;
    case T_LIMIT: {
        struct kc_bound at;
        e = eval_bound(r, nd->kid[1], &a, &at);
        if (e == KC_OK)
            e = kc_limit(m, bound_eval, &fn, at, out, &info);
        break;
    }
    case T_SOLVE: {
        const struct node *f = &r->p->nodes[nd->kid[0]];
        if (f->op == N_BIN && f->kind == T_EQ)
            fn.difference = true;
        else if (f->op == N_BIN && is_comparison(f->kind)) {
            e = refuse(r, KC_E_ARGUMENT, "SOLVE solves an equation (=) or finds where an "
                                         "expression is 0, not an inequality.");
            break;
        }
        if (nd->kids == 2) {
            e = eval_node(r, nd->kid[1], &a);
        } else if (nd->kids == 3) {
            e = eval_node(r, nd->kid[1], &a);
            if (e == KC_OK)
                e = eval_node(r, nd->kid[2], &b);
        }
        if (e == KC_OK && (!kc_is_real(&a) || !kc_is_real(&b)))
            e = refuse(r, KC_E_ARGUMENT, "SOLVE looks for real roots: its guess and bounds "
                                         "must be real.");
        if (e == KC_OK)
            e = kc_solve(m, bound_eval, &fn, &a, &a, &b, nd->kids == 3, out, &info);
        break;
    }
    case T_SUM:
    case T_PROD: {
        e = eval_node(r, nd->kid[1], &a);
        if (e == KC_OK)
            e = eval_node(r, nd->kid[2], &b);
        int64_t from = 0, to = 0;
        bool f1 = false, f2 = false;
        if (e == KC_OK && (!kc_is_int(&a, &from, &f1) || !kc_is_int(&b, &to, &f2) || !f1 ||
                           !f2 || from < -1000000000000LL || to > 1000000000000LL))
            e = refuse(r, KC_E_ARGUMENT, nd->kind == T_SUM
                       ? "Σ runs X over whole numbers: its bounds must be whole numbers."
                       : "Π runs X over whole numbers: its bounds must be whole numbers.");
        if (e != KC_OK)
            break;
        kc_set_si(out, nd->kind == T_SUM ? 0 : 1);
        kc_num x, term;
        kc_num_init(&x);
        kc_num_init(&term);
        /* an empty range (to < from) is the empty sum 0 or product 1 */
        for (int64_t i = from; i <= to && e == KC_OK; i++) {
            kc_set_si(&x, i);
            e = bound_eval(&fn, &x, &term);
            if (e == KC_OK)
                e = nd->kind == T_SUM ? kc_add(m, out, out, &term) : kc_mul(m, out, out, &term);
        }
        kc_num_free(&x);
        kc_num_free(&term);
        break;
    }
    default:
        e = refuse(r, KC_E_SYNTAX, "Unknown function.");
        break;
    }
    note_calc(r, &info);
    kc_num_free(&a);
    kc_num_free(&b);
    return e;
}

static enum kc_err eval_function(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_math *m = &r->env->m;
    switch (nd->kind) {
    case T_INTEGRAL: case T_DERIV: case T_LIMIT: case T_SOLVE: case T_SUM: case T_PROD:
        return eval_calculus(r, nd, out);
    default:
        break;
    }
    kc_num arg[3];
    for (int i = 0; i < 3; i++)
        kc_num_init(&arg[i]);
    enum kc_err e = KC_OK;
    for (int i = 0; i < nd->kids && e == KC_OK; i++)
        e = eval_node(r, nd->kid[i], &arg[i]);
    if (e == KC_OK) {
        switch (nd->kind) {
        case T_SIN:   e = kc_fn(m, out, KC_SIN, &arg[0]); break;
        case T_COS:   e = kc_fn(m, out, KC_COS, &arg[0]); break;
        case T_TAN:   e = kc_fn(m, out, KC_TAN, &arg[0]); break;
        case T_ASIN:  e = kc_fn(m, out, KC_ASIN, &arg[0]); break;
        case T_ACOS:  e = kc_fn(m, out, KC_ACOS, &arg[0]); break;
        case T_ATAN:  e = kc_fn(m, out, KC_ATAN, &arg[0]); break;
        case T_SINH:  e = kc_fn(m, out, KC_SINH, &arg[0]); break;
        case T_COSH:  e = kc_fn(m, out, KC_COSH, &arg[0]); break;
        case T_TANH:  e = kc_fn(m, out, KC_TANH, &arg[0]); break;
        case T_ASINH: e = kc_fn(m, out, KC_ASINH, &arg[0]); break;
        case T_ACOSH: e = kc_fn(m, out, KC_ACOSH, &arg[0]); break;
        case T_ATANH: e = kc_fn(m, out, KC_ATANH, &arg[0]); break;
        case T_LN:    e = kc_ln(m, out, &arg[0]); break;
        case T_LOG:
            e = nd->kids == 2 ? kc_logb(m, out, &arg[0], &arg[1]) : kc_log10(m, out, &arg[0]);
            break;
        case T_EXP10: {
            kc_num ten;
            kc_num_init(&ten);
            kc_set_si(&ten, 10);
            e = kc_pow(m, out, &ten, &arg[0]);
            kc_num_free(&ten);
            break;
        }
        case T_EXPE:  e = kc_exp(m, out, &arg[0]); break;
        case T_ABS:   e = kc_abs(m, out, &arg[0]); break;
        case T_NCR:   e = kc_ncr(m, out, &arg[0], &arg[1]); break;
        case T_NPR:   e = kc_npr(m, out, &arg[0], &arg[1]); break;
        case T_RE:    e = kc_part(m, out, KC_RE, &arg[0]); break;
        case T_IM:    e = kc_part(m, out, KC_IM, &arg[0]); break;
        case T_ARG:   e = kc_part(m, out, KC_ARG, &arg[0]); break;
        case T_CONJ:  e = kc_part(m, out, KC_CONJ, &arg[0]); break;
        case T_FLOOR: e = kc_part(m, out, KC_FLOOR, &arg[0]); break;
        case T_CEIL:  e = kc_part(m, out, KC_CEIL, &arg[0]); break;
        case T_ROUND: e = kc_part(m, out, KC_ROUND, &arg[0]); break;
        case T_INTP:  e = kc_part(m, out, KC_INT, &arg[0]); break;
        case T_FRACP: e = kc_part(m, out, KC_FRAC, &arg[0]); break;
        case T_SIGN:  e = kc_part(m, out, KC_SIGN, &arg[0]); break;
        case T_GCD:   e = kc_gcd(m, out, &arg[0], &arg[1], false); break;
        case T_LCM:   e = kc_gcd(m, out, &arg[0], &arg[1], true); break;
        default:      e = refuse(r, KC_E_SYNTAX, "Unknown function."); break;
        }
    }
    for (int i = 0; i < 3; i++)
        kc_num_free(&arg[i]);
    return e;
}

static enum kc_err eval_value(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_env *env = r->env;
    switch (nd->kind) {
    case T_PI: {
        bf_t *re = &out->re;
        int st = bf_const_pi(re, KC_PREC, BF_RNDN);
        bf_set_zero(&out->im, 0);
        return (st & BF_ST_MEM_ERROR) ? refuse(r, KC_E_MEMORY, "Not enough memory.") : KC_OK;
    }
    case T_E: {
        kc_num one;
        kc_num_init(&one);
        kc_set_si(&one, 1);
        enum kc_err e = kc_exp(&env->m, out, &one);
        kc_num_free(&one);
        return e;
    }
    case T_I:
        kc_zero(out);
        bf_set_ui(&out->im, 1);
        return KC_OK;
    case T_ANS:
        return kc_copy(out, &env->ans);
    case T_X:
        return kc_copy(out, env->bound_x != NULL ? env->bound_x : &env->x);
    case T_Y:
        return kc_copy(out, &env->y);
    case T_M:
        return kc_copy(out, &env->mem);
    case T_RAN: {
        uint64_t v = next_random(env->rng);
        int st = bf_set_ui(&out->re, v);
        st |= bf_mul_2exp(&out->re, -64, KC_PREC, BF_RNDN);
        bf_set_zero(&out->im, 0);
        return (st & BF_ST_MEM_ERROR) ? refuse(r, KC_E_MEMORY, "Not enough memory.") : KC_OK;
    }
    case T_CONST:
        if (tables.constant == NULL || nd->arg >= tables.constants)
            return refuse(r, KC_E_SYNTAX, "Unknown constant.");
        return tables.constant(&env->m, nd->arg, out);
    default:
        return refuse(r, KC_E_SYNTAX, "Unknown value.");
    }
}

static enum kc_err eval_post(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_math *m = &r->env->m;
    kc_num a;
    kc_num_init(&a);
    enum kc_err e = eval_node(r, nd->kid[0], &a);
    if (e == KC_OK) {
        switch (nd->kind) {
        case T_FACT:
            e = kc_factorial(m, out, &a);
            break;
        case T_PERCENT: {
            kc_num h;
            kc_num_init(&h);
            kc_set_si(&h, 100);
            e = kc_div(m, out, &a, &h);
            kc_num_free(&h);
            break;
        }
        case T_SQUARE:
            e = kc_mul(m, out, &a, &a);
            break;
        case T_CUBE: {
            kc_num t;
            kc_num_init(&t);
            e = kc_mul(m, &t, &a, &a);
            if (e == KC_OK)
                e = kc_mul(m, out, &t, &a);
            kc_num_free(&t);
            break;
        }
        case T_INV: {
            kc_num one;
            kc_num_init(&one);
            kc_set_si(&one, 1);
            e = kc_div(m, out, &one, &a);
            kc_num_free(&one);
            break;
        }
        case T_RADMARK:
            e = kc_angle_from(m, out, &a, KC_RAD);
            break;
        case T_GRADMARK:
            e = kc_angle_from(m, out, &a, KC_GRAD);
            break;
        case T_SI: {
            if (nd->arg >= SI_COUNT) {
                e = refuse(r, KC_E_SYNTAX, "Unknown prefix.");
                break;
            }
            kc_num p, ten;
            kc_num_init(&p);
            kc_num_init(&ten);
            kc_set_si(&ten, 10);
            kc_set_si(&p, kc_si_table[nd->arg].exponent);
            e = kc_pow(m, &p, &ten, &p);
            if (e == KC_OK)
                e = kc_mul(m, out, &a, &p);
            kc_num_free(&p);
            kc_num_free(&ten);
            break;
        }
        case T_CONV:
            if (tables.convert == NULL || nd->arg >= tables.conversions)
                e = refuse(r, KC_E_SYNTAX, "Unknown conversion.");
            else
                e = tables.convert(m, nd->arg, &a, out);
            break;
        default:
            e = refuse(r, KC_E_SYNTAX, "Unknown operator.");
            break;
        }
    }
    kc_num_free(&a);
    return e;
}

static enum kc_err eval_dms(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_math *m = &r->env->m;
    static const int divisor[3] = { 1, 60, 3600 };
    kc_zero(out);
    enum kc_err e = KC_OK;
    kc_num part, d;
    kc_num_init(&part);
    kc_num_init(&d);
    for (int i = 0; i < 3 && e == KC_OK; i++) {
        if (nd->kid[i] < 0)
            continue;
        e = eval_node(r, nd->kid[i], &part);
        if (e == KC_OK && !kc_is_real(&part))
            e = refuse(r, KC_E_ARGUMENT, "Degrees, minutes and seconds must be real numbers.");
        if (e == KC_OK && i > 0) {
            kc_set_si(&d, divisor[i]);
            e = kc_div(m, &part, &part, &d);
        }
        if (e == KC_OK)
            e = kc_add(m, out, out, &part);
    }
    if (e == KC_OK)
        e = kc_angle_from(m, out, out, KC_DEG);
    kc_num_free(&part);
    kc_num_free(&d);
    return e;
}

static enum kc_err eval_binary(struct run *r, const struct node *nd, kc_num *out)
{
    struct kc_math *m = &r->env->m;
    kc_num a, b;
    kc_num_init(&a);
    kc_num_init(&b);
    enum kc_err e = eval_node(r, nd->kid[0], &a);
    if (e == KC_OK)
        e = eval_node(r, nd->kid[1], &b);
    if (e == KC_OK) {
        switch (nd->kind) {
        case T_ADD:   e = kc_add(m, out, &a, &b); break;
        case T_SUB:   e = kc_sub(m, out, &a, &b); break;
        case T_MUL:   e = kc_mul(m, out, &a, &b); break;
        case T_DIV:   e = kc_div(m, out, &a, &b); break;
        case T_POW:   e = kc_pow(m, out, &a, &b); break;
        case T_ROOT:  e = kc_root(m, out, &a, &b); break;
        case T_MOD:   e = kc_mod(m, out, &a, &b); break;
        case T_POLAR: e = kc_polar(m, out, &a, &b); break;
        case T_EQ: case T_NE: case T_LT: case T_GT: case T_LE: case T_GE: {
            int c = 0;
            e = kc_compare(m, &a, &b, &c);
            if (e == KC_E_ARGUMENT && (nd->kind == T_EQ || nd->kind == T_NE)) {
                /* complex numbers are equal when both parts are */
                kc_num d;
                kc_num_init(&d);
                e = kc_sub(m, &d, &a, &b);
                c = kc_is_zero(&d) ? 0 : 1;
                kc_num_free(&d);
            }
            if (e == KC_OK) {
                bool t = nd->kind == T_EQ ? c == 0 : nd->kind == T_NE ? c != 0
                       : nd->kind == T_LT ? c < 0 : nd->kind == T_GT ? c > 0
                       : nd->kind == T_LE ? c <= 0 : c >= 0;
                kc_set_si(out, t ? 1 : 0);
            }
            break;
        }
        default:
            e = refuse(r, KC_E_SYNTAX, "Unknown operator.");
            break;
        }
    }
    kc_num_free(&a);
    kc_num_free(&b);
    return e;
}

static enum kc_err eval_node_once(struct run *r, int n, kc_num *out);

/* The step budget of this evaluation (kc_env.steps_max) and its refusal:
 * the whole budget, or the part of a shared one (TABLE) that was left. */
static long steps_limit(const struct kc_env *env)
{
    return env->steps_max > 0 && env->steps_max < KC_STEPS_MAX ? env->steps_max : KC_STEPS_MAX;
}

static const char *too_long(const struct kc_env *env)
{
    return steps_limit(env) < KC_STEPS_MAX
               ? "The steps left for this work ran out: try a smaller range or a simpler "
                 "function."
               : "The calculation needs too many steps (more than 400 000): try a smaller "
                 "range or a simpler function.";
}

/* One node, then the work its costly functions did is charged to the
 * step budget (KC_WORK_PER_STEP), so a cheap-looking expression can't
 * hide minutes of work under its node count. */
static enum kc_err eval_node(struct run *r, int n, kc_num *out)
{
    enum kc_err e = eval_node_once(r, n, out);
    struct kc_math *m = &r->env->m;
    if (m->work >= KC_WORK_PER_STEP) {
        r->env->steps += m->work / KC_WORK_PER_STEP;
        m->work %= KC_WORK_PER_STEP;
        if (e == KC_OK && r->env->steps > steps_limit(r->env))
            e = refuse(r, KC_E_TIME, too_long(r->env));
    }
    return e;
}

static enum kc_err eval_node_once(struct run *r, int n, kc_num *out)
{
    if (n < 0 || n >= r->p->count)
        return refuse(r, KC_E_SYNTAX, "Something is missing.");
    if (++r->env->steps > steps_limit(r->env))
        return refuse(r, KC_E_TIME, too_long(r->env));
    const struct node *nd = &r->p->nodes[n];
    switch (nd->op) {
    case N_LIT:
        return kc_copy(out, &r->p->lits[nd->lit]);
    case N_VALUE:
        return eval_value(r, nd, out);
    case N_INF:
        return refuse(r, KC_E_ARGUMENT, "∞ can only be a bound of ∫ or the point a lim "
                                        "approaches.");
    case N_BIN:
    case N_IMPLIED:
        return eval_binary(r, nd, out);
    case N_UNARY: {
        kc_num a;
        kc_num_init(&a);
        enum kc_err e = eval_node(r, nd->kid[0], &a);
        if (e == KC_OK) {
            if (nd->kind == T_SUB)
                e = kc_neg(&r->env->m, out, &a);
            else if (nd->kind == T_SQRT)
                e = kc_sqrt(&r->env->m, out, &a);
            else if (nd->kind == T_CBRT) {
                kc_num three;
                kc_num_init(&three);
                kc_set_si(&three, 3);
                e = kc_root(&r->env->m, out, &three, &a);
                kc_num_free(&three);
            } else
                e = kc_copy(out, &a);
        }
        kc_num_free(&a);
        return e;
    }
    case N_POST:
        return eval_post(r, nd, out);
    case N_DMS:
        return eval_dms(r, nd, out);
    case N_FUNC:
        return eval_function(r, nd, out);
    default:
        return refuse(r, KC_E_SYNTAX, "Unknown part.");
    }
}

static struct kc_result run_expr(struct kc_env *env, const struct kc_expr *e, const kc_num *x,
                                 kc_num *value)
{
    static struct parse p;               /* big: the tree and the literals */
    struct kc_result res = { .err = KC_OK, .where = -1 };
    int root = parse_all(&p, e);
    if (root < 0) {
        res.err = p.err != KC_OK ? p.err : KC_E_SYNTAX;
        res.where = p.where;
        res.why = p.why != NULL ? p.why : "The expression can't be read.";
        parse_free(&p);
        return res;
    }
    env->steps = 0;
    env->m.work = 0;
    env->m.why = NULL;
    const kc_num *saved = env->bound_x;
    env->bound_x = x;
    struct run r = { &p, env, &res };
    res.err = eval_node(&r, root, value);
    env->bound_x = saved;
    /* the result rule once more on the whole value: a variable (M, X, Y,
     * Ans) is copied as it is, so one that came from outside the
     * arithmetic can't hand back a value beyond the range (kcmath.h) */
    if (res.err == KC_OK)
        res.err = kc_normalize(&env->m, value);
    if (res.err != KC_OK) {
        res.why = env->m.why != NULL ? env->m.why : kc_err_title(res.err);
    } else {
        const struct node *top = &p.nodes[root];
        res.boolean = top->op == N_BIN && is_comparison(top->kind);
    }
    parse_free(&p);
    return res;
}

struct kc_result kc_evaluate(struct kc_env *env, const struct kc_expr *e, kc_num *value)
{
    return run_expr(env, e, NULL, value);
}

struct kc_result kc_evaluate_at(struct kc_env *env, const struct kc_expr *e, const kc_num *x,
                                kc_num *value)
{
    return run_expr(env, e, x, value);
}
