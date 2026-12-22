/*
 * kosh_test.c - kosh's parser (user/programs/kosh/parse.c) on the build
 * machine, with the sanitizers: every part of the syntax in parse.h, each
 * refusal, and each limit at its edge. `make kosh-host-test`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "parse.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "kosh_test.c:%d: CHECK(%s) failed\n", __LINE__, #cond); failures++; } } while (0)

static struct kosh_script script;

static const char *lookup(const char *name, size_t length, void *context)
{
    (void)context;
    struct { const char *name, *value; } vars[] = {
        { "HOME", "/home/alice" }, { "X", "one two" }, { "EMPTY", "" }, { "?", "3" },
        { "LONG", "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789" },
    };
    for (size_t i = 0; i < sizeof vars / sizeof vars[0]; i++)
        if (strlen(vars[i].name) == length && memcmp(vars[i].name, name, length) == 0)
            return vars[i].value;
    return NULL;
}

/* Parse; the words of all commands joined by '|' between commands and
 * ' ' between words, with "<f" ">f" ">>f" and pipeline marks. */
static int parse(const char *line, char *out, size_t size, const char **message)
{
    struct kosh_parse_error error;
    int r = kosh_parse(line, &script, lookup, NULL, &error);
    *message = error.message;
    out[0] = '\0';
    if (r < 0)
        return r;
    for (unsigned i = 0; i < script.pipeline_count; i++) {
        const struct kosh_pipeline *pl = &script.pipelines[i];
        for (unsigned j = 0; j < pl->command_count; j++) {
            const struct kosh_command *c = &script.commands[pl->first_command + j];
            if (j > 0)
                strncat(out, " | ", size - strlen(out) - 1);
            for (unsigned k = 0; k < c->word_count; k++) {
                if (k > 0)
                    strncat(out, " ", size - strlen(out) - 1);
                strncat(out, "[", size - strlen(out) - 1);
                strncat(out, kosh_argv(&script, c)[k], size - strlen(out) - 1);
                strncat(out, "]", size - strlen(out) - 1);
            }
            if (c->input) { strncat(out, " <", size - strlen(out) - 1); strncat(out, c->input, size - strlen(out) - 1); }
            if (c->output) { strncat(out, c->append ? " >>" : " >", size - strlen(out) - 1); strncat(out, c->output, size - strlen(out) - 1); }
            if (c->assignments) strncat(out, " =", size - strlen(out) - 1);
        }
        if (pl->background) strncat(out, " &", size - strlen(out) - 1);
        if (i + 1 < script.pipeline_count)
            strncat(out, pl->next == KOSH_AND ? " && " : pl->next == KOSH_OR ? " || " : " ; ",
                    size - strlen(out) - 1);
    }
    return 0;
}

static void ok(const char *line, const char *expected)
{
    char out[4096];
    const char *message;
    if (parse(line, out, sizeof out, &message) != 0) {
        fprintf(stderr, "refused '%s': %s\n", line, message);
        failures++;
    } else if (strcmp(out, expected) != 0) {
        fprintf(stderr, "'%s' gave '%s', expected '%s'\n", line, out, expected);
        failures++;
    }
}

static void refused(const char *line, const char *part_of_message)
{
    char out[4096];
    const char *message;
    if (parse(line, out, sizeof out, &message) == 0) {
        fprintf(stderr, "accepted '%s' as '%s'\n", line, out);
        failures++;
    } else if (message == NULL || strstr(message, part_of_message) == NULL) {
        fprintf(stderr, "'%s' refused with '%s', expected '%s'\n", line,
                message ? message : "(none)", part_of_message);
        failures++;
    }
}

int main(void)
{
    /* Words, blanks, comments. */
    ok("", "");
    ok("   \t ", "");
    ok("# only a comment", "");
    ok("ls", "[ls]");
    ok("  ls   -l  /disk  ", "[ls] [-l] [/disk]");
    ok("echo a#b # comment", "[echo] [a#b]");
    /* Quotes and escapes. */
    ok("echo 'a b' \"c d\"", "[echo] [a b] [c d]");
    ok("echo 'it''s'", "[echo] [its]");
    ok("echo \"say \\\"hi\\\" \\\\ \\$X\"", "[echo] [say \"hi\" \\ $X]");
    ok("echo \"a\\nb\"", "[echo] [a\\nb]");
    ok("echo a\\ b \\|", "[echo] [a b] [|]");
    ok("echo '' \"\"", "[echo] [] []");
    ok("echo '$X'", "[echo] [$X]");
    /* Variables: not split, empty ones vanish unless quoted. */
    ok("echo $X", "[echo] [one two]");
    ok("echo \"$X\"x", "[echo] [one twox]");
    ok("echo ${X}y $?", "[echo] [one twoy] [3]");
    ok("echo $EMPTY end", "[echo] [end]");
    ok("echo $NOPE \"$NOPE\"", "[echo] []");
    ok("echo $ $5 a$", "[echo] [$] [$5] [a$]");
    /* Home. */
    ok("cd ~", "[cd] [/home/alice]");
    ok("cd ~/docs a~b", "[cd] [/home/alice/docs] [a~b]");
    ok("echo ~x", "[echo] [~x]");
    /* Assignments. */
    ok("A=1 B=two", "[A=1] [B=two] =");
    ok("A=\"x y\"", "[A=x y] =");
    ok("\"A\"=1", "[A=1]");
    ok("A=1 ls", "[A=1] [ls]");
    ok("1A=x", "[1A=x]");
    /* Pipes, redirections, separators. */
    ok("a | b | c", "[a] | [b] | [c]");
    ok("a<in >out", "[a] <in >out");
    ok("a >> log", "[a] >>log");
    ok("a < in | b > out", "[a] <in | [b] >out");
    ok("a && b || c ; d", "[a] && [b] || [c] ; [d]");
    ok("a & b &", "[a] & ; [b] &");
    ok("a;", "[a]");
    ok("a ; # c", "[a]");
    ok("a&&b", "[a] && [b]");
    /* Refusals. */
    refused("echo 'abc", "quote ' is not closed");
    refused("echo \"abc", "quote \" is not closed");
    refused("echo ${X", "not closed");
    refused("echo ${1x}", "not a variable name");
    refused("echo \\", "escapes nothing");
    refused("| a", "before it");
    refused("a |", "should follow");
    refused("a | | b", "before it");
    refused("a &&", "should follow");
    refused("a || ;", "before it");
    refused("a ; ; b", "before it");
    refused("&& a", "before it");
    refused("; a", "before it");
    refused("a >", "file name");
    refused("a > | b", "file name");
    refused("a > $EMPTY", "file name");
    refused("a > ''", "empty");
    refused("a < x < y", "only one file");
    refused("a > x >> y", "only one file");
    refused("> f", "needs a command");
    refused("> f ; a", "needs a command");
    refused("a > f | b", "both to a file");
    refused("a | b < f", "both from '|'");
    {
        /* Without HOME, '~' is refused; without a lookup every variable
         * is empty. */
        struct kosh_parse_error e;
        CHECK(kosh_parse("cd ~", &script, NULL, NULL, &e) < 0 && strstr(e.message, "HOME"));
        CHECK(kosh_parse("echo $X", &script, NULL, NULL, &e) == 0 && script.word_count == 1);
        CHECK(kosh_parse("a 'x", &script, NULL, NULL, NULL) < 0);
    }

    /* Limits, at their edges. */
    {
        static char line[KOSH_LINE_MAX + 2];
        memset(line, 'a', KOSH_LINE_MAX);
        line[KOSH_LINE_MAX] = '\0';
        char out[4096]; const char *m;
        CHECK(parse(line, out, sizeof out, &m) == 0);
        line[KOSH_LINE_MAX] = 'a';
        line[KOSH_LINE_MAX + 1] = '\0';
        refused(line, "too long");
    }
    {
        /* KOSH_WORDS_MAX words fit, one more doesn't. */
        static char line[KOSH_LINE_MAX + 1];
        size_t n = 0;
        for (int i = 0; i < KOSH_WORDS_MAX; i++) { line[n++] = 'w'; line[n++] = ' '; }
        line[n] = '\0';
        char out[8192]; const char *m;
        CHECK(n <= KOSH_LINE_MAX && parse(line, out, sizeof out, &m) == 0);
        CHECK(script.word_count == KOSH_WORDS_MAX);
        line[n++] = 'w';
        line[n] = '\0';
        refused(line, "too many words");
    }
    {
        /* KOSH_COMMANDS_MAX commands. */
        static char line[KOSH_LINE_MAX + 1];
        size_t n = 0;
        for (int i = 0; i < KOSH_COMMANDS_MAX; i++) {
            if (i) { line[n++] = '|'; }
            line[n++] = 'c';
        }
        line[n] = '\0';
        char out[8192]; const char *m;
        CHECK(parse(line, out, sizeof out, &m) == 0);
        CHECK(script.command_count == KOSH_COMMANDS_MAX);
        line[n++] = ';';
        line[n++] = 'c';
        line[n] = '\0';
        refused(line, "too many commands");
    }
    {
        /* Expansion past KOSH_TEXT_MAX: a long value used many times. */
        static char line[KOSH_LINE_MAX + 1];
        size_t n = 0;
        while (n + 5 < KOSH_LINE_MAX) { memcpy(line + n, "$LONG", 5); n += 5; }
        line[n] = '\0';
        refused(line, "too long once");
    }
    /* kosh_is_assignment / kosh_valid_name. */
    size_t nl = 0;
    CHECK(kosh_is_assignment("PATH=/bin", &nl) && nl == 4);
    CHECK(kosh_is_assignment("_=", &nl) && nl == 1);
    CHECK(!kosh_is_assignment("=x", NULL));
    CHECK(!kosh_is_assignment("a-b=x", NULL));
    CHECK(!kosh_is_assignment("ls", NULL));
    CHECK(kosh_valid_name("a1_", 3));
    CHECK(!kosh_valid_name("", 0));
    {
        char longname[KOSH_NAME_MAX + 2];
        memset(longname, 'n', sizeof longname);
        CHECK(kosh_valid_name(longname, KOSH_NAME_MAX));
        CHECK(!kosh_valid_name(longname, KOSH_NAME_MAX + 1));
    }

    if (failures) {
        fprintf(stderr, "kosh parser: %d failures\n", failures);
        return 1;
    }
    printf("kosh parser: all checks passed\n");
    return 0;
}
