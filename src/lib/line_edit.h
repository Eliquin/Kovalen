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

/*
 * TAB COMPLETION (optional). On Tab the editor finds the word before the
 * cursor and asks the program's `complete` callback what could replace
 * it; the callback answers with line_completion_offer() for every text it
 * knows (a command name, "docs/notes.txt", ...) and the editor keeps
 * those that start with the word:
 *
 *   one        it replaces the word, then a space (or nothing after a
 *              folder's '/', so the next Tab goes on inside it)
 *   several    it adds what they all start with; when that adds nothing,
 *              a second Tab lists them (and prints the prompt again)
 *   none       a bell ("\a": the Terminal flashes)
 *
 * A text with a space gets double quotes, as the shell wants them. The
 * collecting needs room (a few KiB, too much for a kernel stack), so the
 * caller provides it: `struct line_completion` in line_edit_io.
 */
#define LINE_COMPLETION_LISTED 64   /* names shown by a second Tab       */
#define LINE_COMPLETION_NAME   64   /* bytes of one shown name           */

struct line_completion {
    /* Set by the editor before it calls complete(): */
    char     word[LINE_HISTORY_WIDTH];  /* the word so far, without a '"' */
    size_t   word_length;
    /* Collected by line_completion_offer(): */
    unsigned count;                     /* texts that start with the word */
    char     common[LINE_HISTORY_WIDTH];/* ... and what they all start with */
    size_t   common_length;
    bool     only_one_is_folder;        /* count == 1 and it ends in '/'  */
    unsigned listed;                    /* names[] filled                 */
    char     names[LINE_COMPLETION_LISTED][LINE_COMPLETION_NAME];
};

/* Offer `text` as a completion. `shown_from`: the list shows the text from
 * there (a file's name, not its folder); `folder` adds a '/'. Texts that
 * don't start with the word are ignored, so a callback may offer all. */
void line_completion_offer(struct line_completion *c, const char *text, size_t shown_from,
                           bool folder);

/* Where the editor's output (echo, cursor movements) goes, and the
 * optional helpers (NULL: that key does nothing). */
struct line_edit_io {
    void (*write)(const char *text, size_t length, void *context);
    void *context;
    /* Tab: offer what could replace the word that starts at
     * line[word_start] (see above). Needs `completion`. */
    void (*complete)(struct line_completion *c, const char *line, size_t word_start,
                     void *context);
    struct line_completion *completion;
    /* Print the prompt again on a fresh line: after Ctrl+L (clear the
     * screen) and after Tab listed the choices. */
    void (*prompt)(void *context);
};

#define LINE_SEARCH_MAX 64          /* bytes of a Ctrl+R search          */

struct line_editor {
    char       *buffer;             /* the line, UTF-8, '\0'-terminated */
    size_t      capacity;
    size_t      length;             /* bytes in the line                */
    size_t      cursor;             /* byte offset of the cursor        */
    struct line_history *history;   /* may be NULL                      */
    int         browsing;           /* -1, or how far back in history   */
    const struct line_edit_io *io;

    bool        tabbed;             /* the last key was a Tab that did nothing */

    /* Ctrl+R: searching the history for a line containing `search`. */
    bool        searching;
    char        search[LINE_SEARCH_MAX];
    size_t      search_length;
    int         search_hit;         /* history entry shown (how far back), -1 */
    size_t      search_shown;       /* screen cells the search line takes   */
    size_t      search_erase;       /* cells of the old line still showing  */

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
