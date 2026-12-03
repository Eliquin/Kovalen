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
 *   - the gap buffer and its line index against a plain reference string,
 *     through thousands of random inserts and deletes;
 *   - editing commands: typing, Backspace/Delete across lines, selections,
 *     columns with tabs, Up/Down keeping the column, word movement;
 *   - undo/redo: grouping, the modified flag following undo, redo dropped
 *     by a new edit;
 *   - cut/copy/paste through the document functions;
 *   - files: save and reload, LF / CRLF / mixed line endings and the byte
 *     order mark round-tripping byte for byte, binary files read-only;
 *   - the safe save: a failure at each step leaves the old file intact and
 *     no temporary file behind; real errors (no such folder, a folder);
 *   - limits: files over 4 MB refused, edits that would pass the limit
 *     refused, a 200 000-character line;
 *   - out of memory at every allocation of an edit, an undo and a load:
 *     always an error, never a crash, never a half-changed document.
 */
#include "notepad.h"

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

/* Is the file's content exactly data[0..length)? */
static bool file_is(const char *path, const char *data, size_t length)
{
    static char buffer[8192];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, buffer, sizeof buffer);
    handle_close(h);
    return n == (long)length && memcmp(buffer, data, length) == 0;
}

/* No "name.notepad-tmpN" / "name.notepad-oldN" left behind. */
static bool no_leftovers(const char *path)
{
    char name[FILE_PATH_MAX];
    struct file_info info;
    snprintf(name, sizeof name, "%s.notepad-tmp0", path);
    if (file_stat(name, &info) == 0)
        return false;
    snprintf(name, sizeof name, "%s.notepad-old0", path);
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

    /* Many steps: the oldest are forgotten, nothing breaks. */
    doc_init(&doc);
    for (int i = 0; i < UNDO_MAX_RECORDS + 100; i++) {
        doc_seal(&doc);
        CHECK(doc_type(&doc, "x", 1) == 0);
    }
    CHECK(doc.record_count <= UNDO_MAX_RECORDS && doc.record_count > 0);
    while (doc_can_undo(&doc))
        CHECK(doc_undo(&doc) == 0);
    CHECK(doc_length(&doc) > 0 && doc_modified(&doc));  /* the oldest are gone */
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
                       const char *text, enum line_ending eol, bool bom)
{
    char path[FILE_PATH_MAX], detail[300];
    snprintf(path, sizeof path, TEST_DIR "/%s", name);
    CHECK(put_file(path, raw, raw_length) == 0);
    struct document doc;
    doc_init(&doc);
    CHECK(doc_load(&doc, path, detail, sizeof detail) == 0);
    CHECK(text_is(&doc, text));
    CHECK(doc.eol == eol && doc.bom == bom && !doc_modified(&doc));
    CHECK(strcmp(doc.path, path) == 0 && strcmp(doc_name(&doc), name) == 0);
    CHECK(doc_file_size(&doc) == raw_length);
    /* Unchanged: saved back byte for byte. */
    CHECK(doc_save(&doc, path, detail, sizeof detail) == 0);
    CHECK(file_is(path, raw, raw_length) && no_leftovers(path));
    doc_free(&doc);
    return true;
}

static bool test_files(void)
{
    char detail[300];
    int r = dir_create(TEST_DIR);
    CHECK(r == 0 || r == -EEXIST);

    CHECK(round_trip("lf.txt", "one\ntwo\n", 8, "one\ntwo\n", EOL_LF, false));
    CHECK(round_trip("crlf.txt", "one\r\ntwo\r\n\r\nend", 15, "one\ntwo\n\nend", EOL_CRLF,
                     false));
    CHECK(round_trip("mixed.txt", "a\r\nb\nc\r", 7, "a\r\nb\nc\r", EOL_MIXED, false));
    CHECK(round_trip("bom.txt", "\xEF\xBB\xBFhi\r\n", 7, "hi\n", EOL_CRLF, true));
    CHECK(round_trip("empty.txt", "", 0, "", EOL_LF, false));
    CHECK(round_trip("cr-cr-lf.txt", "x\r\r\ny\r\n", 7, "x\r\ny\n", EOL_CRLF, false));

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

    /* Not UTF-8: a warning, the bytes kept. */
    CHECK(put_file(TEST_DIR "/latin1.txt", "caf\xE9\n", 5) == 0);
    doc_init(&doc);
    CHECK(doc_load(&doc, TEST_DIR "/latin1.txt", detail, sizeof detail) == 0);
    CHECK(doc.invalid_utf8 == 1 && !doc.read_only && detail[0] != '\0');
    CHECK(doc_column(&doc, 4) == 4);                /* the bad byte is one character */
    CHECK(doc_save(&doc, doc.path, detail, sizeof detail) == 0);
    CHECK(file_is(TEST_DIR "/latin1.txt", "caf\xE9\n", 5));

    /* Opening what can't be opened leaves the document alone. */
    CHECK(doc_load(&doc, TEST_DIR "/missing.txt", detail, sizeof detail) == -ENOENT);
    CHECK(detail[0] != '\0' && strcmp(doc.path, TEST_DIR "/latin1.txt") == 0);
    CHECK(doc_load(&doc, TEST_DIR, detail, sizeof detail) == -EISDIR);
    CHECK(text_is(&doc, "caf\xE9\n"));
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
    snprintf(leftover, sizeof leftover, "%s.notepad-tmp0", path);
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
    /* A file a little over the limit is refused; the document is kept. */
    const char *big = TEST_DIR "/big.txt";
    static char block[64 * 1024];
    memset(block, 'a', sizeof block);
    int h = file_open(big, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    bool written = true;
    for (size_t done = 0; done < DOC_MAX_BYTES; done += sizeof block)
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
    size_t size = DOC_MAX_BYTES - 10;
    char *data = np_malloc(size + 16);
    CHECK(data != NULL);
    memset(data, 'z', size);
    struct text_buffer text;
    tb_init(&text);
    CHECK(tb_adopt(&text, data, size, size + 16) == 0);
    doc_replace_text(&doc, &text);
    doc_move(&doc, 5, false, false);
    char twenty[20];
    memset(twenty, 'q', sizeof twenty);
    CHECK(doc_type(&doc, twenty, 20) == -EFBIG && doc_length(&doc) == size);
    CHECK(doc_type(&doc, twenty, 10) == 0 && doc_length(&doc) == DOC_MAX_BYTES);
    CHECK(doc_type(&doc, "x", 1) == -EFBIG);
    doc_select(&doc, 0, 4);                         /* replacing is fine */
    CHECK(doc_type(&doc, twenty, 4) == 0 && doc_length(&doc) == DOC_MAX_BYTES);
    doc_free(&doc);

    /* A very long line. */
    enum { LONG = 200000 };
    data = np_malloc(LONG + 2);
    CHECK(data != NULL);
    for (size_t i = 0; i < LONG; i++)
        data[i] = i % 50 == 49 ? ' ' : 'w';
    data[LONG] = '\n';
    tb_init(&text);
    CHECK(tb_adopt(&text, data, LONG + 1, LONG + 2) == 0);
    doc_init(&doc);
    doc_replace_text(&doc, &text);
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

/* ---------------------------------------------------------------- main -- */

/* Remove what the tests made (best effort: a failed test may leave more). */
static void clean_up(void)
{
    static const char *const names[] = {
        "lf.txt", "crlf.txt", "mixed.txt", "bom.txt", "empty.txt", "cr-cr-lf.txt",
        "copy.txt", "prog.bin", "prog2.bin", "latin1.txt", "safe.txt", "oom.txt",
    };
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(path, sizeof path, TEST_DIR "/%s", names[i]);
        file_delete(path);
    }
    dir_delete(TEST_DIR);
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
        { "cut, copy and paste",    test_clipboard },
        { "files and line endings", test_files },
        { "safe save",              test_safe_save },
        { "limits",                 test_limits },
        { "out of memory",          test_out_of_memory },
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
