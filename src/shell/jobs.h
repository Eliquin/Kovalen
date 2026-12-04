/* jobs.h - shell commands for user programs. See jobs.c. */
#ifndef SHELL_JOBS_H
#define SHELL_JOBS_H

void cmd_run(const char *args);
void cmd_desktop(const char *args);
void cmd_config(const char *args);
void cmd_jobs(const char *args);
void cmd_kill(const char *args);
void cmd_programs(const char *args);

/* Wait for a program started with SPAWN_FOREGROUND, which then has the
 * keyboard; Ctrl+C at the console kills it. Reports an unusual end,
 * releases `p` and returns its exit code. */
struct process;
int jobs_wait_foreground(struct process *p);

/* Report (and clean up after) background jobs that have finished. */
void jobs_reap(void);

/* Stop every user program and wait (up to 2 seconds) until they are gone,
 * so their open files are closed. For shutdown. */
void jobs_stop_all(void);
/* Stop this shell's background jobs and let go of them (a terminal
 * window's shell, ending). */
void jobs_release_all(void);

#endif
