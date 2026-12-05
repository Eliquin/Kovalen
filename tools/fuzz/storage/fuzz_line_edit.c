/*
 * fuzz_line_edit.c - fuzz the line editor (lib/line_edit.c).
 *
 * The kernel's shell edits its lines with it, and any program can open a
 * terminal and type into that shell (threat 3): every byte it sends goes
 * through line_edit_feed - escape sequences, UTF-8, Tab completion,
 * Ctrl+R searches through the history. Input format:
 *
 *   u8 capacity selector, then the bytes typed
 *
 * The line buffer is exactly `capacity` bytes (8 .. 1031) in its own
 * allocation, so writing one byte past it is caught; after every byte the
 * editor's own bookkeeping must hold together (the cursor inside the line,
 * the line inside the buffer and terminated). The history is kept between
 * inputs, as the shell keeps it between lines.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/line_edit.h"

static struct line_history history;
static struct line_completion completion;
static size_t screen_bytes;

static void fail(const char *why)
{
    fprintf(stderr, "fuzz_line_edit: %s\n", why);
    abort();
}

static void write_out(const char *text, size_t length, void *context)
{
    (void)context;
    for (size_t i = 0; i < length; i++)         /* touch every byte: ASan reads it */
        screen_bytes += (unsigned char)text[i] != 0;
}

/* Completions like the shell's: commands for the first word, names (with
 * folders, spaces, UTF-8, and one as long as an offer may be) after it. */
static void complete(struct line_completion *c, const char *line, size_t word_start,
                     void *context)
{
    (void)context;
    if (strlen(line) < word_start)
        fail("completion word starts past the end of the line");
    static char longest[LINE_HISTORY_WIDTH];
    if (longest[0] == '\0')
        memset(longest, 'n', sizeof longest - 3);   /* 253: room for '/' and '\0' */
    if (word_start == 0) {
        static const char *const names[] = { "echo", "exit", "help", "ls", "log" };
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            line_completion_offer(c, names[i], 0, false);
    } else {
        line_completion_offer(c, "docs", 0, true);
        line_completion_offer(c, "docs/notes.txt", 5, false);
        line_completion_offer(c, "my file.txt", 0, false);
        line_completion_offer(c, "caf\xc3\xa9 cr\xc3\xa8me", 0, false);
        line_completion_offer(c, longest, 0, true);
        line_completion_offer(c, longest, 200, false);
        /* What was typed, offered back with more (so long words match). */
        line_completion_offer(c, c->word, 0, false);
    }
    if (c->word_length >= LINE_HISTORY_WIDTH || c->word[c->word_length] != '\0')
        fail("completion word not terminated inside its buffer");
    if (c->common_length >= LINE_HISTORY_WIDTH || c->listed > LINE_COMPLETION_LISTED)
        fail("completion state out of bounds");
}

static void prompt(void *context)
{
    (void)context;
}

static void check(const struct line_editor *e)
{
    if (e->length >= e->capacity || e->cursor > e->length)
        fail("cursor or length outside the line");
    if (e->buffer[e->length] != '\0')
        fail("line not terminated at its length");
    if (e->search_length >= LINE_SEARCH_MAX || e->pending_length > sizeof e->pending)
        fail("search or pending character outside its buffer");
    if (e->browsing >= (int)LINE_HISTORY_MAX)
        fail("browsing past the history");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    size_t capacity = 8 + (size_t)data[0] * 4;
    char *buffer = malloc(capacity);
    if (buffer == NULL)
        return 0;
    struct line_edit_io io = { .write = write_out, .complete = complete,
                               .completion = &completion, .prompt = prompt };
    struct line_editor editor;
    line_edit_start(&editor, buffer, capacity, &history, &io);
    for (size_t i = 1; i < size; i++) {
        enum line_edit_result r = line_edit_feed(&editor, (char)data[i]);
        check(&editor);
        if (r != LINE_EDIT_CONTINUE) {
            if (strlen(buffer) != editor.length)
                fail("a finished line's length is not its strlen");
            line_edit_start(&editor, buffer, capacity, &history, &io);
        }
    }
    /* Now and then, as the shell does for a password line. */
    if (size > 1 && data[size - 1] == 0x7F)
        line_history_forget_newest(&history);
    free(buffer);
    return 0;
}
