/*
 * line_edit_test.c - tests for the line editor: feed it keystrokes, check
 * the line it builds AND what it would show on the screen.
 */
#include "test/ktest.h"
#include "lib/line_edit.h"
#include "lib/string.h"
#include "lib/format.h"

struct capture {
    char   text[2048];     /* room for a whole search's redraws */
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

/* K887: the line stays valid UTF-8. Overlong forms (C0/C1 leads, E0 80,
 * F0 80), surrogates (ED A0-BF), leads past U+10FFFF (F4 90, F5-F7) and
 * stray continuations are dropped; valid 2-, 3- and 4-byte ones stay. */
KTEST(line_edit_refuses_invalid_utf8)
{
    char line[64];
    struct capture screen;
    static const char *const refused[] = {
        "\xC0\xAF", "\xC1\xBF", "\xE0\x80\xAF", "\xED\xA0\x80", "\xED\xBF\xBF",
        "\xF0\x80\x80\xAF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80",
        "\xF7\xBF\xBF\xBF", "\x80", "\xBF",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        char keys[32];
        ksnprintf(keys, sizeof keys, "a%sb\n", refused[i]);
        type(keys, line, sizeof line, NULL, &screen);
        KCHECK_STR_EQ(line, "ab");
    }
    /* The edges that are valid: U+0080, U+07FF, U+0800, U+D7FF, U+E000,
     * U+FFFF, U+10000 and U+10FFFF. */
    static const char *const kept[] = {
        "\xC2\x80", "\xDF\xBF", "\xE0\xA0\x80", "\xED\x9F\xBF", "\xEE\x80\x80",
        "\xEF\xBF\xBF", "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF",
    };
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        char keys[32], want[16];
        ksnprintf(keys, sizeof keys, "a%sb\n", kept[i]);
        ksnprintf(want, sizeof want, "a%sb", kept[i]);
        type(keys, line, sizeof line, NULL, &screen);
        KCHECK_STR_EQ(line, want);
    }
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

/* ------------------------------------------------- Tab, Ctrl+L, Ctrl+R -- */

/* A completer that knows a few commands and folders, like the shell's. */
static struct line_completion completion;
static int prompts;

static void fake_complete(struct line_completion *c, const char *line, size_t word_start,
                          void *context)
{
    (void)line; (void)context;
    if (word_start == 0) {
        static const char *const names[] = { "echo", "exit", "help", "ls", "cpus" };
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            line_completion_offer(c, names[i], 0, false);
    } else {
        line_completion_offer(c, "docs", 0, true);
        line_completion_offer(c, "docs/notes.txt", 5, false);
        line_completion_offer(c, "my file.txt", 0, false);
    }
}

static void fake_prompt(void *context)
{
    struct capture *screen = context;
    prompts++;
    capture_write("$ ", 2, screen);
}

static enum line_edit_result type_full(const char *keys, char *line, size_t capacity,
                                       struct line_history *history, struct capture *screen)
{
    memset(screen, 0, sizeof *screen);
    struct line_edit_io io = { .write = capture_write, .context = screen,
                               .complete = fake_complete, .completion = &completion,
                               .prompt = fake_prompt };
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

KTEST(line_edit_tab_completes_words)
{
    char line[64];
    struct capture screen;

    /* One match: the word, then a space. */
    type_full("ec\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "echo ");
    type_full("cp\tx\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "cpus x");
    /* Several: what they share ("e" -> nothing more: a bell). */
    type_full("e\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "e");
    KCHECK(strchr(screen.text, '\a') != NULL);
    /* No match at all: a bell, the line unchanged. */
    type_full("zz\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "zz");
    KCHECK(strchr(screen.text, '\a') != NULL);
    /* A folder gets '/' and no space; Tab again goes inside it. */
    type_full("cat do\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "cat docs/");
    type_full("cat docs/\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "cat docs/notes.txt ");
    /* A name with a space is quoted. */
    type_full("cat my\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "cat \"my file.txt\" ");
    type_full("cat \"my f\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "cat \"my file.txt\" ");
    /* In the middle of a line: only the word before the cursor. */
    type_full("ec x" LEFT LEFT "\t\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "echo  x");
    /* A line too full for the completion stays as it was. */
    char small[5];
    type_full("ec\t\n", small, sizeof small, NULL, &screen);
    KCHECK_STR_EQ(small, "ec");
}

/* A program's line can be longer than the completion's word buffer
 * (LINE_HISTORY_WIDTH): Tab after a longer word must ring the bell, not
 * copy the word past the end of that buffer. */
KTEST(line_edit_tab_after_a_word_too_long_to_complete)
{
    static char line[600];
    static char keys[600];
    struct capture screen;
    memset(keys, 'a', 400);
    keys[0] = 'x';
    keys[1] = ' ';
    memcpy(keys + 400, "\t\n", 3);
    KCHECK_EQ(type_full(keys, line, sizeof line, NULL, &screen), LINE_EDIT_DONE);
    KCHECK_EQ(strlen(line), 400);
    KCHECK(strchr(screen.text, '\a') != NULL || screen.length + 1 >= sizeof screen.text);
    /* The completion state was not written past its word. */
    KCHECK(completion.word_length < LINE_HISTORY_WIDTH);
}

KTEST(line_edit_second_tab_lists_and_ctrl_l_clears)
{
    char line[64];
    struct capture screen;

    prompts = 0;
    type_full("e\t\t", line, sizeof line, NULL, &screen);
    KCHECK_EQ(prompts, 1);
    /* Sorted, below the line, then the prompt and the line again. */
    KCHECK(strstr(screen.text, "echo  exit") != NULL);
    KCHECK(strstr(screen.text, "$ e") != NULL);
    /* A key in between: the next Tab is a "first" one again. */
    prompts = 0;
    type_full("e\t" LEFT RIGHT "\t", line, sizeof line, NULL, &screen);
    KCHECK_EQ(prompts, 0);

    /* Ctrl+L: form feed, the prompt, the line, the cursor where it was. */
    prompts = 0;
    type_full("abc" LEFT "\x0c" "X\n", line, sizeof line, NULL, &screen);
    KCHECK_EQ(prompts, 1);
    KCHECK_STR_EQ(line, "abXc");
    KCHECK(strstr(screen.text, "\f$ abc\x1b[1D") != NULL);
    /* Without a prompt helper, Ctrl+L and Tab do nothing. */
    type("a\x0c\tb\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "ab");
}

KTEST(line_edit_ctrl_r_searches_the_history)
{
    static struct line_history history;
    memset(&history, 0, sizeof history);
    char line[64];
    struct capture screen;
    type("ls /disk\n", line, sizeof line, &history, &screen);
    type("echo one\n", line, sizeof line, &history, &screen);
    type("echo two\n", line, sizeof line, &history, &screen);

    /* The newest line containing the text; Enter takes it. */
    KCHECK_EQ(type_full("\x12" "echo\n", line, sizeof line, &history, &screen),
              LINE_EDIT_DONE);
    KCHECK_STR_EQ(line, "echo two");
    KCHECK(strstr(screen.text, "(search)'echo': echo two") != NULL);
    /* Ctrl+R again: the one before. */
    type_full("\x12" "echo\x12\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "echo one");
    /* Backspace widens the search again. */
    type_full("\x12" "disk\b\b\b\bo\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "echo one");
    /* Another key takes the line to edit. */
    type_full("\x12" "ls" "\x05" "/x\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "ls /disk/x");
    /* Ctrl+G gives up: back to what was typed. */
    type_full("draft\x12" "echo\x07" "!\n", line, sizeof line, &history, &screen);
    KCHECK_STR_EQ(line, "draft!");
    /* Nothing found: says so, keeps the search text. */
    type_full("\x12" "zzz", line, sizeof line, &history, &screen);
    KCHECK(strstr(screen.text, "(failed search)'zzz': ") != NULL);
    /* K887: malformed UTF-8 never joins the search text - an overlong
     * '/', a surrogate, an F5 lead, a cut-short sequence. (The newest
     * line with "echo" is "echo one" now: the steps above took it.) */
    type_full("\x12" "ec\xC0\xAF" "h\xED\xA0\x80" "o\xF5\x80\xE2\x82" "\n", line,
              sizeof line, &history, &screen);
    KCHECK(strstr(screen.text, "(search)'echo': echo one") != NULL);
    KCHECK_STR_EQ(line, "echo one");
    /* No history: Ctrl+R is only a bell. */
    type_full("\x12" "a\n", line, sizeof line, NULL, &screen);
    KCHECK_STR_EQ(line, "a");
}
