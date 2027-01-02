/*
 * selftest.c - `notepad --selftest`: checks the editing core on its own.
 *
 * The core (buffer.c, document.c, fileio.c) doesn't draw anything, so it
 * can be tested without a screen: the kernel's test suite runs this
 * (src/proc/notepad_test.c) and only looks at the exit code. 0 means
 * every check passed; otherwise the first failing check of each test is
 * printed with its line number, and the exit code is 1.
 *
 * What is covered:
 *   - UTF-8 decoding, including every kind of broken sequence;
 *   - the eight-bytes-at-a-time scans against plain loops;
 *   - the gap buffer and its line index against a plain reference string,
 *     through thousands of random inserts and deletes;
 *   - the column cache of long lines against a fresh walk, through random
 *     edits with tabs, multi-byte and broken characters; word wrap rows;
 *     the widest line counted in slices;
 *   - editing commands: typing, Backspace/Delete across lines, selections,
 *     columns with tabs, Up/Down keeping the column, word movement,
 *     indent / unindent, Enter keeping the indentation, smart Home;
 *   - undo/redo: grouping by words and lines, the modified flag following
 *     undo, redo dropped by a new edit, the memory limit;
 *   - find (case, whole words, backwards, wrapping, letters beyond ASCII)
 *     and replace all as one undo step, out of memory and over the limit;
 *   - cut/copy/paste through the document functions;
 *   - files: save and reload, LF / CRLF / CR / mixed line endings and the
 *     byte order mark round-tripping byte for byte, NUL bytes, invalid
 *     UTF-8, binary files read-only, converting line endings;
 *   - the safe save: a failure at each step leaves the old file intact and
 *     no temporary file behind; real errors; the permissions kept;
 *   - the file changed or deleted by another program;
 *   - the recovery file: written in slices, cancelled by edits, found
 *     after a crash, a cut-short one refused;
 *   - limits: files over the limit refused, edits that would pass it
 *     refused, a 200 000-character line;
 *   - out of memory at every allocation of an edit, an undo and a load:
 *     always an error, never a crash, never a half-changed document;
 *   - performance: a 50 MB file of a million lines and a 10 MB line
 *     loaded, typed in, searched, scrolled and painted, and saved, with
 *     the times printed and bounded;
 *   - the golden pictures: the window drawn headless in five fixed
 *     states (main.c's notepad_scene), its pixels hashed (golden.h).
 */
#include "notepad.h"
#include "golden.h"
#include "gfx/system.h"

#define TEST_DIR "/tmp/notepad-selftest"

static unsigned checks;

#define CHECK(condition)                                                        \
    do {                                                                        \
        checks++;                                                               \
        if (!(condition)) {                                                     \
            printf("notepad selftest: FAILED at selftest.c:%d: %s\n", __LINE__,  \
                   #condition);                                                 \
            return false;                                                       \
        }                                                                       \
    } while (0)

/* ------------------------------------------------------------- helpers -- */

/* Is the document's text exactly `expected` (length n)? */
static bool text_is_n(const struct document *doc, const char *expected, size_t n)
{
    if (doc_length(doc) != n)
        return false;
    static char copy[4096];
    size_t done = 0;
    while (done < n) {
        size_t chunk = n - done < sizeof copy ? n - done : sizeof copy;
        tb_copy(&doc->text, done, chunk, copy);
        if (memcmp(copy, expected + done, chunk) != 0)
            return false;
        done += chunk;
    }
    return true;
}

static bool text_is(const struct document *doc, const char *expected)
{
    return text_is_n(doc, expected, strlen(expected));
}

/* Write raw bytes to a file (replacing it). */
static int put_file(const char *path, const char *data, size_t length)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = length ? file_write(h, data, length) : 0;
    handle_close(h);
    return n == (long)length ? 0 : -EIO;
}

/* Is the file's content exactly data[0..length)? Read a block at a
 * time, so a file of any size is compared whole. */
static bool file_is(const char *path, const char *data, size_t length)
{
    static char buffer[8192];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    size_t at = 0;
    bool same = true;
    for (;;) {
        long n = file_read(h, buffer, sizeof buffer);
        if (n < 0 || (size_t)n > length - at ||
            memcmp(buffer, data + at, (size_t)n) != 0) {
            same = false;
            break;
        }
        if (n == 0)
            break;
        at += (size_t)n;
    }
    handle_close(h);
    return same && at == length;
}

/* No "name.kvsave-PID-N" (the safe save's new file) left behind. */
static bool no_leftovers(const char *path)
{
    char name[FILE_PATH_MAX];
    struct file_info info;
    snprintf(name, sizeof name, "%s.kvsave-%ld-0", path, (long)getpid());
    return file_stat(name, &info) != 0;
}

/* A document holding `text`, caret at the end, no undo history. */
static bool doc_with(struct document *doc, const char *text)
{
    doc_init(doc);
    if (doc_type(doc, text, strlen(text)) != 0)
        return false;
    doc_clear_undo(doc);
    doc_mark_saved(doc);
    return true;
}

/* --------------------------------------------------------------- UTF-8 -- */

static bool test_utf8(void)
{
    size_t n;
    CHECK(utf8_decode("A", 1, &n) == 'A' && n == 1);
    CHECK(utf8_decode("\xC3\xA9", 2, &n) == 0xE9 && n == 2);
    CHECK(utf8_decode("\xE2\x82\xAC", 3, &n) == 0x20AC && n == 3);
    CHECK(utf8_decode("\xF0\x9F\x98\x80", 4, &n) == 0x1F600 && n == 4);
    CHECK(utf8_decode("\xC0\x80", 2, &n) == 0xFFFD && n == 1);         /* overlong  */
    CHECK(utf8_decode("\xE0\x80\x80", 3, &n) == 0xFFFD && n == 1);     /* overlong  */
    CHECK(utf8_decode("\xED\xA0\x80", 3, &n) == 0xFFFD && n == 1);     /* surrogate */
    CHECK(utf8_decode("\xF4\x90\x80\x80", 4, &n) == 0xFFFD && n == 1); /* > 10FFFF  */
    CHECK(utf8_decode("\xE2\x82", 2, &n) == 0xFFFD && n == 1);         /* cut off   */
    CHECK(utf8_decode("\x80", 1, &n) == 0xFFFD && n == 1);             /* stray     */
    CHECK(utf8_decode("\xFF", 1, &n) == 0xFFFD && n == 1);
    CHECK(utf8_decode("", 0, &n) == 0 && n == 0);

    /* Moving by characters through good and broken text. */
    struct document doc;
    CHECK(doc_with(&doc, "a\xC3\xA9\x80\xE2\x82\xAC" "b"));
    size_t stops[] = { 0, 1, 3, 4, 7, 8 };
    for (size_t i = 0; i + 1 < sizeof stops / sizeof stops[0]; i++) {
        CHECK(doc_next_char(&doc, stops[i]) == stops[i + 1]);
        CHECK(doc_prev_char(&doc, stops[i + 1]) == stops[i]);
    }
    CHECK(doc_column(&doc, 8) == 5);
    doc_free(&doc);
    return true;
}

/* ------------------------------------------------ buffer vs. reference -- */

static uint32_t random_state = 12345;

static uint32_t random_next(void)
{
    /* A small "xorshift" generator: fast, and the same sequence every
     * run, so a failure can be reproduced. */
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

/* Check the line index against a plain scan of the reference text. */
static bool lines_match(const struct text_buffer *tb, const char *ref, size_t length)
{
    size_t line = 0, start = 0;
    for (size_t i = 0; i <= length; i++) {
        if (i == length || ref[i] == '\n') {
            if (tb_line_start(tb, line) != start || tb_line_end(tb, line) != i)
                return false;
            if (tb_line_of(tb, start) != line || tb_line_of(tb, i) != line)
                return false;
            line++;
            start = i + 1;
        }
    }
    return tb_lines(tb) == line;
}

static bool test_buffer_random(void)
{
    enum { MAX = 6000 };
    static char ref[MAX + 64];
    size_t length = 0;
    struct text_buffer tb;
    tb_init(&tb);
    static const char alphabet[] = "abc\n\n \t\xC3\xA9xyz";
    for (int op = 0; op < 4000; op++) {
        size_t pos = length ? random_next() % (length + 1) : 0;
        if (random_next() % 3 != 0 && length < MAX) {
            char text[48];
            size_t n = 1 + random_next() % (random_next() % 8 == 0 ? 40 : 4);
            for (size_t i = 0; i < n; i++)
                text[i] = alphabet[random_next() % (sizeof alphabet - 1)];
            CHECK(tb_insert(&tb, pos, text, n) == 0);
            memmove(ref + pos + n, ref + pos, length - pos);
            memcpy(ref + pos, text, n);
            length += n;
        } else {
            size_t n = random_next() % 30;
            tb_delete(&tb, pos, n);
            if (n > length - pos)
                n = length - pos;
            memmove(ref + pos, ref + pos + n, length - pos - n);
            length -= n;
        }
        CHECK(tb_length(&tb) == length);
        if (op % 25 == 0 || op > 3990) {
            static char copy[MAX + 64];
            CHECK(tb_copy(&tb, 0, length, copy) == length);
            CHECK(memcmp(copy, ref, length) == 0);
            CHECK(lines_match(&tb, ref, length));
        }
    }
    /* Byte access across the gap. */
    for (size_t i = 0; i < length; i++)
        CHECK(tb_byte(&tb, i) == ref[i]);
    CHECK(tb_byte(&tb, length) == 0);
    tb_free(&tb);
    return true;
}

/* ------------------------------------------------------------- editing -- */

static bool test_editing(void)
{
    struct document doc;
    doc_init(&doc);
    CHECK(tb_lines(&doc.text) == 1 && doc_length(&doc) == 0);
    CHECK(doc_type(&doc, "hello", 5) == 0);
    CHECK(doc_type(&doc, "\n", 1) == 0);
    CHECK(doc_type(&doc, "world", 5) == 0);
    CHECK(text_is(&doc, "hello\nworld"));
    CHECK(tb_lines(&doc.text) == 2 && doc.caret == 11);

    /* Backspace at the start of a line joins it with the one above. */
    doc_move(&doc, 6, false, false);
    CHECK(doc_backspace(&doc) == 0);
    CHECK(text_is(&doc, "helloworld") && doc.caret == 5 && tb_lines(&doc.text) == 1);
    /* Enter splits it again; Delete at a line's end joins. */
    CHECK(doc_type(&doc, "\n", 1) == 0);
    doc_move(&doc, 5, false, false);
    CHECK(doc_delete_forward(&doc) == 0);
    CHECK(text_is(&doc, "helloworld"));
    /* Delete at the very end, Backspace at the very start: nothing. */
    doc_move(&doc, doc_length(&doc), false, false);
    CHECK(doc_delete_forward(&doc) == 0 && text_is(&doc, "helloworld"));
    doc_move(&doc, 0, false, false);
    CHECK(doc_backspace(&doc) == 0 && text_is(&doc, "helloworld"));

    /* Typing replaces the selection; a selection across lines. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "one\ntwo\nthree\n"));
    doc_select(&doc, 2, 9);                         /* "e\ntwo\nt" */
    CHECK(doc_sel_start(&doc) == 2 && doc_sel_end(&doc) == 9);
    CHECK(doc_type(&doc, "X", 1) == 0);
    CHECK(text_is(&doc, "onXhree\n") && tb_lines(&doc.text) == 2 && doc.caret == 3);
    doc_select(&doc, 8, 0);                         /* backwards selection */
    CHECK(doc_backspace(&doc) == 0 && text_is(&doc, "") && tb_lines(&doc.text) == 1);

    /* Columns with tabs, and the way back. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "\tab\tc\nxy\n\t\tz"));
    CHECK(doc_column(&doc, 1) == 4);                /* after the tab */
    CHECK(doc_column(&doc, 3) == 6);
    CHECK(doc_column(&doc, 4) == 8);                /* "ab" then a tab to 8 */
    CHECK(doc_line_columns(&doc, 0) == 9);
    CHECK(doc_pos_at_column(&doc, 0, 4, false) == 1);
    CHECK(doc_pos_at_column(&doc, 0, 2, false) == 0);   /* inside the tab: before it */
    CHECK(doc_pos_at_column(&doc, 0, 3, true) == 1);    /* nearer its end    */
    CHECK(doc_pos_at_column(&doc, 0, 1, true) == 0);
    CHECK(doc_pos_at_column(&doc, 0, 99, false) == 5);  /* past the end      */
    doc_recount_widest(&doc);
    CHECK(doc.widest == 9);

    /* Up/Down keep aiming at the column across a short line. */
    doc_move(&doc, 5, false, false);                /* line 0, column 9 (end) */
    size_t p = doc_vertical(&doc, 1);
    CHECK(p == 8);                                  /* "xy" is shorter: its end */
    doc_move(&doc, p, false, true);
    p = doc_vertical(&doc, 1);
    CHECK(p == 12);                                 /* "\t\tz" column 9 = end */
    doc_move(&doc, p, false, true);
    CHECK(doc_vertical(&doc, -2) == 5);             /* and back up to column 9 */
    CHECK(doc_vertical(&doc, -100) == 5 && doc_vertical(&doc, 100) == 12);

    /* Words. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "int x = foo_bar(42);  \n  next"));
    CHECK(doc_word_right(&doc, 0) == 4);            /* "int " */
    CHECK(doc_word_right(&doc, 4) == 6);            /* "x "   */
    CHECK(doc_word_right(&doc, 8) == 15);           /* "foo_bar" */
    CHECK(doc_word_right(&doc, 15) == 16);          /* "("    */
    CHECK(doc_word_right(&doc, 19) == 22);          /* ");  " to the line end */
    CHECK(doc_word_right(&doc, 22) == 23);          /* over the newline */
    CHECK(doc_word_right(&doc, 23) == 25);
    CHECK(doc_word_left(&doc, 25) == 23);           /* to the line's start */
    CHECK(doc_word_left(&doc, 23) == 22);           /* to the end of line 0 */
    CHECK(doc_word_left(&doc, 22) == 18);           /* over ");  " */
    CHECK(doc_word_left(&doc, 15) == 8);
    CHECK(doc_word_left(&doc, 3) == 0);
    size_t a, b;
    doc_word_at(&doc, 10, &a, &b);
    CHECK(a == 8 && b == 15);
    doc_word_at(&doc, 22, &a, &b);                  /* at the line end: the spaces */
    CHECK(a == 20 && b == 22);
    doc_free(&doc);

    /* Read-only documents refuse every edit. */
    CHECK(doc_with(&doc, "fixed"));
    doc.read_only = true;
    CHECK(doc_type(&doc, "x", 1) == -EROFS);
    CHECK(doc_backspace(&doc) == -EROFS);
    CHECK(text_is(&doc, "fixed") && !doc_modified(&doc));
    doc_free(&doc);
    return true;
}

/* ---------------------------------------------------------------- undo -- */

/* Save as through the system chooser (TK5d): the text is written, then
 * Notepad waits for the portal to put the file in place. The state that
 * counts as saved is the one written, not the one when the answer came:
 * edits typed meanwhile stay "modified", and a written state the undo
 * history can't reach any more never comes back as clean. */
static bool test_chooser_save(void)
{
    struct document doc;
    doc_init(&doc);
    CHECK(doc_type(&doc, "abc", 3) == 0);
    doc_mark_written(&doc);
    doc_mark_saved_written(&doc);
    CHECK(!doc_modified(&doc));

    /* Typed while the portal commits: still modified; undo is clean. */
    CHECK(doc_type(&doc, "d", 1) == 0);
    doc_mark_written(&doc);
    CHECK(doc_type(&doc, "e", 1) == 0);
    doc_mark_saved_written(&doc);
    CHECK(doc_modified(&doc));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "abcd") && !doc_modified(&doc));

    /* The written state dropped (undo, then a new edit): never clean. */
    CHECK(doc_type(&doc, "f", 1) == 0);
    doc_mark_written(&doc);
    CHECK(doc_undo(&doc) == 0 && doc_type(&doc, "g", 1) == 0);
    doc_mark_saved_written(&doc);
    CHECK(doc_modified(&doc));
    CHECK(doc_undo(&doc) == 0 && doc_modified(&doc));
    CHECK(doc_redo(&doc) == 0 && doc_modified(&doc));

    /* The history cleared while saving: modified (we can't tell). */
    doc_mark_written(&doc);
    doc_mark_saved_written(&doc);
    CHECK(!doc_modified(&doc));
    doc_mark_written(&doc);
    doc_clear_undo(&doc);
    doc_mark_saved_written(&doc);
    CHECK(doc_modified(&doc));

    /* The format changed while saving: modified; written back: clean. */
    doc_mark_written(&doc);
    doc_mark_saved_written(&doc);
    CHECK(!doc_modified(&doc));
    doc_mark_written(&doc);
    doc_set_encoding(&doc, doc.encoding == ENC_UTF8 ? ENC_UTF16LE : ENC_UTF8);
    doc_mark_saved_written(&doc);
    CHECK(doc_modified(&doc));
    doc_mark_written(&doc);
    doc_mark_saved_written(&doc);
    CHECK(!doc_modified(&doc));
    doc_free(&doc);
    return true;
}

static bool test_undo(void)
{
    struct document doc;
    doc_init(&doc);
    CHECK(!doc_modified(&doc) && !doc_can_undo(&doc));
    const char *sentence = "hello world";
    for (size_t i = 0; sentence[i] != '\0'; i++)
        CHECK(doc_type(&doc, sentence + i, 1) == 0);
    CHECK(doc_modified(&doc));
    CHECK(doc.record_count == 2);                   /* "hello " and "world" */
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "hello ") && doc.caret == 6);
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "") && !doc_modified(&doc));
    CHECK(doc_undo(&doc) == 1);                     /* nothing left */
    CHECK(doc_redo(&doc) == 0 && doc_redo(&doc) == 0 && text_is(&doc, "hello world"));
    CHECK(doc_redo(&doc) == 1);

    /* Saved state: undo makes it modified, redo clean again. */
    doc_mark_saved(&doc);
    CHECK(!doc_modified(&doc));
    CHECK(doc_type(&doc, "!", 1) == 0);             /* must not join the saved step */
    CHECK(doc_modified(&doc));
    CHECK(doc_undo(&doc) == 0 && !doc_modified(&doc) && text_is(&doc, "hello world"));
    CHECK(doc_undo(&doc) == 0 && doc_modified(&doc));
    CHECK(doc_redo(&doc) == 0 && !doc_modified(&doc));

    /* A new edit after an undo drops the redo part - and with it the
     * saved state, which can then never come back by undo/redo. */
    CHECK(doc_undo(&doc) == 0);
    CHECK(doc_type(&doc, "X", 1) == 0);
    CHECK(!doc_can_redo(&doc) && doc_modified(&doc));
    CHECK(doc_undo(&doc) == 0 && doc_modified(&doc));

    /* Backspaces group; the selection comes back with undo. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "abcdef"));
    for (int i = 0; i < 3; i++)
        CHECK(doc_backspace(&doc) == 0);
    CHECK(text_is(&doc, "abc") && doc.record_count == 1);
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "abcdef") && doc.caret == 6);
    doc_move(&doc, 1, false, false);
    for (int i = 0; i < 2; i++)
        CHECK(doc_delete_forward(&doc) == 0);
    CHECK(text_is(&doc, "adef"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "abcdef") && doc.caret == 1);
    doc_select(&doc, 1, 4);
    CHECK(doc_type(&doc, "Z", 1) == 0 && text_is(&doc, "aZef"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "abcdef"));
    CHECK(doc.anchor == 1 && doc.caret == 4);       /* the selection is back */

    /* Moving the caret ends a typing step. */
    doc_move(&doc, 0, false, false);
    CHECK(doc_type(&doc, "1", 1) == 0);
    doc_move(&doc, 7, false, false);
    CHECK(doc_type(&doc, "2", 1) == 0);
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "1abcdef"));
    doc_free(&doc);

    /* Undo has no step limit, only a memory limit: past it the oldest
     * steps go, the newest stay, and the memory is accounted exactly. */
    size_t saved_limit = undo_max_bytes;
    undo_max_bytes = 64 * 1024;
    doc_init(&doc);
    for (int i = 0; i < 20000; i++) {
        doc_seal(&doc);
        CHECK(doc_type(&doc, "x", 1) == 0);
        CHECK(doc.undo_bytes <= undo_max_bytes || doc.record_count == 1);
    }
    CHECK(doc.record_count > 100 && doc.record_count < 20000);
    size_t steps = 0;
    while (doc_can_undo(&doc)) {
        CHECK(doc_undo(&doc) == 0);
        steps++;
    }
    CHECK(doc_length(&doc) == 20000 - steps && doc_modified(&doc));  /* the oldest are gone */
    while (doc_can_redo(&doc))
        CHECK(doc_redo(&doc) == 0);
    CHECK(doc_length(&doc) == 20000);
    /* One step bigger than the whole limit still stays (the newest). */
    static char big[100 * 1024];
    memset(big, 'b', sizeof big);
    doc_seal(&doc);
    CHECK(doc_paste(&doc, big, sizeof big) == 0);
    CHECK(doc.record_count == 1 && doc_undo(&doc) == 0 && doc_length(&doc) == 20000);
    undo_max_bytes = saved_limit;
    doc_free(&doc);

    /* Without limits in the way: 100 000 steps all undo. */
    doc_init(&doc);
    for (int i = 0; i < 100000; i++) {
        doc_seal(&doc);
        CHECK(doc_type(&doc, i % 10 == 9 ? "\n" : "y", 1) == 0);
    }
    CHECK(doc.record_count == 100000);
    while (doc_can_undo(&doc))
        CHECK(doc_undo(&doc) == 0);
    CHECK(doc_length(&doc) == 0 && !doc_modified(&doc) && tb_lines(&doc.text) == 1);
    doc_free(&doc);

    /* Coalescing: a typed word and the blank after it are one step; a
     * newline, a paste, a move, a deletion all start a new one. */
    doc_init(&doc);
    const char *typed = "one two\nthree";
    for (size_t i = 0; typed[i] != '\0'; i++)
        CHECK(doc_type(&doc, typed + i, 1) == 0);
    CHECK(doc.record_count == 3);
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "one two\n"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "one "));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, ""));
    CHECK(doc_undo(&doc) == 1);
    doc_free(&doc);
    return true;
}

/* ------------------------------------------------------ cut/copy/paste -- */

static bool test_clipboard(void)
{
    struct document doc;
    CHECK(doc_with(&doc, "alpha\nbeta\ngamma"));
    size_t n;
    doc_select(&doc, 3, 3);
    CHECK(doc_copy_selection(&doc, &n) == NULL && n == 0);
    doc_select(&doc, 3, 8);                         /* "ha\nbe" */
    char *clip = doc_copy_selection(&doc, &n);
    CHECK(clip != NULL && n == 5 && memcmp(clip, "ha\nbe", 5) == 0);
    /* Cut = copy + delete. */
    CHECK(doc_delete_selection(&doc) == 0 && text_is(&doc, "alpta\ngamma"));
    /* Paste at the end, twice. */
    doc_move(&doc, doc_length(&doc), false, false);
    CHECK(doc_paste(&doc, clip, n) == 0);
    CHECK(doc_paste(&doc, clip, n) == 0);
    CHECK(text_is(&doc, "alpta\ngammaha\nbeha\nbe") && tb_lines(&doc.text) == 4);
    /* Paste over a selection, then undo everything step by step. */
    doc_select(&doc, 0, 5);
    CHECK(doc_paste(&doc, clip, n) == 0 && text_is(&doc, "ha\nbe\ngammaha\nbeha\nbe"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "alpta\ngammaha\nbeha\nbe"));
    CHECK(doc_undo(&doc) == 0 && doc_undo(&doc) == 0 && text_is(&doc, "alpta\ngamma"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "alpha\nbeta\ngamma"));
    free(clip);
    /* Select all + copy. */
    doc_select(&doc, 0, doc_length(&doc));
    clip = doc_copy_selection(&doc, &n);
    CHECK(clip != NULL && n == doc_length(&doc));
    free(clip);
    doc_free(&doc);
    return true;
}

/* --------------------------------------------------------------- files -- */

/* Load raw bytes, check the text and line ending, edit, save, compare. */
static bool round_trip(const char *name, const char *raw, size_t raw_length,
                       const char *text, enum line_ending eol, enum text_encoding encoding)
{
    char path[FILE_PATH_MAX], detail[300];
    snprintf(path, sizeof path, TEST_DIR "/%s", name);
    CHECK(put_file(path, raw, raw_length) == 0);
    struct document doc;
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(text_is(&doc, text));
    if (doc.eol != eol || doc.encoding != encoding || doc_modified(&doc))
        printf("notepad selftest: %s opened as eol %d, encoding %d, modified %d\n", name,
               (int)doc.eol, (int)doc.encoding, (int)doc_modified(&doc));
    CHECK(doc.eol == eol && doc.encoding == encoding && !doc_modified(&doc));
    CHECK(strcmp(doc.path, path) == 0 && strcmp(doc_name(&doc), name) == 0);
    CHECK(doc_file_size(&doc) == raw_length);
    /* Unchanged: saved back byte for byte. */
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, raw, raw_length) && no_leftovers(path));
    doc_free(&doc);
    return true;
}

/* K559: a file in another encoding, opened and saved back unchanged. */
static bool enc_trip(const char *name, const char *raw, size_t raw_length, const char *text,
                     enum line_ending eol, enum text_encoding encoding)
{
    CHECK(round_trip(name, raw, raw_length, text, eol, encoding));
    return true;
}

/* K559: UTF-16 and Windows-1252 open, show and save back byte for byte;
 * a change of encoding writes the text that way; text an encoding can't
 * hold is refused with its place, the file left as it was. */
static bool test_encodings(void)
{
    char detail[400], path[FILE_PATH_MAX];
    int r = dir_create(TEST_DIR);
    CHECK(r == 0 || r == -EEXIST);
    /* UTF-16 with its byte order mark, both ends; CRLF; a character
     * beyond 16 bits (a surrogate pair) and an accent. */
    CHECK(enc_trip("le.txt", "\xFF\xFEh\0\xE9\0\r\0\n\0=\xD8\0\xDE", 14,
                   "h\xC3\xA9\n\xF0\x9F\x98\x80", EOL_CRLF, ENC_UTF16LE));
    CHECK(enc_trip("be.txt", "\xFE\xFF\0h\0\xE9\0\n", 8, "h\xC3\xA9\n", EOL_LF, ENC_UTF16BE));
    CHECK(enc_trip("le-empty.txt", "\xFF\xFE", 2, "", EOL_LF, ENC_UTF16LE));
    /* Without a mark, only when it is plainly UTF-16. */
    CHECK(enc_trip("le-bare.txt", "N\0o\0t\0e\0s\0\r\0\n\0", 14, "Notes\n", EOL_CRLF,
                   ENC_UTF16LE));
    {
        /* Chosen from the menu, UTF-16 is written the usual way: with
         * its mark. */
        struct document bare;
        doc_init(&bare);
        snprintf(path, sizeof path, TEST_DIR "/le-bare.txt");
        CHECK(doc_load(&bare, path, detail, sizeof detail) == 0 && bare.no_bom);
        doc_set_encoding(&bare, ENC_UTF16LE);
        CHECK(doc_modified(&bare) && !bare.no_bom && doc_file_size(&bare) == 16);
        CHECK(doc_save(&bare, path, detail, sizeof detail) == 0);
        CHECK(file_is(path, "\xFF\xFEN\0o\0t\0e\0s\0\r\0\n\0", 16));
        doc_free(&bare);
    }
    /* A lone surrogate (not a character): kept, written back as it was. */
    CHECK(enc_trip("lone.txt", "\xFF\xFE" "a\0\x00\xD8" "b\0", 8, "a\xED\xA0\x80" "b",
                   EOL_LF, ENC_UTF16LE));
    /* Windows-1252: its letters, the euro, an undefined byte. */
    CHECK(enc_trip("ansi.txt", "caf\xE9 \x80 5\x81\r\n", 11,
                   "caf\xC3\xA9 \xE2\x82\xAC 5\xC2\x81\n", EOL_CRLF, ENC_CP1252));
    /* UTF-16's mark on an odd length: not UTF-16; its bytes kept. */
    struct document doc;
    doc_init(&doc);
    snprintf(path, sizeof path, TEST_DIR "/odd.txt");
    CHECK(put_file(path, "\xFF\xFEh\0i", 5) == 0);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(doc.encoding == ENC_UTF8 && doc.binary && doc_length(&doc) == 5);
    doc_free(&doc);

    /* A UTF-8 file saved as UTF-16 LE, with CRLF: exact bytes; the
     * status bar's size follows; back to UTF-8, and then 1252. */
    doc_init(&doc);
    snprintf(path, sizeof path, TEST_DIR "/to16.txt");
    CHECK(put_file(path, "a\xC3\xA9\r\nb\r\n", 8) == 0);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0 && doc.encoding == ENC_UTF8);
    doc_set_encoding(&doc, ENC_UTF16LE);
    CHECK(doc_modified(&doc) && doc_file_size(&doc) == 16);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0 && !doc_modified(&doc));
    CHECK(file_is(path, "\xFF\xFE" "a\0\xE9\0\r\0\n\0b\0\r\0\n\0", 16) && no_leftovers(path));
    doc_set_encoding(&doc, ENC_CP1252);
    CHECK(doc_file_size(&doc) == 7);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, "a\xE9\r\nb\r\n", 7));
    doc_free(&doc);

    /* Text Windows-1252 can't hold: refused, with the line and the
     * character; the file unchanged; no temporary left. Its place is
     * the text's, past the CRLFs the save puts in. */
    doc_init(&doc);
    snprintf(path, sizeof path, TEST_DIR "/emoji.txt");
    CHECK(put_file(path, "one\r\ntwo\r\n", 10) == 0);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(doc_length(&doc) == 8);
    CHECK(doc_replace(&doc, 8, 8, "x\xF0\x9F\x98\x80", 5, UNDO_OTHER) == 0);
    doc_set_encoding(&doc, ENC_CP1252);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == -EILSEQ);
    CHECK(doc.encode_bad == 9);
    CHECK(strstr(detail, "Windows-1252") != NULL && strstr(detail, "line 3") != NULL &&
          strstr(detail, "U+1F600") != NULL && strstr(detail, "not changed") != NULL);
    CHECK(file_is(path, "one\r\ntwo\r\n", 10) && no_leftovers(path) && doc_modified(&doc));
    /* Bytes that aren't text can't be UTF-16 either: refused at them.
     * (A UTF-8 letter in it, or the file would read as Windows-1252.) */
    CHECK(put_file(path, "ok\xC3\xA9\nbad\xFF\n", 10) == 0);
    doc_free(&doc);
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0 && doc.invalid_utf8 == 1);
    doc_set_encoding(&doc, ENC_UTF16BE);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == -EILSEQ && doc.encode_bad == 8);
    CHECK(strstr(detail, "line 2") != NULL && strstr(detail, "FF") != NULL);
    CHECK(file_is(path, "ok\xC3\xA9\nbad\xFF\n", 10) && no_leftovers(path));
    doc_free(&doc);

    /* Bigger than the save's staging block (64 KiB), CRLF, UTF-16 BE,
     * with a character that ends exactly across many block edges:
     * every byte right. */
    static char big_text[100000], big_raw[2 + 2 * 120000];
    size_t t = 0, w = 0;
    big_raw[w++] = (char)0xFE;
    big_raw[w++] = (char)0xFF;
    for (int i = 0; t + 8 < sizeof big_text; i++) {
        if (i % 7 == 6) {
            memcpy(big_text + t, "\xE2\x82\xAC", 3);     /* the euro, U+20AC */
            t += 3;
            big_raw[w++] = (char)0x20;
            big_raw[w++] = (char)0xAC;
        } else if (i % 7 == 5) {
            big_text[t++] = '\n';
            memcpy(big_raw + w, "\0\r\0\n", 4);
            w += 4;
        } else {
            big_text[t++] = (char)('a' + i % 26);
            big_raw[w++] = 0;
            big_raw[w++] = (char)('a' + i % 26);
        }
    }
    CHECK(doc_with(&doc, ""));
    CHECK(doc_replace(&doc, 0, 0, big_text, t, UNDO_OTHER) == 0);
    doc.eol = EOL_CRLF;
    doc_set_encoding(&doc, ENC_UTF16BE);
    snprintf(path, sizeof path, TEST_DIR "/big16.txt");
    CHECK(doc_file_size(&doc) == w);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, big_raw, w));
    doc_free(&doc);
    /* And opened again: the same text, UTF-16 BE, CRLF. */
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(doc.encoding == ENC_UTF16BE && doc.eol == EOL_CRLF && doc_length(&doc) == t);
    CHECK(text_is(&doc, big_text));
    doc_free(&doc);
    return true;
}

static bool test_files(void)
{
    char detail[300];
    int r = dir_create(TEST_DIR);
    CHECK(r == 0 || r == -EEXIST);

    CHECK(round_trip("lf.txt", "one\ntwo\n", 8, "one\ntwo\n", EOL_LF, ENC_UTF8));
    CHECK(round_trip("crlf.txt", "one\r\ntwo\r\n\r\nend", 15, "one\ntwo\n\nend", EOL_CRLF,
                     ENC_UTF8));
    CHECK(round_trip("mixed.txt", "a\r\nb\nc\r", 7, "a\r\nb\nc\r", EOL_MIXED, ENC_UTF8));
    CHECK(round_trip("bom.txt", "\xEF\xBB\xBFhi\r\n", 7, "hi\n", EOL_CRLF, ENC_UTF8_BOM));
    CHECK(round_trip("empty.txt", "", 0, "", EOL_LF, ENC_UTF8));
    CHECK(round_trip("cr-cr-lf.txt", "x\r\r\ny\r\n", 7, "x\r\ny\n", EOL_CRLF, ENC_UTF8));
    CHECK(round_trip("cr.txt", "old\rmac\r\rtext", 13, "old\nmac\n\ntext", EOL_CR, ENC_UTF8));
    CHECK(round_trip("bom-only.txt", "\xEF\xBB\xBF", 3, "", EOL_LF, ENC_UTF8_BOM));

    /* Edit a CRLF file: new lines get CRLF too. */
    struct document doc;
    doc_init(&doc);
    CHECK(put_file(TEST_DIR "/crlf.txt", "a\r\nb\r\n", 6) == 0);
    CHECK(doc_load(&doc, TEST_DIR "/crlf.txt", detail, sizeof detail) == 0);
    doc_move(&doc, 2, false, false);
    CHECK(doc_type(&doc, "x\ny\n", 4) == 0 && doc_modified(&doc));
    CHECK(doc_file_size(&doc) == 12);
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0 && !doc_modified(&doc));
    CHECK(file_is(TEST_DIR "/crlf.txt", "a\r\nx\r\ny\r\nb\r\n", 12));
    /* ...and reloading gives the same text. */
    struct document again;
    doc_init(&again);
    CHECK(doc_load(&again, TEST_DIR "/crlf.txt", detail, sizeof detail) == 0);
    CHECK(text_is(&again, "a\nx\ny\nb\n") && again.eol == EOL_CRLF);
    doc_free(&again);

    /* Save as: a new name; the document follows it. */
    CHECK(doc_save(&doc, TEST_DIR "/copy.txt", detail, sizeof detail) == 0);
    CHECK(strcmp(doc.path, TEST_DIR "/copy.txt") == 0);
    CHECK(file_is(TEST_DIR "/copy.txt", "a\r\nx\r\ny\r\nb\r\n", 12));
    doc_free(&doc);

    /* A binary file: read-only, warned about, copied exactly. */
    static const char binary[] = { 'M', 'Z', 0, 1, '\n', (char)0xFF, 0, 'x' };
    CHECK(put_file(TEST_DIR "/prog.bin", binary, sizeof binary) == 0);
    doc_init(&doc);
    CHECK(doc_load(&doc, TEST_DIR "/prog.bin", detail, sizeof detail) == 0);
    CHECK(doc.binary && doc.read_only && detail[0] != '\0');
    CHECK(doc_type(&doc, "x", 1) == -EROFS);
    CHECK(doc_save(&doc, TEST_DIR "/prog2.bin", detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/prog2.bin", binary, sizeof binary));
    doc_free(&doc);

    /* Not UTF-8 and no UTF-8 character in it: an old Windows file
     * (Windows-1252, K559), shown as its letters, the bytes kept. */
    CHECK(put_file(TEST_DIR "/latin1.txt", "caf\xE9\n", 5) == 0);
    doc_init(&doc);
    CHECK(doc_load(&doc, TEST_DIR "/latin1.txt", detail, sizeof detail) == 0);
    CHECK(doc.encoding == ENC_CP1252 && doc.invalid_utf8 == 0 && !doc.read_only);
    CHECK(text_is(&doc, "caf\xC3\xA9\n"));
    CHECK(doc_column(&doc, 5) == 4);                /* the accent: two bytes, one column */
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/latin1.txt", "caf\xE9\n", 5));

    /* Opening what can't be opened leaves the document alone. */
    CHECK(doc_load(&doc, TEST_DIR "/missing.txt", detail, sizeof detail) == -ENOENT);
    CHECK(detail[0] != '\0' && strcmp(doc.path, TEST_DIR "/latin1.txt") == 0);
    CHECK(doc_load(&doc, TEST_DIR, detail, sizeof detail) == -EISDIR);
    CHECK(text_is(&doc, "caf\xC3\xA9\n"));
    doc_free(&doc);
    return true;
}

/* ------------------------------------------------------------ safe save -- */

static bool test_safe_save(void)
{
    char detail[300];
    const char *path = TEST_DIR "/safe.txt";
    CHECK(put_file(path, "ORIGINAL", 8) == 0);
    struct document doc;
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    doc_select(&doc, 0, doc_length(&doc));
    CHECK(doc_type(&doc, "new text\nline two\n", 18) == 0);

    /* A failure at each step: the old file stays, nothing is left over,
     * the document is still "modified". */
    for (int step = 1; step <= 3; step++) {
        np_save_fail_step = step;
        int err = doc_save(&doc, path, detail, sizeof detail);
        np_save_fail_step = 0;
        CHECK(err < 0 && detail[0] != '\0');
        CHECK(file_is(path, "ORIGINAL", 8));
        CHECK(no_leftovers(path));
        CHECK(doc_modified(&doc));
    }
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, "new text\nline two\n", 18) && no_leftovers(path));
    CHECK(!doc_modified(&doc));

    /* A brand-new file that fails at the last step doesn't appear. */
    const char *fresh = TEST_DIR "/fresh.txt";
    struct file_info info;
    np_save_fail_step = 3;
    CHECK(doc_save(&doc, fresh, detail, sizeof detail) < 0);
    np_save_fail_step = 0;
    CHECK(file_stat(fresh, &info) == -ENOENT && no_leftovers(fresh));
    CHECK(strcmp(doc.path, path) == 0);             /* still the old name */

    /* Real errors. */
    CHECK(doc_save(&doc, TEST_DIR "/no/such/folder.txt", detail, sizeof detail) == -ENOENT);
    CHECK(doc_save(&doc, TEST_DIR, detail, sizeof detail) == -EISDIR);
    CHECK(doc_save(&doc, "", detail, sizeof detail) == -EINVAL);
    CHECK(strcmp(doc.path, path) == 0 && !doc_modified(&doc));
    /* A leftover temporary file from an earlier crash is not overwritten. */
    char leftover[FILE_PATH_MAX];
    snprintf(leftover, sizeof leftover, "%s.kvsave-%ld-0", path, (long)getpid());
    CHECK(put_file(leftover, "keep me", 7) == 0);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(leftover, "keep me", 7));
    file_delete(leftover);
    doc_free(&doc);
    return true;
}

/* -------------------------------------------------------------- limits -- */

static bool test_limits(void)
{
    char detail[300];
    /* The limit, lowered so it can be tested in little memory (the code
     * reads doc_max_bytes, so this is the same path as 1 GB). */
    size_t saved_limit = doc_max_bytes;
    doc_max_bytes = 256 * 1024;

    /* A file a little over the limit is refused; the document is kept. */
    const char *big = TEST_DIR "/big.txt";
    static char block[64 * 1024];
    memset(block, 'a', sizeof block);
    int h = file_open(big, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    bool written = true;
    for (size_t done = 0; done < doc_max_bytes; done += sizeof block)
        written = written && file_write(h, block, sizeof block) == (long)sizeof block;
    written = written && file_write(h, "b", 1) == 1;
    handle_close(h);
    CHECK(written);
    struct document doc;
    CHECK(doc_with(&doc, "keep"));
    CHECK(doc_load(&doc, big, detail, sizeof detail) == -EFBIG);
    CHECK(text_is(&doc, "keep") && detail[0] != '\0');
    file_delete(big);
    doc_free(&doc);

    /* Edits may not push the document past the limit. */
    doc_init(&doc);
    size_t size = doc_max_bytes - 10;
    char *data = np_malloc(size + 16);
    CHECK(data != NULL);
    memset(data, 'z', size);
    struct text_buffer text;
    tb_init(&text);
    CHECK(tb_adopt(&text, data, size, size + 16, 0) == 0);
    doc_replace_text(&doc, &text);
    doc_move(&doc, 5, false, false);
    char twenty[20];
    memset(twenty, 'q', sizeof twenty);
    CHECK(doc_type(&doc, twenty, 20) == -EFBIG && doc_length(&doc) == size);
    CHECK(doc_type(&doc, twenty, 10) == 0 && doc_length(&doc) == doc_max_bytes);
    CHECK(doc_type(&doc, "x", 1) == -EFBIG);
    doc_select(&doc, 0, 4);                         /* replacing is fine */
    CHECK(doc_type(&doc, twenty, 4) == 0 && doc_length(&doc) == doc_max_bytes);
    /* Replace all that would grow past it: refused, nothing changed. */
    size_t count;
    CHECK(doc_replace_all(&doc, "z", 1, "zz", 2, FIND_CASE, 0, doc_length(&doc), &count) ==
          -EFBIG && count == 0 && doc_length(&doc) == doc_max_bytes);
    CHECK(doc_replace_all(&doc, "zz", 2, "z", 1, FIND_CASE, 0, doc_length(&doc), &count) == 0 &&
          count > 0 && doc_length(&doc) < doc_max_bytes);
    doc_free(&doc);
    doc_max_bytes = saved_limit;

    /* A very long line. */
    enum { LONG = 200000 };
    data = np_malloc(LONG + 2);
    CHECK(data != NULL);
    for (size_t i = 0; i < LONG; i++)
        data[i] = i % 50 == 49 ? ' ' : 'w';
    data[LONG] = '\n';
    tb_init(&text);
    CHECK(tb_adopt(&text, data, LONG + 1, LONG + 2, SIZE_MAX) == 0);
    doc_init(&doc);
    doc_replace_text(&doc, &text);
    doc_recount_widest(&doc);
    CHECK(doc.widest == LONG && tb_lines(&doc.text) == 2);
    CHECK(doc_column(&doc, LONG) == LONG);
    CHECK(doc_pos_at_column(&doc, 0, 123456, false) == 123456);
    CHECK(doc_word_right(&doc, 0) == 50);
    doc_move(&doc, LONG, false, false);
    CHECK(doc_vertical(&doc, 1) == LONG + 1);
    doc_free(&doc);
    return true;
}

/* -------------------------------------------------------- out of memory -- */

static bool test_out_of_memory(void)
{
    /* Fail the 1st, 2nd, 3rd... allocation of an edit until it succeeds;
     * each failure must leave the document exactly as it was. */
    struct document doc;
    CHECK(doc_with(&doc, "first line\nsecond line\n"));
    doc_select(&doc, 3, 15);
    static char paste[20000];
    for (size_t i = 0; i < sizeof paste; i++)
        paste[i] = i % 40 == 39 ? '\n' : 'p';
    bool done = false;
    for (int k = 0; k < 20 && !done; k++) {
        size_t records = doc.record_count;
        np_fail_after = k;
        int err = doc_type(&doc, paste, sizeof paste);
        np_fail_after = -1;
        if (err == 0) {
            done = true;
            break;
        }
        CHECK(err == -ENOMEM);
        CHECK(text_is(&doc, "first line\nsecond line\n"));
        CHECK(doc.anchor == 3 && doc.caret == 15 && doc.record_count == records);
        CHECK(tb_lines(&doc.text) == 3);
    }
    CHECK(done && doc_length(&doc) == 23 - 12 + sizeof paste);

    /* Undo when memory is short: refused cleanly, then works. */
    size_t length = doc_length(&doc);
    done = false;
    for (int k = 0; k < 20 && !done; k++) {
        np_fail_after = k;
        int err = doc_undo(&doc);
        np_fail_after = -1;
        if (err == 0)
            done = true;
        else
            CHECK(err == -ENOMEM && doc_length(&doc) == length && doc_can_undo(&doc));
    }
    CHECK(done && text_is(&doc, "first line\nsecond line\n"));

    /* Copying the selection. */
    doc_select(&doc, 0, 5);
    size_t n;
    np_fail_after = 0;
    char *copy = doc_copy_selection(&doc, &n);
    np_fail_after = -1;
    CHECK(copy == NULL && n == SIZE_MAX);

    /* Loading: the document is kept whatever fails. */
    char detail[300];
    CHECK(put_file(TEST_DIR "/oom.txt", "a\nb\nc\n", 6) == 0);
    done = false;
    for (int k = 0; k < 10 && !done; k++) {
        np_fail_after = k;
        int err = doc_load(&doc, TEST_DIR "/oom.txt", detail, sizeof detail);
        np_fail_after = -1;
        if (err == 0)
            done = true;
        else
            CHECK(err == -ENOMEM && text_is(&doc, "first line\nsecond line\n"));
    }
    CHECK(done && text_is(&doc, "a\nb\nc\n"));
    doc_free(&doc);
    return true;
}

/* ---------------------------------------------------------- byte scans -- */

static bool test_scans(void)
{
    /* The eight-at-a-time scans against plain loops, at every alignment
     * and length, with bytes that look like the ones searched for. */
    static char buffer[320];
    for (int round = 0; round < 3000; round++) {
        size_t n = random_next() % 270, offset = random_next() % 8;
        char *p = buffer + offset;
        for (size_t i = 0; i < n; i++) {
            uint32_t r = random_next() % 24;
            p[i] = r == 0   ? '\n'
                 : r == 1   ? '\t'
                 : r == 2   ? (char)0xC3
                 : r == 3   ? (char)0x8A        /* '\n' | 0x80 */
                 : r == 4   ? '\r'
                 : r == 5   ? 0
                 : r == 6   ? (char)0x89        /* '\t' | 0x80 */
                 : round % 3 == 0 ? 'a'         /* long plain runs too */
                                  : (char)('a' + r);
        }
        size_t count = 0, simple = n;
        const char *first = NULL, *last = NULL;
        for (size_t i = 0; i < n; i++)
            if (p[i] == '\n') {
                count++;
                if (first == NULL)
                    first = p + i;
                last = p + i;
            }
        for (size_t i = 0; i < n; i++)
            if ((uint8_t)p[i] >= 0x80 || p[i] == '\t' || p[i] == '\n') {
                simple = i;
                break;
            }
        CHECK(np_count_byte(p, n, '\n') == count);
        CHECK(np_find_byte(p, n, '\n') == first);
        CHECK(np_find_byte_back(p, n, '\n') == last);
        CHECK(np_simple_prefix(p, n) == simple);
        const char *zero = NULL;
        for (size_t i = 0; i < n && zero == NULL; i++)
            if (p[i] == 0)
                zero = p + i;
        CHECK(np_find_byte(p, n, 0) == zero);
    }
    CHECK(np_count_byte(buffer, 0, 'a') == 0 && np_find_byte(buffer, 0, 'a') == NULL);
    CHECK(np_find_byte_back(buffer, 0, 'a') == NULL && np_simple_prefix(buffer, 0) == 0);
    return true;
}

/* ------------------------------------------------------- column cache -- */

/* The column of text[at] in a line starting at text[0], the slow way. */
static size_t ref_column(const char *line, size_t at, size_t tab)
{
    size_t col = 0, i = 0;
    while (i < at) {
        size_t size;
        uint32_t c = utf8_decode(line + i, at - i, &size);
        col += c == '\t' ? tab - col % tab : 1;
        i += size;
    }
    return col;
}

/* Every column question about line `line` (whose text is ref[0..n),
 * starting at offset `base`) answered right, at sampled positions. */
static bool columns_agree(const struct document *doc, size_t line, const char *ref, size_t n,
                          size_t base, size_t samples)
{
    size_t tab = doc->tab_width;
    size_t width = ref_column(ref, n, tab);
    CHECK(doc_line_columns(doc, line) == width);
    bool exact;
    CHECK(doc_line_columns_bound(doc, line, &exact) >= width);
    for (size_t k = 0; k < samples; k++) {
        /* A character boundary (where the caret can be). */
        size_t target = random_next() % (n + 1), at = 0;
        while (at < target) {
            size_t size;
            utf8_decode(ref + at, n - at, &size);
            if (at + size > target)
                break;
            at += size;
        }
        size_t col = ref_column(ref, at, tab);
        CHECK(doc_column(doc, base + at) == col);
        CHECK(doc_pos_at_column(doc, line, col, false) == base + at);
    }
    CHECK(doc_pos_at_column(doc, line, width + 5, false) == base + n);
    return true;
}

static bool test_column_cache(void)
{
    /* One long line (many checkpoints), edited at random: the cached
     * answers must always match a fresh walk. Tabs, multi-byte and broken
     * characters make every column different from its offset. */
    enum { MAX = 60000 };
    static char ref[MAX + 64];
    static const char *const pieces[] = { "a", "bc", "\t", " ", "\xC3\xA9", "\xE2\x82\xAC",
                                          "\x80", "xyz", "\xF0\x9F\x98\x80", "\xC3",
                                          "\xE2\x82" };
    enum { PIECES = sizeof pieces / sizeof pieces[0] };
    size_t n = 0;
    while (n < 40000) {
        const char *piece = pieces[random_next() % PIECES];
        size_t k = strlen(piece);
        memcpy(ref + n, piece, k);
        n += k;
    }
    struct document doc;
    doc_init(&doc);
    CHECK(doc_type(&doc, "first\n", 6) == 0);
    CHECK(doc_type(&doc, ref, n) == 0);
    CHECK(doc_type(&doc, "\nlast", 5) == 0);
    size_t base = 6;
    CHECK(columns_agree(&doc, 1, ref, n, base, 40));
    for (int op = 0; op < 300; op++) {
        size_t at = random_next() % (n + 1);
        if (random_next() % 3 != 0 && n < MAX) {
            const char *piece = pieces[random_next() % PIECES];
            size_t k = strlen(piece);
            CHECK(doc_replace(&doc, base + at, base + at, piece, k, UNDO_OTHER) == 0);
            memmove(ref + at + k, ref + at, n - at);
            memcpy(ref + at, piece, k);
            n += k;
        } else {
            size_t k = random_next() % 50;
            if (k > n - at)
                k = n - at;
            CHECK(doc_replace(&doc, base + at, base + at + k, "", 0, UNDO_OTHER) == 0);
            memmove(ref + at, ref + at + k, n - at - k);
            n -= k;
        }
        CHECK(columns_agree(&doc, 1, ref, n, base, 4));
        if (op % 50 == 0) {
            /* Lines added and removed above: the cache follows the line. */
            CHECK(doc_replace(&doc, 0, 0, "x\n", 2, UNDO_OTHER) == 0);
            CHECK(columns_agree(&doc, 2, ref, n, base + 2, 3));
            CHECK(doc_replace(&doc, 0, 2, "", 0, UNDO_OTHER) == 0);
        }
    }
    /* A different tab width changes every column. */
    doc_set_tab_width(&doc, 8);
    CHECK(columns_agree(&doc, 1, ref, n, base, 20));
    doc_set_tab_width(&doc, 3);
    CHECK(columns_agree(&doc, 1, ref, n, base, 20));
    /* Undo all of it, and the first line comes back the same. */
    while (doc_can_undo(&doc))
        CHECK(doc_undo(&doc) == 0);
    CHECK(doc_length(&doc) == 0);
    doc_free(&doc);

    /* Many long lines in use at once: more than the cache's slots. */
    doc_init(&doc);
    static char line[5000];
    for (size_t i = 0; i < sizeof line; i++)
        line[i] = i % 9 == 0 ? '\t' : 'm';
    for (int i = 0; i < COL_SLOTS * 2; i++) {
        CHECK(doc_type(&doc, line, sizeof line) == 0);
        CHECK(doc_type(&doc, "\n", 1) == 0);
    }
    size_t width = ref_column(line, sizeof line, doc.tab_width);
    for (int round = 0; round < 3; round++)
        for (size_t l = 0; l < (size_t)COL_SLOTS * 2; l++) {
            size_t at = random_next() % sizeof line, s = tb_line_start(&doc.text, l);
            CHECK(doc_column(&doc, s + at) == ref_column(line, at, doc.tab_width));
            CHECK(doc_line_columns(&doc, l) == width);
        }
    doc_free(&doc);
    return true;
}

/* ------------------------------------------------------------ the widest -- */

static bool test_widest(void)
{
    struct document doc;
    CHECK(doc_with(&doc, "short\n\tx\nthe longest line here\n\xC3\xA9\xC3\xA9"));
    doc_recount_widest(&doc);
    CHECK(doc.widest == 21 && !doc.widest_stale);
    /* Typing widens at once. */
    doc_move(&doc, 5, false, false);
    CHECK(doc_type(&doc, "......................", 22) == 0 && doc.widest == 27);
    /* Deleting may leave it too wide: a recount in small slices fixes it. */
    CHECK(doc_undo(&doc) == 0);
    CHECK(doc.widest >= 21);
    int slices = 0;
    while (!doc_recount_widest_step(&doc, 4) && slices < 1000)
        slices++;
    CHECK(slices > 1 && doc.widest == 21 && !doc.widest_stale);
    doc_free(&doc);

    /* A loaded text: counted in steps, growing towards the exact value. */
    doc_init(&doc);
    static char text[200000];
    size_t n = 0, longest = 0;
    for (int line = 0; n + 600 < sizeof text; line++) {
        size_t len = random_next() % (line % 97 == 0 ? 500 : 60);
        memset(text + n, line % 5 == 0 ? '\t' : 'w', len);
        size_t cols = line % 5 == 0 ? len * doc.tab_width : len;
        if (cols > longest)
            longest = cols;
        n += len;
        text[n++] = '\n';
    }
    char *data = np_malloc(n);
    CHECK(data != NULL);
    memcpy(data, text, n);
    struct text_buffer tb;
    tb_init(&tb);
    CHECK(tb_adopt(&tb, data, n, n, SIZE_MAX) == 0);
    doc_replace_text(&doc, &tb);
    size_t last = 0;
    while (!doc_recount_widest_step(&doc, 1000)) {
        CHECK(doc.widest >= last && doc.widest <= longest);
        last = doc.widest;
    }
    CHECK(doc.widest == longest);
    doc_free(&doc);
    return true;
}

/* ----------------------------------------------------------- word wrap -- */

/* Check the rows of `line` for width `w`: they tile the line, each fits
 * (but for one long word, or a blank or tab hanging over the edge), and
 * the cached functions agree with walking row by row. */
static bool rows_agree(const struct document *doc, size_t line, int32_t w)
{
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    size_t row = 0, pos = start;
    for (;;) {
        CHECK(doc_wrap_row_start(doc, line, row, w) == pos);
        size_t next = doc_wrap_row_end(doc, pos, end, w);
        CHECK(next > pos || (next == end && pos == end));
        size_t cols = doc_columns_between(doc, pos, next, 0);
        if (cols > (size_t)w) {
            size_t last = doc_prev_char(doc, next);
            char c = tb_byte(tb, last);
            bool hangs = c == ' ' || c == '\t';
            bool one_word = doc_columns_between(doc, pos, last, 0) <= (size_t)w;
            CHECK(hangs || one_word);
        }
        if ((row & 7) == 0 || next == end) {
            size_t row_start, probe = pos + (next - pos) / 2;
            while (probe > pos && (tb_byte(tb, probe) & 0xC0) == 0x80)
                probe--;
            CHECK(doc_wrap_locate(doc, probe, w, &row_start) == row && row_start == pos);
        }
        row++;
        if (next >= end)
            break;
        pos = next;
    }
    CHECK(doc_wrap_rows(doc, line, w) == row);
    CHECK(doc_wrap_row_start(doc, line, row, w) == SIZE_MAX);
    return true;
}

static bool test_wrap(void)
{
    struct document doc;
    CHECK(doc_with(&doc, "aaa bbb ccc\nabcdefghij\naaaa bbbb\n\tx\tyy\tzzz\n"));
    size_t s;
    CHECK(doc_wrap_row_end(&doc, 0, 11, 8) == 8);           /* "aaa bbb " | "ccc" */
    CHECK(doc_wrap_rows(&doc, 0, 8) == 2);
    CHECK(doc_wrap_rows(&doc, 1, 4) == 3);                  /* "abcd" "efgh" "ij" */
    CHECK(doc_wrap_row_start(&doc, 1, 2, 4) == 12 + 8);
    CHECK(doc_wrap_row_end(&doc, 23, 32, 4) == 28);         /* "aaaa " hangs the blank */
    CHECK(doc_wrap_locate(&doc, 30, 4, &s) == 1 && s == 28);
    CHECK(doc_wrap_rows(&doc, 4, 8) == 1);                  /* an empty line: one row */
    for (size_t l = 0; l < tb_lines(&doc.text); l++)
        for (int32_t w = 1; w < 14; w++)
            CHECK(rows_agree(&doc, l, w));
    doc_free(&doc);

    /* A long line of words: many rows, checkpoints in the cache; edits
     * in the middle keep every answer right. */
    doc_init(&doc);
    static char text[50000];
    size_t n = 0;
    while (n < 40000) {
        size_t word = 1 + random_next() % 12;
        for (size_t i = 0; i < word; i++)
            text[n++] = random_next() % 17 == 0 ? '\t' : (char)('a' + random_next() % 26);
        text[n++] = ' ';
    }
    memset(text + 20000, 'L', 300);                         /* longer than a row */
    CHECK(doc_type(&doc, "top\n", 4) == 0 && doc_type(&doc, text, n) == 0);
    CHECK(doc_type(&doc, "\nend", 4) == 0);
    CHECK(rows_agree(&doc, 1, 80));
    CHECK(rows_agree(&doc, 1, 37));
    for (int op = 0; op < 40; op++) {
        size_t at = 4 + random_next() % n;
        while ((tb_byte(&doc.text, at) & 0xC0) == 0x80)
            at++;
        if (op % 2 == 0)
            CHECK(doc_replace(&doc, at, at, "word ", 5, UNDO_OTHER) == 0);
        else
            CHECK(doc_replace(&doc, at, at + 3 < 4 + n ? at + 3 : at, "", 0, UNDO_OTHER) == 0);
        n = tb_line_end(&doc.text, 1) - 4;
        CHECK(rows_agree(&doc, 1, op % 3 == 0 ? 37 : 80));
    }
    doc_free(&doc);
    return true;
}

/* -------------------------------------------------------- find, replace -- */

static bool found_at(const struct document *doc, const char *needle, size_t from,
                     unsigned flags, size_t want_start, bool want_wrapped)
{
    size_t s, e;
    bool wrapped;
    if (!doc_find(doc, needle, strlen(needle), from, flags, &s, &e, &wrapped))
        return want_start == SIZE_MAX;
    return s == want_start && e - s >= 1 && wrapped == want_wrapped;
}

static bool test_find(void)
{
    struct document doc;
    /*                  0         1         2         3         4 */
    /*                  0123456789012345678901234567890123456789012 */
    CHECK(doc_with(&doc, "Cat catalog CAT\nconcat cat_x cat.\nend cat"));
    CHECK(found_at(&doc, "cat", 0, 0, 0, false));
    CHECK(found_at(&doc, "cat", 1, 0, 4, false));
    CHECK(found_at(&doc, "cat", 1, FIND_CASE, 4, false));
    CHECK(found_at(&doc, "CAT", 0, FIND_CASE, 12, false));
    CHECK(found_at(&doc, "cat", 1, FIND_WORD, 12, false));      /* not "catalog" */
    /* Whole words: "concat", "cat_x" are not "cat"; "cat." is. */
    size_t s, e;
    bool wrapped;
    CHECK(doc_find(&doc, "cat", 3, 13, FIND_WORD, &s, &e, &wrapped) && s == 29 && e == 32);
    CHECK(doc_find(&doc, "cat", 3, 30, FIND_WORD, &s, &e, &wrapped) && s == 38);
    /* Off the end: not found, or found from the start when wrapping. */
    CHECK(!doc_find(&doc, "cat", 3, 39, FIND_WORD, &s, &e, &wrapped));
    CHECK(doc_find(&doc, "cat", 3, 39, FIND_WORD | FIND_WRAP, &s, &e, &wrapped) && s == 0 &&
          wrapped);
    /* Backwards: the last match ending at or before `from`. */
    CHECK(doc_find(&doc, "cat", 3, 15, FIND_BACKWARD, &s, &e, &wrapped) && s == 12);
    CHECK(doc_find(&doc, "cat", 3, 14, FIND_BACKWARD, &s, &e, &wrapped) && s == 4);
    CHECK(!doc_find(&doc, "cat", 3, 2, FIND_BACKWARD, &s, &e, &wrapped));
    CHECK(doc_find(&doc, "cat", 3, 2, FIND_BACKWARD | FIND_WRAP, &s, &e, &wrapped) &&
          s == 38 && wrapped);
    /* Across a line break, and a needle longer than the text. */
    CHECK(doc_find(&doc, "CAT\ncon", 7, 0, FIND_CASE, &s, &e, &wrapped) && s == 12);
    static char huge[FIND_MAX];
    memset(huge, 'c', sizeof huge);
    CHECK(!doc_find(&doc, huge, sizeof huge, 0, FIND_WRAP, &s, &e, &wrapped));
    CHECK(!doc_find(&doc, "", 0, 0, 0, &s, &e, &wrapped));
    /* doc_match_at and the range search (for highlighting). */
    CHECK(doc_match_at(&doc, "cat", 3, 12, 0, &e) && e == 15);
    CHECK(!doc_match_at(&doc, "cat", 3, 12, FIND_CASE, &e));
    CHECK(!doc_match_at(&doc, "cat", 3, 4, FIND_WORD, &e));
    CHECK(doc_find_range(&doc, "cat", 3, 5, 20, 0, &s, &e) && s == 12);
    CHECK(!doc_find_range(&doc, "cat", 3, 13, 19, 0, &s, &e));
    doc_free(&doc);

    /* Letters beyond ASCII match in either case; others only as they are. */
    CHECK(doc_with(&doc, "Ünïcode ÉTÉ été Привет мир ΣΟΦΙΑ σοφια"));
    CHECK(found_at(&doc, "üNÏCODE", 0, 0, 0, false));
    CHECK(!doc_find(&doc, "üNÏCODE", strlen("üNÏCODE"), 0, FIND_CASE, &s, &e, &wrapped));
    CHECK(doc_find(&doc, "été", strlen("été"), 0, 0, &s, &e, &wrapped) &&
          s == strlen("Ünïcode "));
    CHECK(doc_find(&doc, "été", strlen("été"), 0, FIND_CASE, &s, &e, &wrapped) &&
          s == strlen("Ünïcode ÉTÉ "));
    CHECK(doc_find(&doc, "пРИВЕТ", strlen("пРИВЕТ"), 0, FIND_WORD, &s, &e, &wrapped) &&
          s == strlen("Ünïcode ÉTÉ été "));
    CHECK(doc_find(&doc, "σοφια", strlen("σοφια"), 0, 0, &s, &e, &wrapped) &&
          s == strlen("Ünïcode ÉTÉ été Привет мир "));
    /* Whole words know letters of every language: "мир" is a word,
     * "ир" inside it is not. */
    CHECK(!doc_find(&doc, "ир", strlen("ир"), 0, FIND_WORD, &s, &e, &wrapped));
    doc_free(&doc);

    /* A broken byte in the text or the needle doesn't confuse anything. */
    CHECK(doc_with(&doc, "a\xFF" "b \xC3 \xC3\xA9"));
    CHECK(found_at(&doc, "\xFF" "B", 0, 0, 1, false));
    CHECK(found_at(&doc, "\xC3\x89", 0, 0, 6, false));      /* É finds é */
    CHECK(found_at(&doc, "\xC3 ", 0, 0, 4, false));
    doc_free(&doc);

    /* A search across the buffer's gap, wherever it is. */
    CHECK(doc_with(&doc, "0123456789needle0123456789"));
    for (size_t gap = 0; gap <= doc_length(&doc); gap++) {
        doc_move(&doc, gap, false, false);          /* the gap goes here */
        CHECK(doc_type(&doc, "#", 1) == 0 && doc_backspace(&doc) == 0);
        CHECK(found_at(&doc, "NEEDLE", 0, 0, 10, false));
        CHECK(doc_find(&doc, "needle", 6, 26, FIND_BACKWARD, &s, &e, &wrapped) && s == 10);
    }
    doc_free(&doc);
    return true;
}

static bool test_replace(void)
{
    struct document doc;
    size_t count;
    CHECK(doc_with(&doc, "one fish two fish\nred Fish blue fish"));
    doc_mark_saved(&doc);
    CHECK(doc_replace_all(&doc, "fish", 4, "cat", 3, 0, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 4 && text_is(&doc, "one cat two cat\nred cat blue cat"));
    CHECK(tb_lines(&doc.text) == 2 && doc_modified(&doc));
    /* All of it is ONE step. */
    CHECK(doc.record_count == 1);
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "one fish two fish\nred Fish blue fish"));
    CHECK(!doc_modified(&doc));
    CHECK(doc_redo(&doc) == 0 && text_is(&doc, "one cat two cat\nred cat blue cat"));
    CHECK(doc_undo(&doc) == 0);
    /* Match case; a range; growing; nothing found. */
    CHECK(doc_replace_all(&doc, "fish", 4, "FISHES", 6, FIND_CASE, 0, doc_length(&doc),
                          &count) == 0 && count == 3);
    CHECK(text_is(&doc, "one FISHES two FISHES\nred Fish blue FISHES"));
    CHECK(doc_undo(&doc) == 0);
    CHECK(doc_replace_all(&doc, "fish", 4, "", 0, 0, 4, 17, &count) == 0 && count == 2);
    CHECK(text_is(&doc, "one  two \nred Fish blue fish"));
    CHECK(doc_undo(&doc) == 0);
    CHECK(doc_replace_all(&doc, "whale", 5, "x", 1, 0, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 0 && text_is(&doc, "one fish two fish\nred Fish blue fish"));
    /* Replacing with text holding the needle doesn't loop. */
    CHECK(doc_replace_all(&doc, "o", 1, "oo", 2, 0, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 2 && text_is(&doc, "oone fish twoo fish\nred Fish blue fish"));
    /* Lines joined and split: the line index follows. */
    CHECK(doc_replace_all(&doc, "\n", 1, " / ", 3, 0, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 1 && tb_lines(&doc.text) == 1);
    CHECK(doc_replace_all(&doc, " ", 1, "\n", 1, 0, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 8 && tb_lines(&doc.text) == 9);
    /* Whole words only. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "id idx id_2 (id) id"));
    CHECK(doc_replace_all(&doc, "id", 2, "key", 3, FIND_WORD, 0, doc_length(&doc), &count) == 0);
    CHECK(count == 3 && text_is(&doc, "key idx id_2 (key) key"));
    /* Read-only documents refuse it. */
    doc.read_only = true;
    CHECK(doc_replace_all(&doc, "key", 3, "x", 1, 0, 0, doc_length(&doc), &count) == -EROFS);
    doc.read_only = false;

    /* Out of memory at each allocation: refused, nothing changed. */
    const char *before = "key idx id_2 (key) key";
    bool done = false;
    for (int k = 0; k < 10 && !done; k++) {
        size_t records = doc.record_count;
        np_fail_after = k;
        int err = doc_replace_all(&doc, "key", 3, "value", 5, 0, 0, doc_length(&doc), &count);
        np_fail_after = -1;
        if (err == 0) {
            done = true;
            break;
        }
        CHECK(err == -ENOMEM && count == 0 && text_is(&doc, before));
        CHECK(doc.record_count == records);
    }
    CHECK(done && text_is(&doc, "value idx id_2 (value) value"));
    doc_free(&doc);
    return true;
}

/* -------------------------------------------- indentation and newlines -- */

static bool test_indent(void)
{
    struct document doc;
    CHECK(doc_with(&doc, "if x:\n    body\n\nend"));
    /* Enter keeps the indentation of the line (only what's before the
     * caret), or not at all when auto-indent is off. */
    doc_move(&doc, 14, false, false);                       /* after "    body" */
    CHECK(doc_newline(&doc, true) == 0 && doc.caret == 19);
    CHECK(text_is(&doc, "if x:\n    body\n    \n\nend"));
    CHECK(doc_undo(&doc) == 0);
    doc_move(&doc, 8, false, false);                        /* inside the indent */
    CHECK(doc_newline(&doc, true) == 0 && text_is(&doc, "if x:\n  \n    body\n\nend"));
    CHECK(doc_undo(&doc) == 0);
    doc_move(&doc, 14, false, false);
    CHECK(doc_newline(&doc, false) == 0 && text_is(&doc, "if x:\n    body\n\n\nend"));
    CHECK(doc_undo(&doc) == 0 && text_is(&doc, "if x:\n    body\n\nend"));

    /* Indent the selected lines (empty ones stay empty), one step. */
    doc_select(&doc, 2, 19);
    CHECK(doc_indent(&doc, false) == 0);
    CHECK(text_is(&doc, "\tif x:\n\t    body\n\n\tend"));
    CHECK(doc_sel_start(&doc) == 0 && doc_sel_end(&doc) == doc_length(&doc));
    CHECK(doc_indent(&doc, true) == 0);
    CHECK(text_is(&doc, "    \tif x:\n    \t    body\n\n    \tend"));
    CHECK(doc_unindent(&doc) == 0 && text_is(&doc, "\tif x:\n\t    body\n\n\tend"));
    CHECK(doc_unindent(&doc) == 0 && text_is(&doc, "if x:\n    body\n\nend"));
    CHECK(doc_unindent(&doc) == 0 && text_is(&doc, "if x:\nbody\n\nend"));
    size_t records = doc.record_count;
    CHECK(doc_unindent(&doc) == 0 && doc.record_count == records);  /* nothing: no step */
    for (int i = 0; i < 5; i++)
        CHECK(doc_undo(&doc) == 0);
    CHECK(text_is(&doc, "if x:\n    body\n\nend"));

    /* Smart Home: the first non-blank, then column 0. */
    doc_move(&doc, 12, false, false);
    CHECK(doc_smart_home(&doc) == 10);
    doc_move(&doc, 10, false, false);
    CHECK(doc_smart_home(&doc) == 6);
    /* Select line. */
    size_t from, to;
    doc_move(&doc, 8, false, false);
    doc_selected_lines(&doc, &from, &to);
    CHECK(from == 6 && to == 15);
    doc_move(&doc, doc_length(&doc), false, false);
    doc_selected_lines(&doc, &from, &to);
    CHECK(from == 16 && to == 19);
    doc_free(&doc);
    return true;
}

/* -------------------------------------------- line endings, BOM, files -- */

static bool test_formats(void)
{
    char detail[300];
    struct document doc;
    doc_init(&doc);
    /* Mixed endings: normalised to one kind as ONE undo step, the caret
     * staying on the same character. */
    CHECK(put_file(TEST_DIR "/mixed2.txt", "a\r\nb\nc\rd\r\n", 10) == 0);
    CHECK(doc_load(&doc, TEST_DIR "/mixed2.txt", detail, sizeof detail) == 0);
    CHECK(doc.eol == EOL_MIXED && text_is(&doc, "a\r\nb\nc\rd\r\n"));
    doc_move(&doc, 7, false, false);                        /* before 'd' */
    CHECK(doc_set_line_ending(&doc, EOL_CRLF) == 0);
    CHECK(text_is(&doc, "a\nb\nc\nd\n") && doc.eol == EOL_CRLF && doc.caret == 6);
    CHECK(doc_modified(&doc) && doc_file_size(&doc) == 12);
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0 && !doc_modified(&doc));
    CHECK(file_is(TEST_DIR "/mixed2.txt", "a\r\nb\r\nc\r\nd\r\n", 12));
    /* Switching between the clean kinds changes only the saved bytes. */
    CHECK(doc_set_line_ending(&doc, EOL_CR) == 0 && doc_modified(&doc));
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/mixed2.txt", "a\rb\rc\rd\r", 8));
    CHECK(doc_set_line_ending(&doc, EOL_LF) == 0);
    doc_set_encoding(&doc, ENC_UTF8_BOM);
    CHECK(doc_modified(&doc) && doc_file_size(&doc) == 11);
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/mixed2.txt", "\xEF\xBB\xBF" "a\nb\nc\nd\n", 11));
    doc_set_encoding(&doc, ENC_UTF8);
    CHECK(doc_modified(&doc) && doc_file_size(&doc) == 8);
    doc_free(&doc);

    /* Bigger than the save's staging buffer, with CRLF: exact bytes. */
    static char lines[300000];
    size_t n = 0;
    while (n + 40 < sizeof lines / 2) {
        size_t len = random_next() % 30;
        for (size_t i = 0; i < len; i++)
            lines[n++] = (char)('a' + random_next() % 26);
        lines[n++] = '\r';
        lines[n++] = '\n';
    }
    CHECK(put_file(TEST_DIR "/crlf-big.txt", lines, n) == 0);
    doc_init(&doc);
    CHECK(doc_load(&doc, TEST_DIR "/crlf-big.txt", detail, sizeof detail) == 0);
    CHECK(doc.eol == EOL_CRLF && doc_file_size(&doc) == n);
    CHECK(doc_save(&doc, TEST_DIR "/crlf-big2.txt", detail, sizeof detail) == 0);
    int h = file_open(TEST_DIR "/crlf-big2.txt", FILE_READ);
    CHECK(h >= 0);
    static char back[300000];
    long got = file_read(h, back, sizeof back);
    handle_close(h);
    CHECK(got == (long)n && memcmp(back, lines, n) == 0);
    doc_free(&doc);

    /* Invalid UTF-8 survives editing and saving byte for byte. */
    /* (It holds a real UTF-8 letter, so it is a damaged UTF-8 file, not
     * a Windows-1252 one: K559.) */
    CHECK(put_file(TEST_DIR "/broken.txt", "\xC3\xA9\xC3(\xFF\xFE\xED\xA0\x80ok\n", 12) == 0);
    doc_init(&doc);
    CHECK(doc_load(&doc, TEST_DIR "/broken.txt", detail, sizeof detail) == 0);
    CHECK(doc.encoding == ENC_UTF8 && doc.invalid_utf8 > 0 && !doc.read_only);
    CHECK(detail[0] != '\0');                     /* the warning */
    doc_move(&doc, 11, false, false);
    CHECK(doc_type(&doc, "!", 1) == 0);
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/broken.txt", "\xC3\xA9\xC3(\xFF\xFE\xED\xA0\x80ok!\n", 13));
    doc_free(&doc);
    return true;
}

/* ---------------------------------------------- the file on the disk -- */

static bool test_disk(void)
{
    char detail[300];
    const char *path = TEST_DIR "/watched.txt";
    CHECK(put_file(path, "mine", 4) == 0);
    struct document doc;
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(doc.disk.known && doc_disk_check(&doc) == DISK_SAME);
    /* Another program writes it. */
    CHECK(put_file(path, "theirs!", 7) == 0);
    CHECK(doc_disk_check(&doc) == DISK_CHANGED);
    doc_disk_refresh(&doc);                         /* "keep mine" */
    CHECK(doc_disk_check(&doc) == DISK_SAME);
    /* Saving makes ours the known version. */
    CHECK(doc_type(&doc, "x", 1) == 0);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(doc_disk_check(&doc) == DISK_SAME);
    /* Deleted while open: noticed; the text is still here and saves. */
    CHECK(file_delete(path) == 0);
    CHECK(doc_disk_check(&doc) == DISK_GONE);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, "xmine", 5) && doc_disk_check(&doc) == DISK_SAME);
    /* Audit 18 M1: the document's own file is replaced only while it is
     * the version Notepad knows - another program's write just before the
     * save is refused (-ESTALE), theirs kept whole. */
    doc_move(&doc, 0, false, false);
    CHECK(doc_type(&doc, "z", 1) == 0 && text_is(&doc, "zxmine"));
    CHECK(put_file(path, "theirs, newer", 13) == 0);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == -ESTALE);
    CHECK(file_is(path, "theirs, newer", 13) && no_leftovers(path) && doc_modified(&doc));
    CHECK(strstr(detail, "changed by another program") != NULL);
    doc_disk_refresh(&doc);                         /* the person: "Replace" */
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0 && !doc_modified(&doc));
    CHECK(file_is(path, "zxmine", 6));
    /* M2: deleted, then a file at the path again: that one is another
     * program's (DISK_CHANGED), not silently ours. */
    CHECK(file_delete(path) == 0 && doc_disk_check(&doc) == DISK_GONE);
    doc_disk_gone(&doc);
    CHECK(doc_disk_check(&doc) == DISK_GONE);       /* still gone */
    CHECK(put_file(path, "recreated", 9) == 0);
    CHECK(doc_disk_check(&doc) == DISK_CHANGED);
    doc_disk_refresh(&doc);
    CHECK(doc_disk_check(&doc) == DISK_SAME && !doc.disk.gone);
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0 && file_is(path, "zxmine", 6));
    /* Save keeps the file's permissions (where the disk has them). */
    if (file_chmod(path, 0640) == 0) {
        CHECK(doc_type(&doc, "y", 1) == 0);
        CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
        struct file_info info;
        CHECK(file_stat(path, &info) == 0 && (info.mode & 0777) == 0640);
        file_chmod(path, 0644);
    }
    doc_free(&doc);
    return true;
}

/* ------------------------------------------------------------ recovery -- */

static bool test_recovery(void)
{
    char detail[300];
    const char *saved_dir = recovery_dir;
    recovery_dir = TEST_DIR "/recovery";
    int r = dir_create(recovery_dir);
    CHECK(r == 0 || r == -EEXIST);

    /* A crashed Notepad's file (its process is gone): found, restored with
     * the original's name and format, and modified until saved. */
    struct document doc;
    CHECK(doc_with(&doc, "unsaved\nwork \xC3\xA9\n"));
    strlcpy(doc.path, TEST_DIR "/report.txt", sizeof doc.path);
    doc.eol = EOL_CRLF;
    doc.encoding = ENC_UTF16BE;
    const char *orphan = TEST_DIR "/recovery/notepad-999999-1.recovery";
    CHECK(recovery_write(&doc, orphan) == 0);
    doc_free(&doc);
    /* Our own file is never offered. */
    char own[FILE_PATH_MAX];
    recovery_own_path(own, sizeof own);
    CHECK(doc_with(&doc, "ours"));
    CHECK(recovery_write(&doc, own) == 0);
    doc_free(&doc);
    struct recovery_info found[RECOVERY_MAX];
    size_t n = recovery_find(found, RECOVERY_MAX);
    CHECK(n == 1 && strcmp(found[0].file, orphan) == 0);
    CHECK(strcmp(found[0].path, TEST_DIR "/report.txt") == 0 && found[0].length == 16);
    CHECK(doc_with(&doc, "something else"));
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0);
    CHECK(text_is(&doc, "unsaved\nwork \xC3\xA9\n") && doc.eol == EOL_CRLF &&
          doc.encoding == ENC_UTF16BE);
    CHECK(strcmp(doc.path, TEST_DIR "/report.txt") == 0 && doc_modified(&doc));
    CHECK(!doc_can_undo(&doc));
    doc_free(&doc);

    /* Cut short (the crash came while writing): not offered, not loaded. */
    int h = file_open(orphan, FILE_READ);
    CHECK(h >= 0);
    static char bytes[512];
    long length = file_read(h, bytes, sizeof bytes);
    handle_close(h);
    CHECK(length > 20);
    CHECK(put_file(orphan, bytes, (size_t)length - 3) == 0);
    CHECK(recovery_find(found, RECOVERY_MAX) == 0);
    doc_init(&doc);
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) < 0 && doc_length(&doc) == 0);
    /* Garbage is not a recovery file either. */
    CHECK(put_file(orphan, "KOVALEN-NOTEPAD-RECOVERY 1\npath=x\n", 34) == 0);
    CHECK(recovery_find(found, RECOVERY_MAX) == 0);
    recovery_delete(orphan);

    /* A finished ".new" whose rename didn't happen is found; an unfinished
     * one beside a finished file is not. */
    CHECK(doc_type(&doc, "new text", 8) == 0);
    char newer[FILE_PATH_MAX];
    snprintf(newer, sizeof newer, "%s.new", orphan);
    CHECK(recovery_write(&doc, newer) == 0);
    CHECK(recovery_find(found, RECOVERY_MAX) == 1 && found[0].length == 8);
    CHECK(recovery_write(&doc, orphan) == 0);
    CHECK(put_file(newer, "half", 4) == 0);
    n = recovery_find(found, RECOVERY_MAX);
    CHECK(n == 1 && strcmp(found[0].file, orphan) == 0);
    recovery_delete(orphan);
    CHECK(recovery_find(found, RECOVERY_MAX) == 0);       /* .new went too */

    /* The job writes in slices; an edit meanwhile cancels it, and the old
     * file stays whole until a new one is complete. */
    static char text[100000];
    for (size_t i = 0; i < sizeof text; i++)
        text[i] = i % 50 == 49 ? '\n' : 'j';
    CHECK(doc_type(&doc, text, sizeof text) == 0);
    struct recovery_job job;
    memset(&job, 0, sizeof job);
    CHECK(recovery_job_start(&job, &doc, orphan) == 0 && job.active);
    CHECK(recovery_job_step(&job, &doc, 10000) == 0);
    CHECK(doc_type(&doc, "!", 1) == 0);
    CHECK(recovery_job_step(&job, &doc, 10000) == -EAGAIN && !job.active);
    CHECK(recovery_find(found, RECOVERY_MAX) == 0);       /* nothing half-done */
    CHECK(recovery_job_start(&job, &doc, orphan) == 0);
    int steps = 0, result;
    while ((result = recovery_job_step(&job, &doc, 7000)) == 0)
        steps++;
    CHECK(result == 1 && steps > 5 && !job.active);
    CHECK(recovery_find(found, RECOVERY_MAX) == 1 && found[0].length == doc_length(&doc));
    struct document back;
    doc_init(&back);
    CHECK(recovery_load(&back, orphan, detail, sizeof detail) == 0);
    CHECK(doc_length(&back) == doc_length(&doc) && tb_lines(&back.text) == tb_lines(&doc.text));
    doc_free(&back);
    /* Cancelling leaves nothing behind but the last complete file. */
    CHECK(recovery_job_start(&job, &doc, orphan) == 0);
    recovery_job_cancel(&job);
    CHECK(recovery_find(found, RECOVERY_MAX) == 1);
    recovery_delete(orphan);

    /* Audit 18 L4: private, never through a link at its name, and a path
     * with a line break (or a backslash) comes back whole. */
    doc_free(&doc);
    CHECK(doc_with(&doc, "odd name\n"));
    static const char odd[] = TEST_DIR "/two\nlines\\back.txt";
    strlcpy(doc.path, odd, sizeof doc.path);
    const char *target = TEST_DIR "/link-target.txt";
    CHECK(put_file(target, "untouched", 9) == 0);
    char planted[FILE_PATH_MAX];
    snprintf(planted, sizeof planted, "%s.new", orphan);
    bool linked = file_symlink(target, planted) == 0;
    CHECK(recovery_write(&doc, orphan) == 0);
    CHECK(file_is(target, "untouched", 9));         /* the link was not followed */
    struct file_info kept;
    CHECK(file_stat(orphan, &kept) == 0 && kept.type == FILE_TYPE_FILE);
    if (kept.mode != 0)
        CHECK((kept.mode & 0777) == 0600);
    n = recovery_find(found, RECOVERY_MAX);
    CHECK(n == 1 && strcmp(found[0].path, odd) == 0 && found[0].disk_line &&
          !found[0].disk_known);
    doc_free(&doc);
    doc_init(&doc);
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0 && text_is(&doc, "odd name\n"));
    CHECK(strcmp(doc.path, odd) == 0);
    if (linked)
        file_delete(planted);
    file_delete(target);
    recovery_delete(orphan);

    /* M3: the original's version is kept with the text; restored, a file
     * changed since is noticed (and Save asks: the window test). */
    const char *original = TEST_DIR "/report.txt";
    CHECK(put_file(original, "as it was", 9) == 0);
    doc_free(&doc);
    doc_init(&doc);
    CHECK(doc_load(&doc, original, detail, sizeof detail) == 0);
    CHECK(doc_type(&doc, "edited, ", 8) == 0);
    CHECK(recovery_write(&doc, orphan) == 0);
    doc_free(&doc);
    CHECK(recovery_find(found, RECOVERY_MAX) == 1 && found[0].disk_known &&
          found[0].disk_size == 9);
    doc_init(&doc);
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0);
    CHECK(doc.disk.known && doc_disk_check(&doc) == DISK_SAME);     /* unchanged: fine */
    doc_free(&doc);
    CHECK(put_file(original, "changed after the crash", 23) == 0);
    doc_init(&doc);
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0);
    CHECK(doc_disk_check(&doc) == DISK_CHANGED && doc_modified(&doc));
    CHECK(doc_save(&doc, original, detail, sizeof detail) == -ESTALE);
    CHECK(file_is(original, "changed after the crash", 23));
    doc_free(&doc);
    /* A version 1 file (no disk line): any file at the path counts as
     * another program's. */
    static const char v1[] = "KOVALEN-NOTEPAD-RECOVERY 1\npath=" TEST_DIR "/report.txt\n"
                             "eol=0\nbom=0\nsaved=1\nlength=3\n\nold";
    CHECK(put_file(orphan, v1, sizeof v1 - 1) == 0);
    doc_init(&doc);
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0 && text_is(&doc, "old"));
    CHECK(!doc.disk.known && doc.disk.gone && doc_disk_check(&doc) == DISK_CHANGED);
    doc_free(&doc);
    recovery_delete(orphan);
    file_delete(original);

    /* L7: restored text never keeps what the old document's file said
     * about itself (read-only, binary, the last encoding refusal). */
    CHECK(doc_with(&doc, "plain"));
    CHECK(recovery_write(&doc, orphan) == 0);
    doc_free(&doc);
    doc_init(&doc);
    doc.read_only = doc.binary = doc.file_read_only = true;
    doc.encode_bad = 7;
    CHECK(recovery_load(&doc, orphan, detail, sizeof detail) == 0);
    CHECK(!doc.read_only && !doc.binary && !doc.file_read_only && doc.encode_bad == 0);
    CHECK(doc_type(&doc, "!", 1) == 0);             /* editable */
    recovery_delete(orphan);
    recovery_delete(own);
    doc_free(&doc);
    dir_delete(recovery_dir);
    recovery_dir = saved_dir;
    return true;
}

/* ---------------------------------------------------------- performance -- */

/*
 * The big-file promises, measured: a ~50 MB file with over a million
 * lines, and a 10 MB line, must load, scroll, paint, type, search and
 * save without stalls. The bounds are generous (the tests run in an
 * emulator without hardware acceleration, many times slower than a real
 * machine); what they catch is work that grows with the file where it
 * should not - a key press that walks the whole text would take seconds.
 */
static uint64_t ms_since(uint64_t start) { return (uptime_ns() - start) / 1000000; }

static void report(const char *what, uint64_t ms)
{
    printf("notepad perf: %s: %lu ms\n", what, (unsigned long)ms);
}

/* An offscreen view of `doc`, as in the window. */
static uint32_t *perf_pixels;
static struct gfx_surface perf_surface;

static bool view_for(struct view *v, const struct document *doc, bool wrap)
{
    fonts_set_text_size(ZOOM_DEFAULT_SIZE, 100);
    if (perf_pixels == NULL) {
        perf_pixels = malloc(800 * 600 * sizeof(uint32_t));
        if (perf_pixels == NULL ||
            !gfx_surface_init(&perf_surface, perf_pixels, 800, 600, 800))
            return false;
    }
    memset(v, 0, sizeof *v);
    v->doc = doc;
    v->surface = &perf_surface;
    v->width = perf_surface.width;
    v->height = perf_surface.height;
    v->focused = true;
    v->wrap = wrap;
    view_set_colors(v, kui_system_theme(true));
    view_layout(v, doc);
    return v->rows > 10;
}

static void paint_all(struct view *v, const struct document *doc)
{
    view_layout(v, doc);
    view_paint_text(v, doc, v->text);
    view_paint_scrollbars(v);
}

/* High contrast (TK9): selected letters are the theme's on-accent black
 * on the cyan selection, never the white ink (1.4:1, unreadable). The
 * first line is all selected; inside its first letters' cells every
 * pixel is the selection's cyan or the letters' black and blends - no
 * white. On the dark theme the ink stays the ink. */
static bool test_contrast_selection(void)
{
    struct document doc;
    doc_init(&doc);
    CHECK(doc_type(&doc, "MMMM\nnot chosen", 15) == 0);
    doc_select(&doc, 0, 4);
    struct view v;
    CHECK(view_for(&v, &doc, false));
    CHECK(v.ink_selected == v.ink);                 /* the dark theme */
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    view_set_colors(&v, hc);
    uint32_t black = kui_theme_color(hc, KUI_C_ON_ACCENT) | 0xFF000000u;
    CHECK(v.ink_selected == kui_theme_color(hc, KUI_C_ON_ACCENT));
    paint_all(&v, &doc);
    int32_t x0 = v.text.x + np_px(TEXT_PAD_X), y0 = v.text.y;
    int blacks = 0, whites = 0;
    for (int32_t y = y0; y < y0 + fonts.text->line_height; y++)
        for (int32_t x = x0; x < x0 + 4 * fonts.cell; x++) {
            uint32_t p = gfx_get_pixel(&perf_surface, x, y) | 0xFF000000u;
            blacks += p == black;
            whites += p == 0xFFFFFFFFu;
        }
    CHECK(blacks > 0 && whites == 0);
    doc_free(&doc);
    return true;
}

#define PERF_LINE_END_NEEDLE "the needle at the very end"

static bool test_big_file(void)
{
    char detail[300];
    const char *path = TEST_DIR "/big50.txt";
    enum { CHUNK = 1024 * 1024, CHUNKS = 50 };
    char *chunk = malloc(CHUNK);
    CHECK(chunk != NULL);
    /* Lines of 0 to 90 characters (about 46 on average): words, tabs, a
     * few non-ASCII letters. Every chunk ends at a line end. */
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    size_t total = 0, lines = 0;
    for (int c = 0; c < CHUNKS; c++) {
        size_t n = 0;
        while (n < CHUNK - 200) {
            size_t len = random_next() % 91;
            for (size_t i = 0; i < len; i++) {
                uint32_t r = random_next() % 64;
                chunk[n++] = r < 10 ? ' ' : r == 10 ? '\t' : (char)('a' + r % 26);
            }
            if (random_next() % 50 == 0) {
                memcpy(chunk + n, "caf\xC3\xA9 ", 6);
                n += 6;
            }
            chunk[n++] = '\n';
            lines++;
        }
        if (c == CHUNKS - 1) {
            memcpy(chunk + n, PERF_LINE_END_NEEDLE, sizeof PERF_LINE_END_NEEDLE - 1);
            n += sizeof PERF_LINE_END_NEEDLE - 1;
        }
        CHECK(file_write(h, chunk, n) == (long)n);
        total += n;
    }
    handle_close(h);
    free(chunk);
    lines++;
    printf("notepad perf: the file: %lu bytes, %lu lines\n", (unsigned long)total,
           (unsigned long)lines);
    CHECK(total >= 50000000 && lines >= 1000000);

    struct document doc;
    doc_init(&doc);
    uint64_t t = uptime_ns(), ms;
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    report("load 50 MB", ms = ms_since(t));
    CHECK(ms < 5000);
    CHECK(doc_length(&doc) == total && tb_lines(&doc.text) == lines && !doc.read_only);
    /* The file is not needed any more (and the memory is): it is deleted
     * while open, which must be noticed, and the text still saves. */
    file_delete(path);
    CHECK(doc_disk_check(&doc) == DISK_GONE);

    t = uptime_ns();
    while (!doc_recount_widest_step(&doc, 2 * 1024 * 1024))
        ;
    report("widest line, all slices", ms = ms_since(t));
    CHECK(doc.widest >= 90 && ms < 5000);

    /* Line lookups anywhere. */
    t = uptime_ns();
    size_t sum = 0;
    for (int i = 0; i < 100000; i++) {
        size_t pos = random_next() % total;
        size_t line = tb_line_of(&doc.text, pos);
        sum += tb_line_start(&doc.text, line) + doc_column(&doc, pos);
    }
    report("100 000 line + column lookups", ms = ms_since(t));
    CHECK(ms < 2000 && sum > 0);

    /* Typing in the middle: the first key moves the gap there (once). */
    doc_move(&doc, total / 2, false, false);
    t = uptime_ns();
    CHECK(doc_type(&doc, "x", 1) == 0);
    report("first key in the middle", ms_since(t));
    t = uptime_ns();
    for (int i = 0; i < 2000; i++) {
        CHECK(doc_type(&doc, i % 40 == 39 ? "\n" : "k", 1) == 0);
        sum += doc_column(&doc, doc.caret);
    }
    report("2000 more keys there", ms = ms_since(t));
    CHECK(ms < 2000);
    t = uptime_ns();
    for (int i = 0; i < 500; i++)
        CHECK(doc_backspace(&doc) == 0);
    report("500 backspaces", ms = ms_since(t));
    CHECK(ms < 1000);
    /* Jumps: each moves the gap, up to the whole text. */
    t = uptime_ns();
    for (int i = 0; i < 20; i++) {
        doc_move(&doc, (size_t)random_next() % doc_length(&doc), false, false);
        CHECK(doc_type(&doc, "j", 1) == 0);
    }
    report("20 keys at random places", ms = ms_since(t));
    CHECK(ms < 5000);

    /* Searching the whole text. */
    size_t s, e;
    bool wrapped;
    t = uptime_ns();
    CHECK(doc_find(&doc, PERF_LINE_END_NEEDLE, sizeof PERF_LINE_END_NEEDLE - 1, 0, FIND_CASE,
                   &s, &e, &wrapped) && e == doc_length(&doc));
    report("find, match case, to the end", ms = ms_since(t));
    CHECK(ms < 5000);
    t = uptime_ns();
    CHECK(doc_find(&doc, "THE NEEDLE AT", 13, 0, 0, &s, &e, &wrapped));
    report("find, any case, to the end", ms = ms_since(t));
    CHECK(ms < 5000);
    t = uptime_ns();
    CHECK(doc_find(&doc, "needle", 6, doc_length(&doc), FIND_BACKWARD, &s, &e, &wrapped));
    CHECK(!doc_find(&doc, "zqzqzq", 6, doc_length(&doc), FIND_BACKWARD | FIND_WORD, &s, &e,
                    &wrapped));
    report("find backwards, all of it", ms = ms_since(t));
    CHECK(ms < 5000);

    /* Scrolling and painting, as the window does. */
    struct view v;
    CHECK(view_for(&v, &doc, false));
    t = uptime_ns();
    for (int i = 0; i < 100; i++) {
        view_scroll_rows(&v, &doc, v.rows);
        paint_all(&v, &doc);
    }
    report("100 pages down, painted", ms = ms_since(t));
    CHECK(ms < 3000);
    t = uptime_ns();
    doc_move(&doc, doc_length(&doc), false, false);
    view_reveal_caret(&v, &doc);
    paint_all(&v, &doc);
    doc_move(&doc, 0, false, false);
    view_reveal_caret(&v, &doc);
    paint_all(&v, &doc);
    view_scroll_to(&v, &doc, (int64_t)lines / 2, 0);
    paint_all(&v, &doc);
    report("jumps to the end, the start, the middle", ms = ms_since(t));
    CHECK(ms < 2000);
    /* With word wrap: the same, and the highlight of a search. */
    CHECK(view_for(&v, &doc, true));
    v.highlight = "needle";
    v.highlight_length = 6;
    t = uptime_ns();
    for (int i = 0; i < 100; i++) {
        view_scroll_rows(&v, &doc, i < 50 ? v.rows : -v.rows);
        paint_all(&v, &doc);
    }
    doc_move(&doc, doc_length(&doc), false, false);
    view_center_caret(&v, &doc);
    paint_all(&v, &doc);
    report("word wrap: 100 pages, then the end", ms = ms_since(t));
    CHECK(ms < 3000);

    /* Undo all the typing, then save it (the file was deleted). */
    t = uptime_ns();
    while (doc_can_undo(&doc))
        CHECK(doc_undo(&doc) == 0);
    report("undo everything", ms = ms_since(t));
    CHECK(ms < 5000);
    CHECK(doc_length(&doc) == total);
    t = uptime_ns();
    int saved = doc_save(&doc, path, detail, sizeof detail);
    if (saved != 0)
        printf("notepad selftest: save 50 MB: %d: %s\n", saved, detail);   /* what to see */
    CHECK(saved == 0);
    report("save 50 MB", ms = ms_since(t));
    CHECK(ms < 5000);
    struct file_info info;
    CHECK(file_stat(path, &info) == 0 && info.size == total && !doc_modified(&doc));
    file_delete(path);
    doc_free(&doc);
    return true;
}

static bool test_long_line(void)
{
    /* One line of 10 MB: words and the odd tab. */
    enum { SIZE = 10 * 1024 * 1024 };
    char *data = np_malloc(SIZE + 4096);
    CHECK(data != NULL);
    for (size_t i = 0; i < SIZE; i++) {
        uint32_t r = random_next() % 40;
        data[i] = r < 6 ? ' ' : r == 6 ? '\t' : (char)('a' + r % 26);
    }
    struct text_buffer text;
    tb_init(&text);
    CHECK(tb_adopt(&text, data, SIZE, SIZE + 4096, 0) == 0);
    struct document doc;
    doc_init(&doc);
    doc_replace_text(&doc, &text);
    uint64_t t = uptime_ns(), ms;
    size_t width = doc_line_columns(&doc, 0);
    report("columns of a 10 MB line (first time)", ms = ms_since(t));
    CHECK(width >= SIZE && ms < 1000);

    /* Typing at its end and in its middle, with what the screen asks
     * after every key: the caret's column, its row with word wrap. */
    struct view v;
    CHECK(view_for(&v, &doc, false));
    doc_move(&doc, SIZE, false, false);
    view_reveal_caret(&v, &doc);
    paint_all(&v, &doc);
    t = uptime_ns();
    for (int i = 0; i < 200; i++) {
        CHECK(doc_type(&doc, i % 7 == 6 ? " " : "z", 1) == 0);
        view_reveal_caret(&v, &doc);
        paint_all(&v, &doc);
    }
    report("200 keys at the end of the line, painted", ms = ms_since(t));
    CHECK(ms < 2000);
    doc_move(&doc, SIZE / 2, false, false);
    view_reveal_caret(&v, &doc);
    t = uptime_ns();
    for (int i = 0; i < 200; i++) {
        CHECK(doc_type(&doc, "m", 1) == 0);
        view_reveal_caret(&v, &doc);
        paint_all(&v, &doc);
    }
    for (int i = 0; i < 100; i++) {
        CHECK(doc_backspace(&doc) == 0);
        view_reveal_caret(&v, &doc);
        paint_all(&v, &doc);
    }
    report("200 keys and 100 backspaces mid-line, painted", ms = ms_since(t));
    CHECK(ms < 3000);

    CHECK(view_for(&v, &doc, true));
    t = uptime_ns();
    view_center_caret(&v, &doc);
    paint_all(&v, &doc);
    report("word wrap: the middle of the line, first time", ms = ms_since(t));
    t = uptime_ns();
    for (int i = 0; i < 200; i++) {
        CHECK(doc_type(&doc, i % 5 == 4 ? " " : "w", 1) == 0);
        view_reveal_caret(&v, &doc);
        paint_all(&v, &doc);
        size_t up = view_vertical(&v, &doc, -1);
        CHECK(up < doc.caret);
    }
    report("word wrap: 200 keys mid-line, painted", ms = ms_since(t));
    CHECK(ms < 5000);
    t = uptime_ns();
    for (int i = 0; i < 50; i++) {
        view_scroll_rows(&v, &doc, v.rows);
        paint_all(&v, &doc);
    }
    doc_move(&doc, doc_length(&doc), false, false);
    view_reveal_caret(&v, &doc);
    paint_all(&v, &doc);
    report("word wrap: 50 pages and the end", ms = ms_since(t));
    CHECK(ms < 3000);
    doc_free(&doc);
    return true;
}

static bool test_replace_speed(void)
{
    /* Replace all over 8 MB with 400 000 matches: one pass to count, one
     * to build, one undo step. */
    enum { SIZE = 8 * 1024 * 1024 };
    char *data = np_malloc(SIZE);
    CHECK(data != NULL);
    static const char line[] = "the cat sat on the mat\n";
    for (size_t i = 0; i < SIZE; i++)
        data[i] = line[i % (sizeof line - 1)];
    struct text_buffer text;
    tb_init(&text);
    CHECK(tb_adopt(&text, data, SIZE, SIZE, SIZE_MAX) == 0);
    struct document doc;
    doc_init(&doc);
    doc_replace_text(&doc, &text);
    size_t count;
    uint64_t t = uptime_ns(), ms;
    CHECK(doc_replace_all(&doc, "cat", 3, "dog", 3, 0, 0, doc_length(&doc), &count) == 0);
    report("replace all, 8 MB", ms = ms_since(t));
    CHECK(count > 300000 && doc.record_count == 1 && ms < 5000);
    t = uptime_ns();
    CHECK(doc_undo(&doc) == 0 && doc_redo(&doc) == 0);
    report("its undo and redo", ms = ms_since(t));
    CHECK(ms < 3000);
    size_t s, e;
    bool wrapped;
    CHECK(!doc_find(&doc, "cat", 3, 0, 0, &s, &e, &wrapped));
    doc_free(&doc);
    free(perf_pixels);
    perf_pixels = NULL;
    return true;
}

/* -------------------------------------------------------------- window -- */

/*
 * THE WINDOW, headless (main.c's scenes): the same app kui_run shows,
 * driven the way a person and an agent drive it - the platform's key
 * events (the editor takes them raw, as kui_run hands them over), kui's
 * pointer events at the elements' places, and kui_act from an agent. The
 * checks look at the state and at what kui shows (focus, title, the
 * meaning tree), never at private parts of the view.
 */
static uint64_t win_time = 1000;

/* Does the document's text start with `prefix`? */
static bool doc_starts(const struct document *doc, const char *prefix)
{
    char copy[64];
    size_t n = strlen(prefix);
    if (n > sizeof copy || doc_length(doc) < n)
        return false;
    tb_copy(&doc->text, 0, n, copy);
    return memcmp(copy, prefix, n) == 0;
}

static void win_step(kui_app *a)
{
    /* two frames a millisecond apart, as kui_run gives them: a focus the
     * program asked for before its element was laid out (a 1 ms retry,
     * apply_focus) lands in the second */
    win_time += 1;
    notepad_scene_step(a, win_time);
    win_time += 1;
    notepad_scene_step(a, win_time);
}

/* A key as kui_run gives it: to the editor raw while it has the keys,
 * else translated for kui (the key, then the character typed). */
static void win_key_event(kui_app *a, uint32_t key, uint32_t codepoint, uint32_t mods)
{
    win_time += 5;
    struct input_event in = { .type = INPUT_EVENT_KEY, .action = KEY_ACTION_PRESS, .key = key,
                              .codepoint = codepoint, .modifiers = mods, .time_ms = win_time };
    if (!kui_app_raw_key(a, &in, sizeof in)) {
        uint32_t kmods = 0;
        uint32_t k = kui_key_of_event(&in, sizeof in, &kmods);
        if (k != 0) {
            struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = k,
                                   .modifiers = kmods, .time_ms = win_time };
            kui_app_event(a, &e);
        }
        if (codepoint >= 0x20 && !(mods & (MOD_CTRL | MOD_LEFT_ALT))) {
            char bytes[8];
            size_t n = gfx_utf8_encode(codepoint, bytes);
            struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = bytes,
                                   .text_len = (uint32_t)n, .time_ms = win_time };
            kui_app_event(a, &t);
        }
    }
    win_step(a);
}

static void win_key(kui_app *a, uint32_t key, uint32_t mods)
{
    win_key_event(a, key, 0, mods);
}

/* Ctrl/Alt + a letter: the key and its plain character, as the input
 * system gives them. */
static void win_chord(kui_app *a, char letter, uint32_t mods)
{
    win_key_event(a, (uint32_t)(KEY_A + (letter - 'a')), (uint32_t)letter, mods);
}

static void win_type(kui_app *a, const char *text)
{
    for (const char *p = text; *p != '\0'; p++)
        win_key_event(a, *p == ' ' ? KEY_SPACE : *p >= 'a' && *p <= 'z'
                                       ? (uint32_t)(KEY_A + (*p - 'a')) : 0,
                      (uint8_t)*p, 0);
}

static void win_pointer(kui_app *a, uint32_t kind, int32_t x, int32_t y, uint32_t button,
                        int32_t delta, uint32_t mods, uint64_t gap)
{
    win_time += gap;
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = button,
                           .delta = delta, .modifiers = mods, .time_ms = win_time };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_click_at(kui_app *a, int32_t x, int32_t y, uint32_t button, uint64_t gap)
{
    win_pointer(a, KUI_EV_POINTER_MOVE, x, y, 0, 0, 0, gap);
    win_pointer(a, KUI_EV_POINTER_DOWN, x, y, button, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_UP, x, y, button, 0, 0, 1);
}

static bool win_click(kui_app *a, kui_id id)
{
    struct gfx_rect r = { 0 };
    if (!kui_rect_of(kui_app_ui(a), id, &r) || r.w <= 0 || r.h <= 0)
        return false;
    win_click_at(a, r.x + r.w / 2, r.y + r.h / 2, 1, 600);
    return true;
}

static int win_act(kui_app *a, kui_id id, enum kui_action what, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, what, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    win_step(a);
    return r;
}

static bool win_meaning_has(kui_app *a, const char *what)
{
    static char meaning[256 * 1024];
    size_t n = kui_meaning(kui_app_ui(a), meaning, sizeof meaning);
    if (n == 0 || n >= sizeof meaning)
        return false;
    meaning[n] = '\0';
    return strstr(meaning, what) != NULL;
}

/* Where the editor is in the window, and a point in its text. */
static bool editor_point(kui_app *a, size_t line, size_t column, int32_t *x, int32_t *y)
{
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(a), ui_editor_id(), &r))
        return false;
    *x = r.x + app.view.text.x + np_px(TEXT_PAD_X) + (int32_t)column * fonts.cell +
         fonts.cell / 4;
    *y = r.y + app.view.text.y + (int32_t)line * fonts.line + fonts.line / 2;
    return true;
}

static bool test_window(void)
{
    size_t length;
    const char *list = notepad_scene_text(&length);
    kui_app *a = NULL;
    CHECK(notepad_scene_open(&a, list, length, TEST_DIR "/list.txt") == 0);
    kui_ui *ui = kui_app_ui(a);
    win_step(a);

    /* The text has the keys; typing goes in raw; the title says so. */
    CHECK(kui_focused(ui) == ui_editor_id());
    CHECK(strcmp(kui_app_title(a), "list.txt - Notepad") == 0);
    win_type(a, "hi ");
    CHECK(doc_starts(&app.doc, "hi Shopping"));
    CHECK(strcmp(kui_app_title(a), "*list.txt - Notepad") == 0);
    win_chord(a, 'z', MOD_CTRL);
    CHECK(doc_starts(&app.doc, "Shopping") && !doc_modified(&app.doc));
    CHECK(strcmp(kui_app_title(a), "list.txt - Notepad") == 0);

    /* Agents read what is on the screen, and where the caret is. */
    CHECK(win_meaning_has(a, "Shopping list"));
    CHECK(win_meaning_has(a, "Caret at line 1, column 1 of 11 lines"));

    /* The menus: Alt+F from the text, Right to the next one, Esc back. */
    win_chord(a, 'f', MOD_LEFT_ALT);
    CHECK(app.menu_open == 0);
    CHECK(kui_focused(ui) != ui_editor_id());
    win_key(a, KEY_RIGHT, 0);
    win_step(a);
    CHECK(app.menu_open == 1);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.menu_open == -1 && kui_focused(ui) == ui_editor_id());
    /* F10: the File menu; a click on its title closes it again. */
    win_key(a, KEY_F10, 0);
    CHECK(app.menu_open == 0);
    CHECK(win_click(a, ui_menu_title_id(0)) && app.menu_open == -1);

    /* An agent may open a menu but not use the File menu's items. */
    CHECK(win_act(a, ui_menu_title_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.menu_open == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_NEW), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_EXIT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(!kui_app_done(a, NULL));
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.menu_open == -1);

    /* Find: Ctrl+F, typing searches as you type, Enter the next one. */
    win_chord(a, 'f', MOD_CTRL);
    CHECK(app.find.open && kui_focused(ui) == ui_find_field_id());
    win_type(a, "the");
    CHECK(app.find.find_length == 3 && memcmp(app.find.find, "the", 3) == 0);
    size_t first = doc_sel_start(&app.doc);
    CHECK(doc_has_selection(&app.doc) && first == (size_t)(strstr(list, "the") - list));
    win_key(a, KEY_ENTER, 0);
    CHECK(doc_sel_start(&app.doc) > first);
    win_key(a, KEY_ENTER, MOD_SHIFT);
    CHECK(doc_sel_start(&app.doc) == first);
    /* Alt+C: match case; Esc closes the bar, the keys back to the text. */
    win_chord(a, 'c', MOD_LEFT_ALT);
    CHECK(app.find.match_case);
    win_chord(a, 'c', MOD_LEFT_ALT);
    CHECK(!app.find.match_case);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(!app.find.open && kui_focused(ui) == ui_editor_id());
    /* Ctrl+F again: the selection is what to find, all selected. */
    win_chord(a, 'f', MOD_CTRL);
    CHECK(app.find.open && kui_focused(ui) == ui_find_field_id());
    win_type(a, "x");               /* replaces "the": nothing matches */
    CHECK(app.find.find_length == 1 && app.find.not_found);
    CHECK(win_meaning_has(a, "No results"));
    win_key(a, KEY_ESCAPE, 0);

    /* Replace all, by an agent: one step, undone by the person. */
    win_chord(a, 'h', MOD_CTRL);
    CHECK(app.find.open && app.find.replace);
    CHECK(kui_act_text(ui, ui_find_field_id(), "the", 3, KUI_SOURCE_PERSON, 0) == 0);
    win_step(a);
    CHECK(kui_act_text(ui, ui_with_field_id(), "THE", 3, KUI_SOURCE_PERSON, 0) == 0);
    win_step(a);
    kui_id all = kui_child_id(kui_child_id(kui_child_id(kui_child_id(ui_root_id(),
                 kui_key("notepad")), kui_key("findbar")), kui_key_n("row", 1)), kui_key("all"));
    CHECK(win_act(a, all, KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(strstr(app.status, "An agent replaced 9 matches") != NULL);
    CHECK(doc_modified(&app.doc));
    win_key(a, KEY_ESCAPE, 0);
    CHECK(kui_focused(ui) == ui_editor_id());
    win_chord(a, 'z', MOD_CTRL);
    CHECK(!doc_modified(&app.doc));

    /* Go to line: the number all selected, typing replaces it. */
    win_chord(a, 'g', MOD_CTRL);
    CHECK(app.dialog.kind == DIALOG_PROMPT && kui_focused(ui) == ui_dialog_field_id());
    win_type(a, "5");
    CHECK(strcmp(app.dialog.field, "5") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(app.dialog.kind == DIALOG_NONE);
    CHECK(tb_line_of(&app.doc.text, app.doc.caret) == 4);
    CHECK(kui_focused(ui) == ui_editor_id());

    /* The mouse: a click puts the caret, a double-click takes a word,
     * a third click the line; Ctrl+wheel zooms; the right button opens
     * the edit menu. */
    int32_t x, y;
    CHECK(editor_point(a, 0, 1, &x, &y));
    win_click_at(a, x, y, 1, 600);
    CHECK(app.doc.caret == 1 && !doc_has_selection(&app.doc));
    win_click_at(a, x, y, 1, 50);
    CHECK(doc_sel_start(&app.doc) == 0 && doc_sel_end(&app.doc) == 8);     /* "Shopping" */
    win_click_at(a, x, y, 1, 50);
    CHECK(doc_sel_start(&app.doc) == 0 &&
          doc_sel_end(&app.doc) == tb_line_start(&app.doc.text, 1));
    int32_t size = app.text_size;
    win_pointer(a, KUI_EV_WHEEL, x, y, 0, -1, KUI_MOD_CTRL, 600);
    CHECK(app.text_size > size);
    win_key(a, KEY_0, MOD_CTRL);
    CHECK(app.text_size == ZOOM_DEFAULT_SIZE);
    win_click_at(a, x, y, 3, 600);
    CHECK(app.context_open);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(!app.context_open && kui_focused(ui) == ui_editor_id());
    win_key(a, KEY_MENU, 0);
    CHECK(app.context_open);
    win_key(a, KEY_ESCAPE, 0);

    /* F5: the time and date (a scene's clock: 23 December 2026). */
    win_key(a, KEY_HOME, MOD_CTRL);
    win_key(a, KEY_F5, 0);
    CHECK(doc_starts(&app.doc, "14:05 2026-12-23Shopping"));
    win_chord(a, 'z', MOD_CTRL);

    /* View > Status bar: off and on, remembered in the state. */
    CHECK(app.status_bar);
    win_chord(a, 'v', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_STATUS_BAR), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(!app.status_bar && app.menu_open == -1);
    win_chord(a, 'v', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_STATUS_BAR), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(app.status_bar);

    /* Format > Font: view-only, so an agent may use it too. Only sizes
     * the font pack has; Esc changes nothing; OK keeps the zoom's steps
     * on top of the new size; Enter is OK. */
    CHECK(app.font_size == ZOOM_DEFAULT_SIZE && app.text_size == ZOOM_DEFAULT_SIZE);
    bool wrap_before = app.view.wrap;
    win_chord(a, 'o', MOD_LEFT_ALT);
    CHECK(app.menu_open == 3);
    CHECK(win_act(a, ui_menu_item_id(CMD_FONT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    win_step(a);
    CHECK(app.font.open && app.font.size == ZOOM_DEFAULT_SIZE && app.menu_open == -1);
    CHECK(kui_focused(ui) == ui_font_ok_id());
    CHECK(win_meaning_has(a, "Preview: The quick brown fox"));
    CHECK(win_meaning_has(a, "Style: Bold, not available for Mono"));
    CHECK(win_act(a, ui_font_size_id(20), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.font.size == 20);
    struct kui_msg odd = { .size = sizeof odd, .msg = MSG_FONT_SIZE, .value = 18,
                           .element = ui_font_size_id(18), .source = KUI_SOURCE_PERSON };
    CHECK(kui_app_deliver(a, &odd));
    CHECK(app.font.size == 20);             /* 18: not in the pack, refused */
    CHECK(win_act(a, ui_font_wrap_id(), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.font.wrap == !wrap_before);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(!app.font.open && app.font_size == ZOOM_DEFAULT_SIZE && app.view.wrap == wrap_before);
    CHECK(kui_focused(ui) == ui_editor_id());
    win_chord(a, 'o', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_FONT), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    win_step(a);
    CHECK(win_act(a, ui_font_size_id(16), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(win_act(a, ui_font_ok_id(), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(!app.font.open && app.font_size == 16 && app.text_size == 16);
    CHECK(strstr(app.status, "Mono 16") != NULL);
    win_key_event(a, KEY_EQUAL, '=', MOD_CTRL);
    CHECK(app.text_size == 20);             /* zoom: one step over 16 */
    win_chord(a, 'o', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_FONT), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    win_step(a);
    CHECK(win_act(a, ui_font_size_id(12), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    win_key(a, KEY_ENTER, 0);               /* the keys are on OK */
    CHECK(!app.font.open && app.font_size == 12 && app.text_size == 14);
    win_key(a, KEY_0, MOD_CTRL);
    CHECK(app.text_size == 12);             /* Ctrl+0: back to the font's size */
    win_chord(a, 'o', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_FONT), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    win_step(a);
    CHECK(win_act(a, ui_font_size_id(ZOOM_DEFAULT_SIZE), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON) == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(app.font_size == ZOOM_DEFAULT_SIZE && app.text_size == ZOOM_DEFAULT_SIZE);

    /* An agent can't take back the person's typing (Undo until nothing
     * looks unsaved, then a close that asks nothing), nor change bytes
     * past the find bar: refused by kui, and by execute() again. */
    win_type(a, "z");
    CHECK(doc_modified(&app.doc));
    win_chord(a, 'e', MOD_LEFT_ALT);
    CHECK(win_act(a, ui_menu_item_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_TIME_DATE), KUI_ACT_PRESS, KUI_SOURCE_AGENT) ==
          -EACCES);
    static const enum command theirs[] = { CMD_UNDO, CMD_REDO, CMD_DELETE, CMD_TIME_DATE,
                                           CMD_INDENT, CMD_UNINDENT, CMD_EOL_LF, CMD_ENC_UTF16LE,
                                           CMD_AUTO_INDENT, CMD_SPACES, CMD_PASTE };
    for (size_t i = 0; i < sizeof theirs / sizeof theirs[0]; i++)
        CHECK(command_person_only(theirs[i]));
    static const enum command agents[] = { CMD_FIND, CMD_REPLACE, CMD_GO_TO, CMD_SELECT_ALL,
                                           CMD_WORD_WRAP, CMD_ZOOM_IN, CMD_STATUS_BAR };
    for (size_t i = 0; i < sizeof agents / sizeof agents[0]; i++)
        CHECK(!command_person_only(agents[i]));
    CHECK(win_act(a, ui_menu_item_id(CMD_SELECT_ALL), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    struct kui_msg undo = { .size = sizeof undo, .msg = MSG_COMMAND, .value = CMD_UNDO,
                            .element = ui_menu_item_id(CMD_UNDO), .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &undo));
    win_step(a);
    CHECK(doc_modified(&app.doc));
    CHECK(strstr(app.status, "for the person only") != NULL);
    win_key(a, KEY_HOME, MOD_CTRL);

    /* Closing with unsaved changes asks; agents can't answer that. */
    kui_id stale = ui_dialog_button_id(1);  /* the last dialog's Don't save */
    win_chord(a, 'q', MOD_CTRL);
    CHECK(app.dialog.kind == DIALOG_MESSAGE && app.dialog.person_only);
    /* a message for an older dialog, or an agent's past kui: ignored */
    struct kui_msg late = { .size = sizeof late, .msg = MSG_DIALOG_BUTTON, .value = 1,
                            .element = stale, .source = KUI_SOURCE_PERSON };
    CHECK(kui_app_deliver(a, &late));
    CHECK(app.dialog.kind == DIALOG_MESSAGE && !kui_app_done(a, NULL));
    late.element = ui_dialog_button_id(1);
    late.source = KUI_SOURCE_AGENT;
    CHECK(kui_app_deliver(a, &late));
    CHECK(app.dialog.kind == DIALOG_MESSAGE && !kui_app_done(a, NULL));
    struct kui_msg shut = { .size = sizeof shut, .msg = MSG_DIALOG, .what = KUI_WHAT_CLOSE,
                            .element = ui_dialog_id(), .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &shut));
    CHECK(app.dialog.kind == DIALOG_MESSAGE);
    win_step(a);
    CHECK(kui_focused(ui) == ui_dialog_button_id(0));
    CHECK(win_act(a, ui_dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(app.dialog.kind == DIALOG_MESSAGE && !kui_app_done(a, NULL));
    win_key(a, KEY_RIGHT, 0);
    CHECK(kui_focused(ui) == ui_dialog_button_id(1));
    win_key(a, KEY_ESCAPE, 0);              /* Cancel */
    CHECK(app.dialog.kind == DIALOG_NONE && doc_modified(&app.doc) && !kui_app_done(a, NULL));
    kui_app_close(a);                       /* the window's X: the same question */
    win_step(a);
    CHECK(app.dialog.kind == DIALOG_MESSAGE);
    win_type(a, "d");                       /* D: Don't save */
    CHECK(kui_app_done(a, NULL));
    notepad_scene_close(a);

    /* Save as through the system's chooser (the test plays the desktop):
     * the file handed over is written, committed, then the document has
     * its name. */
    CHECK(notepad_scene_open(&a, "draft\n", 6, NULL) == 0);
    app.scene_chooser = true;
    win_step(a);
    win_chord(a, 's', MOD_CTRL);
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0);
    CHECK(strstr(app.scene_log, "untitled.txt") != NULL);
    file_delete(TEST_DIR "/chosen.txt");
    int h = file_open(TEST_DIR "/chosen.txt", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    static const char chosen_path[] = TEST_DIR "/chosen.txt";
    struct kui_msg m = { .size = sizeof m, .msg = MSG_CHOOSER, .source = KUI_SOURCE_PROGRAM,
                         .what = KUI_WHAT_CHOSEN, .value = h, .last = app.scene_requests,
                         .x = WM_CHOOSE_SAVE, .text = chosen_path,
                         .text_len = sizeof chosen_path - 1 };
    CHECK(kui_app_deliver(a, &m));
    CHECK(strcmp(app.scene_log, "save finish commit") == 0);
    CHECK(file_is(TEST_DIR "/chosen.txt", "draft\n", 6));
    struct kui_msg done = { .size = sizeof done, .msg = MSG_CHOOSER,
                            .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_SAVED, .value = 0,
                            .last = app.scene_requests };
    CHECK(kui_app_deliver(a, &done));
    win_step(a);
    CHECK(strcmp(app.doc.path, chosen_path) == 0 && !doc_modified(&app.doc));
    CHECK(strcmp(kui_app_title(a), "chosen.txt - Notepad") == 0);
    /* A stale answer (another request) is ignored, its handle closed. */
    h = file_open(TEST_DIR "/chosen.txt", FILE_READ);
    CHECK(h >= 0);
    m.value = h;
    m.last = 99;
    CHECK(kui_app_deliver(a, &m));
    CHECK(strcmp(app.doc.path, chosen_path) == 0);
    /* (In a scene Notepad leaves a stale answer's handle to the test,
     * main.c chosen(): closed here, or chosen.txt stays open and can't be
     * deleted - it stayed in /tmp after every run, K654.) */
    CHECK(handle_close(h) == 0);
    /* The window's X while Go to line is open: that closes first, then
     * Notepad (nothing unsaved: no question). */
    win_chord(a, 'g', MOD_CTRL);
    CHECK(app.dialog.kind == DIALOG_PROMPT && !app.dialog.person_only);
    kui_app_close(a);
    win_step(a);
    CHECK(app.dialog.kind == DIALOG_NONE && kui_app_done(a, NULL));
    /* --json: the recent files, escaped (a quote, a tab, a byte that
     * isn't UTF-8); and a buffer too small refuses it whole. */
    app_remember_file("/tmp/a\"b\tc\xFF.txt");
    static char json[8192];
    int n = notepad_json(json, sizeof json);
    CHECK(n > 0 && (size_t)n == strlen(json));
    static const char head[] = "{\"format\":\"kovalen.notepad/1\",\"settings\":{";
    CHECK(strncmp(json, head, sizeof head - 1) == 0);
    CHECK(strstr(json, "\"/tmp/a\\\"b\\u0009c\xEF\xBF\xBD.txt\"") != NULL);
    CHECK(strstr(json, "\"" TEST_DIR "/chosen.txt\"") != NULL);
    CHECK(strstr(json, "\"status_bar\":true") != NULL && json[n - 1] == '}');
    CHECK(notepad_json(json, 40) == -E2BIG && json[0] == '\0');
    notepad_scene_close(a);
    file_delete(TEST_DIR "/chosen.txt");
    return true;
}

/* The person's click on a dialog button (the window's message, as kui
 * sends it for a press): the dialog's answer. */
static bool win_button(kui_app *a, int index, enum kui_source source)
{
    return win_act(a, ui_dialog_button_id(index), KUI_ACT_PRESS, source) == 0;
}

static bool dialog_is(const char *title)
{
    return app.dialog.kind == DIALOG_MESSAGE && strcmp(app.dialog.title, title) == 0;
}

/* Audit 18 M1, M2, M5's twin and L5, through the window as a person uses
 * it: Save never replaces another program's newer file unasked; the path
 * of a deleted file is still watched; the chooser's Open answer never
 * drops text typed while it was up, nor does Exit after a chooser's Save;
 * a recovery file that can't be written is said in the status bar. */
static bool test_window_disk(void)
{
    const char *path = TEST_DIR "/shared.txt";
    CHECK(put_file(path, "ours\n", 5) == 0);
    kui_app *a = NULL;
    CHECK(notepad_scene_open(&a, "ours\n", 5, path) == 0);
    doc_disk_refresh(&app.doc);             /* as loaded from the file */
    win_step(a);

    /* M1: another program writes while Notepad is not looking (the
     * window inactive: no poll), then Ctrl+S: asked, theirs untouched. */
    win_type(a, "mine ");
    CHECK(put_file(path, "theirs, newer\n", 14) == 0);
    win_chord(a, 's', MOD_CTRL);
    CHECK(dialog_is("File changed") && app.dialog.person_only);
    CHECK(file_is(path, "theirs, newer\n", 14) && doc_modified(&app.doc));
    CHECK(!win_button(a, 0, KUI_SOURCE_AGENT));     /* an agent can't say Replace */
    CHECK(dialog_is("File changed") && file_is(path, "theirs, newer\n", 14));
    CHECK(win_button(a, 2, KUI_SOURCE_PERSON));     /* Cancel: nothing happens */
    CHECK(app.dialog.kind == DIALOG_NONE && file_is(path, "theirs, newer\n", 14));
    win_chord(a, 's', MOD_CTRL);
    CHECK(dialog_is("File changed"));
    CHECK(win_button(a, 0, KUI_SOURCE_PERSON));     /* Replace */
    CHECK(app.dialog.kind == DIALOG_NONE && file_is(path, "mine ours\n", 10) &&
          !doc_modified(&app.doc));
    /* Reload takes theirs. */
    win_type(a, "x");
    CHECK(put_file(path, "theirs again\n", 13) == 0);
    win_chord(a, 's', MOD_CTRL);
    CHECK(dialog_is("File changed") && win_button(a, 1, KUI_SOURCE_PERSON));
    CHECK(doc_starts(&app.doc, "theirs again") && !doc_modified(&app.doc));

    /* M2: deleted (the poll says so), then another program makes it
     * again before the next look: Save asks; the look after asks too. */
    struct kui_msg front = { .size = sizeof front, .msg = MSG_SHOWN, .value = 1,
                             .source = KUI_SOURCE_PROGRAM };
    CHECK(kui_app_deliver(a, &front));
    win_step(a);
    CHECK(file_delete(path) == 0);
    win_time += 2100;
    win_step(a);
    CHECK(strstr(app.status, "deleted or moved") != NULL && app.doc.disk.gone);
    CHECK(put_file(path, "made again\n", 11) == 0);
    win_chord(a, 's', MOD_CTRL);
    CHECK(dialog_is("File changed") && file_is(path, "made again\n", 11));
    CHECK(win_button(a, 2, KUI_SOURCE_PERSON));
    win_time += 2100;
    win_step(a);
    CHECK(dialog_is("File changed"));               /* the poll's question */
    CHECK(win_button(a, 1, KUI_SOURCE_PERSON));     /* Keep mine */
    CHECK(app.dialog.kind == DIALOG_NONE && !app.doc.disk.gone);
    win_chord(a, 's', MOD_CTRL);                    /* decided: it saves */
    CHECK(app.dialog.kind == DIALOG_NONE && file_is(path, "theirs again\n", 13));
    struct kui_msg back = front;
    back.value = 0;
    CHECK(kui_app_deliver(a, &back));
    notepad_scene_close(a);

    /* The chooser's Open answer after typing while it was up: "Save
     * changes?" first; Cancel keeps the text and lets the file go. */
    CHECK(notepad_scene_open(&a, "saved\n", 6, NULL) == 0);
    app.scene_chooser = true;
    win_step(a);
    win_chord(a, 'o', MOD_CTRL);                    /* nothing unsaved: asked at once */
    CHECK(strncmp(app.scene_log, "choose open", 11) == 0);
    win_type(a, "typed ");
    static const char other[] = TEST_DIR "/other.txt";
    CHECK(put_file(other, "other file\n", 11) == 0);
    int h = file_open(other, FILE_READ);
    CHECK(h >= 0);
    struct kui_msg answer = { .size = sizeof answer, .msg = MSG_CHOOSER,
                              .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_CHOSEN,
                              .value = h, .last = app.scene_requests, .x = WM_CHOOSE_OPEN,
                              .text = other, .text_len = sizeof other - 1 };
    CHECK(kui_app_deliver(a, &answer));
    win_step(a);
    CHECK(dialog_is("Notepad") && app.dialog.person_only);
    CHECK(doc_starts(&app.doc, "typed saved"));
    CHECK(win_button(a, 2, KUI_SOURCE_PERSON));     /* Cancel */
    CHECK(doc_starts(&app.doc, "typed saved") && app.dialog.kind == DIALOG_NONE);
    CHECK(file_delete(other) == 0);                 /* let go: not held open */
    /* Again, and Don't save: the chosen file opens. */
    CHECK(put_file(other, "other file\n", 11) == 0);
    win_chord(a, 'o', MOD_CTRL);                    /* unsaved now: asked first */
    CHECK(dialog_is("Notepad") && win_button(a, 1, KUI_SOURCE_PERSON));
    win_type(a, "more ");                           /* (the chooser is up) */
    h = file_open(other, FILE_READ);
    CHECK(h >= 0);
    answer.value = h;
    answer.last = app.scene_requests;
    CHECK(kui_app_deliver(a, &answer));
    win_step(a);
    CHECK(dialog_is("Notepad"));                    /* typed after "Don't save" */
    CHECK(win_button(a, 1, KUI_SOURCE_PERSON));     /* Don't save */
    CHECK(doc_starts(&app.doc, "other file") && !doc_modified(&app.doc));
    CHECK(file_delete(other) == 0);
    notepad_scene_close(a);

    /* Exit after "Save" through the chooser, with typing while the file
     * is put in place: not quit - asked again about the newer text. */
    CHECK(notepad_scene_open(&a, "draft\n", 6, NULL) == 0);
    app.scene_chooser = true;
    win_step(a);
    win_type(a, "x");
    win_chord(a, 'q', MOD_CTRL);
    CHECK(dialog_is("Notepad") && win_button(a, 0, KUI_SOURCE_PERSON));    /* Save */
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0);
    static const char target[] = TEST_DIR "/target.txt";
    h = file_open(target, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    struct kui_msg chosen = { .size = sizeof chosen, .msg = MSG_CHOOSER,
                              .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_CHOSEN,
                              .value = h, .last = app.scene_requests, .x = WM_CHOOSE_SAVE,
                              .text = target, .text_len = sizeof target - 1 };
    CHECK(kui_app_deliver(a, &chosen));
    CHECK(strcmp(app.scene_log, "save finish commit") == 0);
    win_type(a, "y");                               /* while "Saving..." */
    struct kui_msg done = { .size = sizeof done, .msg = MSG_CHOOSER,
                            .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_SAVED, .value = 0,
                            .last = app.scene_requests };
    CHECK(kui_app_deliver(a, &done));
    win_step(a);
    CHECK(!kui_app_done(a, NULL) && dialog_is("Notepad") && doc_modified(&app.doc));
    CHECK(win_button(a, 1, KUI_SOURCE_PERSON));     /* Don't save: now it quits */
    CHECK(kui_app_done(a, NULL));
    notepad_scene_close(a);
    file_delete(target);

    /* L5: the recovery file can't be written (its folder is a file):
     * after three tries the status bar says so, until one succeeds. */
    const char *saved_dir = recovery_dir;
    static const char blocker[] = TEST_DIR "/not-a-folder";
    CHECK(put_file(blocker, "x", 1) == 0);
    recovery_dir = blocker;
    CHECK(notepad_scene_open(&a, "text\n", 5, NULL) == 0);
    notepad_scene_recovery_file(TEST_DIR "/not-a-folder/notepad-1-1.recovery");
    win_step(a);
    win_type(a, "unsaved ");
    bool error = false;
    for (int i = 0; i < 2; i++) {
        win_time += 16000;
        win_step(a);
    }
    CHECK(strstr(app_status_text(&error), "not kept for recovery") == NULL);
    win_time += 16000;
    win_step(a);
    CHECK(strstr(app_status_text(&error), "not kept for recovery") != NULL && error);
    CHECK(win_meaning_has(a, "not kept for recovery"));
    /* the folder can be made now: the next write works, the line goes */
    CHECK(file_delete(blocker) == 0);
    recovery_dir = TEST_DIR "/recovery-l5";
    notepad_scene_recovery_file(TEST_DIR "/recovery-l5/notepad-1-1.recovery");
    win_time += 16000;
    win_step(a);
    win_step(a);
    CHECK(strstr(app_status_text(&error), "not kept for recovery") == NULL);
    CHECK(app.recovery_fails == 0);
    notepad_scene_close(a);
    recovery_delete(TEST_DIR "/recovery-l5/notepad-1-1.recovery");
    dir_delete(TEST_DIR "/recovery-l5");
    recovery_dir = saved_dir;
    return true;
}

/*
 * The window with a 5 MB file: opening it (read, the line index, the
 * first frame through kui), the first key in its middle and the keys
 * after, each with its frame painted, and paging down - the costs a
 * person feels. The bounds catch work that grows with the file.
 */
static bool test_window_speed(void)
{
    static const char line[] =
        "The quick brown fox jumps over the lazy dog, line after line of it.\n";
    size_t line_length = sizeof line - 1;
    size_t lines = 5u * 1024 * 1024 / line_length;
    int handle = file_open(TEST_DIR "/five.txt", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(handle >= 0);
    static char chunk[64 * 1024];
    size_t per = sizeof chunk / line_length, written = 0;
    for (size_t i = 0; i < per; i++)
        memcpy(chunk + i * line_length, line, line_length);
    while (written < lines) {
        size_t n = lines - written < per ? lines - written : per;
        CHECK(file_write(handle, chunk, n * line_length) == (long)(n * line_length));
        written += n;
    }
    handle_close(handle);
    kui_app *a = NULL;
    CHECK(notepad_scene_open(&a, NULL, 0, NULL) == 0);
    char detail[200];
    uint64_t start = uptime_ns();
    CHECK(app_open_file(TEST_DIR "/five.txt", detail, sizeof detail));
    win_step(a);
    uint64_t open_ms = ms_since(start);
    report("window: open 5 MB and paint it", open_ms);
    CHECK(tb_lines(&app.doc.text) == lines + 1);
    doc_move(&app.doc, tb_line_start(&app.doc.text, lines / 2) + 10, false, false);
    win_step(a);
    start = uptime_ns();
    win_type(a, "x");
    uint64_t first_ms = ms_since(start);
    report("window: first key in the middle, painted", first_ms);
    start = uptime_ns();
    for (int i = 0; i < 200; i++)
        win_type(a, "y");
    uint64_t keys_ms = ms_since(start);
    report("window: 200 more keys there, each painted", keys_ms);
    start = uptime_ns();
    for (int i = 0; i < 50; i++)
        win_key(a, KEY_PAGE_DOWN, 0);
    uint64_t pages_ms = ms_since(start);
    report("window: 50 pages down, each painted", pages_ms);
    CHECK(open_ms < 4000 && first_ms < 500 && keys_ms < 4000 && pages_ms < 4000);
    notepad_scene_close(a);
    file_delete(TEST_DIR "/five.txt");
    return true;
}

/* The File menu's recent files: a long path keeps its end after "…",
 * never cut inside a character (whichever byte the cut falls on). */
static bool test_recent_label(void)
{
    char out[RECENT_LABEL_MAX];
    recent_label(out, sizeof out, 1, "/disk/notes.txt");
    CHECK(strcmp(out, "1  /disk/notes.txt") == 0);
    for (int shift = 0; shift < 3; shift++) {
        char path[300];
        size_t n = 0;
        path[n++] = '/';
        for (int i = 0; i < shift; i++)
            path[n++] = 'a';
        for (int i = 0; i < 60; i++) {      /* "é" and "€": 2 and 3 bytes */
            const char *c = i % 2 ? "\xC3\xA9" : "\xE2\x82\xAC";
            memcpy(path + n, c, strlen(c));
            n += strlen(c);
        }
        memcpy(path + n, "/x.txt", 7);
        recent_label(out, sizeof out, 8, path);
        size_t length = strlen(out);
        CHECK(length < sizeof out && strncmp(out, "8  \xE2\x80\xA6", 6) == 0);
        CHECK(((uint8_t)out[6] & 0xC0) != 0x80);  /* a character's first byte */
        CHECK(length > 12 && strcmp(out + length - 6, "/x.txt") == 0);
        CHECK(strstr(path, out + 6) != NULL);     /* the path's own end */
    }
    recent_label(out, 8, 1, "/a/very/long/path.txt");     /* little room */
    CHECK(strcmp(out, "1  \xE2\x80\xA6t") == 0);
    recent_label(out, 6, 1, "/a/very/long/path.txt");     /* none: the number */
    CHECK(strcmp(out, "1  ") == 0);
    return true;
}

/* ------------------------------------------------------------ pictures -- */

/* The window drawn headless (main.c's notepad_scene), its pixels hashed:
 * the golden pictures (golden.h). A changed hash is printed with the new
 * number; the picture is looked at (--golden-out) before the number here
 * changes. */
static bool test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[NOTEPAD_SCENE_COUNT] = {
        [NOTEPAD_SCENE_TEXT] = { "text", 0x9c467a1cf5c54e34ull },
        [NOTEPAD_SCENE_MENU] = { "menu", 0x6158191022f16e82ull },
        [NOTEPAD_SCENE_FIND] = { "find", 0x212503f63a47d46dull },
        [NOTEPAD_SCENE_SAVE] = { "save", 0x960adb7bd6cbbcf6ull },
        [NOTEPAD_SCENE_WRAP] = { "wrap", 0x666dbc30a24021dfull },
        [NOTEPAD_SCENE_CONTEXT] = { "context", 0x9e31aaea7f1aaf13ull },
        [NOTEPAD_SCENE_GO_TO] = { "go-to", 0x13e2ad63ea225f71ull },
        [NOTEPAD_SCENE_FONT] = { "font", 0xaad684ef02f74e3bull },
    };
    bool ok = true;
    for (int i = 0; i < NOTEPAD_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = notepad_scene(i, &s);
        checks++;
        if (r < 0) {
            printf("notepad selftest: scene %s: %s\n", scenes[i].name, error_name(r));
            ok = false;
            continue;
        }
        checks++;
        if (golden_check("notepad", scenes[i].name, &s, scenes[i].expected) < 0)
            ok = false;
        gfx_surface_free(&s);
    }
    return ok;
}

/* ---------------------------------------------------------------- main -- */

/* Delete every file in `folder` (one level: the names are read first, a
 * batch at a time, then deleted, so the listing never changes under the
 * read) and the folder itself; a folder in it is emptied the same way. */
static void delete_folder(const char *folder, int depth)
{
    for (int pass = 0; pass < 64; pass++) {
        int h = file_open(folder, FILE_READ | FILE_DIRECTORY);
        if (h < 0)
            return;
        static char names[32][FILE_NAME_MAX];
        bool dirs[32];
        int n = 0;
        struct file_entry e;
        while (n < 32 && dir_read(h, &e) == 1) {
            if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
                continue;
            strlcpy(names[n], e.name, sizeof names[n]);
            dirs[n++] = e.type == FILE_TYPE_DIR;
        }
        handle_close(h);
        if (n == 0)
            break;
        char path[FILE_PATH_MAX];
        for (int i = 0; i < n; i++) {
            snprintf(path, sizeof path, "%s/%s", folder, names[i]);
            if (!dirs[i])
                file_delete(path);
            else if (depth < 4)
                delete_folder(path, depth + 1);
        }
    }
    dir_delete(folder);
}

/* Why TEST_DIR/name can't be deleted (for the report): the error. */
static int file_delete_error(const char *name)
{
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, TEST_DIR "/%s", name);
    return file_delete(path);
}

/* Remove everything the tests made, also what a failed test left: /tmp
 * is RAM, for every later program (the kernel's test run fails a test
 * that leaves files there; K654). */
static void clean_up(void)
{
    delete_folder(TEST_DIR, 0);
    free(perf_pixels);
    perf_pixels = NULL;
}

int notepad_selftest(void)
{
    static const struct {
        const char *name;
        bool (*run)(void);
    } tests[] = {
        { "utf-8",                  test_utf8 },
        { "buffer and line index",  test_buffer_random },
        { "editing",                test_editing },
        { "undo and redo",          test_undo },
        { "chooser save",           test_chooser_save },
        { "cut, copy and paste",    test_clipboard },
        { "files and line endings", test_files },
        { "file encodings (K559)", test_encodings },
        { "safe save",              test_safe_save },
        { "limits",                 test_limits },
        { "out of memory",          test_out_of_memory },
        { "byte scans",             test_scans },
        { "column cache",           test_column_cache },
        { "widest line",            test_widest },
        { "word wrap",              test_wrap },
        { "find",                   test_find },
        { "replace",                test_replace },
        { "indentation",            test_indent },
        { "line endings and BOM",   test_formats },
        { "file changed on disk",   test_disk },
        { "recovery file",          test_recovery },
        { "50 MB file",             test_big_file },
        { "10 MB line",             test_long_line },
        { "replace all speed",      test_replace_speed },
        { "recent file labels",     test_recent_label },
        { "the window",             test_window },
        { "the window and the disk (audit 18)", test_window_disk },
        { "high contrast selection", test_contrast_selection },
        { "the window with 5 MB",   test_window_speed },
        { "golden pictures",        test_pictures },
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        np_fail_after = -1;
        np_save_fail_step = 0;
        if (tests[i].run()) {
            printf("notepad selftest: %s: ok\n", tests[i].name);
        } else {
            printf("notepad selftest: %s: FAILED\n", tests[i].name);
            failed++;
        }
    }
    np_fail_after = -1;
    np_save_fail_step = 0;
    clean_up();
    struct file_info left;
    if (file_stat(TEST_DIR, &left) != -ENOENT) {
        printf("notepad selftest: %s stays after the tests:", TEST_DIR);
        int h = file_open(TEST_DIR, FILE_READ | FILE_DIRECTORY);
        struct file_entry e;
        while (h >= 0 && dir_read(h, &e) == 1)
            printf(" %s (%d)", e.name, file_delete_error(e.name));
        if (h >= 0)
            handle_close(h);
        printf("\n");
        failed++;
    }
    /* The heap must have survived all of that intact. */
    malloc_check();
    if (failed > 0) {
        printf("notepad selftest: %d test%s FAILED (%u checks run)\n", failed,
               failed == 1 ? "" : "s", checks);
        return 1;
    }
    printf("notepad selftest: all %u checks passed\n", checks);
    return 0;
}

/* `notepad --selftest save PATH N`: a text made from N (the same N, the
 * same bytes) typed into a document and saved to PATH with doc_save - the
 * real save, no window. The kernel's power-cut test (src/proc/
 * safe_save_test.c) runs it with the disk's writes cut at many places. */
int notepad_save_only(const char *path, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    static char text[40 * 1024];
    size_t used = 0;
    unsigned lines = 400 + n * 150;
    for (unsigned i = 0; i < lines && used + 64 < sizeof text; i++)
        used += (size_t)snprintf(text + used, sizeof text - used,
                                 "Save %u, line %u: the quick brown fox.\n", n, i);
    struct document doc;
    doc_init(&doc);
    char detail[300];
    int err = doc_type(&doc, text, used);
    if (err == 0)
        err = doc_save(&doc, path, detail, sizeof detail);
    else
        snprintf(detail, sizeof detail, "%s", error_name(err));
    if (err < 0)
        printf("notepad: %s\n", detail);
    doc_free(&doc);
    return err < 0 ? 1 : 0;
}
