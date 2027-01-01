/*
 * find_rules.h - what `find` looks for (K1787): its command line read
 * into rules, and the name patterns matched. Plain C with no system
 * calls, so the host checks (tests/host/find_test.c) and the fuzzer
 * (tools/fuzz/find) run the very code the command does.
 *
 *   find [PATH...] [-name PATTERN] [-type f|d|l] [-maxdepth N]
 *        [-mindepth N] [-newer FILE]
 *
 * A POSIX-like subset: the paths come first ("." when none); every test
 * given must hold (they are joined by an implicit "and"); -name and -type
 * may be repeated (each must hold; -type also takes a list, "f,d", any of
 * which may hold). There is no -o, !, ( ), -exec or -delete: find only
 * reads and prints.
 *
 * PATTERNS (-name): `*` any run of characters, `?` one character, `[...]`
 * one character of a set ("[abc]", ranges "[a-z]", "[!...]" or "[^...]"
 * for any other), `\` makes the next character plain. Characters are
 * UTF-8: `?` is one whole character, not a byte. A `[` with no closing
 * `]` is a plain `[`. A leading `.` is matched by `*` and `?` as find
 * does (unlike the shell). Matching takes at most (pattern length x name
 * length) steps - never the exponential back-tracking of a naive matcher
 * - so a hostile pattern can't hang it.
 */
#ifndef USER_FIND_RULES_H
#define USER_FIND_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIND_PATHS_MAX     32       /* PATHs on one command line            */
#define FIND_NAMES_MAX     8        /* -name tests                          */
#define FIND_PATTERN_MAX   256      /* bytes in one pattern                 */
/* The hard cap on how deep the walk goes below a PATH, whatever -maxdepth
 * says: a folder deeper than this is reported (and counted as a failure)
 * instead of entered. Each level holds one open folder while it is read,
 * well inside a program's 128 handles. */
#define FIND_DEPTH_MAX     64
#define FIND_DEPTH_NUMBER_MAX 1000000   /* -maxdepth / -mindepth words     */

#define FIND_TYPE_FILE     (1u << 0)    /* -type f */
#define FIND_TYPE_DIR      (1u << 1)    /* -type d */
#define FIND_TYPE_LINK     (1u << 2)    /* -type l */
#define FIND_TYPE_ALL      (FIND_TYPE_FILE | FIND_TYPE_DIR | FIND_TYPE_LINK)

struct find_rules {
    const char *paths[FIND_PATHS_MAX];  /* as typed; "." when none given   */
    unsigned    path_count;
    const char *names[FIND_NAMES_MAX];  /* -name patterns, every one must match */
    unsigned    name_count;
    unsigned    types;                  /* FIND_TYPE_* allowed (ALL: no -type) */
    bool        other_types;            /* no -type: devices and the rest too */
    int         max_depth;              /* -maxdepth, or -1 for none        */
    int         min_depth;              /* -mindepth, 0 when not given      */
    const char *newer;                  /* -newer FILE, or NULL             */
};

/*
 * Reads find's words (argv[1..argc), argv[0] being the command's name)
 * into `rules`, which keeps pointers into argv. 0, or -1 with the reason
 * in `why` ("-maxdepth needs a number from 0 to 1000000, not x"): an
 * unknown option, a missing or bad value, a path after the tests, too
 * many paths or patterns, a pattern over FIND_PATTERN_MAX bytes.
 * A "--" before the paths is skipped (POSIX: it ends the options).
 */
int  find_parse(int argc, char *const *argv, struct find_rules *rules, char *why, size_t size);

/* Does `name` (one file name, no '/') match `pattern` (above)? */
bool find_name_matches(const char *pattern, const char *name);

#endif
