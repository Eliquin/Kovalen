/*
 * fuzz_shell_split.c - the rescue console's line splitter (src/shell/
 * split.c: shell_split, shell_split_plain) with random lines (K71: it was
 * reviewed but never fuzzed; kosh's parser, which replaced it everywhere
 * but the rescue console, is fuzz_kosh_parse.c's).
 *
 * The input is the line (cut at the first '\0' and at KOSH_LINE_MAX + 8
 * bytes). It is split three times and every answer is checked:
 *  - with room for KOSH_WORDS_MAX words: on success every word lies inside
 *    the line, in order, without overlapping the next, and *last_plain is
 *    true only for a last word with no quote and no '\' in it; on -1
 *    *last_plain is false;
 *  - with room for fewer words (a count taken from the line's length):
 *    the same count when they fit, -1 when they don't;
 *  - against kosh's parser (user/programs/kosh/parse.c), whose rules the
 *    splitter promises to follow without variables and operators: for a
 *    line without '$', the operators | & ; < >, '#', '~' and line breaks,
 *    both give the same words, or both refuse the line (a line ending in
 *    '\' is left out: a lone one there is kept by the splitter and
 *    refused by kosh, the one difference split.h states).
 * A line with no quote and no '\' must also split exactly at its spaces
 * and tabs.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "parse.h"
#include "shell/split.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static const char *no_variables(const char *name, size_t length, void *context)
{
    (void)name;
    (void)length;
    (void)context;
    return NULL;
}

static struct kosh_script script;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    enum { LINE = KOSH_LINE_MAX + 8 };
    static char original[LINE + 1], line[LINE + 1], again[LINE + 1];
    static const char *words[KOSH_WORDS_MAX], *fewer_words[KOSH_WORDS_MAX];
    if (size > LINE)
        size = LINE;
    memcpy(original, data, size);
    original[size] = '\0';
    size_t length = strlen(original);
    memcpy(line, original, length + 1);
    memcpy(again, original, length + 1);

    bool plain = true;
    int n = shell_split_plain(line, words, KOSH_WORDS_MAX, &plain);
    MUST(n >= -1 && n <= KOSH_WORDS_MAX);
    if (n < 0) {
        MUST(!plain);
    } else {
        if (n == 0)
            MUST(!plain);
        for (int i = 0; i < n; i++) {
            size_t w = strlen(words[i]);
            MUST(words[i] >= line && words[i] + w <= line + length);
            if (i + 1 < n)
                MUST(words[i] + w < words[i + 1]);
        }
        if (n > 0 && plain) {
            /* A plainly typed last word holds no quote and no '\', and is
             * the line's last word exactly as typed. */
            const char *last = words[n - 1];
            size_t w = strlen(last), end = length;
            /* (A lone '\' ending the line stands for itself: split.h.) */
            bool lone = length > 0 && original[length - 1] == '\\' && w > 0 &&
                        last[w - 1] == '\\';
            for (size_t i = 0; i + (lone ? 1 : 0) < w; i++)
                MUST(last[i] != '\'' && last[i] != '"' && last[i] != '\\');
            while (end > 0 && (original[end - 1] == ' ' || original[end - 1] == '\t'))
                end--;
            MUST(end >= w && memcmp(original + end - w, last, w) == 0);
            MUST(end == w || original[end - w - 1] == ' ' || original[end - w - 1] == '\t');
        }
    }

    /* Fewer places: the same answer while the words fit, -1 past that. */
    int room = (int)(length % 9);
    int fewer = shell_split(again, fewer_words, room);
    if (n >= 0 && n <= room)
        MUST(fewer == n);
    else if (n > room)
        MUST(fewer == -1);

    /* No quote and no '\': split exactly at the blanks. */
    if (strpbrk(original, "'\"\\") == NULL) {
        MUST(n >= 0);
        int count = 0;
        size_t i = 0;
        while (i < length) {
            while (i < length && (original[i] == ' ' || original[i] == '\t'))
                i++;
            if (i == length)
                break;
            size_t start = i;
            while (i < length && original[i] != ' ' && original[i] != '\t')
                i++;
            if (count < KOSH_WORDS_MAX) {
                MUST(strlen(words[count]) == i - start);
                MUST(memcmp(words[count], original + start, i - start) == 0);
            }
            count++;
        }
        MUST(count == n || (count > KOSH_WORDS_MAX && n == -1));
    }

    /* The same words as kosh, where kosh's extra syntax is not used. */
    if (length <= KOSH_LINE_MAX && strpbrk(original, "$|&;<>#~\n\r") == NULL &&
        (length == 0 || original[length - 1] != '\\')) {
        struct kosh_parse_error error;
        memcpy(again, original, length + 1);
        int parsed = kosh_parse(again, &script, no_variables, NULL, &error);
        if (n < 0) {
            /* Refused: a quote not closed, or more words than kosh takes. */
            MUST(parsed < 0);
        } else {
            MUST(parsed == 0);
            MUST((int)script.word_count == n);
            for (int i = 0; i < n; i++)
                MUST(strcmp(script.words[i], words[i]) == 0);
        }
    }
    return 0;
}
