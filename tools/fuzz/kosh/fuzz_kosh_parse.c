/*
 * fuzz_kosh_parse.c - kosh's command-line parser (user/programs/kosh/
 * parse.c) with random lines (the rescue console's own splitter, which
 * K71 said was never fuzzed, is fuzz_shell_split.c's). The input is the line, cut at KOSH_LINE_MAX + 8 so
 * both sides of the length limit are reached. A line is refused with a
 * message, or gives a script whose every part is checked here: words lie
 * inside script.text and end there, every command has a word, commands
 * and pipelines are contiguous and counted right.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "parse.h"

static const char *lookup(const char *name, size_t length, void *context)
{
    (void)context;
    if (length == 4 && memcmp(name, "HOME", 4) == 0)
        return "/home/fuzz";
    if (length == 1 && name[0] == 'L')
        return "a rather long value with spaces in it, used to fill the text quickly....";
    if (length == 1 && name[0] == 'E')
        return "";
    return length == 1 && name[0] == '?' ? "0" : NULL;
}

static struct kosh_script script;

#define MUST(c) do { if (!(c)) abort(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char line[KOSH_LINE_MAX + 9];
    if (size > sizeof line - 1)
        size = sizeof line - 1;
    memcpy(line, data, size);
    line[size] = '\0';
    struct kosh_parse_error error;
    if (kosh_parse(line, &script, lookup, NULL, &error) < 0) {
        MUST(error.message != NULL && error.message[0] != '\0');
        MUST(error.offset <= KOSH_LINE_MAX);
        return 0;
    }
    MUST(strlen(line) <= KOSH_LINE_MAX);
    MUST(script.text_used <= KOSH_TEXT_MAX);
    MUST(script.word_count <= KOSH_WORDS_MAX);
    MUST(script.command_count <= KOSH_COMMANDS_MAX);
    MUST(script.pipeline_count <= KOSH_PIPELINES_MAX);
    for (unsigned w = 0; w < script.word_count; w++) {
        const char *word = script.words[w];
        MUST(word >= script.text && word < script.text + script.text_used);
        MUST(memchr(word, '\0', (size_t)(script.text + script.text_used - word)) != NULL);
    }
    unsigned next_command = 0, next_word = 0;
    for (unsigned i = 0; i < script.pipeline_count; i++) {
        const struct kosh_pipeline *pl = &script.pipelines[i];
        MUST(pl->first_command == next_command && pl->command_count >= 1);
        for (unsigned j = 0; j < pl->command_count; j++) {
            const struct kosh_command *c = &script.commands[pl->first_command + j];
            MUST(c->word_count >= 1 && c->first_word == next_word);
            next_word += c->word_count;
            if (j > 0)
                MUST(c->input == NULL);
            if (j + 1 < pl->command_count)
                MUST(c->output == NULL);
            if (c->input != NULL)
                MUST(c->input[0] != '\0');
            if (c->output != NULL)
                MUST(c->output[0] != '\0');
            if (c->assignments)
                for (unsigned k = 0; k < c->word_count; k++)
                    MUST(kosh_is_assignment(kosh_argv(&script, c)[k], NULL));
        }
        next_command += pl->command_count;
    }
    MUST(next_command == script.command_count && next_word == script.word_count);
    return 0;
}
