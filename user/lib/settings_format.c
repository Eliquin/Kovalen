/*
 * settings_format.c - reading and writing the settings file format.
 *
 * The format is described in settings.h. This file turns text into a
 * `struct doc` (a list of lines) and back, without system calls, so it can
 * be tested on the build machine (see settings_internal.h).
 *
 * Every function here is written to survive any input: overlong lines,
 * missing quotes, numbers too big for 64 bits, binary junk. Bad lines
 * become LINE_OTHER - reported, kept verbatim, otherwise ignored. Running
 * out of memory is reported as -ENOMEM and leaves what the caller passed
 * in unchanged (or, for settings_doc_parse, empty) - never half-made.
 */
#include "settings_internal.h"

/* --------------------------------------------------------------- text -- */

static bool is_blank(char c)
{
    return c == ' ' || c == '\t';
}

static bool is_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '.';
}

bool settings_name_valid(const char *name, bool empty_ok)
{
    if (name == NULL)
        return empty_ok;
    size_t n = 0;
    for (; name[n] != '\0'; n++)
        if (n >= SETTINGS_NAME_MAX || !is_name_char(name[n]))
            return false;
    return n > 0 || empty_ok;
}

/* A malloc'd copy of text[0..length). */
static char *copy_of(const char *text, size_t length)
{
    char *out = malloc(length + 1);
    if (out != NULL) {
        memcpy(out, text, length);
        out[length] = '\0';
    }
    return out;
}

/* A string that grows; once an allocation failed it stays failed, so the
 * callers can append without checking each step. */
struct buffer {
    char  *data;
    size_t length;
    size_t capacity;
    bool   failed;
};

static void put_bytes(struct buffer *b, const char *text, size_t length)
{
    if (b->failed)
        return;
    if (b->length + length + 1 > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 64;
        while (capacity < b->length + length + 1)
            capacity *= 2;
        char *data = realloc(b->data, capacity);
        if (data == NULL) {
            b->failed = true;
            return;
        }
        b->data = data;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, text, length);
    b->length += length;
    b->data[b->length] = '\0';
}

static void put_text(struct buffer *b, const char *text)
{
    put_bytes(b, text, strlen(text));
}

static void put_char(struct buffer *b, char c)
{
    put_bytes(b, &c, 1);
}

/* The buffer's text, or NULL (and freed) if anything failed. */
static char *finish(struct buffer *b)
{
    if (b->failed) {
        free(b->data);
        return NULL;
    }
    if (b->data == NULL)
        return copy_of("", 0);
    return b->data;
}

/* ------------------------------------------------------------- values -- */

void settings_value_free(struct value *v)
{
    if (v == NULL)
        return;
    free(v->text);
    for (size_t i = 0; i < v->count; i++)
        settings_value_free(&v->items[i]);
    free(v->items);
    free(v->display);
    free(v->item_texts);
    memset(v, 0, sizeof *v);
}

int settings_value_copy(struct value *dst, const struct value *src)
{
    memset(dst, 0, sizeof *dst);
    dst->type = src->type;
    dst->number = src->number;
    if (src->text != NULL && (dst->text = copy_of(src->text, strlen(src->text))) == NULL)
        return -ENOMEM;
    if (src->count > 0) {
        dst->items = calloc(src->count, sizeof *dst->items);
        if (dst->items == NULL) {
            settings_value_free(dst);
            return -ENOMEM;
        }
        for (size_t i = 0; i < src->count; i++) {
            if (settings_value_copy(&dst->items[i], &src->items[i]) < 0) {
                dst->count = i;
                settings_value_free(dst);
                return -ENOMEM;
            }
        }
        dst->count = src->count;
    }
    return 0;
}

/*
 * A whole token as an integer: [+-] then decimal digits, or 0x and hex
 * digits. Returns 1 (a number), 0 (not a number: it is text) or -1 (a
 * number, but too big for 64 bits).
 */
static int parse_number(const char *p, size_t length, int64_t *out)
{
    size_t i = 0;
    bool negative = false;
    if (i < length && (p[i] == '+' || p[i] == '-'))
        negative = p[i++] == '-';
    unsigned base = 10;
    if (i + 1 < length && p[i] == '0' && (p[i + 1] == 'x' || p[i + 1] == 'X')) {
        base = 16;
        i += 2;
    }
    if (i == length)
        return 0;
    uint64_t magnitude = 0;
    bool overflow = false;
    for (; i < length; i++) {
        char c = p[i];
        unsigned digit;
        if (c >= '0' && c <= '9')
            digit = (unsigned)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f')
            digit = (unsigned)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F')
            digit = (unsigned)(c - 'A' + 10);
        else
            return 0;
        if (magnitude > (UINT64_MAX - digit) / base)
            overflow = true;
        else
            magnitude = magnitude * base + digit;
    }
    /* INT64_MIN's magnitude is one more than INT64_MAX's. */
    uint64_t limit = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    if (overflow || magnitude > limit)
        return -1;
    *out = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
    return 1;
}

/* true/false, yes/no, on/off - any letter case. 1, 0, -1 (not a word). */
static int parse_bool_word(const char *p, size_t length)
{
    static const struct { const char *word; int value; } words[] = {
        { "true", 1 }, { "false", 0 }, { "yes", 1 }, { "no", 0 }, { "on", 1 }, { "off", 0 },
    };
    for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
        const char *word = words[w].word;
        if (strlen(word) != length)
            continue;
        bool same = true;
        for (size_t i = 0; i < length && same; i++) {
            char c = p[i];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            same = c == word[i];
        }
        if (same)
            return words[w].value;
    }
    return -1;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* A quoted string starting at *p (on the '"'). Advances *p past it. */
static int parse_string(const char **p, const char *end, struct value *out,
                        const char **error)
{
    struct buffer b = { 0 };
    const char *s = *p + 1;
    for (;;) {
        if (s >= end) {
            free(b.data);
            *error = "the string has no closing '\"'";
            return -EINVAL;
        }
        char c = *s++;
        if (c == '"')
            break;
        if (c != '\\') {
            put_char(&b, c);
            continue;
        }
        if (s >= end) {
            free(b.data);
            *error = "the string has no closing '\"'";
            return -EINVAL;
        }
        char e = *s++;
        switch (e) {
        case '\\': put_char(&b, '\\'); break;
        case '"':  put_char(&b, '"'); break;
        case 'n':  put_char(&b, '\n'); break;
        case 't':  put_char(&b, '\t'); break;
        case 'r':  put_char(&b, '\r'); break;
        case 'x': {
            int high = s < end ? hex_digit(s[0]) : -1;
            int low = s + 1 < end ? hex_digit(s[1]) : -1;
            if (high < 0 || low < 0 || (high == 0 && low == 0)) {
                free(b.data);
                *error = "\\x needs two hex digits (not 00)";
                return -EINVAL;
            }
            put_char(&b, (char)(high * 16 + low));
            s += 2;
            break;
        }
        default:
            free(b.data);
            *error = "unknown escape in the string (use \\\\ \\\" \\n \\t \\r \\xHH)";
            return -EINVAL;
        }
    }
    char *text = finish(&b);
    if (text == NULL)
        return -ENOMEM;
    out->type = SETTINGS_STRING;
    out->text = text;
    *p = s;
    return 0;
}

/*
 * One value that isn't a list, at *p: a quoted string, or a token. In a
 * list the token ends at ',' or ']'. Everywhere it ends where a comment
 * starts: '#' or ';' after a blank (so "a#b" is text, "a #b" is "a").
 */
static int parse_scalar(const char **p, const char *end, bool in_list, struct value *out,
                        const char **error)
{
    memset(out, 0, sizeof *out);
    const char *s = *p;
    if (s < end && *s == '"')
        return parse_string(p, end, out, error);
    if (s < end && *s == '[') {
        *error = in_list ? "a list can't hold lists" : "unexpected '['";
        return -EINVAL;
    }
    const char *t = s;
    while (t < end) {
        if (in_list && (*t == ',' || *t == ']'))
            break;
        if ((*t == '#' || *t == ';') && t > s && is_blank(t[-1]))
            break;
        t++;
    }
    const char *token_end = t;
    while (token_end > s && is_blank(token_end[-1]))
        token_end--;
    size_t length = (size_t)(token_end - s);
    if (length == 0) {
        *error = "a value was expected";
        return -EINVAL;
    }
    int64_t number;
    int kind = parse_number(s, length, &number);
    if (kind < 0) {
        *error = "the number is too big (the limit is 9223372036854775807)";
        return -EINVAL;
    }
    if (kind > 0) {
        out->type = SETTINGS_INT;
        out->number = number;
    } else if ((kind = parse_bool_word(s, length)) >= 0) {
        out->type = SETTINGS_BOOL;
        out->number = kind;
    } else {
        for (size_t i = 0; i < length; i++) {
            if (s[i] == '"' || s[i] == '[' || s[i] == ']') {
                *error = "text with quotes or brackets must be in double quotes";
                return -EINVAL;
            }
        }
        out->type = SETTINGS_STRING;
        out->text = copy_of(s, length);
        if (out->text == NULL)
            return -ENOMEM;
    }
    *p = token_end;
    return 0;
}

static int parse_list(const char **p, const char *end, struct value *out, const char **error)
{
    memset(out, 0, sizeof *out);
    out->type = SETTINGS_LIST;
    const char *s = *p + 1;                         /* past '[' */
    size_t capacity = 0;
    for (;;) {
        while (s < end && is_blank(*s))
            s++;
        if (s >= end) {
            *error = "the list has no closing ']'";
            goto fail;
        }
        if (*s == ']') {
            s++;
            break;
        }
        if (out->count == SETTINGS_LIST_MAX) {
            *error = "the list has more than 64 items";
            goto fail;
        }
        if (out->count == capacity) {
            size_t more = capacity ? capacity * 2 : 4;
            struct value *items = realloc(out->items, more * sizeof *items);
            if (items == NULL) {
                settings_value_free(out);
                return -ENOMEM;
            }
            out->items = items;
            capacity = more;
        }
        int err = parse_scalar(&s, end, true, &out->items[out->count], error);
        if (err < 0) {
            settings_value_free(out);
            return err;
        }
        out->count++;
        while (s < end && is_blank(*s))
            s++;
        if (s < end && *s == ',') {
            s++;
            continue;
        }
        if (s < end && *s == ']') {
            s++;
            break;
        }
        *error = s < end ? "a ',' or ']' was expected in the list"
                         : "the list has no closing ']'";
        goto fail;
    }
    *p = s;
    return 0;
fail:
    settings_value_free(out);
    return -EINVAL;
}

/* A value at the start of text[0..length) (after blanks); *used is how
 * much of the text it took. */
static int parse_value_prefix(const char *text, size_t length, struct value *out,
                              size_t *used, const char **error)
{
    const char *p = text, *end = text + length;
    while (p < end && is_blank(*p))
        p++;
    memset(out, 0, sizeof *out);
    if (p == end || ((*p == '#' || *p == ';'))) {
        *error = "a value was expected after '='";
        return -EINVAL;
    }
    int err = *p == '[' ? parse_list(&p, end, out, error)
                        : parse_scalar(&p, end, false, out, error);
    if (err == 0)
        *used = (size_t)(p - text);
    return err;
}

int settings_value_parse(const char *text, size_t length, struct value *out, const char **error)
{
    size_t used;
    int err = parse_value_prefix(text, length, out, &used, error);
    if (err < 0)
        return err;
    for (size_t i = used; i < length; i++) {
        if (!is_blank(text[i])) {
            settings_value_free(out);
            *error = "unexpected text after the value";
            return -EINVAL;
        }
    }
    return 0;
}

static void format_into(struct buffer *b, const struct value *v)
{
    char number[32];
    switch (v->type) {
    case SETTINGS_STRING:
        put_char(b, '"');
        for (const char *c = v->text ? v->text : ""; *c; c++) {
            unsigned char u = (unsigned char)*c;
            if (u == '\\')
                put_text(b, "\\\\");
            else if (u == '"')
                put_text(b, "\\\"");
            else if (u == '\n')
                put_text(b, "\\n");
            else if (u == '\t')
                put_text(b, "\\t");
            else if (u == '\r')
                put_text(b, "\\r");
            else if (u < 0x20 || u == 0x7F) {
                static const char hex[] = "0123456789ABCDEF";
                char e[4] = { '\\', 'x', hex[u >> 4], hex[u & 15] };
                put_bytes(b, e, 4);
            } else
                put_char(b, (char)u);
        }
        put_char(b, '"');
        break;
    case SETTINGS_INT:
        snprintf(number, sizeof number, "%ld", (long)v->number);
        put_text(b, number);
        break;
    case SETTINGS_BOOL:
        put_text(b, v->number ? "true" : "false");
        break;
    case SETTINGS_LIST:
        put_char(b, '[');
        for (size_t i = 0; i < v->count; i++) {
            if (i > 0)
                put_text(b, ", ");
            format_into(b, &v->items[i]);
        }
        put_char(b, ']');
        break;
    case SETTINGS_NONE:
        break;
    }
}

char *settings_value_format(const struct value *v)
{
    struct buffer b = { 0 };
    format_into(&b, v);
    return finish(&b);
}

/* ---------------------------------------------------------- documents -- */

static void line_free(struct line *l)
{
    free(l->raw);
    free(l->section);
    free(l->key);
    settings_value_free(&l->value);
    free(l->indent);
    free(l->comment);
    memset(l, 0, sizeof *l);
}

void settings_doc_free(struct doc *d)
{
    for (size_t i = 0; i < d->count; i++)
        line_free(&d->lines[i]);
    free(d->lines);
    memset(d, 0, sizeof *d);
}

/* Make room for one more line at `index` (moved up). -ENOMEM. */
static int open_slot(struct doc *d, size_t index)
{
    if (d->count == d->capacity) {
        size_t capacity = d->capacity ? d->capacity * 2 : 16;
        struct line *lines = realloc(d->lines, capacity * sizeof *lines);
        if (lines == NULL)
            return -ENOMEM;
        d->lines = lines;
        d->capacity = capacity;
    }
    memmove(&d->lines[index + 1], &d->lines[index], (d->count - index) * sizeof *d->lines);
    memset(&d->lines[index], 0, sizeof *d->lines);
    d->count++;
    return 0;
}

static void close_slot(struct doc *d, size_t index)
{
    line_free(&d->lines[index]);
    memmove(&d->lines[index], &d->lines[index + 1], (d->count - index - 1) * sizeof *d->lines);
    d->count--;
}

static void report(problem_fn problem, void *context, unsigned line, const char *format,
                   const char *detail)
{
    if (problem == NULL)
        return;
    char message[192];
    snprintf(message, sizeof message, format, detail);
    problem(context, line, message);
}

/* The name between [ and ] trimmed into out; false if it isn't valid. */
static bool section_name(const char *from, const char *to, char *out)
{
    while (from < to && is_blank(*from))
        from++;
    while (to > from && is_blank(to[-1]))
        to--;
    size_t length = (size_t)(to - from);
    if (length >= SETTINGS_NAME_MAX)
        return false;
    memcpy(out, from, length);
    out[length] = '\0';
    return settings_name_valid(out, false);
}

/* Is text[0..length) blank, or blanks and then a comment? */
static bool only_comment(const char *text, size_t length)
{
    size_t i = 0;
    while (i < length && is_blank(text[i]))
        i++;
    return i == length || text[i] == '#' || text[i] == ';';
}

/* Parse one line into d (appended). -ENOMEM only. */
static int parse_line(struct doc *d, const char *raw, size_t length, unsigned number,
                      char *section, bool *section_ok, problem_fn problem, void *context)
{
    int err = open_slot(d, d->count);
    if (err < 0)
        return err;
    struct line *l = &d->lines[d->count - 1];
    l->number = number;
    l->kind = LINE_OTHER;
    if ((l->raw = copy_of(raw, length)) == NULL)
        goto no_memory;
    if (length > SETTINGS_LINE_MAX) {
        report(problem, context, number, "the line is longer than %s characters; skipped",
               "1024");
        return 0;
    }

    const char *p = raw, *end = raw + length;
    while (p < end && is_blank(*p))
        p++;
    if (p == end || *p == '#' || *p == ';')
        return 0;                                   /* blank or comment */

    if (*p == '[') {
        const char *close = memchr(p, ']', (size_t)(end - p));
        char name[SETTINGS_NAME_MAX];
        if (close == NULL) {
            report(problem, context, number, "%s", "a section name needs a closing ']'");
        } else if (!section_name(p + 1, close, name)) {
            report(problem, context, number, "%s",
                   "not a valid section name (letters, digits, '_', '-', '.'; at most 63)");
        } else if (!only_comment(close + 1, (size_t)(end - close - 1))) {
            report(problem, context, number, "%s", "unexpected text after ']'");
        } else {
            memcpy(section, name, strlen(name) + 1);
            *section_ok = true;
            l->kind = LINE_SECTION;
            if ((l->section = copy_of(name, strlen(name))) == NULL)
                goto no_memory;
            return 0;
        }
        /* Until the next good header, keys have no section to go in. */
        *section_ok = false;
        return 0;
    }

    const char *eq = memchr(p, '=', (size_t)(end - p));
    if (eq == NULL) {
        report(problem, context, number, "%s", "not understood (expected: key = value)");
        return 0;
    }
    const char *key_end = eq;
    while (key_end > p && is_blank(key_end[-1]))
        key_end--;
    char key[SETTINGS_NAME_MAX];
    size_t key_length = (size_t)(key_end - p);
    if (key_length == 0 || key_length >= SETTINGS_NAME_MAX) {
        report(problem, context, number, "%s", "a key name is missing or too long");
        return 0;
    }
    memcpy(key, p, key_length);
    key[key_length] = '\0';
    if (!settings_name_valid(key, false)) {
        report(problem, context, number,
               "'%s' is not a valid key name (letters, digits, '_', '-', '.')", key);
        return 0;
    }
    if (!*section_ok) {
        report(problem, context, number, "%s",
               "ignored: the section header above it is not valid");
        return 0;
    }
    if (d->entries >= SETTINGS_ENTRIES_MAX) {
        report(problem, context, number, "%s", "more than 1000 settings: ignored");
        return 0;
    }

    struct value value;
    size_t used;
    const char *error = NULL;
    err = parse_value_prefix(eq + 1, (size_t)(end - eq - 1), &value, &used, &error);
    if (err == -ENOMEM)
        goto no_memory;
    if (err < 0) {
        report(problem, context, number, "%s", error);
        return 0;
    }
    const char *rest = eq + 1 + used;
    if (!only_comment(rest, (size_t)(end - rest))) {
        settings_value_free(&value);
        report(problem, context, number, "%s", "unexpected text after the value");
        return 0;
    }
    l->value = value;
    l->kind = LINE_ENTRY;
    l->key = copy_of(key, key_length);
    l->section = copy_of(section, strlen(section));
    l->indent = copy_of(raw, (size_t)(p - raw));
    l->comment = copy_of(rest, (size_t)(end - rest));
    if (l->key == NULL || l->section == NULL || l->indent == NULL || l->comment == NULL)
        goto no_memory;
    d->entries++;
    return 0;

no_memory:
    close_slot(d, d->count - 1);                /* frees whatever it holds */
    return -ENOMEM;
}

int settings_doc_parse(struct doc *d, const char *text, size_t size, problem_fn problem, void *context)
{
    memset(d, 0, sizeof *d);
    /* A '\0' means this isn't text (and lines are kept as C strings). */
    if (memchr(text, '\0', size) != NULL)
        return -EINVAL;
    char section[SETTINGS_NAME_MAX] = "";
    bool section_ok = true;
    size_t start = 0;
    unsigned number = 0;
    bool first_end = true;
    while (start < size) {
        const char *nl = memchr(text + start, '\n', size - start);
        size_t end = nl ? (size_t)(nl - text) : size;
        size_t length = end - start;
        if (nl != NULL && first_end) {
            d->crlf = length > 0 && text[end - 1] == '\r';
            first_end = false;
        }
        if (length > 0 && text[start + length - 1] == '\r')
            length--;
        number++;
        if (parse_line(d, text + start, length, number, section, &section_ok, problem,
                       context) < 0) {
            settings_doc_free(d);
            return -ENOMEM;
        }
        start = end + 1;
    }
    return 0;
}

static bool is_entry(const struct line *l, const char *section, const char *key)
{
    return l->kind == LINE_ENTRY && strcmp(l->section, section) == 0 &&
           strcmp(l->key, key) == 0;
}

struct value *settings_doc_find(const struct doc *d, const char *section, const char *key)
{
    if (section == NULL)
        section = "";
    for (size_t i = d->count; i-- > 0;)
        if (is_entry(&d->lines[i], section, key))
            return &d->lines[i].value;
    return NULL;
}

size_t settings_doc_remove(struct doc *d, const char *section, const char *key)
{
    if (section == NULL)
        section = "";
    size_t removed = 0;
    for (size_t i = d->count; i-- > 0;) {
        if (is_entry(&d->lines[i], section, key)) {
            close_slot(d, i);
            d->entries--;
            removed++;
        }
    }
    return removed;
}

/* An empty (or all blanks) line? */
static bool is_blank_line(const struct line *l)
{
    if (l->kind != LINE_OTHER || l->raw == NULL)
        return false;
    for (const char *c = l->raw; *c; c++)
        if (!is_blank(*c))
            return false;
    return true;
}

/* Does the line try to be a section header (valid or not)? A broken
 * header still ends the keyless part at the top of the file: keys after it
 * are ignored until the next good header. */
static bool looks_like_header(const struct line *l)
{
    if (l->kind == LINE_SECTION)
        return true;
    if (l->kind != LINE_OTHER || l->raw == NULL)
        return false;
    const char *c = l->raw;
    while (is_blank(*c))
        c++;
    return *c == '[';
}

/* Where a new key of `section` goes, or SIZE_MAX if there is no such
 * section yet. */
static size_t insertion_point(const struct doc *d, const char *section)
{
    size_t after_entry = SIZE_MAX, after_header = SIZE_MAX, first_header = SIZE_MAX;
    for (size_t i = 0; i < d->count; i++) {
        const struct line *l = &d->lines[i];
        if (looks_like_header(l) && first_header == SIZE_MAX)
            first_header = i;
        if (l->kind == LINE_SECTION && strcmp(l->section, section) == 0)
            after_header = i + 1;
        else if (l->kind == LINE_ENTRY && strcmp(l->section, section) == 0)
            after_entry = i + 1;
    }
    if (after_entry != SIZE_MAX)
        return after_entry;
    if (after_header != SIZE_MAX)
        return after_header;
    if (section[0] == '\0')                     /* before the first section */
        return first_header != SIZE_MAX ? first_header : d->count;
    return SIZE_MAX;
}

int settings_doc_set(struct doc *d, const char *section, const char *key, const struct value *v)
{
    if (section == NULL)
        section = "";
    struct value copy;
    if (settings_value_copy(&copy, v) < 0)
        return -ENOMEM;

    size_t last = SIZE_MAX;
    for (size_t i = d->count; i-- > 0 && last == SIZE_MAX;)
        if (is_entry(&d->lines[i], section, key))
            last = i;
    if (last != SIZE_MAX) {
        struct line *l = &d->lines[last];
        settings_value_free(&l->value);
        l->value = copy;
        l->rewrite = true;
        /* Earlier duplicates would only confuse a reader: the last one
         * counts anyway. */
        for (size_t i = last; i-- > 0;) {
            if (is_entry(&d->lines[i], section, key)) {
                close_slot(d, i);
                d->entries--;
            }
        }
        return 0;
    }

    if (d->entries >= SETTINGS_ENTRIES_MAX) {
        settings_value_free(&copy);
        return -ENOSPC;
    }
    struct line entry = {
        .kind = LINE_ENTRY,
        .section = copy_of(section, strlen(section)),
        .key = copy_of(key, strlen(key)),
        .indent = copy_of("", 0),
        .comment = copy_of("", 0),
        .value = copy,
        .rewrite = true,
    };
    if (entry.section == NULL || entry.key == NULL || entry.indent == NULL ||
        entry.comment == NULL) {
        line_free(&entry);
        return -ENOMEM;
    }

    size_t at = insertion_point(d, section);
    if (at != SIZE_MAX) {
        if (open_slot(d, at) < 0) {
            line_free(&entry);
            return -ENOMEM;
        }
        d->lines[at] = entry;
        d->entries++;
        return 0;
    }

    /* A new section at the end: a blank line, [section], the entry. */
    size_t before = d->count;
    bool blank = before > 0 && !is_blank_line(&d->lines[before - 1]);
    char header[SETTINGS_NAME_MAX + 3];
    snprintf(header, sizeof header, "[%s]", section);
    int err = 0;
    if (blank && (err = open_slot(d, d->count)) == 0 &&
        (d->lines[d->count - 1].raw = copy_of("", 0)) == NULL)
        err = -ENOMEM;
    if (err == 0 && (err = open_slot(d, d->count)) == 0) {
        struct line *h = &d->lines[d->count - 1];
        h->kind = LINE_SECTION;
        h->raw = copy_of(header, strlen(header));
        h->section = copy_of(section, strlen(section));
        if (h->raw == NULL || h->section == NULL)
            err = -ENOMEM;
    }
    if (err == 0 && (err = open_slot(d, d->count)) == 0) {
        d->lines[d->count - 1] = entry;
        d->entries++;
        return 0;
    }
    /* Out of memory part way: take back what was added. */
    while (d->count > before)
        close_slot(d, d->count - 1);
    line_free(&entry);
    return -ENOMEM;
}

char *settings_doc_write(const struct doc *d, size_t *size_out)
{
    struct buffer b = { 0 };
    const char *newline = d->crlf ? "\r\n" : "\n";
    for (size_t i = 0; i < d->count; i++) {
        const struct line *l = &d->lines[i];
        if (l->kind == LINE_ENTRY && (l->rewrite || l->raw == NULL)) {
            put_text(&b, l->indent ? l->indent : "");
            put_text(&b, l->key);
            put_text(&b, " = ");
            format_into(&b, &l->value);
            put_text(&b, l->comment ? l->comment : "");
        } else {
            put_text(&b, l->raw ? l->raw : "");
        }
        put_text(&b, newline);
    }
    size_t length = b.length;
    char *text = finish(&b);
    if (text != NULL && size_out != NULL)
        *size_out = length;
    return text;
}
