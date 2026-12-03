/* jobs.h - shell commands for user programs. See jobs.c. */
#ifndef SHELL_JOBS_H
#define SHELL_JOBS_H

void cmd_run(const char *args);
void cmd_desktop(const char *args);
void cmd_jobs(const char *args);
void cmd_kill(const char *args);
void cmd_programs(const char *args);

/* Report (and clean up after) background jobs that have finished. */
void jobs_reap(void);

/* Stop every user program and wait (up to 2 seconds) until they are gone,
 * so their open files are closed. For shutdown. */
void jobs_stop_all(void);

#endif
