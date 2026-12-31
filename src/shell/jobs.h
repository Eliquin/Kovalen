/* jobs.h - shell commands for user programs. See jobs.c. */
#ifndef SHELL_JOBS_H
#define SHELL_JOBS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void cmd_run(const char *args);
/* A command name the shell doesn't have: start the program of that name
 * as `run` would (/bin, then an installed app; the same checks), quieter
 * (K655). False if there is no such program (nothing was said). */
bool jobs_run_typed(const char *name, const char *args);
void cmd_nice(const char *args);
void cmd_suspend(const char *args);
void cmd_resume(const char *args);
void cmd_service(const char *args);
void cmd_firewall(const char *args);
void cmd_security(const char *args);
void cmd_agents(const char *args);
void cmd_volume(const char *args);
void cmd_startup(const char *args);
void cmd_kondensar(const char *args);
/* Installed apps: Kondensar's program does the work (security/apps.h). */
void cmd_install(const char *args);
void cmd_uninstall(const char *args);
void cmd_apps(const char *args);
void cmd_search(const char *args);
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
/* The same, and `still_ok(argument)` is asked 20 times a second: when it
 * says false, the program is killed (the session's start deadline). */
int jobs_wait_foreground_watched(struct process *p, bool (*still_ok)(void *), void *argument);

/* Report (and clean up after) background jobs that have finished. */
void jobs_reap(void);

/* Stop every user program (but process 1 and the security service) and
 * wait until they are gone, so their open files are closed. For shutdown:
 * SIGTERM, `grace_ms` for them to end, SIGKILL to the rest, as long again
 * (2 s at most) for those. Pages through all of them; allocates nothing.
 * How many were still running at the end (0: all gone). */
size_t jobs_stop_all(uint32_t grace_ms);
/* The same for the programs from pid `first` on only (the tests: theirs). */
size_t jobs_stop_programs(int64_t first, uint32_t grace_ms);
/* Stop the console shell's background jobs and let go of them (the
 * console handed to the next person: shell_console_reset): all killed at
 * once, then one shared wait of JOBS_RELEASE_WAIT_MS. */
#define JOBS_RELEASE_WAIT_MS 2000
void jobs_release_all(void);

#endif
