/*
 * line_edit_test.c - tests for the line editor: feed it keystrokes, check
 * the line it builds AND what it would show on the screen.
 */
#include "test/ktest.h"
#include "lib/line_edit.h"
#include "lib/string.h"

struct capture {
    char   text[512];
    size_t length;
};

static void capture_write(const char *text, size_t length, void *context)
{
    struct capture *c = context;
    for (size_t i = 0; i < length && c->length + 1 < sizeof c->text; i++)
        c->text[c->length++] = text[i];
    c->text[c->length] = '\0';
}

/* Type `keys` into a fresh editor; returns the last result. */
static enum line_edit_result type(const char *keys, char *line, size_t capacity,
                                  struct line_history *history, struct capture *screen)
{
    memset(screen, 0, sizeof *screen);
    struct line_edit_io io = { .write = capture_write, .context = screen };
    struct line_editor editor;
    line_edit_start(&editor, line, capacity, history, &io);
    enum line_edit_result result = LINE_EDIT_CONTINUE;
    for (size_t i = 0; keys[i] != '\0'; i++) {
        result = line_edit_feed(&editor, keys[i]);
        if (result != LINE_EDIT_CONTINUE)
            break;
    }
    return result;
}

#define LEFT   "\x1b[D"
#define RIGHT  "\x1b[C"
#define UP     "\x1b[A"
#define DOWN   "\x1b[B"
#define HOME   "\x1b[H"
#define END    "\x1b[F"
#define DELETE "\x1b[3~"

KTEST(line_edit_moves_inserts_and_deletes)
{
    char line[64];
    struct capture screen;

    KCHECK_EQ(type("hello\n", line, sizeof line, NULL, &screen), LINE_EDIT_DONE);
    KCHECK_STR_EQ(line, "hello");
    KCHECK_STR_EQ(screen.text, "hello\n");

    /* Insert in the middle: the screen gets the new character, the rest
     * of the line again, and the cursor goes back. */
    type("ab" LEFT "X", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "aXb");
    KCHECK_STR_EQ(screen.text, "ab\x1b[1DXb\x1b[1D");

    type("abc" LEFT LEFT "X\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "aXbc");
    type("bc" HOME "a" END "d\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "abcd");
    type("bc\x01" "a\x05" "d\n", line, sizeof line, NULL, &screen);   /* Ctrl+A/E */
    KCHECK_STR_EQ(line, "abcd");
    type("abcd" LEFT LEFT "\b\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "acd");
    type("abc" HOME DELETE "\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "bc");
    type("abc" HOME "\x1b[4~" "d\n", line, sizeof line, NULL, &screen); /* End, vt style */
    KCHECK_STR_EQ(line, "abcd");
    type("abc" LEFT LEFT "\x0b\n", line, sizeof line, NULL, &screen);   /* Ctrl+K */
    KCHECK_STR_EQ(line, "a");
    type("foo bar\x17\n", line, sizeof line, NULL, &screen);           /* Ctrl+W */
    KCHECK_STR_EQ(line, "foo ");
    type("anything\x15ok\n", line, sizeof line, NULL, &screen);        /* Ctrl+U */
    KCHECK_STR_EQ(line, "ok");
    /* Moving past either end does nothing. */
    type(LEFT "a" RIGHT RIGHT "b\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "ab");
}

KTEST(line_edit_handles_utf8_limits_and_end_of_input)
{
    char line[64];
    struct capture screen;

    /* é is two bytes but one character: one Left steps over all of it. */
    type("\xC3\xA9x" LEFT LEFT "a\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "a\xC3\xA9x");
    type("\xC3\xA9x" LEFT "\b\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "x");
    /* A broken UTF-8 sequence is dropped, the rest survives. */
    type("a\xC3" "b\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "ab");

    /* A full line ignores further keys (room for 3 + the '\0'). */
    char small[4];
    type("abcdef\n", small, sizeof small, NULL, &screen);
    KCHECK_STR_EQ(small, "abc");
    /* A 2-byte character that doesn't fit is not split. */
    type("ab\xC3\xA9\n", small, sizeof small, NULL, &screen);
    KCHECK_STR_EQ(small, "ab");

    KCHECK_EQ(type("\x04", line, sizeof line, NULL, &screen), LINE_EDIT_END_OF_INPUT);
    KCHECK_EQ(type("ab" LEFT "\x04\n", line, sizeof line, NULL, &screen), LINE_EDIT_DONE);
    KCHECK_STR_EQ(line, "a");
    /* Unknown escape sequences and control keys are ignored. */
    type("a\x1b[1;5C\x1bOP\tb\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "ab");
}

KTEST(line_edit_history)
{
    static struct line_history history;
    memset(&history, 0, sizeof history);
    char line[64];
    struct capture screen;

    type("one\n", line, sizeof line, &history, &screen);
    type("two\n", line, sizeof line, &history, &screen);
    type("two\n", line, sizeof line, &history, &screen);       /* no duplicate */
    type("\n", line, sizeof line, &history, &screen);          /* empty: not kept */
    KCHECK_EQ(history.count, 2);

    type("dr" UP "\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "two");
    type(UP UP UP "\n", line, sizeof line, &history, &screen); /* stops at the oldest */
    KCHECK_STR_EQ(line, "one");
    /* Back down to the draft that was being typed. */
    type("draft" UP UP DOWN DOWN "!\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "draft!");
    /* Ctrl+P / Ctrl+N work too, and a recalled line can be edited. */
    type("\x10" "\x10" "\x0e" "?\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "draft!?");

    /* The history keeps only the newest LINE_HISTORY_MAX lines. */
    for (int i = 0; i < LINE_HISTORY_MAX + 5; i++) {
        char entry[8] = { 'l', (char)('a' + i % 26), (char)('a' + i / 26), '\n', 0 };
        type(entry, line, sizeof line, &history, &screen);
    }
    KCHECK_EQ(history.count, LINE_HISTORY_MAX);
}
