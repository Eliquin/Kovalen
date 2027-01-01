/*
 * find_rules.c - find's command line and its name patterns
 * (find_rules.h; K1787). No system calls and no C library beyond the
 * freestanding headers: the same file builds into libkovalen, the host
 * checks and the fuzzer.
 */
#include "find_rules.h"

/* --------------------------------------------------------- patterns -- */

/* A value no UTF-8 character has: an invalid byte b is matched as
 * INVALID_BASE + b, so it equals only that same byte. */
#define INVALID_BASE 0x110000u

/* The character at s (never at its end: *s != 0), its length in *n. */
static uint32_t next_char(const unsigned char *s, size_t *n)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        *n = 1;
        return c;
    }
    size_t length = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3
                  : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    /* The continuation bytes are checked one at a time, so a NUL (the
     * end) stops the scan before it could run past the string. */
    for (size_t i = 1; i < length; i++)
        if ((s[i] & 0xC0) != 0x80)
            length = 0;
    if (length >= 3 && ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] >= 0xA0) ||
                        (c == 0xF0 && s[1] < 0x90) || (c == 0xF4 && s[1] >= 0x90)))
        length = 0;                     /* overlong, a surrogate, past U+10FFFF */
    if (length == 0) {
        *n = 1;
        return INVALID_BASE + c;
    }
    uint32_t value = c & (length == 2 ? 0x1F : length == 3 ? 0x0F : 0x07);
    for (size_t i = 1; i < length; i++)
        value = value << 6 | (s[i] & 0x3F);
    *n = length;
    return value;
}

/*
 * Does the set starting at p (just after its '[') hold `ch`? Its length
 * up to and with the closing ']' in *used; false with *used 0 when there
 * is no closing ']' (the '[' is then a plain character).
 */
static bool set_holds(const unsigned char *p, uint32_t ch, size_t *used)
{
    const unsigned char *at = p;
    bool negated = *at == '!' || *at == '^';
    if (negated)
        at++;
    bool found = false, first = true;
    while (*at != '\0' && (first || *at != ']')) {
        first = false;
        size_t n;
        if (*at == '\\' && at[1] != '\0')
            at++;
        uint32_t low = next_char(at, &n);
        at += n;
        uint32_t high = low;
        if (at[0] == '-' && at[1] != '\0' && at[1] != ']') {
            at++;
            if (*at == '\\' && at[1] != '\0')
                at++;
            high = next_char(at, &n);
            at += n;
        }
        if (low <= ch && ch <= high)
            found = true;
    }
    if (*at != ']') {
        *used = 0;
        return false;
    }
    *used = (size_t)(at - p) + 1;
    return found != negated;
}

/*
 * Does the pattern element at p match the character `ch`? Its length in
 * *used. The pattern is never at its end here.
 */
static bool element_matches(const unsigned char *p, uint32_t ch, size_t *used)
{
    size_t n;
    if (*p == '?') {
        *used = 1;
        return true;
    }
    if (*p == '[') {
        size_t set;
        bool holds = set_holds(p + 1, ch, &set);
        if (set != 0) {
            *used = 1 + set;
            return holds;
        }
        *used = 1;                      /* no ']': a plain '[' */
        return ch == '[';
    }
    if (*p == '\\' && p[1] != '\0') {
        uint32_t plain = next_char(p + 1, &n);
        *used = 1 + n;
        return plain == ch;
    }
    uint32_t plain = next_char(p, &n);
    *used = n;
    return plain == ch;
}

bool find_name_matches(const char *pattern, const char *name)
{
    const unsigned char *p = (const unsigned char *)pattern;
    const unsigned char *s = (const unsigned char *)name;
    /* The last '*' seen and where in the name it is trying now: when the
     * rest fails, that star takes one character more and the rest tries
     * again. Only the last star needs remembering (an earlier one can't
     * do better), so the work is at most pattern x name steps. */
    const unsigned char *star_p = NULL, *star_s = NULL;
    while (*s != '\0') {
        if (*p == '*') {
            while (*p == '*')
                p++;
            star_p = p;
            star_s = s;
            continue;
        }
        size_t n, used;
        uint32_t ch = next_char(s, &n);
        if (*p != '\0' && element_matches(p, ch, &used)) {
            p += used;
            s += n;
            continue;
        }
        if (star_p == NULL)
            return false;
        next_char(star_s, &n);          /* the star takes one more character */
        star_s += n;
        s = star_s;
        p = star_p;
    }
    while (*p == '*')
        p++;
    return *p == '\0';
}

/* ---------------------------------------------------- the command line -- */

static bool same(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

/* why = a + b + c, cut to fit. Returns -1 for the caller's return. */
static int say(char *why, size_t size, const char *a, const char *b, const char *c)
{
    size_t at = 0;
    const char *parts[3] = { a, b, c };
    for (int i = 0; i < 3 && size > 0; i++)
        for (const char *q = parts[i]; q != NULL && *q != '\0' && at + 1 < size; q++)
            why[at++] = *q;
    if (size > 0)
        why[at] = '\0';
    return -1;
}

/* A whole number from 0 to FIND_DEPTH_NUMBER_MAX: that, or -1. */
static int depth_number(const char *word)
{
    if (word[0] == '\0')
        return -1;
    long value = 0;
    for (const char *q = word; *q != '\0'; q++) {
        if (*q < '0' || *q > '9')
            return -1;
        value = value * 10 + (*q - '0');
        if (value > FIND_DEPTH_NUMBER_MAX)
            return -1;
    }
    return (int)value;
}

/* -type's letters: "f", "d", "l", or a list "f,d". FIND_TYPE_* or 0. */
static unsigned type_letters(const char *word)
{
    unsigned types = 0;
    const char *q = word;
    for (;;) {
        unsigned one = *q == 'f' ? FIND_TYPE_FILE : *q == 'd' ? FIND_TYPE_DIR
                     : *q == 'l' ? FIND_TYPE_LINK : 0;
        if (one == 0)
            return 0;
        types |= one;
        q++;
        if (*q == '\0')
            return types;
        if (*q != ',')
            return 0;
        q++;
    }
}

int find_parse(int argc, char *const *argv, struct find_rules *rules, char *why, size_t size)
{
    rules->path_count = 0;
    rules->name_count = 0;
    rules->types = FIND_TYPE_ALL;
    rules->other_types = true;
    rules->max_depth = -1;
    rules->min_depth = 0;
    rules->newer = NULL;
    if (size > 0)
        why[0] = '\0';
    int i = 1;
    if (i < argc && same(argv[i], "--"))
        i++;
    /* The paths: every word up to the first that starts with '-'. */
    for (; i < argc && argv[i][0] != '-'; i++) {
        if (argv[i][0] == '\0')
            return say(why, size, "an empty word is no path", NULL, NULL);
        if (rules->path_count == FIND_PATHS_MAX)
            return say(why, size, "at most 32 paths at once", NULL, NULL);
        rules->paths[rules->path_count++] = argv[i];
    }
    for (; i < argc; i++) {
        const char *option = argv[i];
        bool known = same(option, "-name") || same(option, "-type") ||
                     same(option, "-maxdepth") || same(option, "-mindepth") ||
                     same(option, "-newer");
        if (!known) {
            if (option[0] != '-')
                return say(why, size, "the paths come first: ", option,
                           " is after the tests");
            return say(why, size, "no option ", option,
                       " (find takes -name, -type, -maxdepth, -mindepth, -newer)");
        }
        if (i + 1 >= argc)
            return say(why, size, option, " needs a value", NULL);
        const char *value = argv[++i];
        if (same(option, "-name")) {
            if (rules->name_count == FIND_NAMES_MAX)
                return say(why, size, "at most 8 -name tests", NULL, NULL);
            if (length_of(value) >= FIND_PATTERN_MAX)
                return say(why, size, "a -name pattern is at most 255 bytes", NULL, NULL);
            if (value[0] == '\0')
                return say(why, size, "-name needs a pattern (it matched nothing empty)",
                           NULL, NULL);
            rules->names[rules->name_count++] = value;
        } else if (same(option, "-type")) {
            unsigned types = type_letters(value);
            if (types == 0)
                return say(why, size, "-type takes f (file), d (folder) or l (link), "
                           "or a list like f,d - not ", value, NULL);
            rules->types &= types;      /* every -type must hold */
            rules->other_types = false;
        } else if (same(option, "-maxdepth") || same(option, "-mindepth")) {
            int depth = depth_number(value);
            if (depth < 0)
                return say(why, size, option, " needs a number from 0 to 1000000, not ",
                           value);
            if (same(option, "-maxdepth"))
                rules->max_depth = depth;
            else
                rules->min_depth = depth;
        } else {
            if (value[0] == '\0')
                return say(why, size, "-newer needs a file", NULL, NULL);
            rules->newer = value;
        }
    }
    if (rules->path_count == 0)
        rules->paths[rules->path_count++] = ".";
    return 0;
}
