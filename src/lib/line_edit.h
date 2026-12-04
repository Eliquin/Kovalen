/*
 * line_edit.h - a line editor: what makes typing a command pleasant.
 * See line_edit.c. Shared by the kernel shell and user programs (the user
 * library's readline), so it uses nothing but a write callback.
 *
 * USE
 *     struct line_editor editor;
 *     line_edit_start(&editor, buffer, sizeof buffer, &history, &io);
 *     for (;;) {
 *         enum line_edit_result r = line_edit_feed(&editor, read_one_byte());
 *         if (r == LINE_EDIT_DONE) break;          // buffer holds the line
 *         if (r == LINE_EDIT_END_OF_INPUT) ...     // Ctrl+D on an empty line
 *     }
 */
#ifndef LIB_LINE_EDIT_H
#define LIB_LINE_EDIT_H

#include <stddef.h>
#include <stdbool.h>

#define LINE_HISTORY_MAX   32       /* lines remembered                 */
#define LINE_HISTORY_WIDTH 256      /* longest line remembered (bytes)  */

/* Lines entered before, newest last. Keep one per "program" (the shell
 * has one), zero-initialised. */
struct line_history {
    char     lines[LINE_HISTORY_MAX][LINE_HISTORY_WIDTH];
    unsigned count;                 /* how many are filled              */
    unsigned newest;                /* index of the newest              */
    char     draft[LINE_HISTORY_WIDTH]; /* the line being typed while
                                           browsing older ones          */
};

/* Where the editor's output (echo, cursor movements) goes. */
struct line_edit_io {
    void (*write)(const char *text, size_t length, void *context);
    void *context;
};

struct line_editor {
    char       *buffer;             /* the line, UTF-8, '\0'-terminated */
    size_t      capacity;
    size_t      length;             /* bytes in the line                */
    size_t      cursor;             /* byte offset of the cursor        */
    struct line_history *history;   /* may be NULL                      */
    int         browsing;           /* -1, or how far back in history   */
    const struct line_edit_io *io;

    /* Input decoding: escape sequences and multi-byte characters. */
    int         escape;             /* 0 none, 1 after ESC, 2 in ESC [, 3 in ESC O */
    unsigned    escape_number;
    char        pending[4];         /* a UTF-8 character still arriving */
    unsigned    pending_length;
    unsigned    pending_needed;
};

enum line_edit_result {
    LINE_EDIT_CONTINUE,             /* feed more                        */
    LINE_EDIT_DONE,                 /* Enter: the line is complete      */
    LINE_EDIT_END_OF_INPUT,         /* Ctrl+D on an empty line          */
};

void line_edit_start(struct line_editor *editor, char *buffer, size_t capacity,
                     struct line_history *history, const struct line_edit_io *io);

/* One byte of input (from the console). */
enum line_edit_result line_edit_feed(struct line_editor *editor, char byte);

/* Add a line to a history (the editor does this itself on Enter). */
void line_history_add(struct line_history *history, const char *line);
/* Take back the newest line (it held a password), or all of them (the
 * next person at the console mustn't see the last one's commands). */
void line_history_forget_newest(struct line_history *history);
void line_history_clear(struct line_history *history);

#endif
