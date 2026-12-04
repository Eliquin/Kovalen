/*
 * selftest.c - `terminal --selftest`: the text grid, without a window.
 *
 * Feeds the grid what the shell sends and checks what it would show -
 * the text (grid_text) and where the cursor is. Exit code: the number of
 * failed checks (0: all passed). The kernel runs it (terminal_test.c).
 */
#include "learnos.h"
#include "terminal.h"

static int failures, checks;

static void check_text(const char *what, const char *expected, const char *got)
{
    checks++;
    if (strcmp(expected, got) != 0) {
        failures++;
        printf("terminal selftest FAILED: %s\n    expected \"%s\"\n    got      \"%s\"\n",
               what, expected, got);
    }
}

static void check_int(const char *what, long expected, long got)
{
    checks++;
    if (expected != got) {
        failures++;
        printf("terminal selftest FAILED: %s: expected %ld, got %ld\n", what, expected, got);
    }
}

/* The whole screen as text. */
static const char *screen(struct grid *g)
{
    static char text[8192];
    grid_text(g, grid_top(g), 0, g->lines - 1, g->cols, text, sizeof text);
    /* Drop the empty lines at the end. */
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == '\n')
        text[--n] = '\0';
    return text;
}

static void feed(struct grid *g, const char *text)
{
    grid_feed(g, text, strlen(text));
}

static bool fresh(struct grid *g, int32_t cols, int32_t rows)
{
    grid_free(g);
    if (grid_init(g, cols, rows) < 0) {
        failures++;
        printf("terminal selftest FAILED: no memory for a grid\n");
        return false;
    }
    return true;
}

int terminal_selftest(void)
{
    struct grid g;
    memset(&g, 0, sizeof g);

    /* Plain text and new lines. */
    if (!fresh(&g, 20, 5))
        return failures;
    feed(&g, "hello\nworld");
    check_text("two lines", "hello\nworld", screen(&g));
    check_int("cursor row", 1, g.row);
    check_int("cursor col", 5, g.col);

    /* \r and \b (back and erase), as the line editor uses them. */
    feed(&g, "\rW");
    check_text("carriage return", "hello\nWorld", screen(&g));
    feed(&g, "\b");
    check_text("backspace erases", "hello\n orld", screen(&g));
    check_int("backspace col", 0, g.col);
    feed(&g, "\b");
    check_int("backspace at the start goes up: row", 0, g.row);
    check_int("backspace at the start goes up: col", 19, g.col);

    /* Escape codes: left (wrapping to the line above), erase line. */
    if (!fresh(&g, 10, 4))
        return failures;
    feed(&g, "abcdefghijKL");          /* 10 columns: wraps after j */
    check_int("wrapped row", 1, g.row);
    check_int("wrapped col", 2, g.col);
    feed(&g, "\x1b[3D");
    check_int("left wraps up: row", 0, g.row);
    check_int("left wraps up: col", 9, g.col);
    feed(&g, "\x1b[K");
    /* (Still one wrapped line: the blank is copied too.) */
    check_text("erase to end of line", "abcdefghi KL", screen(&g));

    /* A wrapped line copies as one. */
    if (!fresh(&g, 4, 4))
        return failures;
    feed(&g, "abcdef\nxy");
    check_text("wrapped line copies whole", "abcdef\nxy", screen(&g));

    /* Colours. */
    if (!fresh(&g, 20, 4))
        return failures;
    feed(&g, "\x1b[92mA\x1b[0mB\x1b[91;1mC");
    check_int("bright green", 10, grid_line(&g, grid_top(&g))[0].fg);
    check_int("reset", GRID_DEFAULT, grid_line(&g, grid_top(&g))[1].fg);
    check_int("last of several", 9, grid_line(&g, grid_top(&g))[2].fg);
    check_text("colour codes don't show", "ABC", screen(&g));

    /* Cursor position, save / restore, erase screen. */
    feed(&g, "\x1b[3;5HX\x1b[s\x1b[1;1HY\x1b[uZ");
    check_text("positioning", "YBC\n\n    XZ", screen(&g));
    feed(&g, "\x1b[2J");
    check_text("erase screen", "", screen(&g));

    /* UTF-8, also split over two feeds; a broken sequence shows U+FFFD. */
    if (!fresh(&g, 20, 3))
        return failures;
    feed(&g, "caf\xc3");
    feed(&g, "\xa9 \xe2\x82\xac");
    check_text("utf-8", "caf\xc3\xa9 \xe2\x82\xac", screen(&g));
    feed(&g, " \xc3x");
    check_text("broken utf-8", "caf\xc3\xa9 \xe2\x82\xac \xef\xbf\xbdx", screen(&g));
    feed(&g, "\x1b[5ZQ");               /* unknown code: swallowed */
    check_text("unknown escape", "caf\xc3\xa9 \xe2\x82\xac \xef\xbf\xbdxQ", screen(&g));

    /* Scrolling into the history; \f keeps the old screen there. */
    if (!fresh(&g, 10, 3))
        return failures;
    feed(&g, "1\n2\n3\n4\n5");
    check_text("scrolled", "3\n4\n5", screen(&g));
    check_int("history", 2, (long)(grid_top(&g) - grid_oldest(&g)));
    feed(&g, "\f");
    check_text("cleared", "", screen(&g));
    char old[64];
    grid_text(&g, grid_oldest(&g), 0, grid_oldest(&g) + 4, 10, old, sizeof old);
    check_text("old screen in the history", "1\n2\n3\n4\n5", old);

    /* Tabs. */
    if (!fresh(&g, 20, 2))
        return failures;
    feed(&g, "a\tb");
    check_int("tab stop", 9, g.col);

    /* Resizing: smaller keeps the cursor's line in view, larger adds
     * room; the cursor stays on its line. */
    if (!fresh(&g, 10, 6))
        return failures;
    feed(&g, "a\nb\nc");
    grid_resize(&g, 10, 2);
    check_text("smaller", "b\nc", screen(&g));
    check_int("smaller: cursor row", 1, g.row);
    grid_resize(&g, 10, 6);
    check_int("larger: cursor row", 2, g.row);
    check_text("larger", "a\nb\nc", screen(&g));
    grid_resize(&g, 3, 6);
    check_int("narrower: cursor col", 1, g.col);

    /* The history is a ring: very long output keeps the newest lines. */
    if (!fresh(&g, 10, 3))
        return failures;
    for (int i = 0; i < GRID_HISTORY + 50; i++)
        feed(&g, "line\n");
    check_int("history is bounded", GRID_HISTORY - 3,
              (long)(grid_top(&g) - grid_oldest(&g)));

    grid_free(&g);
    if (failures == 0)
        printf("terminal selftest: all %d checks passed\n", checks);
    else
        printf("terminal selftest: %d of %d checks FAILED\n", failures, checks);
    return failures;
}
