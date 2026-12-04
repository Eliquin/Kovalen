/* shell.h - a tiny command line. See shell.c. */
#ifndef SHELL_SHELL_H
#define SHELL_SHELL_H

__attribute__((noreturn)) void shell_run(void);

/* Run one command line, as if typed (sudo uses it). `line` is changed. */
void shell_execute(char *line);

#endif
