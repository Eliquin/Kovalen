/*
 * find_test.c - find's name patterns and command line
 * (user/lib/find_rules.c, K1787) and help's group words
 * (user/include/help_group.h, K1786) on the build machine, with the
 * sanitizers. `make find-host-test`.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "find_rules.h"
#include "help_group.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "find_test.c:%d: CHECK(%s) failed\n", __LINE__, #cond); failures++; } } while (0)

#define MATCH(pattern, name)    CHECK(find_name_matches(pattern, name))
#define NO_MATCH(pattern, name) CHECK(!find_name_matches(pattern, name))

static void patterns(void)
{
    MATCH("abc", "abc");
    NO_MATCH("abc", "abd");
    NO_MATCH("abc", "ab");
    NO_MATCH("ab", "abc");
    MATCH("*", "anything");
    MATCH("*", ".hidden");              /* find: * matches a leading dot */
    MATCH("?x", ".x");
    MATCH("*.txt", "a.txt");
    MATCH("*.txt", ".txt");
    NO_MATCH("*.txt", "a.txt.bak");
    MATCH("*.txt*", "a.txt.bak");
    MATCH("a*b*c", "aXXbYYc");
    MATCH("a*b*c", "abc");
    NO_MATCH("a*b*c", "acb");
    MATCH("***", "");
    MATCH("", "");
    NO_MATCH("", "x");
    NO_MATCH("?", "");
    MATCH("??", "ab");
    NO_MATCH("??", "abc");
    /* Sets. */
    MATCH("[abc]", "b");
    NO_MATCH("[abc]", "d");
    MATCH("[a-c]x", "bx");
    NO_MATCH("[a-c]x", "dx");
    MATCH("[!a-c]", "d");
    MATCH("[^a-c]", "d");
    NO_MATCH("[!a-c]", "a");
    MATCH("[]]", "]");                  /* ']' first is a member */
    MATCH("[!]]", "a");
    NO_MATCH("[!]]", "]");
    MATCH("[a-]", "-");                 /* '-' last is a member */
    MATCH("[\\]]", "]");
    MATCH("x[", "x[");                  /* no closing ']': a plain '[' */
    MATCH("[ab", "[ab");
    NO_MATCH("[ab", "a");
    /* Escapes. */
    MATCH("\\*", "*");
    NO_MATCH("\\*", "a");
    MATCH("a\\?", "a?");
    NO_MATCH("a\\?", "ab");
    MATCH("a\\", "a\\");                /* a trailing backslash is itself */
    /* UTF-8: ? is one character; sets and ranges by code point. */
    MATCH("caf?", "caf\xc3\xa9");
    NO_MATCH("caf?", "caf\xc3\xa9x");
    MATCH("?", "\xf0\x9f\x98\x80");     /* one emoji, four bytes */
    MATCH("[\xc3\xa0-\xc3\xbf]", "\xc3\xa9");
    NO_MATCH("[\xc3\xa0-\xc3\xbf]", "e");
    MATCH("*\xc3\xa9", "caf\xc3\xa9");
    /* Invalid UTF-8: a byte matches only itself (and ? takes it alone). */
    MATCH("?", "\xff");
    MATCH("??", "\xc3\x28");            /* a broken pair is two characters */
    MATCH("\xff", "\xff");
    NO_MATCH("\xfe", "\xff");
    MATCH("*\xff*", "a\xff" "b");
    /* No exponential back-tracking: a hostile pattern ends fast. */
    char name[4097], pattern[2049];
    memset(name, 'a', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    for (size_t i = 0; i + 1 < sizeof pattern; i += 2) {
        pattern[i] = 'a';
        pattern[i + 1] = '*';
    }
    pattern[sizeof pattern - 1] = '\0';
    pattern[sizeof pattern - 2] = 'b';
    clock_t start = clock();
    NO_MATCH(pattern, name);
    double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
    CHECK(seconds < 2.0);
}

static int parse(const char *line, struct find_rules *rules, char *why)
{
    static char copy[1024];
    static char *argv[64];
    snprintf(copy, sizeof copy, "%s", line);
    int argc = 0;
    argv[argc++] = "find";
    for (char *word = strtok(copy, " "); word != NULL && argc < 63; word = strtok(NULL, " "))
        argv[argc++] = word;
    argv[argc] = NULL;
    return find_parse(argc, argv, rules, why, 160);
}

static void command_lines(void)
{
    struct find_rules r;
    char why[160];
    CHECK(parse("", &r, why) == 0);
    CHECK(r.path_count == 1 && strcmp(r.paths[0], ".") == 0);
    CHECK(r.name_count == 0 && r.types == FIND_TYPE_ALL && r.other_types);
    CHECK(r.max_depth == -1 && r.min_depth == 0 && r.newer == NULL);

    CHECK(parse("/a b -name *.txt -type f -maxdepth 3 -mindepth 1 -newer ref", &r, why) == 0);
    CHECK(r.path_count == 2 && strcmp(r.paths[0], "/a") == 0 && strcmp(r.paths[1], "b") == 0);
    CHECK(r.name_count == 1 && strcmp(r.names[0], "*.txt") == 0);
    CHECK(r.types == FIND_TYPE_FILE && !r.other_types);
    CHECK(r.max_depth == 3 && r.min_depth == 1 && strcmp(r.newer, "ref") == 0);

    CHECK(parse("-- x", &r, why) == 0 && r.path_count == 1 && strcmp(r.paths[0], "x") == 0);
    CHECK(parse("-type f,d", &r, why) == 0 && r.types == (FIND_TYPE_FILE | FIND_TYPE_DIR));
    CHECK(parse("-type f -type d", &r, why) == 0 && r.types == 0);   /* both must hold */
    CHECK(parse("-type l", &r, why) == 0 && r.types == FIND_TYPE_LINK);
    CHECK(parse("-name a -name b", &r, why) == 0 && r.name_count == 2);
    CHECK(parse("-maxdepth 0", &r, why) == 0 && r.max_depth == 0);
    CHECK(parse("-maxdepth 1000000", &r, why) == 0 && r.max_depth == 1000000);

    /* Refusals, each with its reason. */
    CHECK(parse("-maxdepth 1000001", &r, why) == -1 && strstr(why, "0 to 1000000") != NULL);
    CHECK(parse("-maxdepth -1", &r, why) == -1 && strstr(why, "-maxdepth needs") != NULL);
    CHECK(parse("-mindepth x", &r, why) == -1 && strstr(why, "not x") != NULL);
    CHECK(parse("-maxdepth 99999999999999999999", &r, why) == -1);
    CHECK(parse("-type x", &r, why) == -1 && strstr(why, "-type takes") != NULL);
    CHECK(parse("-type f,", &r, why) == -1);
    CHECK(parse("-type fd", &r, why) == -1);
    CHECK(parse("-type ,f", &r, why) == -1);
    CHECK(parse("-name", &r, why) == -1 && strstr(why, "needs a value") != NULL);
    CHECK(parse("-newer", &r, why) == -1);
    CHECK(parse("-print", &r, why) == -1 && strstr(why, "no option -print") != NULL);
    CHECK(parse("-exec rm", &r, why) == -1);
    CHECK(parse("-name x late", &r, why) == -1 && strstr(why, "paths come first") != NULL);
    CHECK(parse("-name a -name b -name c -name d -name e -name f -name g -name h", &r,
                why) == 0);
    CHECK(parse("-name a -name b -name c -name d -name e -name f -name g -name h -name i", &r,
                why) == -1 && strstr(why, "at most 8") != NULL);
    char many[512] = "";
    for (int i = 0; i < 33; i++)
        strcat(many, "p ");
    CHECK(parse(many, &r, why) == -1 && strstr(why, "at most 32 paths") != NULL);
    char long_pattern[400] = "-name ";
    memset(long_pattern + 6, 'x', 256);
    long_pattern[262] = '\0';
    CHECK(parse(long_pattern, &r, why) == -1 && strstr(why, "at most 255") != NULL);
    long_pattern[261] = '\0';                          /* 255 bytes: fits */
    CHECK(parse(long_pattern, &r, why) == 0);
    /* An empty word: never a path, never a pattern. */
    char *empty_path[] = { "find", "", NULL };
    CHECK(find_parse(2, empty_path, &r, why, sizeof why) == -1);
    char *empty_name[] = { "find", "-name", "", NULL };
    CHECK(find_parse(3, empty_name, &r, why, sizeof why) == -1);
    /* A reason cut to a small buffer still ends. */
    char tiny[8];
    CHECK(parse("-print", &r, why) == -1);
    char *print[] = { "find", "-print", NULL };
    CHECK(find_parse(2, print, &r, tiny, sizeof tiny) == -1 && strlen(tiny) == 7);
}

static void groups(void)
{
    for (int g = HELP_GROUP_NONE + 1; g < HELP_GROUP_COUNT; g++) {
        const char *name = help_group_name((enum help_group)g);
        CHECK(name != NULL && help_group_about((enum help_group)g) != NULL);
        CHECK(help_group_parse(name) == (enum help_group)g);
    }
    CHECK(help_group_name(HELP_GROUP_NONE) == NULL);
    CHECK(help_group_name(HELP_GROUP_COUNT) == NULL);
    CHECK(help_group_parse("") == HELP_GROUP_NONE);
    CHECK(help_group_parse("file") == HELP_GROUP_NONE);
    CHECK(help_group_parse("filesx") == HELP_GROUP_NONE);
    CHECK(help_group_parse("Files") == HELP_GROUP_NONE);
    CHECK(help_group_parse("files") == HELP_GROUP_FILES);
}

int main(void)
{
    patterns();
    command_lines();
    groups();
    if (failures != 0) {
        fprintf(stderr, "find_test: %d check(s) failed\n", failures);
        return 1;
    }
    printf("find_test: the patterns, the command line and help's groups passed\n");
    return 0;
}
