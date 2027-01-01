/*
 * command.h - what every command in /bin shares (G8d stage 3).
 *
 * The shell's commands moved out of the kernel into small programs, one
 * per command (ls, cat, cp, ps, ...). kosh starts them like any program.
 * This file keeps them alike, so a person or an agent learns the rules
 * once:
 *
 *   --help       what the command does and how to call it (exit 0)
 *   --json       the result as one JSON object on standard output, for
 *                programs and agents (docs/AI.md section 3.1: honest,
 *                machine-readable state). Its shape is versioned:
 *                  {"command":"ls","version":1, ...the command's keys...,
 *                   "errors":[{"path":..,"errno":2,"error":"not found",
 *                              "message":"there is no /x"}],
 *                   "ok":false}
 *                A new key may be added within a version; a key changes
 *                meaning or goes away only with a new version. The
 *                convention and the schemas: docs/JSON_OUTPUT.md (K1790).
 *                A wrong command line (exit 2) prints no JSON at all.
 *   --preview    (commands that change things) say what would be done,
 *                and do nothing
 *   --selftest   the command checks itself (exit 0 = passed)
 *
 * Each command names its group (help_group.h) in its definition; its
 * --help ends with it ("Group: files"), and kosh's `help` lists the
 * commands by it (K1786).
 *
 * Exit codes: 0 done, 1 something failed (each failure says what and
 * why), 2 the command was called wrongly (the usage is shown).
 *
 * FAILURES name the reason, the way the kernel shell did: not just "not
 * found" but "there is no /home/ana/Docs"; not just "permission denied"
 * but whose the folder is and its mode; a read-only volume says why
 * (the boot's write gates, NTFS, ...). Permission is decided by the
 * kernel at every system call: a command has no power of its own, and
 * an agent's refusals come back with the rule that decided.
 *
 * Errors go to standard error (handle 2) as text, also with --json, so a
 * person watching sees them; the JSON carries them too.
 */
#ifndef USER_COMMAND_H
#define USER_COMMAND_H

#include "kovalen.h"
#include "lib/safe_name.h"   /* safe_format (review of K1430, L1) */
#include "help_group.h"      /* .group: kosh's `help` by group (K1786) */
#include "json_write.h"      /* the JSON writer (K1790) */

#define COMMAND_JSON       (1u << 0)    /* takes --json                     */
#define COMMAND_PREVIEW    (1u << 1)    /* takes --preview                  */

#define COMMAND_JSON_DEPTH  JSON_WRITE_DEPTH
#define COMMAND_ERRORS_KEPT 16          /* in the JSON; the rest counted     */
#define COMMAND_OUT_SIZE    4096

#define COMMAND_RUN        (-1)         /* command_begin: go on              */
#define COMMAND_USAGE_EXIT 2

struct command_error {
    int  err;
    char path[FILE_PATH_MAX];
    char message[160];
};

struct command {
    /* Filled by the program. */
    const char *name;                   /* "ls"                              */
    enum help_group group;              /* HELP_GROUP_FILES: where `help`
                                         * lists it (help_group.h; one line,
                                         * read by tools/command_index.sh)   */
    const char *usage;                  /* "ls [-l] [PATH...]" (may hold \n) */
    const char *about;                  /* a few lines of help               */
    unsigned    options;                /* COMMAND_JSON | COMMAND_PREVIEW    */
    /* Filled by command_begin. */
    bool json, preview, selftest;
    int  status;                        /* 0, or 1 once something failed     */
    char cwd[FILE_PATH_MAX];
    /* Output, buffered (one system call per few KiB, not per line). */
    char   out[COMMAND_OUT_SIZE];
    size_t used;
    bool   out_failed;                  /* standard output went away         */
    int    out_error;                   /* ...with this error (not -EPIPE):
                                         * command_end fails (audit 16 M1)   */
    bool   out_started;                 /* some of it has been written: a
                                         * usage error can no longer take
                                         * the JSON back (K1790)             */
    /* The JSON writer (user/lib/json_write.c), into `out`. */
    struct json_writer jw;
    /* Failures, kept for the JSON. */
    struct command_error *errors;       /* malloc'd, COMMAND_ERRORS_KEPT     */
    unsigned error_count;
};

/*
 * Takes --help, --json, --preview and --selftest out of argv (only before
 * a "--"; the "--" itself stays for the command). Returns COMMAND_RUN to
 * go on, or an exit code to return at once (after --help, or an option
 * this command doesn't take). Opens the JSON object when --json.
 */
int  command_begin(struct command *c, int *argc, char **argv);

/* Closes the JSON (errors, "ok"), flushes, and returns the exit code. */
int  command_end(struct command *c);

/* A word that is no option of this command, or a missing argument:
 * "ls: no option -q" and the usage. Returns COMMAND_USAGE_EXIT. With
 * --json, standard output stays empty (the JSON opened by command_begin
 * is dropped), so a wrong command line never leaves half an object
 * (docs/JSON_OUTPUT.md); if output had already gone out, the object is
 * closed whole, the usage error in its "errors" and "ok": false. */
int  command_usage(struct command *c, const char *format, ...) PRINTF_FORMAT(2, 3);

/* The command's options: true when `arg` is one of the single letters in
 * `letters` ("-l", "-rf"), each found letter set in `set` (a bit per
 * letter, by its place in `letters`). False for anything else, "-" and
 * "--" included. */
bool command_flags(const char *arg, const char *letters, unsigned *set);

/* ---------------------------------------------------------- failures -- */

/* "cp: can't copy /a to /b: there is no /a" - the shell's wording.
 * `action` is a verb phrase ("open", "copy /a to"); `path` the thing the
 * error is about. Sets status 1, writes to standard error, and keeps it
 * for the JSON. */
void command_fail(struct command *c, const char *action, const char *path, int err);

/* Any other failure: "NAME: text". Sets status 1; kept for the JSON with
 * `err` (0 when there is no error number). */
void command_error(struct command *c, int err, const char *format, ...) PRINTF_FORMAT(3, 4);

/* Just the reason, for a line of the command's own: "there is no /a",
 * "/disk is read-only: ...". */
void command_explain(const char *path, int err, char *out, size_t size);

/* ------------------------------------------------------------- paths -- */

/* A typed path, made absolute from the working directory and normal
 * ("." and ".." resolved). 0, or the error said with the typed word. */
int  command_path(struct command *c, const char *typed, char *out);

/* Copy the file `from` to `to` safely (file_save: a new file next to
 * `to`, synced, then put in its place in one step): a failure or a power
 * cut leaves `to` as it was, and `from` can't be emptied even when the
 * two names are one file. A new `to` gets `from`'s permission bits (it
 * is private until then); an existing one keeps its own (audit 16).
 * `copied` gets the bytes; `reading` is set when the error came from
 * reading `from`. 0 or the error. */
int  command_copy_file(const char *from, const char *to, uint64_t *copied, bool *reading);
/* The same, stopped before the last step: the copy is whole and synced
 * beside `to` (in *staged, sealed: file_save_seal), not yet in its place.
 * The caller ends it with file_save_put_in_place (and, if that fails, the
 * copy is still at staged->temp) or file_save_abort. mv across volumes
 * deletes the original in between, so a failed delete never costs the
 * file that was at `to` (audit 16, H1). */
int  command_copy_file_staged(const char *from, const char *to, struct file_save *staged,
                              uint64_t *copied, bool *reading);

/* Where `from` goes when the person typed `typed_to`: that path, or,
 * when it is a folder, the same name inside it ("cp a.txt docs" means
 * docs/a.txt). 0, or the error said. */
int  command_destination(struct command *c, const char *from, const char *typed_to,
                         char *out);

/* ------------------------------------------------------------ output -- */

void command_write(struct command *c, const void *data, size_t size);
/* A line for the screen (or the pipe). Control bytes are escaped
 * (lib/safe_name.h); the format's own line breaks stay, but a carriage
 * return, line break or tab inside a %s or %c argument is escaped too, so
 * a name can't overwrite its line or forge another (review of K1430, L1).
 * A line past 1024 bytes is cut. */
void command_print(struct command *c, const char *format, ...) PRINTF_FORMAT(2, 3);
/* The command's own multi-line text (its help, a report the kernel
 * wrote): safe_text, its line breaks and tabs kept - never for a name. */
void command_print_text(struct command *c, const char *text);
/* What --preview would do ("Would remove the folder x"): the line, ended
 * here, on the screen; with --json part of the JSON - {"would": TEXT} in
 * the array being written, or the key "would" of the object. Every
 * command's preview goes through it, so --preview --json is JSON (audit
 * 16, M4). */
void command_would(struct command *c, const char *format, ...) PRINTF_FORMAT(2, 3);
void command_flush(struct command *c);
/* A secret for the person at the screen (review r3, finding 2: the
 * recovery key): standard output flushed, then `text` with
 * CONSOLE_WRITE_SCREEN_ONLY - on the screen's console, never on its copy
 * on the serial port; in a terminal window as any text; to a pipe or a
 * file when standard output is redirected (the caller decides whether a
 * secret may go there). 0, or the error: -EPERM when this program is not
 * the console's foreground program now (nothing was shown). */
int  command_print_secret(struct command *c, const char *text);

/* Is handle 0 (1) a pipe or a file rather than the keyboard (screen)? */
bool command_input_redirected(void);
bool command_output_redirected(void);

/* ------------------------------------------------------------- words -- */

/* "12 KiB", "3.4 MiB" (1024-based, as everywhere in Kovalen). */
void command_size_text(uint64_t bytes, char *out, size_t size);
/* A time span, as uptime says it: "2h 05m 31s", "3d 4h 05m 31s". */
void command_duration_text(uint64_t ms, char *out, size_t size);
/* "drwxr-xr-x" (11 bytes). */
void command_mode_text(uint32_t type, uint32_t mode, char out[11]);
/* "2026-12-21 14:03" in local time; blanks for an unknown time. */
void command_date_text(int64_t seconds, char out[20]);
/* An account's name by id ("uid 1005" when there is none). */
const char *command_user_name(uint32_t uid, char *out, size_t size);
const char *command_group_name(uint32_t gid, char *out, size_t size);
/* An account by name, or a number: 0 or -ENOENT. */
int  command_user_id(const char *name, uint32_t *uid, uint32_t *gid);
int  command_group_id(const char *name, uint32_t *gid);

/* A mode as chmod takes it: octal ("644", "1777") or symbolic ("u+x",
 * "go-w", "a=r", "+t", clauses joined by ','), applied to `current`.
 * 0, or -EINVAL for anything else (setuid/setgid: Kovalen has neither). */
int  command_mode_parse(const char *spec, uint32_t current, uint32_t *out);

/* A running program by pid ("12") or by name ("notepad": the first one
 * running with that name). 0 with `out` filled, or the failure said
 * ("no running program called notepad") and an error. */
int  command_find_process(struct command *c, const char *word, struct process_entry *out);

/* Why the kernel refused to act on program `p` (-EPERM from SYS_SCHED,
 * SYS_SIGNAL, SYS_PROCESS_END), said with the rule that decided:
 * another account's, process 1, a service, or not in the foreground. */
void command_process_refused(struct command *c, const struct process_entry *p, int err);

/* -------------------------------------------------------------- JSON -- */

/* Within the object or array open now. `key` is NULL inside an array. */
void json_string(struct command *c, const char *key, const char *value);
/* The first `length` bytes of `value` (a '\0' among them is escaped, not
 * an end): a long line from a log is never cut to fit a buffer. */
void json_string_n(struct command *c, const char *key, const char *value, size_t length);
void json_int(struct command *c, const char *key, int64_t value);
void json_uint(struct command *c, const char *key, uint64_t value);
void json_bool(struct command *c, const char *key, bool value);
void json_null(struct command *c, const char *key);
void json_object(struct command *c, const char *key);   /* opens {        */
void json_array(struct command *c, const char *key);    /* opens [        */
void json_end_object(struct command *c);
void json_end_array(struct command *c);

/* ---------------------------------------------------------- selftest -- */

/* For --selftest: one check; prints "FAIL: what" and counts it. */
#define COMMAND_CHECK(failures, condition, what)                          \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__);       \
            (failures)++;                                                 \
        }                                                                 \
    } while (0)

/*
 * A password, typed at the keyboard: `prompt` is shown, the console reads
 * one line WITHOUT showing it (CONSOLE_LINE_MODE without CONSOLE_ECHO),
 * and the mode before comes back. Into `out` without the line end. 0, or
 * -ENOTTY (input is a pipe or file: a password is typed, never piped),
 * -ECANCELED (Ctrl+D or the window closed), -E2BIG (longer than `size` -
 * 1; what was typed is read and forgotten). The caller wipes `out` with
 * command_wipe when done.
 */
int  command_read_password(const char *prompt, char *out, size_t size);
/* A new password, typed twice (command_read_password). 0, or 1 with the
 * reason written (not the same twice, empty, too long, not typed). */
int  command_read_new_password(struct command *c, char *out, size_t size);
/* A dangerous change confirmed by typing `word` (a partition's name) at
 * the keyboard, shown as typed. false: anything else, a pipe or a file
 * (the reason written: "cancelled; nothing was changed"). */
bool command_confirm(struct command *c, const char *prompt, const char *word);
/* Zero `size` bytes in a way the compiler keeps (passwords). */
void command_wipe(void *p, size_t size);

/*
 * su and sudo: start argv[0] (a program in /bin, or a path) as `account`
 * after its password, typed at the keyboard (root types none), give it
 * the keyboard, wait, and return its exit code. Refusals are written
 * (with what decided) and give 1. Whether this program may ask at all
 * (no agent, in the foreground) is checked before the password prompt.
 */
int  command_run_as(struct command *c, const char *account, const char *const *argv,
                    size_t argc);

/* Runs this very program with `argv` (argv[0] is its name, looked up in
 * /bin) and its standard output and error going to `output` (at most
 * `size` - 1 bytes kept, ended with 0). Returns its exit code, or a
 * negative error when it could not be started. For self-tests: the
 * command checks what a person would see. */
/* Run argv[0] with this program's input and output, the keyboard handed
 * to it while it runs (a selftest runner, say). 0 with its exit code in
 * *exit_code, or a negative error: it could not be started. */
int  command_run_foreground(const char *const *argv, size_t argc, int *exit_code);
int  command_run_capture(const char *const *argv, size_t argc, char *output, size_t size);

/* A fresh folder for a self-test, /tmp/NAME-test-PID (made empty), and
 * its removal with everything in it. 0 or an error. */
int  command_scratch(const char *name, char *out);
void command_scratch_remove(const char *path);

/* Is `needle` in `haystack`? (For self-tests reading output.) */
bool command_contains(const char *haystack, const char *needle);
/* Is `text` one whole JSON value and nothing else (RFC 8259's grammar,
 * strictly: no raw control characters in strings, nesting to 64)? For
 * self-tests checking --json output (audit 16, M4). */
bool command_json_whole(const char *text);     /* json_whole (json_write.h) */

#endif
