/*
 * selftest.c - `terminal --selftest`: the Terminal's models, without a
 * window or a shell.
 *
 *   the grid      feed it what the shell sends, check what it would show
 *                 (grid_text), where the cursor is, titles, the bell,
 *                 "Clear", a changed scrollback length
 *   selecting     words and lines (double / triple click), dragging
 *   find          matches, also over a wrapped line, case, next/previous
 *   tabs          adding, closing, which one is active, labels
 *   schemes       every scheme's text and bright colours readable
 *   preferences   parsing terminal.conf's words and numbers
 *
 * Exit code: the number of failed checks (0: all passed). The kernel runs
 * it (src/proc/terminal_test.c).
 */
#include "kovalen.h"
#include "settings.h"
#include "terminal.h"
#include "app.h"
#include "golden.h"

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

static void check(const char *what, bool ok)
{
    check_int(what, 1, ok ? 1 : 0);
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

/* The text between two places. */
static const char *between(struct grid *g, struct grid_pos a, struct grid_pos b)
{
    static char text[1024];
    grid_text(g, a.line, a.col, b.line, b.col, text, sizeof text);
    return text;
}

static void feed(struct grid *g, const char *text)
{
    grid_feed(g, text, strlen(text));
}

static bool fresh(struct grid *g, int32_t cols, int32_t rows)
{
    grid_free(g);
    if (grid_init(g, cols, rows, GRID_HISTORY_MIN) < 0) {
        failures++;
        printf("terminal selftest FAILED: no memory for a grid\n");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ grid -- */

static void test_grid(struct grid *g)
{
    /* Plain text and new lines. */
    if (!fresh(g, 20, 5))
        return;
    feed(g, "hello\nworld");
    check_text("two lines", "hello\nworld", screen(g));
    check_int("cursor row", 1, g->row);
    check_int("cursor col", 5, g->col);

    /* \r and \b (back and erase), as the line editor uses them. */
    feed(g, "\rW");
    check_text("carriage return", "hello\nWorld", screen(g));
    feed(g, "\b");
    check_text("backspace erases", "hello\n orld", screen(g));
    check_int("backspace col", 0, g->col);
    feed(g, "\b");
    check_int("backspace at the start goes up: row", 0, g->row);
    check_int("backspace at the start goes up: col", 19, g->col);

    /* Escape codes: left (wrapping to the line above), erase line. */
    if (!fresh(g, 10, 4))
        return;
    feed(g, "abcdefghijKL");            /* 10 columns: wraps after j */
    check_int("wrapped row", 1, g->row);
    check_int("wrapped col", 2, g->col);
    feed(g, "\x1b[3D");
    check_int("left wraps up: row", 0, g->row);
    check_int("left wraps up: col", 9, g->col);
    feed(g, "\x1b[K");
    /* (Still one wrapped line: the blank is copied too.) */
    check_text("erase to end of line", "abcdefghi KL", screen(g));

    /* A wrapped line copies as one. */
    if (!fresh(g, 4, 4))
        return;
    feed(g, "abcdef\nxy");
    check_text("wrapped line copies whole", "abcdef\nxy", screen(g));

    /* Colours. */
    if (!fresh(g, 20, 4))
        return;
    feed(g, "\x1b[92mA\x1b[0mB\x1b[91;1mC");
    check_int("bright green", 10, grid_line(g, grid_top(g))[0].fg);
    check_int("reset", GRID_DEFAULT, grid_line(g, grid_top(g))[1].fg);
    check_int("last of several", 9, grid_line(g, grid_top(g))[2].fg);
    check_text("colour codes don't show", "ABC", screen(g));

    /* Cursor position, save / restore, erase screen. */
    feed(g, "\x1b[3;5HX\x1b[s\x1b[1;1HY\x1b[uZ");
    check_text("positioning", "YBC\n\n    XZ", screen(g));
    feed(g, "\x1b[2J");
    check_text("erase screen", "", screen(g));

    /* UTF-8, also split over two feeds; a broken sequence shows U+FFFD. */
    if (!fresh(g, 20, 3))
        return;
    feed(g, "caf\xc3");
    feed(g, "\xa9 \xe2\x82\xac");
    check_text("utf-8", "caf\xc3\xa9 \xe2\x82\xac", screen(g));
    feed(g, " \xc3x");
    check_text("broken utf-8", "caf\xc3\xa9 \xe2\x82\xac \xef\xbf\xbdx", screen(g));
    feed(g, "\x1b[5ZQ");                /* unknown code: swallowed */
    check_text("unknown escape", "caf\xc3\xa9 \xe2\x82\xac \xef\xbf\xbdxQ", screen(g));

    /* Scrolling into the history; \f keeps the old screen there. */
    if (!fresh(g, 10, 3))
        return;
    feed(g, "1\n2\n3\n4\n5");
    check_text("scrolled", "3\n4\n5", screen(g));
    check_int("history", 2, (long)(grid_top(g) - grid_oldest(g)));
    feed(g, "\f");
    check_text("cleared", "", screen(g));
    char old[64];
    grid_text(g, grid_oldest(g), 0, grid_oldest(g) + 4, 10, old, sizeof old);
    check_text("old screen in the history", "1\n2\n3\n4\n5", old);

    /* Tabs. */
    if (!fresh(g, 20, 2))
        return;
    feed(g, "a\tb");
    check_int("tab stop", 9, g->col);

    /* Resizing: smaller keeps the cursor's line in view, larger adds
     * room; the cursor stays on its line. */
    if (!fresh(g, 10, 6))
        return;
    feed(g, "a\nb\nc");
    grid_resize(g, 10, 2);
    check_text("smaller", "b\nc", screen(g));
    check_int("smaller: cursor row", 1, g->row);
    grid_resize(g, 10, 6);
    check_int("larger: cursor row", 2, g->row);
    check_text("larger", "a\nb\nc", screen(g));
    grid_resize(g, 3, 6);
    check_int("narrower: cursor col", 1, g->col);

    /* The history is a ring: very long output keeps the newest lines. */
    if (!fresh(g, 10, 3))
        return;
    for (unsigned i = 0; i < g->history + 50; i++)
        feed(g, "line\n");
    check_int("history is bounded", (long)g->history - 3, (long)(grid_top(g) - grid_oldest(g)));
}

/* Titles, the folder, the bell, Clear, the scrollback length. */
static void test_grid_extras(struct grid *g)
{
    if (!fresh(g, 30, 4))
        return;
    feed(g, "a\x1b]0;my title\x07" "b");
    check_text("ESC ] 0 sets the title", "my title", g->title);
    check_text("... and doesn't show", "ab", screen(g));
    feed(g, "\x1b]2;other\x1b\\c");
    check_text("ESC ] 2, ended by ESC \\", "other", g->title);
    feed(g, "\x1b]7;file://kovalen/disk/my%20docs\x07");
    check_text("ESC ] 7 gives the folder", "/disk/my docs", g->cwd);
    feed(g, "\x1b]7;/plain/path\x07");
    check_text("... also a plain path", "/plain/path", g->cwd);
    uint64_t changes = g->title_changes;
    feed(g, "\x1b]0;split ");
    feed(g, "in two\x07");
    check_text("a title over two feeds", "split in two", g->title);
    check_int("title changes counted", (long)changes + 1, (long)g->title_changes);
    feed(g, "\x1b]0;bad\x01title\x07");
    check_text("control bytes in a title become spaces", "bad title", g->title);
    feed(g, "\x1b]99;unknown\x07" "d");
    check_text("unknown ESC ] codes are swallowed", "abcd", screen(g));
    uint64_t bells = g->bells;
    feed(g, "\a\a");
    check_int("the bell is counted", (long)bells + 2, (long)g->bells);
    check_text("... and doesn't show", "abcd", screen(g));

    /* Audit 17 L6: strictly RFC 3629 - an overlong form, a surrogate or
     * past U+10FFFF is U+FFFD, so Copy never hands on invalid UTF-8. */
    if (!fresh(g, 30, 4))
        return;
    feed(g, "a\xED\xA0\x80" "b\xE0\x80\xAF" "c\xF4\x90\x80\x80" "d\xC3\xA9\xF0\x9F\x98\x80");
    check_int("a surrogate is U+FFFD", 0xFFFD, (long)grid_line(g, grid_top(g))[1].ch);
    check_int("an overlong '/' is U+FFFD", 0xFFFD, (long)grid_line(g, grid_top(g))[3].ch);
    check_int("past U+10FFFF is U+FFFD", 0xFFFD, (long)grid_line(g, grid_top(g))[5].ch);
    check_int("a real 2-byte character stays", 0xE9, (long)grid_line(g, grid_top(g))[7].ch);
    check_int("a real 4-byte character stays", 0x1F600, (long)grid_line(g, grid_top(g))[8].ch);
    check_text("... and copies as valid UTF-8",
               "a\xEF\xBF\xBD" "b\xEF\xBF\xBD" "c\xEF\xBF\xBD" "d\xC3\xA9\xF0\x9F\x98\x80",
               screen(g));

    /* Clear keeps only the cursor's line, at the top. */
    if (!fresh(g, 10, 4))
        return;
    feed(g, "1\n2\n3\n4\n5\n$ typed");
    grid_clear(g);
    check_text("clear keeps the prompt line", "$ typed", screen(g));
    check_int("clear: nothing to scroll back to", 0, (long)(grid_top(g) - grid_oldest(g)));
    check_int("clear: cursor row", 0, g->row);
    check_int("clear: cursor col", 7, g->col);
    /* ... also when that line wrapped. */
    feed(g, "abcdefgh");                /* "$ typedabc|defgh" */
    grid_clear(g);
    check_text("clear keeps a wrapped prompt line", "$ typedabcdefgh", screen(g));
    check_int("clear: wrapped cursor row", 1, g->row);

    /* Audit 17 L5 (the fuzzer found it): a taller window after Clear
     * showed the forgotten lines again - and after a history change, memory
     * the new ring never had written. Both are blank now. */
    grid_resize(g, 10, 10);
    const char *shown = screen(g);
    while (*shown == '\n')
        shown++;
    check_text("a taller screen after clear shows nothing forgotten", "$ typedabcdefgh", shown);
    check_int("... and its prompt line stays the cursor's", 7, (long)g->row);
    if (!fresh(g, 10, 4))
        return;
    feed(g, "secret1\nsecret2\n$ ");
    grid_clear(g);
    check_int("a new history size", 0, grid_set_history(g, GRID_HISTORY_MIN * 2));
    grid_resize(g, 10, 30);
    bool blank = true;
    for (uint64_t line = grid_top(g); line + 1 < g->lines; line++)
        for (int32_t x = 0; x < GRID_MAX_COLS; x++)
            if (line != grid_top(g) + (uint64_t)g->row && grid_line(g, line)[x].ch != ' ')
                blank = false;
    check("a taller screen after a new history size is blank, never unwritten memory", blank);

    /* A different scrollback length keeps the newest lines. */
    if (!fresh(g, 10, 3))
        return;
    for (int i = 0; i < 700; i++) {
        char line[16];
        snprintf(line, sizeof line, "%d\n", i);
        feed(g, line);
    }
    check_int("set history", 0, grid_set_history(g, 1000));
    check_int("longer: the lines kept", 500 - 3, (long)(grid_top(g) - grid_oldest(g)));
    char text[16];
    grid_text(g, grid_oldest(g), 0, grid_oldest(g), 10, text, sizeof text);
    check_text("longer: the oldest kept", "201", text);
    check_text("longer: the screen", "698\n699", screen(g));
    check_int("shorter", 0, grid_set_history(g, 100));     /* (at least the minimum) */
    check_int("shorter: the minimum", GRID_HISTORY_MIN, (long)g->history);
    for (int i = 0; i < 600; i++)
        feed(g, "x\n");
    check_int("after more output", GRID_HISTORY_MIN - 3, (long)(grid_top(g) - grid_oldest(g)));
}

/* ------------------------------------------------------- selecting -- */

static void test_selecting(struct grid *g)
{
    if (!fresh(g, 20, 4))
        return;
    feed(g, "ls /disk/my_docs; echo hi\n");
    uint64_t line = grid_top(g);
    struct grid_pos from, to;
    grid_word_at(g, (struct grid_pos){ line, 6 }, &from, &to);
    check_text("double-click a path", "/disk/my_docs", between(g, from, to));
    grid_word_at(g, (struct grid_pos){ line, 16 }, &from, &to);
    check_text("a ';' is a word of its own", ";", between(g, from, to));
    grid_word_at(g, (struct grid_pos){ line, 0 }, &from, &to);
    check_text("the first word", "ls", between(g, from, to));
    /* Wrapped: the line was 25 characters on a 20-column grid. */
    grid_word_at(g, (struct grid_pos){ line + 1, 1 }, &from, &to);
    check_text("a word over a wrap", "echo", between(g, from, to));
    grid_line_at(g, line + 1, &from, &to);
    check_text("triple-click the whole wrapped line", "ls /disk/my_docs; echo hi",
               between(g, from, to));

    /* Selecting by words, dragging forwards and backwards. */
    struct tab *t = calloc(1, sizeof *t);
    if (t == NULL || grid_init(&t->grid, 40, 3, GRID_HISTORY_MIN) < 0) {
        free(t);
        check("no memory for a tab", false);
        return;
    }
    feed(&t->grid, "one two three four");
    uint64_t l = grid_top(&t->grid);
    tab_select_start(t, (struct grid_pos){ l, 5 }, SELECT_WORDS);
    check("double-click selects at once", t->selected);
    check_text("the word", "two", between(&t->grid, t->anchor, t->end));
    tab_select_to(t, (struct grid_pos){ l, 15 });
    struct grid_pos a, b;
    tab_selection(t, &a, &b);
    check_text("drag on by words", "two three four", between(&t->grid, a, b));
    tab_select_to(t, (struct grid_pos){ l, 1 });
    tab_selection(t, &a, &b);
    check_text("drag back by words", "one two", between(&t->grid, a, b));
    tab_select_start(t, (struct grid_pos){ l, 2 }, SELECT_CHARS);
    check("a click alone selects nothing", !t->selected);
    tab_select_to(t, (struct grid_pos){ l, 6 });
    tab_selection(t, &a, &b);
    check_text("drag by characters", "e tw", between(&t->grid, a, b));
    tab_select_all(t);
    tab_selection(t, &a, &b);
    check_text("select all", "one two three four", between(&t->grid, a, b));
    grid_free(&t->grid);
    free(t);
}

/* ------------------------------------------------------------ find -- */

static void test_find(struct grid *g)
{
    if (!fresh(g, 10, 4))
        return;
    feed(g, "cat dog\nCat\nconcatenate\n");     /* "concatenat|e" wraps */
    struct finder f;
    finder_init(&f);
    strlcpy(f.query, "cat", sizeof f.query);
    check_int("find runs", 0, finder_run(&f, g));
    check_int("three without case", 3, (long)f.count);
    f.match_case = true;
    finder_run(&f, g);
    check_int("two with case", 2, (long)f.count);
    uint64_t top = grid_oldest(g);
    check_int("a match's cell", 1, finder_cell(&f, top, 1, g->cols));
    check_int("not a match", 0, finder_cell(&f, top, 5, g->cols));

    /* Across the wrap. */
    strlcpy(f.query, "tenate", sizeof f.query);
    f.searched = false;
    finder_run(&f, g);
    check_int("found over a wrapped line", 1, (long)f.count);
    check_int("its last cell is on the next row", 1, finder_cell(&f, top + 3, 0, g->cols));

    /* Next / previous, and the current one. */
    f.match_case = false;
    strlcpy(f.query, "cat", sizeof f.query);
    finder_run(&f, g);
    finder_pick_near(&f, top + 3, g->cols);
    check_int("picked the last one above", 2, f.current);
    check_int("the current one shows as such", 2, finder_cell(&f, top + 2, 4, g->cols));
    finder_step(&f, 1);
    check_int("next wraps around", 0, f.current);
    finder_step(&f, -1);
    check_int("previous wraps back", 2, f.current);
    check_int("its line", (long)(top + 2), (long)finder_current_line(&f, g->cols));
    /* More output: the same match stays current. */
    feed(g, "more cat\n");
    check("stale after output", finder_stale(&f, g));
    finder_run(&f, g);
    check_int("four now", 4, (long)f.count);
    check_int("still the same one", 2, f.current);
    /* UTF-8 and Latin-1 case. */
    feed(g, "\xc3\x89t\xc3\xa9\n");                 /* Été */
    strlcpy(f.query, "\xc3\xa9t\xc3\xa9", sizeof f.query);   /* été */
    finder_run(&f, g);
    check_int("accented, without case", 1, (long)f.count);
    strlcpy(f.query, "", sizeof f.query);
    finder_run(&f, g);
    check_int("an empty query finds nothing", 0, (long)f.count);
    finder_free(&f);
}

/* ------------------------------------------------------------ tabs -- */

static void test_tabs(void)
{
    struct tab_list l = { .count = 0, .active = -1 };
    static struct tab tabs[TABS_MAX + 1];
    memset(tabs, 0, sizeof tabs);
    check("add the first", tabs_add(&l, &tabs[0]));
    check("add a second", tabs_add(&l, &tabs[1]));
    check_int("the new one is active", 1, l.active);
    tabs_activate(&l, 0);
    tabs_add(&l, &tabs[2]);
    check("added right after the active one", l.tabs[1] == &tabs[2] && l.tabs[2] == &tabs[1]);
    check_int("... and active", 1, l.active);
    tabs_cycle(&l, 1);
    check_int("next", 2, l.active);
    tabs_cycle(&l, 1);
    check_int("next wraps", 0, l.active);
    tabs_cycle(&l, -1);
    check_int("previous wraps", 2, l.active);
    /* Closing the active one: its right neighbour (or the last). */
    tabs_activate(&l, 1);
    check("remove gives the tab", tabs_remove(&l, 1) == &tabs[2]);
    check_int("count", 2, l.count);
    check_int("the right neighbour is active", 1, l.active);
    tabs_remove(&l, 1);
    check_int("the last one closed: the one left", 0, l.active);
    tabs_add(&l, &tabs[3]);
    tabs_activate(&l, 1);
    tabs_remove(&l, 0);
    check_int("one before the active closed: same tab active", 0, l.active);
    check("... which is the same tab", l.tabs[0] == &tabs[3]);
    check("a bad index", tabs_remove(&l, 5) == NULL);
    tabs_remove(&l, 0);
    check_int("none left", -1, l.active);
    for (int i = 0; i < TABS_MAX; i++)
        tabs_add(&l, &tabs[i]);
    check("full", !tabs_add(&l, &tabs[TABS_MAX]));

    /* Labels. */
    char label[64];
    struct tab *t = &tabs[0];
    memset(t, 0, sizeof *t);
    tab_label(t, label, sizeof label);
    check_text("no title yet", "Terminal", label);
    strlcpy(t->grid.cwd, "/disk/docs", sizeof t->grid.cwd);
    tab_label(t, label, sizeof label);
    check_text("the folder's name", "docs", label);
    strlcpy(t->grid.title, "/", sizeof t->grid.title);
    tab_label(t, label, sizeof label);
    check_text("the root", "/", label);
    strlcpy(t->grid.title, "/disk/", sizeof t->grid.title);
    tab_label(t, label, sizeof label);
    check_text("a trailing slash", "disk", label);
    strlcpy(t->grid.title, "greet", sizeof t->grid.title);
    tab_label(t, label, sizeof label);
    check_text("a program's title", "greet", label);
    /* Audit 17 L2: a program's title is hostile - no C1 or bidi controls,
     * no invalid UTF-8, never a character cut at the end. */
    strlcpy(t->grid.title,
            "a\xC2\x9B" "b\xE2\x80\xAE" "c\xE2\x81\xA6" "d\xED\xA0\x80" "e\xFF" "\xD8\x9C" "f",
            sizeof t->grid.title);
    tab_label(t, label, sizeof label);
    check_text("controls and bad bytes leave a title", "abcdef", label);
    char small[6];
    strlcpy(t->grid.title, "abcd\xC3\xA9", sizeof t->grid.title);   /* 6 bytes */
    tab_label(t, small, sizeof small);
    check_text("a title cut on a character's boundary", "abcd", small);
    strlcpy(t->grid.title, "/disk/\xE2\x80\xAE" "evil", sizeof t->grid.title);
    tab_label(t, label, sizeof label);
    check_text("a folder's name cleaned too", "evil", label);
}

/* ------------------------------------------------------------- paste -- */

/* Audit 17 F3: pasted text is hostile. */
static void test_paste(void)
{
    char text[256];
    size_t n;
    strlcpy(text, "echo a\x1b[2J\x03\x04\x15\x1a\x7f b\tc", sizeof text);
    n = paste_clean(text, strlen(text));
    text[n] = '\0';
    check_text("control characters leave a paste (tab stays)", "echo a[2J b\tc", text);
    strlcpy(text, "one\r\ntwo\rthree\n", sizeof text);
    n = paste_clean(text, strlen(text));
    text[n] = '\0';
    check_text("Windows and old Mac line ends become \\n", "one\ntwo\nthree\n", text);
    check_int("three lines", 3, (long)paste_lines(text, n));
    check("several lines ask", paste_should_ask(text, n));
    strlcpy(text, "ls -l\r\n", sizeof text);
    n = paste_clean(text, strlen(text));
    text[n] = '\0';
    check_text("one line loses its Enter", "ls -l", text);
    check("one short line doesn't ask", !paste_should_ask(text, n));
    check_int("one line", 1, (long)paste_lines(text, n));
    /* C1, bidi controls and invalid UTF-8 go; real characters stay. */
    strlcpy(text, "x\xC2\x9B" "y\xE2\x80\xAE" "z\xE2\x81\xA9" "\xC0\xAF" "\xED\xA0\x80"
                  "\xF4\x90\x80\x80" "\xE2\x82" "q\xE2\x80\x8E\xE2\x80\x8F\xD8\x9C"
                  "\xC3\xA9\xF0\x9F\x98\x80\xE2\x82",
            sizeof text);
    n = paste_clean(text, strlen(text));
    text[n] = '\0';
    check_text("C1, bidi and bad UTF-8 leave a paste", "xyzq\xC3\xA9\xF0\x9F\x98\x80", text);
    /* The hidden second command: asked about. */
    strlcpy(text, "echo safe\nrm -r ~/x\n", sizeof text);
    n = paste_clean(text, strlen(text));
    check("a hidden second line asks", paste_should_ask(text, n));
    /* Large text asks even on one line. */
    static char big[PASTE_LARGE + 2];
    memset(big, 'a', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    n = paste_clean(big, strlen(big));
    check_int("a long line is kept whole", PASTE_LARGE + 1, (long)n);
    check("more than PASTE_LARGE asks", paste_should_ask(big, n));
    check("PASTE_LARGE itself doesn't", !paste_should_ask(big, PASTE_LARGE));
    strlcpy(text, "\x1b\x07\r\n", sizeof text);
    check_int("only controls: nothing left", 0, (long)paste_clean(text, strlen(text)));
    /* The question's preview: the first lines, cut on a character. */
    static char lines[2048];
    lines[0] = '\0';
    for (int i = 0; i < 6; i++) {
        char line[96];
        snprintf(line, sizeof line, "line %d\n", i);
        size_t have = strlen(lines);
        snprintf(lines + have, sizeof lines - have, "%s", line);
    }
    char preview[PASTE_PREVIEW_LINES * (PASTE_PREVIEW_COLUMNS + 4) + 1];
    paste_preview(lines, strlen(lines), preview, sizeof preview);
    check_text("the preview: the first four lines", "line 0\nline 1\nline 2\nline 3", preview);
    memset(lines, 'b', PASTE_PREVIEW_COLUMNS - 1);
    memcpy(lines + PASTE_PREVIEW_COLUMNS - 1, "\xC3\xA9zz", 5);   /* é across the cut */
    paste_preview(lines, PASTE_PREVIEW_COLUMNS + 3, preview, sizeof preview);
    check_int("a long line cut before a character it would split",
              PASTE_PREVIEW_COLUMNS - 1 + 3, (long)strlen(preview));
    check("... with \"...\"", strcmp(preview + PASTE_PREVIEW_COLUMNS - 1, "...") == 0);
    /* Audit 17 review L-5 (K1697): a paste stopped inside a character
     * sends the rest of that character first, never a lone lead byte. */
    static const char mixed[] = "a\xC3\xA9\xF0\x9F\x98\x80z";
    size_t ml = sizeof mixed - 1;
    check_int("at the start: nothing to finish", 0, (long)paste_char_tail(mixed, ml, 0));
    check_int("after a: a boundary", 0, (long)paste_char_tail(mixed, ml, 1));
    check_int("inside \u00e9: its last byte", 1, (long)paste_char_tail(mixed, ml, 2));
    check_int("after \u00e9: a boundary", 0, (long)paste_char_tail(mixed, ml, 3));
    check_int("after the emoji's lead byte: three", 3, (long)paste_char_tail(mixed, ml, 4));
    check_int("after two of its bytes: two", 2, (long)paste_char_tail(mixed, ml, 5));
    check_int("one byte left of it", 1, (long)paste_char_tail(mixed, ml, 6));
    check_int("at the end: nothing", 0, (long)paste_char_tail(mixed, ml, ml));
    check_int("a text cut short stops at its end", 1, (long)paste_char_tail(mixed, 3, 2));
    struct prefs p;
    prefs_defaults(&p);
    check("the paste question is on by default", p.paste_warning);
}

/* --------------------------------------------- schemes, preferences -- */

static void test_schemes_and_prefs(void)
{
    for (int i = 0; i < SCHEME_COUNT; i++) {
        const struct scheme *s = &schemes[i];
        char what[96];
        snprintf(what, sizeof what, "%s: the text is readable", s->name);
        check(what, scheme_contrast(s->foreground, s->background) >= 450);
        /* The prompt's colours (bright green, red, white) and the other
         * bright ones: at least 3:1. */
        for (int c = 9; c < 16; c++) {
            snprintf(what, sizeof what, "%s: bright colour %d is readable", s->name, c);
            check(what, scheme_contrast(s->colors[c], s->background) >= 300);
        }
        snprintf(what, sizeof what, "%s: selected text is readable", s->name);
        check(what, scheme_contrast(s->foreground, s->selection) >= 300);
        snprintf(what, sizeof what, "%s: found text is readable", s->name);
        check(what, scheme_contrast(s->foreground, s->match) >= 300);
        snprintf(what, sizeof what, "%s: the current match is readable", s->name);
        check(what, scheme_contrast(s->background, s->match_current) >= 300);
        check("found by its id", scheme_find(s->id) == s);
    }
    check("an unknown scheme gives the first", scheme_find("nope") == &schemes[0]);
    check_int("black on white", 2100, (long)scheme_contrast(0x000000, 0xFFFFFF));

    struct prefs p;
    prefs_defaults(&p);
    check_text("default scheme", "pantheon", p.scheme);
    enum cursor_shape shape = CURSOR_BLOCK;
    check("parse bar", prefs_parse_cursor("bar", &shape) && shape == CURSOR_BAR);
    check("parse nonsense", !prefs_parse_cursor("round", &shape) && shape == CURSOR_BAR);
    enum right_click rc = RIGHT_CLICK_MENU;
    check("parse copy-paste",
          prefs_parse_right_click("copy-paste", &rc) && rc == RIGHT_CLICK_COPY_PASTE);
    check_text("cursor names", "underline", prefs_cursor_name(CURSOR_UNDERLINE));
    check_int("scrollback rounds down", 2000, prefs_nearest_scrollback(4999));
    check_int("scrollback at least the smallest", 1000, prefs_nearest_scrollback(3));
    check_int("scrollback at most the largest", 10000, prefs_nearest_scrollback(99999));
    check_int("font 15 -> 14", 14, prefs_nearest_font(15));
    check_int("font 40 -> 16", 16, prefs_nearest_font(40));

    /* Through the settings library: values set in memory (never saved:
     * this domain has no file). */
    struct settings *s = settings_open("terminal-selftest");
    check("settings open", s != NULL);
    settings_set_string(s, "appearance", "scheme", "solarized-dark");
    settings_set_int(s, "appearance", "font_size", 14);
    settings_set_string(s, "appearance", "cursor", "underline");
    settings_set_int(s, "behavior", "scrollback", 5000);
    settings_set_string(s, "behavior", "right_click", "sideways");    /* bad */
    settings_set_bool(s, "behavior", "copy_on_select", true);
    settings_set_int(s, "window", "width", 50);                       /* too small */
    prefs_load(&p, s);
    check_text("loaded scheme", "solarized-dark", p.scheme);
    check_int("loaded font", 14, p.font_size);
    check_int("loaded cursor", CURSOR_UNDERLINE, p.cursor);
    check_int("loaded scrollback", 5000, (long)p.scrollback);
    check_int("a bad word: the default", RIGHT_CLICK_MENU, p.right_click);
    check("loaded copy on select", p.copy_on_select);
    check_int("a bad width: the default", 0, p.width);
    settings_set_string(s, "appearance", "scheme", "no-such-scheme");
    prefs_load(&p, s);
    check_text("an unknown scheme: the default", "pantheon", p.scheme);
    /* Storing writes only what changed. */
    struct prefs was = p, now = p;
    now.cursor_blink = !was.cursor_blink;
    settings_remove(s, "appearance", "cursor");
    check_int("store", 0, prefs_store(&now, &was, s));
    check("the change is stored",
          settings_get_bool(s, "appearance", "cursor_blink", was.cursor_blink) ==
              now.cursor_blink);
    check("what didn't change is not",
          settings_type_of(s, "appearance", "cursor", NULL) != SETTINGS_STRING ||
              strcmp(settings_get_string(s, "appearance", "cursor", ""), "underline") != 0);
    settings_close(s);
}

/* The window drawn headless through kui (main.c's scenes), its pixels
 * hashed. Taken on the old window before the move to kui (TK7) and
 * compared side by side after it: the text, the tabs and the scroll bar
 * look as before; the find bar, the menu and Preferences are kui's own
 * controls (the owner kept kui's look, 23 December 2026). Since kui 1.4
 * the scroll bar is kui's (4 pixels at rest, kui's thumb colour) instead
 * of look's (6 pixels). A changed hash is printed with the new number;
 * the picture is looked at (--golden-out) before the number here
 * changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[SCENE_COUNT] = {
        [SCENE_TABS]  = { "tabs", 0xc868333c3168e932ull },
        [SCENE_FIND]  = { "find", 0xf320e86386e97d1full },
        [SCENE_MENU]  = { "menu", 0x78cb0738b3672db4ull },
        [SCENE_PREFS] = { "prefs", 0x055c9fd1d23b7d81ull },
    };
    for (int i = 0; i < SCENE_COUNT; i++) {
        struct gfx_surface s;
        char what[48];
        snprintf(what, sizeof what, "scene %s drawn", scenes[i].name);
        check_int(what, 0, terminal_scene(i, &s));
        if (s.pixels == NULL)
            continue;
        snprintf(what, sizeof what, "the picture %s", scenes[i].name);
        check_int(what, 0, golden_check("terminal", scenes[i].name, &s, scenes[i].expected));
        free(s.pixels);
    }
}

/* High contrast (TK9, K582): the text's ground, default text, cursor,
 * selection and find marks are the theme's tokens; the 16 colours stay
 * (content). Then the window: drawn with the person's high contrast on,
 * the text area is the theme's black (no grey of the scheme left), and
 * the chosen "notes.md" is the cyan selection with black letters on it -
 * never the white text (1.4:1 on the cyan). */
static void test_contrast(void)
{
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    const struct scheme *base = scheme_find("campbell");
    struct scheme c;
    scheme_for_contrast(base, hc, &c);
    check_text("contrast keeps the scheme's id", "campbell", c.id);
    check_int("contrast ground", (long)(kui_theme_color(hc, KUI_C_WINDOW) & 0xFFFFFF),
              (long)c.background);
    check_int("contrast text", (long)(kui_theme_color(hc, KUI_C_TEXT) & 0xFFFFFF),
              (long)c.foreground);
    check_int("contrast selection", (long)(kui_theme_color(hc, KUI_C_TEXT_SELECTION) & 0xFFFFFF),
              (long)c.selection);
    check_int("contrast letters on the selection",
              (long)(0xFF000000u | kui_theme_color(hc, KUI_C_ON_ACCENT)), (long)c.selection_text);
    check_int("contrast current match", (long)(kui_theme_color(hc, KUI_C_FOCUS_RING) & 0xFFFFFF),
              (long)c.match_current);
    check("contrast keeps the 16 colours (content)",
          memcmp(c.colors, base->colors, sizeof c.colors) == 0);
    check("the normal schemes leave the selection's letters alone",
          schemes[0].selection_text == 0 && base->selection_text == 0);
    /* every pair high contrast promises: 7:1 for text */
    check("contrast: text on the ground 7:1", scheme_contrast(c.foreground, c.background) >= 700);
    check("contrast: letters on the selection 7:1",
          scheme_contrast(c.selection_text & 0xFFFFFF, c.selection) >= 700);
    check("contrast: the ground on the current match 7:1",
          scheme_contrast(c.background, c.match_current) >= 700);
    check("contrast: text on a match 7:1", scheme_contrast(c.foreground, c.match) >= 700);

    struct gfx_surface s;
    check_int("the scene in high contrast drawn", 0, terminal_scene(SCENE_CONTRAST, &s));
    if (s.pixels == NULL)
        return;
    struct scheme shown;
    scheme_for_contrast(scheme_find("pantheon"), hc, &shown);
    uint32_t ground = 0xFF000000u | shown.background;
    uint32_t old_ground = 0xFF000000u | scheme_find("pantheon")->background;
    uint32_t cyan = 0xFF000000u | shown.selection, black = shown.selection_text;
    long grey = 0, cyans = 0, blacks_on_cyan = 0, whites_on_cyan = 0;
    for (int32_t y = TAB_STRIP_H; y < s.height; y++)
        for (int32_t x = 0; x < s.width - SCROLLBAR_W; x++) {
            uint32_t p = gfx_get_pixel(&s, x, y) | 0xFF000000u;
            grey += p == old_ground;
            if (p != cyan)
                continue;
            cyans++;
            /* the letters inside the selection: what is right of a cyan pixel */
            uint32_t next = x + 1 < s.width ? gfx_get_pixel(&s, x + 1, y) | 0xFF000000u : cyan;
            blacks_on_cyan += next == black;
            whites_on_cyan += next == 0xFFFFFFFFu;
        }
    check("high contrast: no scheme grey left in the text", grey == 0);
    check("high contrast: the ground is the theme's",
          (gfx_get_pixel(&s, 4, TAB_STRIP_H + 4) | 0xFF000000u) == ground);
    check("high contrast: the selection is the theme's cyan", cyans > 100);
    check("high contrast: black letters on the selection", blacks_on_cyan > 0);
    check("high contrast: no white letters on the selection", whites_on_cyan == 0);
    free(s.pixels);
}

int terminal_selftest(const char *golden_out)
{
    if (golden_out != NULL)
        golden_set_output(golden_out);
    struct grid g;
    memset(&g, 0, sizeof g);
    test_grid(&g);
    test_grid_extras(&g);
    test_selecting(&g);
    test_find(&g);
    grid_free(&g);
    test_tabs();
    test_paste();
    test_schemes_and_prefs();
    test_pictures();
    test_contrast();
    /* the window itself, driven headless through kui (main.c) */
    int window = terminal_window_selftest();
    checks++;
    if (window != 0)
        failures++;

    if (failures == 0)
        printf("terminal selftest: all %d checks passed\n", checks);
    else
        printf("terminal selftest: %d of %d checks FAILED\n", failures, checks);
    return failures;
}
