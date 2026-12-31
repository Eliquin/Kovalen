/* shell.h - the kernel's own command line: the console's (the rescue
 * console, and the console before the desktop). A terminal window runs
 * kosh, a program, instead (proc/terminal.c; audit 13). See shell.c. */
#ifndef SHELL_SHELL_H
#define SHELL_SHELL_H

/* The console shell, as the thread's account, until `logout` (or
 * `exit` without an `su` to leave). */
void shell_run_session(void);
/* Make the console shell fresh for the next person: no history, no su,
 * no jobs, working directory `cwd`. */
void shell_console_reset(const char *cwd);

/* Run one command line, as if typed (sudo uses it). `line` is changed. */
void shell_execute(char *line);

#endif
