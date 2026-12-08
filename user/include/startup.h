/*
 * startup.h - the person's startup apps: programs started in their own
 * account once they have logged in, as Windows' "Startup apps".
 *
 * WHERE THE LIST IS
 * In the person's own settings, domain "startup" (settings.h): the file
 * /config/startup.conf, which is /home/NAME/Settings/startup.conf while
 * they are logged in - so each account has its own list, and nobody can
 * put a program into somebody else's. One section per entry:
 *
 *   [app.notepad]
 *   name        = "Notepad"              # shown
 *   program     = "notepad"              # /bin/notepad; or a full path
 *   arguments   = ["/home/alice/todo.txt"]
 *   enabled     = true
 *   # Written by the desktop at each login (startup_run):
 *   last_start  = 1765000000             # Unix time; 0 never
 *   last_result = "started (process 41)"
 *   last_ok     = true
 *   last_pid    = 41
 *   # Measured by the desktop after it (startup_measure, below):
 *   impact_cpu_ms     = 140              # CPU time in its first 10 s
 *   impact_read_bytes = 52000            # bytes it read from files then
 *   impact            = "low"            # for people; the numbers count
 *
 * The Task Manager's Startup apps page edits it (enable, disable, add,
 * remove); `config` or Notepad can too.
 *
 * WHO RUNS IT, AND WITH WHICH RIGHTS
 * The desktop, once, after the FIRST desktop of a login has its first
 * frame on the screen (SYS_LOGIN LOGIN_READY answers LOGIN_READY_FIRST
 * then; a desktop restarted after a crash gets 0 and starts nothing, so
 * a crash does not start everything twice). The desktop runs as the
 * person, and starts the programs with an ordinary spawn(): they get
 * exactly the person's rights, nothing more. A session of root starts
 * none (startup_run refuses uid 0): startup apps never run as root.
 *
 * WHICH PROGRAMS
 * Only what the execution control lets run (S3, src/security/policy.c):
 * the kernel refuses anything outside a trusted place at spawn time
 * anyway (-EUNTRUSTED); startup_run asks first (SECURITY_CHECK_EXEC) so
 * the log can say why. Never the session's own programs (desktop, login)
 * nor the services' (initk, sessionk, ...): see startup_check().
 *
 * NOTHING BLOCKS THE LOGIN
 * A program that is missing, not trusted, or fails to start is logged
 * (with the reason, also kept in last_result for the Task Manager) and
 * skipped; the others start. A damaged file gives no entries, not an
 * error. Starting is spawn() only: nothing waits for a started program.
 */
#ifndef STARTUP_H
#define STARTUP_H

#include "kovalen.h"
#include "settings.h"

#define STARTUP_DOMAIN       "startup"
#define STARTUP_SECTION      "app."          /* the sections' prefix          */
#define STARTUP_MAX          16              /* entries read                  */
#define STARTUP_ID_MAX       28              /* the id (section without app.) */
#define STARTUP_NAME_MAX     48
#define STARTUP_PROGRAM_MAX  128
#define STARTUP_ARGS_MAX     6
#define STARTUP_ARG_MAX      128
#define STARTUP_RESULT_MAX   96
#define STARTUP_COMMAND_MAX  256             /* "program arg arg" typed in    */

/*
 * STARTUP IMPACT (K146) - how much an app weighs on the login, as
 * Windows' "Startup impact". THE THRESHOLDS ARE HERE AND NOWHERE ELSE:
 * startup_impact_rate() is the only code that compares against them,
 * and the Task Manager, `startup` and the tests all ask it.
 *
 * What is measured: over the app's first STARTUP_IMPACT_WINDOW_MS after
 * it started, the CPU time it used (SYS_PROCESS_LIST cpu_time_ms) and
 * the bytes it read from files (SYS_PROCESS_DETAILS file_read_bytes).
 * The latest reading inside the window counts; an app that ends early
 * keeps what it had used by then. Its threads' work is in its CPU time;
 * programs it starts itself are not.
 *
 *   High    more than 1 s of CPU, or more than 3 MB read
 *   Medium  at least 300 ms of CPU, or at least 300 KB read
 *   Low     less than both
 *   (none)  not measured yet: never started, not started at the last
 *           login, or the desktop could not see it
 *
 * The figures are Windows' own (its documentation of startup impact);
 * a reading is one login's, so it can change from one login to the next.
 */
#define STARTUP_IMPACT_WINDOW_MS       10000u
#define STARTUP_IMPACT_HIGH_CPU_MS     1000u                /* more than     */
#define STARTUP_IMPACT_HIGH_READ       (3u * 1024 * 1024)   /* more than     */
#define STARTUP_IMPACT_MEDIUM_CPU_MS   300u                 /* at least      */
#define STARTUP_IMPACT_MEDIUM_READ     (300u * 1024)        /* at least      */

enum startup_impact {
    STARTUP_IMPACT_NONE,                     /* not measured                  */
    STARTUP_IMPACT_LOW,
    STARTUP_IMPACT_MEDIUM,
    STARTUP_IMPACT_HIGH,
};

/* The rating of one reading (see above). Never NONE. */
enum startup_impact startup_impact_rate(uint64_t cpu_ms, uint64_t read_bytes);
/* "Low", "Medium", "High"; "Not measured" for NONE. */
const char *startup_impact_text(enum startup_impact impact);

struct startup_entry {
    char     id[STARTUP_ID_MAX];             /* "notepad", "notepad-2"        */
    char     name[STARTUP_NAME_MAX];
    char     program[STARTUP_PROGRAM_MAX];
    char     arguments[STARTUP_ARGS_MAX][STARTUP_ARG_MAX];
    uint32_t argument_count;
    bool     enabled;
    /* The last login's start (startup_run). */
    int64_t  last_start;                     /* Unix time; 0 never            */
    char     last_result[STARTUP_RESULT_MAX];
    bool     last_ok;
    int64_t  last_pid;                       /* 0 none                        */
    /* Its impact at the last measured login (startup_measure): rated from
     * the numbers when read, so a change of threshold counts at once. */
    enum startup_impact impact;              /* NONE: not measured            */
    uint64_t impact_cpu_ms;
    uint64_t impact_read_bytes;
};

/* Every entry of the list in `s` (file order), at most `max`. Sections
 * without a program are left out (a removed entry, a mistake). Returns
 * how many. `s` may be NULL (none). */
size_t startup_load(struct settings *s, struct startup_entry *out, size_t max);

/* Can the entry run at all? 0, or -EINVAL with the reason in `why`: an
 * empty or malformed program ("../x", "/a//b"), one of the session's or
 * the services' own programs, too many or too long arguments. Whether
 * its place is trusted is the kernel's to say (startup_run asks). */
int  startup_check(const struct startup_entry *e, char *why, size_t size);

/* The program's file: "notepad" -> "/bin/notepad"; a full path as it is. */
void startup_program_path(const char *program, char *out, size_t size);

/* "notepad /home/a/b.txt" or `paint "/home/a/my picture.png"`: the first
 * word is the program, the rest its arguments (double quotes keep spaces
 * in one). Fills e->program and e->arguments; 0, or -EINVAL with `why`. */
int  startup_parse_command(const char *text, struct startup_entry *e, char *why, size_t size);
/* The other way: the command line as one would type it. */
void startup_command_text(const struct startup_entry *e, char *out, size_t size);

/* A friendly name for a program: "Notepad" for notepad (the apps that
 * come with Kovalen), else the file's name. */
void startup_default_name(const char *program, char *out, size_t size);

/* The apps that come with Kovalen and make sense at login, for an "Add"
 * menu: program and name; returns how many (pointers to static text). */
size_t startup_known_apps(const char *const **programs, const char *const **names);

/* A new id for `program` not used by any of entries[0..count): the file's
 * name in lower case, "-2", "-3"... after it if taken. */
void startup_new_id(const struct startup_entry *entries, size_t count, const char *program,
                    char *out, size_t size);

/* Write an entry's name, program, arguments and enabled into `s` (in
 * memory: settings_save() writes the file). 0 or a negative error. */
int  startup_store(struct settings *s, const struct startup_entry *e);
/* Write only its last_* (the runner's). */
int  startup_store_result(struct settings *s, const struct startup_entry *e);
/* Remove entry `id` from `s`. 0, or -ENOENT. */
int  startup_remove(struct settings *s, const char *id);

/*
 * Start every enabled entry of `s` (see the top of this file). `log`
 * hears one line per entry and per problem ("notepad: started (process
 * 41)", "x: not started: /tmp/x is not in a trusted place"); `start` does
 * the spawn (NULL: spawn() itself) - the desktop passes its own, which
 * remembers the children. Each entry's result goes into `s` and the file
 * is saved (a failure to save is logged; it changes nothing else).
 * Returns how many were started; 0 for root (nothing is started) or when
 * there is nothing to start.
 */
struct startup_runner {
    void    (*log)(void *context, const char *line);
    int64_t (*start)(void *context, const char *program, const char *const *argv,
                     size_t argc, const char *name);
    void     *context;
};
int  startup_run(struct settings *s, const struct startup_runner *runner);

/*
 * Measure the apps the last startup_run started (their last_pid, in the
 * person's list) for `window_ms` - STARTUP_IMPACT_WINDOW_MS at login -
 * sampling every `step_ms`, and write each one's impact_* into the list
 * (saved: merged with what changed meanwhile). An enabled entry that
 * did not start at this login loses its old reading (it would be
 * another login's); a disabled one keeps it. Blocks for the window: the desktop runs it on a thread of
 * its own. `log` hears one line per app ("spin: high impact: 2010 ms of
 * CPU, 0 KB read"). Returns how many were measured.
 */
int  startup_measure(uint64_t window_ms, uint64_t step_ms, const struct startup_runner *runner);

#endif
