/*
 * common.h - things all shell commands share: splitting a line into words,
 * the working directory, reading a line, and noticing Ctrl+C.
 */
#ifndef SHELL_COMMON_H
#define SHELL_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define SHELL_LINE_MAX 256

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

/* Read a line from the keyboard, with editing and history
 * (lib/line_edit.c). */
void shell_read_line(char *line, size_t capacity);

/* Ctrl+C: take a mark before a long job, then ask whether it was pressed
 * since. */
uint64_t shell_break_mark(void);
bool     shell_break_pressed(uint64_t mark);

#endif
