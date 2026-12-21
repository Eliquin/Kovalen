/*
 * parse.h - kosh's command-line parser: one typed line into the commands
 * to run. See parse.c. Pure code (no system calls, no allocation), so the
 * host test (tests/host/kosh_test.c) and the fuzzer
 * (tools/fuzz/kosh/fuzz_kosh_parse.c) run exactly what kosh runs.
 *
 * THE SYNTAX (small on purpose: owner, 21 December 2026; PLAN.md G8d)
 *
 *     line      := pipeline { sep pipeline } [ ';' | '&' ]
 *     sep       := ';'  (then)   '&'  (the one before in the background)
 *                  '&&' (only if it succeeded)  '||' (only if it failed)
 *     pipeline  := command { '|' command }
 *     command   := { word | '<' word | '>' word | '>>' word }
 *
 *   'text'      exactly as written
 *   "text"      $NAME is replaced inside; \" \\ \$ stand for themselves
 *   \c          outside quotes: the character c itself
 *   $NAME ${NAME}  the variable's value (letters, digits, '_'); $? the
 *               last exit code. NOT split into words afterwards: a value
 *               with spaces stays one word (no Unix word-splitting
 *               surprises). A word made only of unquoted variables that
 *               are empty disappears, as in sh ("" keeps an empty word).
 *   ~ ~/x       the home folder ($HOME), at the start of a word only
 *   # ...       a comment, where a word would start
 *   NAME=value  a word of that form, unquoted before the '=', is an
 *               ASSIGNMENT (kosh sets the variable when a command is
 *               only assignments)
 *
 * There are no loops, functions, globbing (* is an ordinary character)
 * or here-documents: scripts are written in Lua.
 *
 * LIMITS: every one is checked and refused with a message (never cut).
 */
#ifndef KOSH_PARSE_H
#define KOSH_PARSE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define KOSH_LINE_MAX       1024    /* bytes of one typed line              */
#define KOSH_TEXT_MAX       8192    /* bytes of all words after expansion   */
#define KOSH_WORDS_MAX      256     /* words in the whole line              */
#define KOSH_COMMANDS_MAX   32      /* commands in the whole line           */
#define KOSH_PIPELINES_MAX  32      /* pipelines in the whole line          */
#define KOSH_NAME_MAX       64      /* bytes of a variable's name           */

enum kosh_join {
    KOSH_THEN,          /* ';', '&' or the end: run the next one anyway    */
    KOSH_AND,           /* '&&': the next one only if this one succeeded   */
    KOSH_OR,            /* '||': the next one only if this one failed      */
};

struct kosh_command {
    uint16_t    first_word;     /* index into kosh_script.words            */
    uint16_t    word_count;
    const char *input;          /* '<' file, or NULL                       */
    const char *output;         /* '>' or '>>' file, or NULL               */
    bool        append;         /* '>>'                                    */
    bool        assignments;    /* every word is NAME=value (word_count>0) */
};

struct kosh_pipeline {
    uint16_t       first_command;
    uint16_t       command_count;   /* at least 1                          */
    bool           background;      /* ended with '&'                      */
    enum kosh_join next;            /* how the next pipeline follows it    */
};

struct kosh_script {
    const char          *words[KOSH_WORDS_MAX];
    struct kosh_command  commands[KOSH_COMMANDS_MAX];
    struct kosh_pipeline pipelines[KOSH_PIPELINES_MAX];
    uint16_t             word_count, command_count, pipeline_count;
    size_t               text_used;
    char                 text[KOSH_TEXT_MAX];   /* the words, '\0'-ended   */
};

/* A variable's value: NULL if it has none. `name` is not '\0'-ended
 * (name_length bytes); "?" asks for the last exit code, "HOME" for ~. */
typedef const char *(*kosh_lookup)(const char *name, size_t name_length, void *context);

struct kosh_parse_error {
    const char *message;        /* plain words: "the quote ' is not closed" */
    size_t      offset;         /* byte in the line where it was found      */
};

/* Parse `line` (at most KOSH_LINE_MAX bytes before its '\0') into
 * `script`. 0 on success (an empty line or a comment gives 0 pipelines);
 * -1 with `error` filled when the line is refused. `lookup` may be NULL
 * (every variable is then empty). */
int kosh_parse(const char *line, struct kosh_script *script, kosh_lookup lookup,
               void *context, struct kosh_parse_error *error);

/* The words of a command, as argv (not '\0'-pointer-ended). */
static inline const char *const *kosh_argv(const struct kosh_script *s,
                                           const struct kosh_command *c)
{
    return &s->words[c->first_word];
}

/* Is `word` NAME=value with a valid name? (name_length: bytes before '='.) */
bool kosh_is_assignment(const char *word, size_t *name_length);

/* Is `name` (length bytes) a valid variable name: a letter or '_', then
 * letters, digits and '_', at most KOSH_NAME_MAX bytes? */
bool kosh_valid_name(const char *name, size_t length);

#endif
