/*
 * kosh.h - kosh, Kovalen's shell, as a program (G8d: the shell out of the
 * kernel; PLAN.md K12). What its files share.
 *
 *   main.c      start, the prompt, reading lines (interactive, -c, or
 *               a pipe/file on standard input), completion
 *   parse.c     the command-line syntax (parse.h; host-tested, fuzzed)
 *   run.c       running a parsed line: pipes, redirections, the
 *               foreground and Ctrl+C, background jobs
 *   builtins.c  what only the shell itself can do (cd, exit, jobs, ...)
 *   vars.c      variables: the environment kosh was given, plus what was
 *               set since; every variable is passed to the programs kosh
 *               starts (there is no separate "export")
 *
 * TRUST: none of its own. kosh runs as the person (or the agent) that
 * started it, and every rule - who may read a file, end a program, use a
 * disk - is the kernel's, checked in the system calls. An agent can run
 * kosh with a pipe for its input (`kosh -c ...`, a script on standard
 * input); the keyboard calls (job control, the console's mode) are then
 * neither needed nor allowed (docs/AGENTS.md).
 */
#ifndef KOSH_H
#define KOSH_H

#include "kovalen.h"
#include "security.h"         /* the installed apps (K655) */
#include "parse.h"
#include "lib/safe_name.h"       /* K1445: names shown as text */
#include "help_group.h"          /* help by group (K1786) */

#define KOSH_VARS_MAX      256          /* = SPAWN_MAX_ENV                    */
#define KOSH_VARS_BYTES    16384        /* = SPAWN_MAX_ENV_BYTES              */
#define KOSH_JOBS_MAX      16           /* background jobs at once            */

/* A background job: one pipeline started with '&'. */
struct kosh_job {
    bool     used;
    unsigned number;                    /* [1], [2], ... as the person sees */
    unsigned count;                     /* programs in it                     */
    int64_t  pids[KOSH_COMMANDS_MAX];
    int      handles[KOSH_COMMANDS_MAX];/* process handles (-1: collected)    */
    int      last_code;                 /* the last program's exit code       */
    char     text[80];                  /* what was typed, shortened          */
};

struct kosh {
    bool     interactive;   /* reading the keyboard: prompt, editing, jobs  */
    bool     in_terminal;   /* a terminal window (the OSC codes)            */
    bool     ended;         /* `exit`, or the input ended                   */
    int      exit_code;     /* kosh's own, at the end                        */
    int      last_code;     /* $?                                            */
    char     last_code_text[12];
    char     cwd[FILE_PATH_MAX];
    struct account_entry me;
    struct kosh_job jobs[KOSH_JOBS_MAX];
    unsigned next_job_number;
};

extern struct kosh kosh;

/* vars.c */
void        vars_init(char **envp);
const char *vars_get(const char *name, size_t length);
int         vars_set(const char *name, size_t name_length, const char *value);
int         vars_unset(const char *name);
/* The environment for a program: "NAME=value" pointers (static storage,
 * valid until the next vars_set/unset). */
const char *const *vars_environment(size_t *count);
/* The parser's lookup (parse.h): $? and every variable. */
const char *vars_lookup(const char *name, size_t length, void *context);

/* run.c */
/* Run one typed line. Its exit code (also in kosh.last_code). */
int  run_line(const char *line);
/* Collect ended background jobs, saying how each ended (interactive). */
void jobs_reap(bool report);
/* Stop every background job (the shell is ending). */
void jobs_stop_all(void);
/* "finished", "failed with code 3", "crashed (exception 14)", ... */
void describe_exit(int code, char *out, size_t size);

/* The installed apps (SECURITY_APP_LIST: names anyone may read), kept
 * for 2 s after each fetch (K1446): `count` of them, valid until the
 * next call.
 * None when there is no place for apps or the list can't be read (then
 * no name is an app's to kosh, and the kernel would refuse to start one
 * anyway if its list could not be read). */
const struct security_app *installed_apps(size_t *count);
/* Is `name` an installed app's? Its program's path to `path` then
 * (FILE_PATH_MAX). */
bool installed_app(const char *name, char *path);

/* Are kosh's words (run.c) exactly KOSH_WORD_NAMES, in order? (selftest) */
bool renamed_match_shared_list(void);

/* builtins.c */
/* Is argv[0] a built-in? Then run it and return true (*code set). */
bool builtin_run(const char *const *argv, size_t argc, int *code);
bool builtin_exists(const char *name);
/* The built-ins' names, for completion and `help`. */
extern const char *const builtin_names[];
/* The /bin commands and their groups (K1786): the build's index of each
 * command's own `.group` line (tools/command_index.sh), sorted by name. */
struct command_index_entry {
    const char     *name;
    enum help_group group;
};
const struct command_index_entry *command_index_list(size_t *count);
/* The command called `name`, or NULL (a binary search). */
const struct command_index_entry *command_index_find(const char *name);

/* main.c */
/* An error message from kosh itself: to handle 2 if it is redirected,
 * else to the console. Ends with a newline. */
void kosh_error(const char *format, ...) PRINTF_FORMAT(1, 2);
/* Keep kosh.cwd in step with the kernel's working directory. */
void kosh_refresh_cwd(void);

#endif
