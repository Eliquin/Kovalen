/*
 * fuzz_find.c - find's name patterns and command line
 * (user/lib/find_rules.c, K1787) with hostile input. A pattern comes from
 * the person (or an agent) and a name from any disk, so both are outside
 * data. Checked for every input, besides no crash or sanitizer report:
 *
 *   - a name with every ASCII byte escaped ("\a\b...", the others left
 *     as they are: a backslash before one byte of a UTF-8 character would
 *     split it) as a pattern matches that name and nothing longer;
 *   - if PATTERN matches NAME, then "*" PATTERN matches X NAME and
 *     PATTERN "*" matches NAME X (a star takes any run; unless PATTERN
 *     ends in a backslash, which would make that star plain);
 *   - "*" matches every name, "" only the empty one;
 *   - find_parse on the words (split at newlines) returns 0 or -1, its
 *     reason always ended, its rules within their limits.
 *
 * Input: PATTERN, a NUL byte, NAME (each cut to 1000 bytes); with no NUL
 * the whole input is both. The driver's time limit catches slowness (the
 * matcher is pattern x name steps at most).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "find_rules.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)
#define PART_MAX 1000

static char pattern[PART_MAX + 1], name[PART_MAX + 1];
static char escaped[2 * PART_MAX + 1], bigger[PART_MAX + 8], starred[PART_MAX + 8];

static void words(const uint8_t *data, size_t size)
{
    static char copy[4096];
    static char *argv[64];
    if (size >= sizeof copy)
        size = sizeof copy - 1;
    memcpy(copy, data, size);
    copy[size] = '\0';
    int argc = 0;
    argv[argc++] = "find";
    char *at = copy;
    while (argc < 63) {
        argv[argc++] = at;
        char *line = strchr(at, '\n');
        if (line == NULL)
            break;
        *line = '\0';
        at = line + 1;
    }
    argv[argc] = NULL;
    struct find_rules rules;
    char why[160];
    memset(why, 'x', sizeof why);
    int r = find_parse(argc, argv, &rules, why, sizeof why);
    MUST(r == 0 || r == -1);
    MUST(memchr(why, '\0', sizeof why) != NULL);
    if (r == 0) {
        MUST(rules.path_count >= 1 && rules.path_count <= FIND_PATHS_MAX);
        MUST(rules.name_count <= FIND_NAMES_MAX);
        for (unsigned i = 0; i < rules.name_count; i++)
            MUST(strlen(rules.names[i]) < FIND_PATTERN_MAX);
        MUST(rules.max_depth >= -1 && rules.max_depth <= FIND_DEPTH_NUMBER_MAX);
        MUST(rules.min_depth >= 0 && rules.min_depth <= FIND_DEPTH_NUMBER_MAX);
        MUST((rules.types & ~FIND_TYPE_ALL) == 0);
    } else {
        MUST(why[0] != '\0');
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const uint8_t *nul = memchr(data, 0, size);
    size_t plen = nul != NULL ? (size_t)(nul - data) : size;
    const uint8_t *nstart = nul != NULL ? nul + 1 : data;
    size_t nlen = nul != NULL ? size - plen - 1 : size;
    if (plen > PART_MAX)
        plen = PART_MAX;
    if (nlen > PART_MAX)
        nlen = PART_MAX;
    memcpy(pattern, data, plen);
    pattern[plen] = '\0';
    memcpy(name, nstart, nlen);
    name[strlen(name) < nlen ? strlen(name) : nlen] = '\0';     /* a NUL ends it */
    nlen = strlen(name);

    bool matched = find_name_matches(pattern, name);
    MUST(find_name_matches("*", name));
    MUST(find_name_matches("", name) == (nlen == 0));

    /* Every byte escaped: exactly the name. */
    size_t e = 0;
    for (size_t i = 0; i < nlen; i++) {
        if ((unsigned char)name[i] < 0x80)
            escaped[e++] = '\\';
        escaped[e++] = name[i];
    }
    escaped[e] = '\0';
    MUST(find_name_matches(escaped, name));
    memcpy(bigger, name, nlen);
    memcpy(bigger + nlen, "x", 2);
    MUST(!find_name_matches(escaped, bigger));

    if (matched && plen < PART_MAX) {
        starred[0] = '*';
        memcpy(starred + 1, pattern, plen + 1);
        bigger[0] = 'q';
        memcpy(bigger + 1, name, nlen + 1);
        MUST(find_name_matches(starred, bigger));
        /* (Not after a trailing backslash: it would make the star plain.) */
        if (plen > 0 && pattern[plen - 1] == '\\')
            goto done;
        memcpy(starred, pattern, plen);
        memcpy(starred + plen, "*", 2);
        memcpy(bigger, name, nlen);
        memcpy(bigger + nlen, "\xc3\xa9z", 4);
        MUST(find_name_matches(starred, bigger));
    }
done:
    words(data, size);
    return 0;
}
