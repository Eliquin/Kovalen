/*
 * common.h - things all shell commands share: splitting a line into words,
 * the working directory, reading a line, and noticing Ctrl+C.
 */
#ifndef SHELL_COMMON_H
#define SHELL_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "fs/vfs.h"
#include "proc/cred.h"
#include "lib/line_edit.h"

#define SHELL_LINE_MAX 256
#define SHELL_SU_DEPTH 8        /* nested `su`s that `exit` can undo   */
#define SHELL_MAX_JOBS 16       /* background programs at once          */

struct terminal;
struct process;

/*
 * One shell's state. There is one shell on the console and one in each
 * terminal window (proc/terminal.h); they run at the same time, so
 * nothing a shell remembers may be global: it lives here, and every
 * command finds its shell's with shell_session().
 */
struct shell_session {
    struct terminal     *terminal;      /* NULL: the real console          */
    char                 cwd[FILE_PATH_MAX];
    struct line_history  history;       /* Up / Down, Ctrl+R                */
    struct line_completion completion;  /* Tab's working room (complete.c)  */
    /* The credentials before each `su`, newest last: what `exit` goes
     * back to. */
    struct cred          su_stack[SHELL_SU_DEPTH];
    int                  su_depth;
    struct process      *jobs[SHELL_MAX_JOBS];
    bool                 ended;         /* terminal: `exit`, or window gone */
};

/* The calling thread's shell (the console's, unless it is a terminal's). */
struct shell_session *shell_session(void);
/* The console's own. */
struct shell_session *shell_console_session(void);

/*
 * May this shell do something to the whole machine or to other programs
 * (switch off, restart, end a program, log out)? At the console: yes - a
 * person is at the keyboard. In a terminal window: only while the program
 * that owns the window is in the foreground. Any program can open a
 * terminal and type into its shell (threat 3); a program in the
 * background must not get through the shell what the system calls refuse
 * it (SYS_POWER and process_end have the same foreground rule). If not,
 * says so, starting with `command`.
 */
bool shell_window_may_act(const char *command);

/* Split `line` in place into words separated by spaces; "double quotes"
 * keep spaces inside one word. Returns the number of words, or -1 if
 * there are more than `max` or a quote isn't closed. */
int  shell_split(char *line, const char **words, int max);

/* The shell's working directory ("/" at start). */
const char *shell_cwd(void);
/* Change it (the directory must exist). 0 or an error. */
int  shell_set_cwd(const char *path);
/* Make a path typed by the user absolute: "notes.txt" -> "/disk/notes.txt"
 * when the working directory is /disk. `out`: FILE_PATH_MAX bytes. */
int  shell_path(const char *typed, char *out);

/* Read a line from the keyboard, with editing and history (Up/Down,
 * Ctrl+R; lib/line_edit.c). In a terminal whose window is gone: an empty
 * line, and the session is marked ended. */
void shell_read_line(char *line, size_t capacity);
/* The same for a command line after the prompt: also Tab completion
 * (complete.c) and Ctrl+L. */
void shell_read_command(char *line, size_t capacity);

/* Print the prompt ("alice@kovalen> "; shell.c). In a terminal window it
 * also tells the window the working directory (an escape code). */
void shell_prompt(void);

/* Read a password: nothing is shown, nothing goes into the history.
 * Backspace works; Enter ends it. False if the terminal is gone. The
 * caller should secure_zero() it after use. */
bool shell_read_secret(char *line, size_t capacity);

/* Ctrl+C: take a mark before a long job, then ask whether it was pressed
 * since. */
uint64_t shell_break_mark(void);
bool     shell_break_pressed(uint64_t mark);

/* Prompt colours: escape codes in a terminal window, the screen's own
 * colours on the console. */
enum shell_color { SHELL_GREEN, SHELL_RED, SHELL_WHITE, SHELL_GRAY };
void shell_color(enum shell_color color);

#endif
