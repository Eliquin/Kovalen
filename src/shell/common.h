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
#include "shell/split.h"

#define SHELL_LINE_MAX 256
#define SHELL_SU_DEPTH 8        /* nested `su`s that `exit` can undo   */
#define SHELL_MAX_JOBS 16       /* background programs at once          */

struct process;

/*
 * The shell's state. The kernel's shell runs only on the console (the
 * rescue console, or the console before the desktop): a terminal window
 * runs kosh, a program (proc/terminal.h; audit 13). It is kept in one
 * place all the same, found with shell_session(), so the console can be
 * reset as a whole (shell_console_reset).
 */
struct shell_session {
    char                 cwd[FILE_PATH_MAX];
    struct line_history  history;       /* Up / Down, Ctrl+R                */
    struct line_completion completion;  /* Tab's working room (complete.c)  */
    /* The credentials before each `su`, newest last: what `exit` goes
     * back to. */
    struct cred          su_stack[SHELL_SU_DEPTH];
    int                  su_depth;
    struct process      *jobs[SHELL_MAX_JOBS];
    bool                 ended;         /* `exit` or `logout`               */
};

/* The shell's state (the console's: there is no other). */
struct shell_session *shell_session(void);
/* The console's own. */
struct shell_session *shell_console_session(void);

/* shell_split, shell_split_plain: shell/split.h (included above). */

/* The shell's working directory ("/" at start). */
const char *shell_cwd(void);
/* Change it (the directory must exist). 0 or an error. */
int  shell_set_cwd(const char *path);
/* Make a path typed by the user absolute: "notes.txt" -> "/disk/notes.txt"
 * when the working directory is /disk. `out`: FILE_PATH_MAX bytes. */
int  shell_path(const char *typed, char *out);

/* Sizes for people: "512 B", "12 KiB", "3.4 MiB", "1.2 GiB". */
void shell_size_text(uint64_t bytes, char *out, size_t size);

/* Where the volume that holds `path` (absolute) is mounted ("/disk3", or
 * "/" for the files in memory). `out`: FILE_PATH_MAX bytes. False if no
 * volume holds it. */
bool shell_volume_of(const char *path, char *out);

/*
 * Why `err` happened to `path` (absolute), in plain words, for a person:
 *   -ENOENT    "there is no /disk55" - the first part of the path that
 *              is missing (walking down from /), or "/disk3/a.txt is a
 *              file, not a folder" when a part is in the way
 *   -EROFS     "/disk3 is read-only: USB disks are read-only in this
 *              boot; ..." - why that volume is (the boot's write gates,
 *              a file system Kovalen only reads, ...)
 *   -EACCES    whose the place is and its permissions
 *   -ENOSPC    how much room is left on the volume
 * and so on; error_name() for anything without more to say.
 */
void shell_explain(const char *path, int err, char *out, size_t size);

/*
 * Say in one line that COMMAND could not ACTION `path` (absolute), and why:
 *     echo: can't write /disk55/a.txt: there is no /disk55
 * When the reason says it all, it is said alone:
 *     cat: there is no /disk3/b.txt
 *     mkdir: /disk3/test already exists
 * "permission denied" adds a pointer to sudo for an account that isn't
 * root. `action` is a verb: "write", "read", "delete", "create", ...
 */
void shell_fail(const char *command, const char *action, const char *path, int err);

/*
 * Write `text` into the file `typed` (as the user typed it), replacing
 * what it held or, with `append`, after it - and say so: "Wrote 19 bytes
 * to /disk3/hello.txt", "Added 19 bytes to ...". On failure, why
 * (shell_fail). `what` is put after the size ("" or " from the
 * clipboard"). 0 or the error.
 */
int shell_write_file(const char *command, const char *typed, const char *text, size_t length,
                     bool append, const char *what);

/* Read a line from the keyboard, with editing and history (Up/Down,
 * Ctrl+R; lib/line_edit.c). */
void shell_read_line(char *line, size_t capacity);
/* The same for a command line after the prompt: also Tab completion
 * (complete.c) and Ctrl+L. */
void shell_read_command(char *line, size_t capacity);

/* Print the prompt ("alice@kovalen:/disk3> "; shell.c). */
void shell_prompt(void);

/* Read a password at the console: nothing is shown, nothing goes into
 * the history. Backspace works; Enter ends it. Ctrl+C, or more than
 * capacity-1 characters, gives an empty string (audit 13: a longer one
 * is not cut to its start) and says so in the result (review r3, finding
 * 12): SHELL_SECRET_TYPED is what Enter ended - possibly empty, which a
 * caller may take as "cancelled" too - never a cancel or a cut. The
 * caller should secure_zero() it after use. */
enum shell_secret {
    SHELL_SECRET_TYPED,             /* Enter: `line` holds what was typed */
    SHELL_SECRET_CANCELLED,         /* Ctrl+C: nothing taken              */
    SHELL_SECRET_TOO_LONG,          /* longer than capacity-1: nothing    */
};
enum shell_secret shell_read_secret(char *line, size_t capacity);

/* Ctrl+C: take a mark before a long job, then ask whether it was pressed
 * since. */
uint64_t shell_break_mark(void);
bool     shell_break_pressed(uint64_t mark);

/* Prompt colours: the screen's own. */
enum shell_color { SHELL_GREEN, SHELL_RED, SHELL_WHITE, SHELL_GRAY };
void shell_color(enum shell_color color);

#endif
