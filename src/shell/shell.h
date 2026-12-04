/* shell.h - a tiny command line. See shell.c. */
#ifndef SHELL_SHELL_H
#define SHELL_SHELL_H

__attribute__((noreturn)) void shell_run(void);

/* Run one command line, as if typed (sudo uses it). `line` is changed. */
void shell_execute(char *line);

struct terminal;
/* The shell of a terminal window (proc/terminal.c). Takes over the
 * caller's reference to `t`; returns when the session ends. */
void shell_terminal_main(struct terminal *t, const char *cwd);

#endif
