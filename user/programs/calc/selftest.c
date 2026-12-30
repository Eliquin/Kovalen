/*
 * selftest.c - `calc --selftest`: checks the engine and the number code
 * without opening a window, against the EXACT text a user must see.
 *
 * The kernel's test run starts it (src/proc/calc_test.c) and expects exit
 * code 0. Every failing case is printed with what was expected and what
 * came out, and the exit code is the number of failures (at most 100), so
 * a failure in the test log says precisely what broke.
 *
 * KEY SEQUENCES are written the way you would type them, separated by
 * spaces: "12.5 + 3 =" presses 1, 2, ., 5, +, 3, =. Numbers are typed
 * digit by digit; the other keys have names:
 *
 *     + - * /  =  %   inv (1/x)  sqr (x²)  sqrt (√x)  neg (±)
 *     CE  C  BS (backspace)   MC MR M+ M- MS
 *
 * The expected expression lines contain the real symbols, spelled as
 * UTF-8 escapes below (MINUS, TIMES, ...), because that is what is shown.
 */
#include "kovalen.h"
#include "calc.h"
#include "selftest.h"
#include "view.h"
#include "golden.h"
#include "gfx/system.h"

#define MINUS "\xE2\x88\x92"
#define TIMES "\xC3\x97"
#define DIVIDE "\xC3\xB7"
#define ROOT "\xE2\x88\x9A"

static int failures, checks;

static void fail(const char *what, const char *input, const char *expected, const char *got)
{
    failures++;
    printf("calc selftest FAILED: %s [%s]\n    expected \"%s\"\n    got      \"%s\"\n", what,
           input, expected, got);
}

static void expect_text(const char *what, const char *input, const char *expected,
                        const char *got)
{
    checks++;
    if (strcmp(expected, got) != 0)
        fail(what, input, expected, got);
}

static void expect_true(const char *what, const char *input, bool condition)
{
    checks++;
    if (!condition)
        fail(what, input, "true", "false");
}

/* ------------------------------------------------------- key sequences -- */

static const struct {
    const char   *name;
    enum calc_key key;
} key_names[] = {
    { "+", CALC_KEY_ADD }, { "-", CALC_KEY_SUBTRACT }, { "*", CALC_KEY_MULTIPLY },
    { "/", CALC_KEY_DIVIDE }, { "=", CALC_KEY_EQUALS }, { "%", CALC_KEY_PERCENT },
    { "inv", CALC_KEY_RECIPROCAL }, { "sqr", CALC_KEY_SQUARE }, { "sqrt", CALC_KEY_SQRT },
    { "neg", CALC_KEY_NEGATE }, { "CE", CALC_KEY_CLEAR_ENTRY }, { "C", CALC_KEY_CLEAR },
    { "BS", CALC_KEY_BACKSPACE }, { "MC", CALC_KEY_MEMORY_CLEAR },
    { "MR", CALC_KEY_MEMORY_RECALL }, { "M+", CALC_KEY_MEMORY_ADD },
    { "M-", CALC_KEY_MEMORY_SUBTRACT }, { "MS", CALC_KEY_MEMORY_STORE },
};

/* Press the keys of `sequence` on c. Returns false for a typo in a test. */
static bool type_keys(struct calc *c, const char *sequence)
{
    const char *p = sequence;
    while (*p != '\0') {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            break;
        const char *end = p;
        while (*end != '\0' && *end != ' ')
            end++;
        size_t n = (size_t)(end - p);
        if ((*p >= '0' && *p <= '9') || *p == '.') {
            for (const char *q = p; q < end; q++) {
                if (*q == '.')
                    calc_press(c, CALC_KEY_POINT);
                else if (*q >= '0' && *q <= '9')
                    calc_press(c, (enum calc_key)(CALC_KEY_0 + (*q - '0')));
                else
                    return false;
            }
        } else {
            bool found = false;
            for (size_t i = 0; i < sizeof key_names / sizeof key_names[0]; i++)
                if (strlen(key_names[i].name) == n && strncmp(key_names[i].name, p, n) == 0) {
                    calc_press(c, key_names[i].key);
                    found = true;
                    break;
                }
            if (!found)
                return false;
        }
        p = end;
    }
    return true;
}

/* A fresh calculator, the keys, then the display and (unless NULL) the
 * expression line must be exactly as given. */
static void check_keys(const char *sequence, const char *display, const char *expression)
{
    static struct calc c;           /* ~8 KB of history: not on the stack */
    calc_init(&c);
    if (!type_keys(&c, sequence)) {
        fail("bad key name in test", sequence, "", "");
        return;
    }
    expect_text("display", sequence, display, c.display);
    if (expression != NULL)
        expect_text("expression", sequence, expression, c.expression);
}

static void test_entry(void)
{
    check_keys("", "0", "");
    check_keys("123", "123", "");
    check_keys("1234567", "1,234,567", "");
    check_keys("000", "0", "");
    check_keys("007", "7", "");
    check_keys(".", "0.", "");
    check_keys("0.50", "0.50", "");
    check_keys("..", "0.", "");
    check_keys("1.2.3", "1.23", "");
    check_keys("1234.5678", "1,234.5678", "");
    /* 16 digits at most; the 17th is ignored. */
    check_keys("12345678901234567", "1,234,567,890,123,456", "");
    check_keys("0.0000000000000001", "0.0000000000000001", "");
    check_keys("0.00000000000000012", "0.0000000000000001", "");
    check_keys("1234567890123456.7", "1,234,567,890,123,456.", "");
    /* +/- while typing; never -0. */
    check_keys("5 neg", "-5", "");
    check_keys("5 neg neg", "5", "");
    check_keys("5 neg 3", "-53", "");
    check_keys("0 neg", "0", "");
    check_keys("neg", "0", "negate(0)");
    check_keys("0. neg", "0.", "");
}

static void test_arithmetic(void)
{
    check_keys("2 + 3 =", "5", "2 + 3 =");
    check_keys("9 - 12 =", "-3", "9 " MINUS " 12 =");
    check_keys("6 * 7 =", "42", "6 " TIMES " 7 =");
    check_keys("1 / 4 =", "0.25", "1 " DIVIDE " 4 =");
    check_keys("1 / 3 =", "0.3333333333333333", NULL);
    /* The double nearest 2/3 is 0.66666666666666662966..., so 16 digits
     * of it end in 6 (a calculator with exact fractions shows ...667). */
    check_keys("2 / 3 =", "0.6666666666666666", NULL);
    check_keys("1 / 3 * 3 =", "1", "0.3333333333333333 " TIMES " 3 =");
    check_keys("1000000 * 1000000 =", "1,000,000,000,000", NULL);
    check_keys("9999999 * 9999999 =", "99,999,980,000,001", NULL);
    check_keys("0 - 1234.5 =", "-1,234.5", "0 " MINUS " 1,234.5 =");
    /* Left to right, like Windows' standard mode. */
    check_keys("2 + 3 * 4 =", "20", "5 " TIMES " 4 =");
    check_keys("2 + 3 *", "5", "5 " TIMES);
    check_keys("2 + 3 * 4 - 1 / 2 =", "9.5", "19 " DIVIDE " 2 =");
    /* Changing the operator. */
    check_keys("5 + * 2 =", "10", "5 " TIMES " 2 =");
    check_keys("5 + -", "5", "5 " MINUS);
    check_keys("5 + - * / + 1 =", "6", "5 + 1 =");
    /* "=" without a second number, and repeated "=". */
    check_keys("5 + =", "10", "5 + 5 =");
    check_keys("5 + 3 = =", "11", "8 + 3 =");
    check_keys("5 + 3 = = =", "14", "11 + 3 =");
    check_keys("10 - 4 = =", "2", "6 " MINUS " 4 =");
    check_keys("2 * 3 = 4 =", "12", "4 " TIMES " 3 =");
    check_keys("5 =", "5", "5 =");
    check_keys("=", "0", "0 =");
    /* Continuing from a result. */
    check_keys("5 + 3 = *", "8", "8 " TIMES);
    check_keys("5 + 3 = * 2 =", "16", "8 " TIMES " 2 =");
    check_keys("5 + 3 = 7", "7", "");
    check_keys("5 + 3 = 7 + 1 =", "8", "7 + 1 =");
    check_keys("5 + 3 = * =", "64", "8 " TIMES " 8 =");
    /* Binary noise is hidden or removed. */
    check_keys("0.1 + 0.2 =", "0.3", "0.1 + 0.2 =");
    check_keys("0.1 + 0.2 - 0.3 =", "0", NULL);
    check_keys("1.1 * 1.1 =", "1.21", NULL);
    check_keys("0.7 + 0.1 =", "0.8", NULL);
    check_keys("3 * 1.1 =", "3.3", NULL);
    check_keys("4.35 * 100 =", "435", NULL);
    check_keys("0.07 * 100 =", "7", NULL);
    check_keys("1.15 * 100 =", "115", NULL);
    check_keys("0.3 - 0.1 =", "0.2", NULL);
    check_keys("1.1 + 2.2 - 3.3 =", "0", NULL);
    check_keys("10 / 3 * 3 =", "10", NULL);
    /* No negative zero, ever. */
    check_keys("0 / 5 neg =", "0", NULL);
    check_keys("1 neg * 0 =", "0", NULL);
    check_keys("0 - 0 =", "0", NULL);
    check_keys("5 + 3 = neg", "-8", "negate(8)");
    check_keys("5 + 3 = neg neg", "8", "negate(negate(8))");
    check_keys("5 + neg =", "0", "5 + negate(5) =");
    /* Big and small results. */
    check_keys("9999999999999999 + 1 =", "1e+16", NULL);
    check_keys("100000000 * 100000000 * 100000000 =", "1e+24", NULL);
    check_keys("123450000000 * 1000000000000 =", "1.2345e+23", NULL);
    check_keys("1 / 1000000 =", "0.000001", NULL);
    check_keys("1 / 700 =", "0.0014285714285714", NULL);
    check_keys("1 / 3 / 1000 =", "3.333333333333333e-4", NULL);
    check_keys("1 / 1000000 / 1000000 / 1000000 =", "1e-18", NULL);
    check_keys("1 / 1000000 / 1000000 / 1000000 * 1.2345 =", "1.2345e-18", NULL);
}

static void test_percent_and_functions(void)
{
    check_keys("200 + 5 %", "10", "200 + 10");
    check_keys("200 + 5 % =", "210", "200 + 10 =");
    check_keys("200 - 10 % =", "180", "200 " MINUS " 20 =");
    check_keys("200 * 5 % =", "10", "200 " TIMES " 0.05 =");
    check_keys("50 / 25 % =", "200", "50 " DIVIDE " 0.25 =");
    check_keys("50 %", "0", "0");
    check_keys("9 sqrt", "3", ROOT "(9)");
    check_keys("5 + 9 sqrt", "3", "5 + " ROOT "(9)");
    check_keys("5 + 9 sqrt =", "8", "5 + " ROOT "(9) =");
    check_keys("5 + sqrt", "2.23606797749979", "5 + " ROOT "(5)");
    check_keys("2 sqrt", "1.414213562373095", NULL);
    check_keys("3 sqr sqr", "81", "sqr(sqr(3))");
    check_keys("4 inv", "0.25", "1/(4)");
    check_keys("3 inv", "0.3333333333333333", "1/(3)");
    check_keys("9 sqrt 5", "5", "");
    check_keys("9 sqrt =", "3", ROOT "(9) =");
    check_keys("2 * 3 = sqrt", "2.449489742783178", ROOT "(6)");
    check_keys("16 sqrt sqrt + 1 =", "3", "2 + 1 =");
    check_keys("1.5 sqr", "2.25", "sqr(1.5)");
    check_keys("1234 sqr", "1,522,756", "sqr(1,234)");
    /* Deep nesting stays bounded (falls back to the value). */
    {
        static struct calc c;
        calc_init(&c);
        for (int i = 0; i < 200; i++)
            calc_press(&c, CALC_KEY_NEGATE);
        calc_press(&c, CALC_KEY_7);
        for (int i = 0; i < 300; i++)
            calc_press(&c, i % 2 ? CALC_KEY_SQRT : CALC_KEY_SQUARE);
        expect_true("deep nesting: expression bounded", "200 neg, 300 sqrt/sqr",
                    strlen(c.expression) < CALC_EXPRESSION_MAX);
        expect_text("deep nesting: value", "7 sqr sqrt x150", "7", c.display);
    }
}

static void test_errors(void)
{
    check_keys("5 / 0 =", "Cannot divide by zero", "5 " DIVIDE " 0 =");
    check_keys("0 / 0 =", "Result is undefined", "0 " DIVIDE " 0 =");
    check_keys("0 inv", "Cannot divide by zero", "1/(0)");
    check_keys("7 + 0 inv", "Cannot divide by zero", "7 + 1/(0)");
    check_keys("4 neg sqrt", "Invalid input", ROOT "(-4)");
    check_keys("5 / 0 +", "Cannot divide by zero", "5 " DIVIDE " 0 +");
    check_keys("10000000000 sqr sqr sqr sqr sqr", "Overflow",
               "sqr(sqr(sqr(sqr(sqr(10,000,000,000)))))");
    check_keys("10000000000 sqr sqr sqr sqr * 10000000000 sqr sqr sqr sqr =", "Overflow", NULL);
    /* In the error state only C, CE, Backspace and digits work. */
    check_keys("5 / 0 = + 3", "3", "");
    check_keys("5 / 0 = + - * / = % inv sqr sqrt neg . MS M+ M- MR",
               "Cannot divide by zero", "5 " DIVIDE " 0 =");
    check_keys("5 / 0 = C", "0", "");
    check_keys("5 / 0 = CE", "0", "");
    check_keys("5 / 0 = BS", "0", "");
    check_keys("5 / 0 = 2 + 2 =", "4", "2 + 2 =");
    check_keys("5 / 0 = = 1", "1", "");
    /* The repeat operation doesn't survive an error. */
    check_keys("5 / 0 = C 3 =", "3", "3 =");

    static struct calc c;
    calc_init(&c);
    type_keys(&c, "1 / 0 =");
    expect_true("error: + disabled", "1 / 0 =", !calc_key_enabled(&c, CALC_KEY_ADD));
    expect_true("error: MS disabled", "1 / 0 =", !calc_key_enabled(&c, CALC_KEY_MEMORY_STORE));
    expect_true("error: digits enabled", "1 / 0 =", calc_key_enabled(&c, CALC_KEY_5));
    expect_true("error: CE enabled", "1 / 0 =", calc_key_enabled(&c, CALC_KEY_CLEAR_ENTRY));
    char copied[64];
    expect_true("error: copy gives nothing", "1 / 0 =", calc_copy(&c, copied, sizeof copied) == 0);
}

static void test_clearing(void)
{
    check_keys("5 + 3 CE", "0", "5 +");
    check_keys("5 + 3 CE 2 =", "7", "5 + 2 =");
    check_keys("5 * CE =", "0", "5 " TIMES " 0 =");
    check_keys("5 + 3 C", "0", "");
    check_keys("5 + 3 C =", "0", "0 =");
    check_keys("5 + 3 = CE", "0", "");
    check_keys("5 + 3 = CE =", "0", "0 =");
    check_keys("5 + 9 sqrt CE", "0", "5 +");
    /* Backspace edits only what is being typed. */
    check_keys("123 BS", "12", "");
    check_keys("123 BS 4", "124", "");
    check_keys("1 BS", "0", "");
    check_keys("BS", "0", "");
    check_keys("BS BS 7", "7", "");
    check_keys("1.5 BS", "1.", "");
    check_keys("1.5 BS BS", "1", "");
    check_keys("5 neg BS", "0", "");
    check_keys("0.5 neg BS", "0.", "");
    check_keys("12 neg BS", "-1", "");
    check_keys("5 + 3 = BS", "8", "");
    check_keys("9 sqrt BS", "3", ROOT "(9)");
    check_keys("5 + BS", "5", "5 +");
    check_keys("5 + 3 BS BS 2 =", "7", "5 + 2 =");
}

static void test_memory(void)
{
    static struct calc c;
    calc_init(&c);
    expect_true("no memory: MR disabled", "", !calc_key_enabled(&c, CALC_KEY_MEMORY_RECALL));
    expect_true("no memory: MC disabled", "", !calc_key_enabled(&c, CALC_KEY_MEMORY_CLEAR));
    type_keys(&c, "5 MS");
    expect_true("MS sets memory", "5 MS", c.has_memory);
    type_keys(&c, "C MR");
    expect_text("MR", "5 MS C MR", "5", c.display);
    type_keys(&c, "3 M+ MR");
    expect_text("M+", "3 M+ MR", "8", c.display);
    type_keys(&c, "2 M- MR");
    expect_text("M-", "2 M- MR", "6", c.display);
    type_keys(&c, "MC");
    expect_true("MC clears", "MC", !c.has_memory);
    type_keys(&c, "MR");
    expect_text("MR without memory", "MC MR", "6", c.display);

    check_keys("5 MS 3", "3", "");
    check_keys("5 MS + MR =", "10", "5 + 5 =");
    check_keys("7 M+ C MR", "7", "");
    check_keys("7 M- C MR", "-7", "");
    check_keys("0.1 M+ 0.2 M+ 0.3 M- C MR", "0", "");
    check_keys("12. MS", "12", "");
    check_keys("2 * 3 = MS 1 + MR =", "7", "1 + 6 =");
    check_keys("5 + 3 = MR", "8", "5 + 3 =");   /* no memory: MR is disabled */
    check_keys("1 / 0 = MS C MR", "0", ""); /* MS ignored during the error */
}

static void test_history(void)
{
    static struct calc c;
    calc_init(&c);
    /* C between: else "9 sqrt =" would repeat "x 4" (that is right too). */
    type_keys(&c, "5 + 3 = 2 * 4 = C 9 sqrt = 7 =");
    expect_true("history count", "3 calculations + a plain =", c.history_count == 3);
    expect_text("history newest", "", ROOT "(9) =", c.history[0].expression);
    expect_text("history oldest", "", "5 + 3 =", c.history[2].expression);
    expect_text("history result", "", "8", c.history[2].result);
    calc_recall_history(&c, 2);
    expect_text("recall display", "", "8", c.display);
    expect_text("recall expression", "", "5 + 3 =", c.expression);
    type_keys(&c, "* 2 =");
    expect_text("recall then use", "", "16", c.display);
    calc_recall_history(&c, 99);    /* out of range: nothing happens */
    calc_recall_history(&c, -1);
    expect_text("recall out of range", "", "16", c.display);
    /* calc_recall: a value and line kept elsewhere (KCalculator); not a
     * finite value: nothing changes. history_serial counts additions. */
    uint32_t serial = c.history_serial;
    calc_recall(&c, 2.5, "1 + 1.5 =");
    expect_text("recall a value", "", "2.5", c.display);
    expect_text("recall its line", "", "1 + 1.5 =", c.expression);
    calc_recall(&c, 1.0 / 0.0, "x =");
    expect_text("recall infinity: nothing", "", "2.5", c.display);
    type_keys(&c, "* 2 =");
    expect_true("history serial", "one more", c.history_serial == serial + 1);
    for (int i = 0; i < 50; i++)
        type_keys(&c, "1 + 1 =");
    expect_true("history bounded", "", c.history_count == CALC_HISTORY_MAX);
    calc_clear_history(&c);
    expect_true("history cleared", "", c.history_count == 0);
}

/* --------------------------------------------------- copy and paste -- */

static void check_paste(const char *before, const char *text, bool accepted,
                        const char *display)
{
    static struct calc c;
    calc_init(&c);
    type_keys(&c, before);
    bool ok = calc_paste(&c, text, strlen(text));
    checks++;
    if (ok != accepted)
        fail("paste accepted?", text, accepted ? "accepted" : "refused",
             ok ? "accepted" : "refused");
    expect_text("paste display", text, display, c.display);
}

static void test_clipboard(void)
{
    static struct calc c;
    char out[64];
    calc_init(&c);
    type_keys(&c, "1234.5");
    calc_copy(&c, out, sizeof out);
    expect_text("copy", "1234.5", "1234.5", out);
    calc_init(&c);
    type_keys(&c, "12.");
    calc_copy(&c, out, sizeof out);
    expect_text("copy", "12.", "12", out);
    calc_init(&c);
    type_keys(&c, "1 / 3 = neg");
    calc_copy(&c, out, sizeof out);
    expect_text("copy", "1 / 3 = neg", "-0.3333333333333333", out);

    check_paste("", "1,234.5", true, "1,234.5");
    check_paste("", "  -42  ", true, "-42");
    check_paste("", "17\r\n", true, "17");                  /* a line from Notepad */
    check_paste("", "\n3.5\n", true, "3.5");
    check_paste("", "1e3", true, "1,000");
    check_paste("", "\xE2\x88\x92" "7", true, "-7");
    check_paste("", "3.14159265358979323846", true, "3.141592653589793");
    check_paste("", "123456789012345678901234567890", true, "1.234567890123457e+29");
    check_paste("", "12,345", true, "12,345");
    check_paste("", ".5", true, "0.5");
    check_paste("", "1e400", true, "Overflow");
    check_paste("", "-0", true, "0");
    check_paste("", "1e-400", true, "0");
    check_paste("7", "abc", false, "7");
    check_paste("7", "", false, "7");
    check_paste("7", ".", false, "7");
    check_paste("7", "1e", false, "7");
    check_paste("7", "e5", false, "7");
    check_paste("7", "1,23", false, "7");
    check_paste("7", "1 2", false, "7");
    check_paste("7", "0x10", false, "7");
    check_paste("1 / 0 =", "5", true, "5");
    check_paste("1 / 0 =", "x", false, "Cannot divide by zero");

    /* A pasted number joins the calculation, and can be edited. */
    calc_init(&c);
    type_keys(&c, "2 +");
    calc_paste(&c, "0.5", 3);
    type_keys(&c, "BS 25 =");
    expect_text("paste then edit", "2 + paste(0.5) BS 25 =", "2.25", c.display);
    calc_init(&c);
    calc_paste(&c, "0.1", 3);
    type_keys(&c, "+ 0.2 =");
    expect_text("paste then add", "paste(0.1) + 0.2 =", "0.3", c.display);
}

/* --------------------------------------------------------- formatting -- */

static uint64_t bits(double v)
{
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    return u;
}

static double from_bits(uint64_t u)
{
    double v;
    memcpy(&v, &u, sizeof v);
    return v;
}

static void check_format(double v, unsigned flags, const char *expected)
{
    char out[CALC_NUMBER_MAX];
    calc_format(v, out, sizeof out, flags);
    char what[48];
    snprintf(what, sizeof what, "format 0x%lx", (unsigned long)bits(v));
    expect_text(what, expected, expected, out);
}

static void test_format(void)
{
    const unsigned G = CALC_FORMAT_GROUP;
    check_format(0.0, G, "0");
    check_format(-0.0, G, "0");
    check_format(1.0, G, "1");
    check_format(-1.0, G, "-1");
    check_format(100.0, G, "100");
    check_format(0.5, G, "0.5");
    check_format(123.456, G, "123.456");
    check_format(0.1, G, "0.1");
    check_format(0.1 + 0.2, G, "0.3");     /* 0.30000000000000004 */
    check_format(1.0 / 3.0, G, "0.3333333333333333");
    check_format(2.0 / 3.0, G, "0.6666666666666666");
    check_format(1234567.891, G, "1,234,567.891");
    check_format(1234567.891, 0, "1234567.891");
    check_format(-1234567.0, G, "-1,234,567");
    check_format(999.0, G, "999");
    check_format(1000.0, G, "1,000");
    check_format(999999999999999.0, G, "999,999,999,999,999");
    check_format(1e15, G, "1,000,000,000,000,000");
    check_format(1234567890123456.0, G, "1,234,567,890,123,456");
    check_format(12345678901234567.0, G, "1.234567890123457e+16");
    check_format(1e16, G, "1e+16");
    check_format(1e20, G, "1e+20");
    check_format(1.2345e20, G, "1.2345e+20");
    check_format(-1.2345e-20, G, "-1.2345e-20");
    check_format(0.001, G, "0.001");
    check_format(0.0001, G, "0.0001");
    check_format(1e-5, G, "0.00001");
    check_format(1.5e-15, G, "0.0000000000000015");
    check_format(1.2345e-15, G, "1.2345e-15");
    check_format(1.0 / 700.0, G, "0.0014285714285714");
    check_format(1.0 / 7000.0, G, "1.428571428571429e-4");
    check_format(0.09999999999999999, G, "0.1");          /* rounding carries */
    check_format(9.9999999999999995, G, "10");
    check_format(99999999999999.98, G, "99,999,999,999,999.98");
    check_format(1.7976931348623157e308, G, "1.797693134862316e+308");
    check_format(2.2250738585072014e-308, G, "2.225073858507201e-308");
    check_format(from_bits(1), G, "4.940656458412465e-324");     /* smallest subnormal */
    check_format(from_bits(0x7FF0000000000000ull), G, "Infinity");
    check_format(from_bits(0xFFF0000000000000ull), G, "-Infinity");
    check_format(from_bits(0x7FF8000000000000ull), G, "NaN");
    check_format(0.5e-3, G, "0.0005");
    check_format(2.5, G, "2.5");
    check_format(0.125, G, "0.125");
    /* Exactly representable, 17 digits ending in 5: an exact tie, which
     * rounds away from zero (half-even would give ...456). */
    check_format(1234567890123456.5, G, "1,234,567,890,123,457");

    /* Every integer up to 15 digits prints as itself, grouped. */
    uint64_t seed = 12345;
    for (int i = 0; i < 300; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t n = (seed >> 11) % 1000000000000000ull;
        char plain[32], grouped[48], out[CALC_NUMBER_MAX];
        snprintf(plain, sizeof plain, "%lu", (unsigned long)n);
        size_t len = strlen(plain), o = 0;
        for (size_t j = 0; j < len; j++) {
            grouped[o++] = plain[j];
            if ((len - 1 - j) > 0 && (len - 1 - j) % 3 == 0)
                grouped[o++] = ',';
        }
        grouped[o] = '\0';
        calc_format((double)n, out, sizeof out, G);
        checks++;
        if (strcmp(out, grouped) != 0) {
            fail("format integer", plain, grouped, out);
            break;
        }
    }

    /* A tiny buffer is never overrun and always terminated. */
    char small[4] = { 'x', 'x', 'x', 'x' };
    calc_format(123456.0, small, 3, G);
    expect_true("format into a small buffer", "123456", small[2] == '\0' && small[3] == 'x');
}

/* ------------------------------------------------------------- parsing -- */

static void check_parse(const char *text, double expected)
{
    double v = 12345;
    bool ok = calc_parse(text, strlen(text), &v);
    checks++;
    if (!ok || bits(v) != bits(expected)) {
        char want[40], got[40];
        snprintf(want, sizeof want, "bits 0x%lx", (unsigned long)bits(expected));
        snprintf(got, sizeof got, ok ? "bits 0x%lx" : "refused", (unsigned long)bits(v));
        fail("parse", text, want, got);
    }
}

static void check_parse_refused(const char *text)
{
    double v;
    checks++;
    if (calc_parse(text, strlen(text), &v))
        fail("parse must refuse", text, "refused", "accepted");
}

static void test_parse(void)
{
    check_parse("0", 0.0);
    check_parse("-0", -0.0);
    check_parse("1", 1.0);
    check_parse("0.1", 0.1);
    check_parse(".5", 0.5);
    check_parse("5.", 5.0);
    check_parse("  12  ", 12.0);
    check_parse("+3", 3.0);
    check_parse("1,000", 1000.0);
    check_parse("1,234,567.25", 1234567.25);
    check_parse("0.30000000000000004", 0.1 + 0.2);
    check_parse("1e23", 1e23);
    check_parse("8.98846567431158e307", 8.98846567431158e307);
    check_parse("123456789012345678901234567890", 1.2345678901234568e29);
    check_parse("2.2250738585072011e-308", 2.2250738585072011e-308);
    check_parse("2.2250738585072014e-308", 2.2250738585072014e-308);
    check_parse("4.9406564584124654e-324", from_bits(1));
    check_parse("2.4703282292062327e-324", 0.0);               /* just below half */
    check_parse("2.4703282292062328e-324", from_bits(1));      /* just above half */
    check_parse("1.7976931348623157e308", 1.7976931348623157e308);
    check_parse("1.7976931348623158e308", 1.7976931348623157e308);
    check_parse("1.7976931348623159e308", from_bits(0x7FF0000000000000ull));
    check_parse("1e400", from_bits(0x7FF0000000000000ull));
    check_parse("-1e400", from_bits(0xFFF0000000000000ull));
    check_parse("1e-400", 0.0);
    check_parse("9007199254740993", 9007199254740992.0);       /* tie: to even */
    check_parse("9007199254740995", 9007199254740996.0);
    check_parse("9007199254740993.0000000000000000000001", 9007199254740994.0);
    check_parse("0.000000000000000000000000000001", 1e-30);
    check_parse("1E+2", 100.0);
    check_parse("1000e-3", 1.0);
    check_parse("1e99999999999", from_bits(0x7FF0000000000000ull));
    check_parse("\xE2\x88\x92" "2.5", -2.5);

    check_parse_refused("");
    check_parse_refused(" ");
    check_parse_refused("+");
    check_parse_refused("-");
    check_parse_refused(".");
    check_parse_refused("1..2");
    check_parse_refused("1.2.3");
    check_parse_refused("1e");
    check_parse_refused("1e+");
    check_parse_refused("e1");
    check_parse_refused("1,2345");
    check_parse_refused(",123");
    check_parse_refused("123,");
    check_parse_refused("1,23,456");
    check_parse_refused("1 2");
    check_parse_refused("0x10");
    check_parse_refused("1.5e3x");
    check_parse_refused("--1");
    check_parse_refused("1.234,5");
    {
        static char long_text[CALC_PARSE_MAX + 2];
        memset(long_text, '1', CALC_PARSE_MAX + 1);
        long_text[CALC_PARSE_MAX + 1] = '\0';
        check_parse_refused(long_text);
    }

    /* Cross-check with the CPU: for m < 2^53 and |p| <= 22, m and 10^p are
     * exact doubles, so ONE multiply or divide - correctly rounded by the
     * hardware - gives the right answer. Our big-integer parser must
     * agree on every one. */
    static const double powers[23] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
    };
    uint64_t seed = 987654321;
    for (int i = 0; i < 2000; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t m = (seed >> 11) & ((1ull << 53) - 1);
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        int p = (int)((seed >> 33) % 45) - 22;
        char text[48];
        snprintf(text, sizeof text, "%lue%d", (unsigned long)m, p);
        double expected = p >= 0 ? (double)m * powers[p] : (double)m / powers[-p];
        double v;
        checks++;
        if (!calc_parse(text, strlen(text), &v) || bits(v) != bits(expected)) {
            fail("parse vs hardware", text, "the same double", "a different one");
            break;
        }
    }
}

static void test_maths(void)
{
    expect_true("sqrt(4)", "", calc_sqrt(4.0) == 2.0);
    expect_true("sqrt(2)", "", bits(calc_sqrt(2.0)) == bits(1.4142135623730951));
    expect_true("sqrt(0)", "", calc_sqrt(0.0) == 0.0);
    expect_true("sqrt(subnormal)", "", calc_sqrt(from_bits(1)) > 0);
    expect_true("sqrt(1e308)", "", calc_sqrt(1e308) == 1e154);
    expect_true("finite", "", calc_is_finite(1e308) && !calc_is_finite(from_bits(0x7FF0000000000000ull)) &&
                              !calc_is_finite(from_bits(0x7FF8000000000000ull)));
    expect_true("fabs", "", calc_fabs(-2.5) == 2.5 && bits(calc_fabs(-0.0)) == 0);
}

/* Random key mashing: whatever is pressed, the engine stays consistent
 * (strings terminated and bounded, never "-0", errors only as defined). */
static void test_random_keys(void)
{
    static struct calc c;
    calc_init(&c);
    uint64_t seed = 42;
    for (int i = 0; i < 20000; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        enum calc_key key = (enum calc_key)((seed >> 33) % CALC_KEY_COUNT);
        calc_press(&c, key);
        if ((seed >> 20) % 97 == 0)
            calc_paste(&c, "-1.5e300", 8);
        if ((seed >> 24) % 389 == 0)
            calc_recall_history(&c, (int)((seed >> 40) % 25));
        bool ok = strnlen(c.display, sizeof c.display) < sizeof c.display &&
                  strnlen(c.expression, sizeof c.expression) < sizeof c.expression &&
                  strcmp(c.display, "-0") != 0 && c.display[0] != '\0' &&
                  calc_is_finite(c.value) && calc_is_finite(c.left) &&
                  (!c.has_memory || calc_is_finite(c.memory));
        checks++;
        if (!ok) {
            char where[32];
            snprintf(where, sizeof where, "step %d", i);
            fail("random keys keep the engine consistent", where, "consistent", c.display);
            break;
        }
    }
}

/* --------------------------------------------------- reference pictures -- */

/* The window in three fixed states, drawn headless and hashed (golden.h;
 * PLAN.md TK1): the look kui must keep when the Calculator moves to it
 * (TK4). A changed hash is printed with the new number; the picture is
 * looked at (--golden-out) before the number here is changed. */
#define GOLDEN_CALC_STANDARD    0xe40879caa56c07ecull
#define GOLDEN_CALC_EXPRESSION  0xde08316536a41dedull
#define GOLDEN_CALC_HISTORY     0xf1ae51bac0425816ull

#define GOLDEN_CALC_HISTORY_LIGHT    0x31562c6e5e41ca68ull
#define GOLDEN_CALC_EXPRESSION_PURPLE  0xa7ae98ed6af0e844ull

/* The state the pictures are drawn in. */
static struct calc_app shown;
/* The person's choices they are drawn with (K481); NULL: the defaults. */
static const struct kui_choices *shown_choices;

static int picture_setup(kui_app *app, void *user)
{
    (void)user;
    return calc_templates(kui_app_ui(app));
}

/* The window at width x height, drawn headless through the toolkit as
 * calc runs it (kui_app_*), and hashed. */
static void picture(const char *name, int32_t width, int32_t height, uint64_t expected)
{
    struct gfx_surface s;
    checks++;
    if (gfx_surface_alloc(&s, width, height) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = &shown, .view = calc_view,
                               .update = calc_update, .setup = picture_setup };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    if (r == 0 && shown_choices != NULL)
        r = kui_app_follow(app, shown_choices, kui_system_theme(shown_choices->dark)) < 0
            ? -1 : 0;
    if (r == 0)
        r = kui_app_frame(app, width, height);
    if (r != 0) {
        printf("FAIL picture %s: the window (%d)\n", name, r);
        failures++;
    } else {
        kui_paint(kui_app_ui(app), &s, true);
        if (golden_check("calc", name, &s, expected) < 0)
            failures++;
    }
    kui_app_destroy(app);
    gfx_surface_free(&s);
}

static void press_all(const enum calc_key *keys, size_t count)
{
    for (size_t i = 0; i < count; i++)
        calc_press(&shown.calc, keys[i]);
}

static void test_pictures(void)
{
    calc_app_init(&shown, false);
    picture("standard", 336, 540, GOLDEN_CALC_STANDARD);

    static const enum calc_key entry[] = {
        CALC_KEY_1, CALC_KEY_2, CALC_KEY_5, CALC_KEY_ADD, CALC_KEY_SQRT, CALC_KEY_9,
    };
    calc_app_init(&shown, false);
    press_all(entry, sizeof entry / sizeof entry[0]);
    picture("expression", 336, 540, GOLDEN_CALC_EXPRESSION);

    /* Wide enough for the history panel, with three results in it. */
    static const enum calc_key sums[] = {
        CALC_KEY_7, CALC_KEY_MULTIPLY, CALC_KEY_6, CALC_KEY_EQUALS,
        CALC_KEY_1, CALC_KEY_DIVIDE, CALC_KEY_8, CALC_KEY_EQUALS,
        CALC_KEY_2, CALC_KEY_SUBTRACT, CALC_KEY_5, CALC_KEY_POINT, CALC_KEY_5, CALC_KEY_EQUALS,
        CALC_KEY_MEMORY_STORE,
    };
    calc_app_init(&shown, false);
    press_all(sums, sizeof sums / sizeof sums[0]);
    picture("history", 720, 540, GOLDEN_CALC_HISTORY);

    /* K481: the light palette, and another accent. */
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    shown_choices = &light;
    picture("history-light", 720, 540, GOLDEN_CALC_HISTORY_LIGHT);
    struct kui_choices purple = *kui_get_choices(NULL);
    purple.accent = 1;
    shown_choices = &purple;
    calc_app_init(&shown, false);
    press_all(entry, sizeof entry / sizeof entry[0]);
    picture("expression-purple", 336, 540, GOLDEN_CALC_EXPRESSION_PURPLE);
    shown_choices = NULL;
    calc_app_init(&shown, false);
}


/* ------------------------------------------------------- the window -- */

/* A check of the window, by its line number. */
#define CHECK(cond) do {                                                       \
        char where[32];                                                        \
        snprintf(where, sizeof where, "line %d", __LINE__);                    \
        expect_true("window", where, (cond));                                  \
    } while (0)

/* An element of the window by its keys under the root. */
static kui_id window_id(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

static kui_id key_id(int row, enum calc_key key)
{
    static const char *const path[] = { "window", "main", "calculator", "keys" };
    kui_id id = window_id(path, 4);
    return kui_child_id(kui_child_id(id, kui_key_n("row", (uint64_t)row)),
                        kui_key_n("key", key));
}

static void step(kui_app *app, uint64_t *now)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(app, &none);          /* the messages, to update */
    *now += 10;
    kui_app_tick(app, *now);
    kui_app_frame(app, 336, 540);
}

static void type_text(kui_app *app, const char *text, uint64_t *now)
{
    for (; *text != '\0'; text++) {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text, .text_len = 1 };
        kui_app_event(app, &e);
        step(app, now);
    }
}

static void key_event(kui_app *app, uint32_t key, uint32_t mods, uint64_t *now)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    kui_app_event(app, &e);
    step(app, now);
}

/* The window as calc runs it, without a screen: buttons, typing, the
 * flash of a typed key, the history, the shortcuts, disabled keys. */
static void test_window(void)
{
    calc_app_init(&shown, false);
    struct kui_app_def def = { .size = sizeof def, .state = &shown, .view = calc_view,
                               .update = calc_update, .setup = picture_setup,
                               .keys_msg = MSG_KEYS };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0);
    if (app == NULL)
        return;
    kui_ui *ui = kui_app_ui(app);
    uint64_t now = 1000;
    kui_app_tick(app, now);
    kui_app_frame(app, 336, 540);
    /* buttons: 7 + 3 = (by a person's press, as a click does) */
    CHECK(kui_act(ui, key_id(2, CALC_KEY_7), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(app, &now);
    CHECK(kui_act(ui, key_id(4, CALC_KEY_ADD), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(app, &now);
    CHECK(kui_act(ui, key_id(4, CALC_KEY_3), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(app, &now);
    CHECK(kui_act(ui, key_id(5, CALC_KEY_EQUALS), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(app, &now);
    CHECK(strcmp(shown.calc.display, "10") == 0 && shown.flash_key == -1);
    CHECK(shown.calc.history_count == 1);
    /* typing: the keys no element used come to the calculator, and the
     * typed key's button flashes until its timer */
    type_text(app, "12*2", &now);
    CHECK(shown.flash_key == CALC_KEY_2);
    key_event(app, KUI_KEY_ENTER, 0, &now);
    CHECK(strcmp(shown.calc.display, "24") == 0 && shown.flash_key == CALC_KEY_EQUALS);
    now += FLASH_MS;
    kui_app_tick(app, now);
    CHECK(shown.flash_key == -1);
    key_event(app, KUI_KEY_ESCAPE, 0, &now);
    CHECK(strcmp(shown.calc.display, "0") == 0);
    type_text(app, "9@", &now);         /* @ = √x */
    CHECK(strcmp(shown.calc.display, "3") == 0);
    key_event(app, KUI_KEY_BACKSPACE, 0, &now);
    key_event(app, KUI_KEY_F9, 0, &now);
    /* the √x and ⌫ keys are controls too (drawn, but pressed like any) */
    key_event(app, KUI_KEY_ESCAPE, 0, &now);
    type_text(app, "16", &now);
    CHECK(kui_act(ui, key_id(1, CALC_KEY_SQRT), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) == 0);
    step(app, &now);
    CHECK(strcmp(shown.calc.display, "4") == 0);
    /* an error disables the operators: they refuse to be pressed */
    key_event(app, KUI_KEY_ESCAPE, 0, &now);
    type_text(app, "1/0=", &now);
    CHECK(shown.calc.error != CALC_OK);
    CHECK(kui_act(ui, key_id(4, CALC_KEY_ADD), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == -EPERM);
    key_event(app, KUI_KEY_ESCAPE, 0, &now);
    /* shortcuts are the window's commands: Ctrl+M stores, and flashes MS */
    type_text(app, "5", &now);
    key_event(app, 'm', KUI_MOD_CTRL, &now);
    CHECK(shown.calc.has_memory && shown.flash_key == CALC_KEY_MEMORY_STORE);
    /* the history, in a wide window: an entry recalls its result; the bin
     * (and Ctrl+Shift+D) clear it */
    kui_app_frame(app, 720, 540);
    static const char *const entry[] = { "window", "main", "history", "panel" };
    kui_id panel = window_id(entry, 4);
    kui_id first = kui_child_id(kui_child_id(panel, kui_key_n("entries",
                                                             shown.history_generation)),
                                kui_key_n("entry", 0));
    CHECK(kui_act(ui, first, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
    CHECK(strcmp(shown.calc.display, shown.calc.history[0].result) == 0);
    kui_app_frame(app, 720, 540);
    CHECK(shown.calc.history_count > 0);
    struct kui_event clear = { .size = sizeof clear, .kind = KUI_EV_KEY_DOWN, .key = 'd',
                               .modifiers = KUI_MOD_CTRL | KUI_MOD_SHIFT };
    kui_app_event(app, &clear);
    CHECK(shown.calc.history_count == 0);
    /* agents see every key, with names where the label is a sign */
    char meaning[16384];
    kui_app_frame(app, 336, 540);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "name=\"Square root\"") != NULL);
    CHECK(strstr(meaning, "name=\"Backspace\"") != NULL);
    CHECK(strstr(meaning, "command id=") != NULL && strstr(meaning, "shortcut=\"Ctrl+C\"") != NULL);
    kui_app_destroy(app);
    calc_app_init(&shown, false);
}

int calc_selftest(void)
{
    failures = checks = 0;
    test_format();
    test_parse();
    test_maths();
    test_entry();
    test_arithmetic();
    test_percent_and_functions();
    test_errors();
    test_clearing();
    test_memory();
    test_history();
    test_clipboard();
    test_random_keys();
    test_pictures();
    test_window();
    if (failures == 0)
        printf("calc selftest: all %d checks passed\n", checks);
    else
        printf("calc selftest: %d of %d checks FAILED\n", failures, checks);
    return failures > 100 ? 100 : failures;
}
