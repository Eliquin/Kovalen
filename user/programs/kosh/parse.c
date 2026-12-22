/*
 * parse.c - kosh's command-line parser (the syntax is in parse.h).
 *
 * WHY IT IS SHAPED LIKE THIS
 * The kernel's old shell split a line at spaces inside ring 0 (K12, K71):
 * every program could type into it. kosh parses in user space, as the
 * person who typed, and this file still treats the line as hostile: it
 * is fuzzed, and every limit is refused with a message, never cut short
 * (a silently cut file name could open or overwrite the wrong file).
 *
 * One pass over the line. A small lexer reads either an operator
 * (| || & && ; < > >>) or a word (quotes, escapes and variables expanded
 * straight into script->text); the parser on top groups words into
 * commands, commands into pipelines, and checks the grammar:
 *   - an operator needs a command before it ('| x', 'a && && b'),
 *   - '|', '&&' and '||' need one after it ('a |' at the end),
 *   - a redirection needs a word after it, and a command has at most one
 *     input and one output,
 *   - a command that is only redirections ('> f') is refused: kosh would
 *     have nothing to run (sh would make an empty file; that surprise is
 *     not kept).
 * Nothing is allocated: struct kosh_script holds everything.
 */
#include "parse.h"

/* No libc here: the same file builds into kosh and on the host. */
static size_t text_length(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

static bool is_name_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_name_char(char c)
{
    return is_name_start(c) || (c >= '0' && c <= '9');
}

bool kosh_valid_name(const char *name, size_t length)
{
    if (length == 0 || length > KOSH_NAME_MAX || !is_name_start(name[0]))
        return false;
    for (size_t i = 1; i < length; i++)
        if (!is_name_char(name[i]))
            return false;
    return true;
}

bool kosh_is_assignment(const char *word, size_t *name_length)
{
    size_t n = 0;
    while (word[n] != '\0' && word[n] != '=')
        n++;
    if (word[n] != '=' || !kosh_valid_name(word, n))
        return false;
    if (name_length != NULL)
        *name_length = n;
    return true;
}

/* Characters that end an unquoted word. */
static bool is_blank(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool is_operator_char(char c)
{
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>';
}

struct parser {
    const char              *line;
    size_t                   at;
    struct kosh_script      *s;
    kosh_lookup              lookup;
    void                    *context;
    struct kosh_parse_error *error;
};

static int refuse(struct parser *p, const char *message, size_t offset)
{
    p->error->message = message;
    p->error->offset = offset;
    return -1;
}

/* Append bytes to the word being built in script->text. */
static int put(struct parser *p, const char *bytes, size_t length, size_t offset)
{
    struct kosh_script *s = p->s;
    /* Keep one byte for the word's '\0'. */
    if (length > KOSH_TEXT_MAX - 1 - s->text_used)
        return refuse(p, "the line is too long once its variables are filled in", offset);
    for (size_t i = 0; i < length; i++)
        s->text[s->text_used + i] = bytes[i];
    s->text_used += length;
    return 0;
}

/* After '$' at p->at: a variable. Appends its value; *was_variable says
 * whether it really was one (a lone '$' is just a '$'). */
static int expand_variable(struct parser *p, bool *was_variable)
{
    const char *line = p->line;
    size_t start = p->at;               /* the '$' */
    size_t i = start + 1;
    const char *name;
    size_t length;
    *was_variable = true;
    if (line[i] == '?') {
        name = "?";
        length = 1;
        i++;
    } else if (line[i] == '{') {
        size_t from = i + 1, to = from;
        while (line[to] != '\0' && line[to] != '}')
            to++;
        if (line[to] != '}')
            return refuse(p, "'${' is not closed with '}'", start);
        if (!kosh_valid_name(line + from, to - from) &&
            !(to - from == 1 && line[from] == '?'))
            return refuse(p, "not a variable name inside ${...}", start);
        name = line + from;
        length = to - from;
        i = to + 1;
    } else if (is_name_start(line[i])) {
        size_t from = i;
        while (is_name_char(line[i]))
            i++;
        if (i - from > KOSH_NAME_MAX)
            return refuse(p, "a variable's name is too long", start);
        name = line + from;
        length = i - from;
    } else {
        *was_variable = false;          /* "$" alone, "$5", "$ x": literal */
        p->at = start + 1;
        return put(p, "$", 1, start);
    }
    p->at = i;
    const char *value = p->lookup != NULL ? p->lookup(name, length, p->context) : NULL;
    if (value == NULL)
        return 0;
    return put(p, value, text_length(value), start);
}

/*
 * One word at p->at (not blank, not an operator). Adds it to the script,
 * unless it was only unquoted variables that came out empty.
 */
static int read_word(struct parser *p, const char **out)
{
    struct kosh_script *s = p->s;
    const char *line = p->line;
    size_t word_start = s->text_used;
    size_t start = p->at;
    bool quoted = false;            /* any quotes or escapes: never dropped */
    bool literal = false;           /* anything but unquoted variables      */
    *out = NULL;

    /* ~ or ~/ at the start: the home folder. */
    if (line[p->at] == '~' && (line[p->at + 1] == '\0' || line[p->at + 1] == '/' ||
                               is_blank(line[p->at + 1]) || is_operator_char(line[p->at + 1]))) {
        const char *home = p->lookup != NULL ? p->lookup("HOME", 4, p->context) : NULL;
        if (home == NULL || home[0] == '\0')
            return refuse(p, "'~' needs HOME, and it is not set", start);
        if (put(p, home, text_length(home), start) < 0)
            return -1;
        literal = true;
        p->at++;
    }

    while (line[p->at] != '\0' && !is_blank(line[p->at]) && !is_operator_char(line[p->at])) {
        char c = line[p->at];
        if (c == '\'') {
            size_t open = p->at++;
            while (line[p->at] != '\0' && line[p->at] != '\'')
                p->at++;
            if (line[p->at] != '\'')
                return refuse(p, "the quote ' is not closed", open);
            if (put(p, line + open + 1, p->at - open - 1, open) < 0)
                return -1;
            p->at++;
            quoted = true;
        } else if (c == '"') {
            size_t open = p->at++;
            for (;;) {
                char d = line[p->at];
                if (d == '\0')
                    return refuse(p, "the quote \" is not closed", open);
                if (d == '"')
                    break;
                if (d == '\\' && (line[p->at + 1] == '"' || line[p->at + 1] == '\\' ||
                                  line[p->at + 1] == '$')) {
                    if (put(p, line + p->at + 1, 1, p->at) < 0)
                        return -1;
                    p->at += 2;
                } else if (d == '$') {
                    bool was;
                    if (expand_variable(p, &was) < 0)
                        return -1;
                } else {
                    if (put(p, line + p->at, 1, p->at) < 0)
                        return -1;
                    p->at++;
                }
            }
            p->at++;                    /* the closing quote */
            quoted = true;
        } else if (c == '\\') {
            if (line[p->at + 1] == '\0')
                return refuse(p, "a '\\' at the end of the line escapes nothing", p->at);
            if (put(p, line + p->at + 1, 1, p->at) < 0)
                return -1;
            p->at += 2;
            quoted = true;
        } else if (c == '$') {
            bool was;
            if (expand_variable(p, &was) < 0)
                return -1;
            if (!was)
                literal = true;
        } else {
            if (put(p, &line[p->at], 1, p->at) < 0)
                return -1;
            p->at++;
            literal = true;
        }
    }

    if (!quoted && !literal && s->text_used == word_start)
        return 0;                       /* only empty variables: no word */
    if (put(p, "", 1, start) < 0)       /* the '\0' (room was kept)      */
        return -1;
    *out = &s->text[word_start];
    return 0;
}

/* Was the word starting at `start` NAME=... with the name unquoted? */
static bool written_as_assignment(const char *line, size_t start)
{
    size_t i = start;
    while (is_name_char(line[i]))
        i++;
    return line[i] == '=' && kosh_valid_name(line + start, i - start);
}

enum token {
    T_END, T_WORD, T_PIPE, T_OR, T_AND, T_BACKGROUND, T_THEN, T_IN, T_OUT, T_APPEND,
};

static void skip_blanks_and_comment(struct parser *p)
{
    while (is_blank(p->line[p->at]))
        p->at++;
    if (p->line[p->at] == '#') {
        while (p->line[p->at] != '\0')
            p->at++;
    }
}

static enum token read_operator(struct parser *p)
{
    const char *l = p->line + p->at;
    switch (l[0]) {
    case '\0': return T_END;
    case '|':  if (l[1] == '|') { p->at += 2; return T_OR; }  p->at++; return T_PIPE;
    case '&':  if (l[1] == '&') { p->at += 2; return T_AND; } p->at++; return T_BACKGROUND;
    case ';':  p->at++; return T_THEN;
    case '<':  p->at++; return T_IN;
    case '>':  if (l[1] == '>') { p->at += 2; return T_APPEND; } p->at++; return T_OUT;
    default:   return T_WORD;
    }
}

/* Start a new, empty command (in the current pipeline). */
static int new_command(struct parser *p, size_t offset)
{
    struct kosh_script *s = p->s;
    if (s->command_count == KOSH_COMMANDS_MAX)
        return refuse(p, "too many commands on one line", offset);
    struct kosh_command *c = &s->commands[s->command_count++];
    c->first_word = s->word_count;
    c->word_count = 0;
    c->input = NULL;
    c->output = NULL;
    c->append = false;
    c->assignments = false;
    s->pipelines[s->pipeline_count - 1].command_count++;
    return 0;
}

static int new_pipeline(struct parser *p, size_t offset)
{
    struct kosh_script *s = p->s;
    if (s->pipeline_count == KOSH_PIPELINES_MAX)
        return refuse(p, "too many commands on one line", offset);
    struct kosh_pipeline *pl = &s->pipelines[s->pipeline_count++];
    pl->first_command = s->command_count;
    pl->command_count = 0;
    pl->background = false;
    pl->next = KOSH_THEN;
    return new_command(p, offset);
}

/* The command being filled must have something to run. */
static bool command_has_words(const struct kosh_script *s)
{
    return s->commands[s->command_count - 1].word_count > 0;
}

static bool command_is_empty(const struct kosh_script *s)
{
    const struct kosh_command *c = &s->commands[s->command_count - 1];
    return c->word_count == 0 && c->input == NULL && c->output == NULL;
}

int kosh_parse(const char *line, struct kosh_script *script, kosh_lookup lookup,
               void *context, struct kosh_parse_error *error)
{
    struct kosh_parse_error ignored;
    struct parser p = {
        .line = line, .at = 0, .s = script, .lookup = lookup, .context = context,
        .error = error != NULL ? error : &ignored,
    };
    script->word_count = 0;
    script->command_count = 0;
    script->pipeline_count = 0;
    script->text_used = 0;
    p.error->message = NULL;
    p.error->offset = 0;

    /* Look for the end within the limit first: a line without its '\0'
     * in KOSH_LINE_MAX bytes is refused before anything reads past it. */
    size_t length = 0;
    while (length <= KOSH_LINE_MAX && line[length] != '\0')
        length++;
    if (length > KOSH_LINE_MAX)
        return refuse(&p, "the line is too long", KOSH_LINE_MAX);

    /* Is there anything at all? */
    skip_blanks_and_comment(&p);
    if (line[p.at] == '\0')
        return 0;
    if (new_pipeline(&p, p.at) < 0)
        return -1;

    /* `want_command`: an operator just asked for a command after it
     * (| && ||), so the end of the line or another operator is wrong. */
    bool want_command = false;
    for (;;) {
        skip_blanks_and_comment(&p);
        size_t here = p.at;
        enum token t = read_operator(&p);
        struct kosh_script *s = script;
        struct kosh_command *c = &s->commands[s->command_count - 1];

        if (t == T_WORD) {
            bool assignment = written_as_assignment(line, here);
            const char *word;
            if (read_word(&p, &word) < 0)
                return -1;
            if (word == NULL)
                continue;               /* an empty variable: no word */
            if (s->word_count == KOSH_WORDS_MAX)
                return refuse(&p, "too many words on one line", here);
            /* The words of one command must be together: they are, since
             * a command's words are added before the next one starts. */
            s->words[s->word_count++] = word;
            c->assignments = (c->word_count == 0 || c->assignments) && assignment;
            c->word_count++;
            want_command = false;
            continue;
        }

        if (t == T_IN || t == T_OUT || t == T_APPEND) {
            skip_blanks_and_comment(&p);
            size_t target_at = p.at;
            if (read_operator(&p) != T_WORD)
                return refuse(&p, t == T_IN ? "'<' needs a file name after it"
                                            : "'>' needs a file name after it", here);
            const char *word;
            if (read_word(&p, &word) < 0)
                return -1;
            if (word == NULL || word[0] == '\0')
                return refuse(&p, "the file name after a redirection is empty", target_at);
            if (t == T_IN) {
                if (s->command_count - 1 != s->pipelines[s->pipeline_count - 1].first_command)
                    return refuse(&p, "a command's input can't come both from '|' and a file",
                                  here);
                if (c->input != NULL)
                    return refuse(&p, "a command can read only one file with '<'", here);
                c->input = word;
            } else {
                if (c->output != NULL)
                    return refuse(&p, "a command can write only one file with '>' or '>>'", here);
                c->output = word;
                c->append = t == T_APPEND;
            }
            want_command = false;
            continue;
        }

        /* An operator that ends a command, or the end of the line. */
        if (t == T_END) {
            if (want_command)
                return refuse(&p, "the line ends where a command should follow", here);
            if (!command_is_empty(s) && !command_has_words(s))
                return refuse(&p, "a redirection needs a command to run", here);
            if (command_is_empty(s)) {
                /* "a ;" or "a &": the last pipeline was already closed. */
                s->command_count--;
                s->pipelines[s->pipeline_count - 1].command_count--;
                if (s->pipelines[s->pipeline_count - 1].command_count == 0)
                    s->pipeline_count--;
            }
            return 0;
        }

        if (!command_has_words(s)) {
            if (command_is_empty(s))
                return refuse(&p, t == T_PIPE ? "'|' needs a command before it"
                                              : "this needs a command before it", here);
            return refuse(&p, "a redirection needs a command to run", here);
        }
        struct kosh_pipeline *pl = &s->pipelines[s->pipeline_count - 1];
        if (t == T_PIPE) {
            if (c->output != NULL)
                return refuse(&p, "a command's output can't go both to a file and into '|'", here);
            if (new_command(&p, here) < 0)
                return -1;
            want_command = true;
            continue;
        }
        if (t == T_BACKGROUND)
            pl->background = true;
        pl->next = t == T_AND ? KOSH_AND : t == T_OR ? KOSH_OR : KOSH_THEN;
        /* After ';' or '&' the line may end; after && or || it may not. */
        skip_blanks_and_comment(&p);
        if (line[p.at] == '\0') {
            if (t == T_AND || t == T_OR)
                return refuse(&p, "the line ends where a command should follow", here);
            return 0;
        }
        if (new_pipeline(&p, p.at) < 0)
            return -1;
        want_command = t == T_AND || t == T_OR;
        /* "a ; ; b" or "a & ; b": a separator right after another one. */
        if (is_operator_char(line[p.at]) && line[p.at] != '<' && line[p.at] != '>')
            return refuse(&p, "this needs a command before it", p.at);
    }
}
