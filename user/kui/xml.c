/*
 * xml.c - the strict part of XML that Kovalen UI's layout files are
 * written in (kui.h "layout files"; layoutfile.c gives the elements their
 * meaning).
 *
 * A layout file is input like any other - it may come from an app's
 * package or a designer - so it is read completely and checked before any
 * of it is used, and anything outside the small part of XML a layout
 * needs is refused with the line and the reason:
 *
 *   - UTF-8 only, every sequence checked (no overlong forms, no
 *     surrogates); no control characters but tab, line feed and carriage
 *     return (XML 1.0's Char); a byte-order mark at the start is skipped;
 *   - an optional <?xml ...?> declaration at the very start (an encoding,
 *     if named, must be UTF-8); no other processing instructions;
 *   - no DOCTYPE, so no DTD, no entity definitions and no external
 *     anything (the classic XML attacks - billion laughs, external
 *     entities - have nothing to stand on); no CDATA sections;
 *   - entities: only &lt; &gt; &amp; &quot; &apos; and &#N; / &#xN; of a
 *     Char;
 *   - names of ASCII letters, digits, '_', '-' and '.' (no namespaces);
 *   - one root element; text only in elements without child elements
 *     (whitespace between elements is ignored); comments anywhere.
 *
 * Line ends are normalized as XML says (CR LF and a lone CR become LF),
 * and in attribute values tab, CR and LF become spaces (write &#10; for a
 * line break in one).
 *
 * Why not a library: expat (MIT) was considered, as PLAN.md section 7
 * asks. A layout needs none of what makes a general parser large - DTDs,
 * entity expansion, encodings, namespaces - and those are where expat's
 * advisories have been; turning them off still ships the code. This
 * reader is a few hundred lines that a fuzzer (tools/fuzz/kui) covers
 * completely, and it builds in kui's three places (Kovalen, musl, host)
 * with no other dependency.
 *
 * The result is a small tree in arrays: every name, value and text
 * decoded once, NUL-ended, into one pool whose size is bounded before
 * parsing starts (2 x the file + 1: a decoded string is never longer than
 * its source, and each NUL stands for at least one byte of markup), so
 * the pool is allocated once and never moves.
 */
#include "kui/internal.h"
#include "kui/xml.h"

#define NAME_MAX_BYTES  64
#define TEXT_MAX_BYTES  65536           /* an element's text                  */
#define DEPTH_MAX       80

struct parser {
    const char *src;
    size_t      length, at;
    struct kui__xml *x;
    struct kui_layout_error *err;
    int         error;
};

static void where(const char *src, size_t length, size_t at, uint32_t *line, uint32_t *column)
{
    uint32_t l = 1, c = 1;
    for (size_t i = 0; i < at && i < length; i++) {
        if (src[i] == '\n') {
            l++;
            c = 1;
        } else if ((src[i] & 0xC0) != 0x80) {   /* count characters, not bytes */
            c++;
        }
    }
    *line = l;
    *column = c;
}

void kui__xml_where(const struct kui__xml *x, uint32_t at, uint32_t *line, uint32_t *column)
{
    where(x->src, x->src_length, at, line, column);
}

static int fail_at(struct parser *ps, size_t at, int error, const char *message)
{
    if (ps->error == 0) {
        ps->error = error;
        if (ps->err != NULL) {
            where(ps->src, ps->length, at, &ps->err->line, &ps->err->column);
            snprintf(ps->err->message, sizeof ps->err->message, "%s", message);
        }
    }
    return error;
}

static int fail(struct parser *ps, const char *message)
{
    return fail_at(ps, ps->at, -EINVAL, message);
}

/* ------------------------------------------------------------- UTF-8 -- */

/* The code point at s[*i] (advancing *i), or -1 for a bad sequence. */
static int32_t utf8_at(const unsigned char *s, size_t length, size_t *i)
{
    unsigned char b = s[*i];
    uint32_t cp, min;
    size_t more;
    if (b < 0x80) {
        (*i)++;
        return b;
    } else if (b >= 0xC2 && b <= 0xDF) {
        cp = b & 0x1F; more = 1; min = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        cp = b & 0x0F; more = 2; min = 0x800;
    } else if (b >= 0xF0 && b <= 0xF4) {
        cp = b & 0x07; more = 3; min = 0x10000;
    } else {
        return -1;
    }
    if (length - *i <= more)
        return -1;
    for (size_t k = 1; k <= more; k++) {
        if ((s[*i + k] & 0xC0) != 0x80)
            return -1;
        cp = (cp << 6) | (s[*i + k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return -1;
    *i += more + 1;
    return (int32_t)cp;
}

/* XML 1.0's Char. */
static bool xml_char(uint32_t c)
{
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) ||
           (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
}

static bool check_text(struct parser *ps)
{
    const unsigned char *s = (const unsigned char *)ps->src;
    size_t i = 0;
    while (i < ps->length) {
        size_t start = i;
        int32_t c = utf8_at(s, ps->length, &i);
        if (c < 0) {
            fail_at(ps, start, -EINVAL, "not UTF-8");
            return false;
        }
        if (!xml_char((uint32_t)c)) {
            fail_at(ps, start, -EINVAL, "a character XML doesn't allow");
            return false;
        }
    }
    return true;
}

static size_t put_utf8(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    } else if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    } else if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* ------------------------------------------------------------ pieces -- */

static bool at_end(const struct parser *ps)
{
    return ps->at >= ps->length;
}

static char peek(const struct parser *ps, size_t ahead)
{
    return ps->at + ahead < ps->length ? ps->src[ps->at + ahead] : '\0';
}

static bool starts(const struct parser *ps, const char *word)
{
    size_t n = strlen(word);
    return ps->length - ps->at >= n && memcmp(ps->src + ps->at, word, n) == 0;
}

static bool space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static void skip_space(struct parser *ps)
{
    while (!at_end(ps) && space(ps->src[ps->at]))
        ps->at++;
}

static bool name_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool name_char(char c)
{
    return name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

/* A name into the pool: its offset, or UINT32_MAX after a failure. */
static uint32_t read_name(struct parser *ps)
{
    size_t start = ps->at;
    if (at_end(ps) || !name_start(ps->src[ps->at])) {
        if (!at_end(ps) && (unsigned char)ps->src[ps->at] >= 0x80)
            fail(ps, "names are ASCII letters, digits, '_', '-' and '.'");
        else
            fail(ps, "a name was expected");
        return UINT32_MAX;
    }
    while (!at_end(ps) && name_char(ps->src[ps->at]))
        ps->at++;
    if (!at_end(ps) && ps->src[ps->at] == ':') {
        fail(ps, "namespaces are not used in a layout file");
        return UINT32_MAX;
    }
    size_t n = ps->at - start;
    if (n > NAME_MAX_BYTES) {
        fail_at(ps, start, -EINVAL, "a name longer than 64 bytes");
        return UINT32_MAX;
    }
    struct kui__xml *x = ps->x;
    uint32_t off = (uint32_t)x->pool_length;
    memcpy(x->pool + off, ps->src + start, n);
    x->pool[off + n] = '\0';
    x->pool_length += n + 1;
    return off;
}

/* An entity at ps->at ('&'): its character appended to the pool. */
static bool read_entity(struct parser *ps)
{
    size_t start = ps->at;
    ps->at++;
    uint32_t c = 0;
    if (peek(ps, 0) == '#') {
        ps->at++;
        bool hex = peek(ps, 0) == 'x';
        if (hex)
            ps->at++;
        size_t digits = 0;
        while (!at_end(ps) && ps->src[ps->at] != ';') {
            char d = ps->src[ps->at];
            uint32_t v;
            if (d >= '0' && d <= '9')
                v = (uint32_t)(d - '0');
            else if (hex && d >= 'a' && d <= 'f')
                v = (uint32_t)(d - 'a' + 10);
            else if (hex && d >= 'A' && d <= 'F')
                v = (uint32_t)(d - 'A' + 10);
            else
                break;
            if (++digits > 7) {
                fail_at(ps, start, -EINVAL, "a character reference out of range");
                return false;
            }
            c = c * (hex ? 16u : 10u) + v;
            ps->at++;
        }
        if (digits == 0 || at_end(ps) || ps->src[ps->at] != ';') {
            fail_at(ps, start, -EINVAL, "a bad character reference");
            return false;
        }
        if (!xml_char(c)) {
            fail_at(ps, start, -EINVAL, "a character reference to a character XML doesn't allow");
            return false;
        }
    } else {
        static const struct { const char *name; char c; } known[] = {
            { "lt", '<' }, { "gt", '>' }, { "amp", '&' }, { "quot", '"' }, { "apos", '\'' },
        };
        size_t i;
        for (i = 0; i < sizeof known / sizeof known[0]; i++) {
            size_t n = strlen(known[i].name);
            if (ps->length - ps->at > n && memcmp(ps->src + ps->at, known[i].name, n) == 0 &&
                ps->src[ps->at + n] == ';') {
                c = (uint32_t)known[i].c;
                ps->at += n;
                break;
            }
        }
        if (i == sizeof known / sizeof known[0]) {
            fail_at(ps, start, -EINVAL,
                    "an unknown entity (only &lt; &gt; &amp; &quot; &apos; and &#N;)");
            return false;
        }
    }
    ps->at++;                           /* the ';' */
    struct kui__xml *x = ps->x;
    x->pool_length += put_utf8(x->pool + x->pool_length, c);
    return true;
}

/* A quoted attribute value into the pool: its offset, or UINT32_MAX. */
static uint32_t read_value(struct parser *ps)
{
    char quote = peek(ps, 0);
    if (quote != '"' && quote != '\'') {
        fail(ps, "a value in quotes was expected");
        return UINT32_MAX;
    }
    size_t start = ps->at;
    ps->at++;
    struct kui__xml *x = ps->x;
    uint32_t off = (uint32_t)x->pool_length;
    for (;;) {
        if (at_end(ps)) {
            fail_at(ps, start, -EINVAL, "a value without its closing quote");
            return UINT32_MAX;
        }
        char c = ps->src[ps->at];
        if (c == quote)
            break;
        if (c == '<') {
            fail(ps, "'<' in a value (write &lt;)");
            return UINT32_MAX;
        }
        if (c == '&') {
            if (!read_entity(ps))
                return UINT32_MAX;
        } else {
            if (c == '\r' && peek(ps, 1) == '\n')
                ps->at++;               /* CR LF is one line end */
            x->pool[x->pool_length++] = space(c) ? ' ' : c;
            ps->at++;
        }
        if (x->pool_length - off > KUI_LAYOUT_VALUE_MAX) {
            fail_at(ps, start, -E2BIG, "a value longer than 4096 bytes");
            return UINT32_MAX;
        }
    }
    ps->at++;                           /* the closing quote */
    x->pool[x->pool_length++] = '\0';
    return off;
}

/* --------------------------------------------------------- the tree -- */

static bool grow(void **array, uint32_t *capacity, uint32_t count, size_t size, uint32_t limit)
{
    if (count < *capacity)
        return true;
    if (count >= limit)
        return false;
    uint32_t want = *capacity ? *capacity * 2 : 64;
    if (want > limit)
        want = limit;
    void *grown = realloc(*array, (size_t)want * size);
    if (grown == NULL)
        return false;
    *array = grown;
    *capacity = want;
    return true;
}

static int start_tag(struct parser *ps, uint32_t parent, uint32_t depth, uint32_t *out)
{
    struct kui__xml *x = ps->x;
    size_t start = ps->at;
    ps->at++;                           /* '<' */
    uint32_t name = read_name(ps);
    if (name == UINT32_MAX)
        return ps->error;
    if (depth >= DEPTH_MAX)
        return fail_at(ps, start, -E2BIG, "elements nested deeper than 80");
    if (!grow((void **)&x->nodes, &x->node_capacity, x->node_count, sizeof *x->nodes,
              KUI_LAYOUT_ELEMENTS))
        return fail_at(ps, start, x->node_count >= KUI_LAYOUT_ELEMENTS ? -E2BIG : -ENOMEM,
                       x->node_count >= KUI_LAYOUT_ELEMENTS ? "more than 8192 elements"
                                                            : "out of memory");
    uint32_t index = x->node_count++;
    struct kui__xml_node *n = &x->nodes[index];
    memset(n, 0, sizeof *n);
    n->name = name;
    n->parent = parent;
    n->depth = depth;
    n->at = (uint32_t)start;
    n->attr_first = x->attr_count;
    n->text = UINT32_MAX;
    for (;;) {
        bool spaced = !at_end(ps) && space(ps->src[ps->at]);
        skip_space(ps);
        if (at_end(ps))
            return fail_at(ps, start, -EINVAL, "a tag without its '>'");
        char c = ps->src[ps->at];
        if (c == '>') {
            ps->at++;
            break;
        }
        if (c == '/') {
            if (peek(ps, 1) != '>')
                return fail(ps, "'/' must be followed by '>'");
            ps->at += 2;
            n->closed = true;
            break;
        }
        if (!spaced)
            return fail(ps, "a space is needed before an attribute");
        size_t attr_at = ps->at;
        uint32_t aname = read_name(ps);
        if (aname == UINT32_MAX)
            return ps->error;
        skip_space(ps);
        if (peek(ps, 0) != '=')
            return fail(ps, "'=' was expected after the attribute's name");
        ps->at++;
        skip_space(ps);
        uint32_t value = read_value(ps);
        if (value == UINT32_MAX)
            return ps->error;
        if (n->attr_count == KUI_LAYOUT_ATTRIBUTES)
            return fail_at(ps, attr_at, -E2BIG, "more than 64 attributes on one element");
        for (uint32_t k = 0; k < n->attr_count; k++)
            if (strcmp(x->pool + x->attrs[n->attr_first + k].name, x->pool + aname) == 0)
                return fail_at(ps, attr_at, -EINVAL, "an attribute given twice");
        if (!grow((void **)&x->attrs, &x->attr_capacity, x->attr_count, sizeof *x->attrs,
                  KUI_LAYOUT_ELEMENTS * KUI_LAYOUT_ATTRIBUTES))
            return fail_at(ps, attr_at, -ENOMEM, "out of memory");
        struct kui__xml_attr *a = &x->attrs[x->attr_count++];
        a->name = aname;
        a->value = value;
        a->at = (uint32_t)attr_at;
        n->attr_count++;
    }
    *out = index;
    return 0;
}

/* Character data up to the next '<', appended to the pool (not ended):
 * whether any of it was other than whitespace. */
static bool char_data(struct parser *ps, bool *solid)
{
    struct kui__xml *x = ps->x;
    *solid = false;
    while (!at_end(ps) && ps->src[ps->at] != '<') {
        char c = ps->src[ps->at];
        if (c == '&') {
            if (!read_entity(ps))
                return false;
            *solid = true;
            continue;
        }
        if (c == ']' && starts(ps, "]]>")) {
            fail(ps, "']]>' in text (write ]]&gt;)");
            return false;
        }
        if (c == '\r') {
            if (peek(ps, 1) == '\n')
                ps->at++;
            c = '\n';
        }
        if (!space(c))
            *solid = true;
        x->pool[x->pool_length++] = c;
        ps->at++;
    }
    return true;
}

int kui__xml_parse(const char *src, size_t length, struct kui__xml *x,
                   struct kui_layout_error *err)
{
    memset(x, 0, sizeof *x);
    struct parser ps = { .src = src, .length = length, .x = x, .err = err };
    if (err != NULL) {
        err->line = err->column = 0;
        err->message[0] = '\0';
    }
    if (length > KUI_LAYOUT_FILE_MAX)
        return fail_at(&ps, 0, -E2BIG, "the file is larger than 1 MiB");
    if (length == 0)
        return fail_at(&ps, 0, -EINVAL, "the file is empty");
    x->src = src;
    x->src_length = length;
    x->pool = malloc(2 * length + 1);
    if (x->pool == NULL)
        return fail_at(&ps, 0, -ENOMEM, "out of memory");
    if (!check_text(&ps))
        return ps.error;
    if (starts(&ps, "\xEF\xBB\xBF"))
        ps.at += 3;
    if (starts(&ps, "<?xml") && space(peek(&ps, 5))) {
        size_t start = ps.at;
        const char *close = NULL;
        for (size_t i = ps.at; i + 1 < length; i++)
            if (src[i] == '?' && src[i + 1] == '>') {
                close = src + i;
                break;
            }
        if (close == NULL)
            return fail_at(&ps, start, -EINVAL, "the <?xml declaration has no '?>'");
        /* only its pseudo-attributes: no markup inside */
        for (const char *p = src + start + 5; p < close; p++)
            if (*p == '<' || *p == '&')
                return fail_at(&ps, start, -EINVAL, "markup inside the <?xml declaration");
        /* if it names an encoding, it must be UTF-8 */
        const char *enc = NULL;
        for (const char *p = src + start; p + 8 <= close; p++)
            if (memcmp(p, "encoding", 8) == 0) {
                enc = p + 8;
                break;
            }
        if (enc != NULL) {
            while (enc < close && (space(*enc) || *enc == '='))
                enc++;
            if (close - enc < 7 || (enc[0] != '"' && enc[0] != '\'') ||
                !((enc[1] == 'U' || enc[1] == 'u') && (enc[2] == 'T' || enc[2] == 't') &&
                  (enc[3] == 'F' || enc[3] == 'f') && enc[4] == '-' && enc[5] == '8' &&
                  enc[6] == enc[0]))
                return fail_at(&ps, start, -EINVAL, "a layout file is UTF-8");
        }
        ps.at = (size_t)(close - src) + 2;
    }
    uint32_t stack[DEPTH_MAX + 1];
    uint32_t depth = 0;
    bool root_seen = false;
    /* the open element's text so far: where it starts in the pool, and
     * whether it has anything but whitespace */
    size_t text_start = 0;
    bool text_solid = false;
    while (!at_end(&ps)) {
        if (ps.src[ps.at] != '<') {
            size_t at = ps.at;
            if (depth == 0) {
                size_t mark = x->pool_length;
                bool solid;
                if (!char_data(&ps, &solid))
                    return ps.error;
                x->pool_length = mark;
                if (solid)
                    return fail_at(&ps, at, -EINVAL, "text outside the root element");
                continue;
            }
            struct kui__xml_node *open = &x->nodes[stack[depth - 1]];
            bool solid;
            size_t mark = x->pool_length;
            if (!char_data(&ps, &solid))
                return ps.error;
            if (open->children > 0) {
                x->pool_length = mark;  /* only whitespace may follow a child */
                if (solid)
                    return fail_at(&ps, at, -EINVAL, "text and elements mixed in one element");
            } else {
                text_solid = text_solid || solid;
                if (x->pool_length - text_start > TEXT_MAX_BYTES)
                    return fail_at(&ps, at, -E2BIG, "a text longer than 65536 bytes");
            }
            continue;
        }
        if (starts(&ps, "<!--")) {
            size_t start = ps.at;
            ps.at += 4;
            for (;;) {
                if (ps.length - ps.at < 3)
                    return fail_at(&ps, start, -EINVAL, "a comment without its '-->'");
                if (starts(&ps, "--")) {
                    if (peek(&ps, 2) != '>')
                        return fail(&ps, "'--' inside a comment");
                    ps.at += 3;
                    break;
                }
                ps.at++;
            }
            continue;
        }
        if (starts(&ps, "<!"))
            return fail(&ps, "DOCTYPE and CDATA are not used in a layout file");
        if (starts(&ps, "<?"))
            return fail(&ps, "processing instructions are not used in a layout file");
        if (starts(&ps, "</")) {
            size_t start = ps.at;
            ps.at += 2;
            uint32_t name = read_name(&ps);
            if (name == UINT32_MAX)
                return ps.error;
            skip_space(&ps);
            if (peek(&ps, 0) != '>')
                return fail(&ps, "'>' was expected to end the closing tag");
            ps.at++;
            x->pool_length = name;      /* the closing name isn't kept */
            if (depth == 0)
                return fail_at(&ps, start, -EINVAL, "a closing tag with nothing open");
            struct kui__xml_node *open = &x->nodes[stack[depth - 1]];
            if (strcmp(x->pool + open->name, x->pool + name) != 0)
                return fail_at(&ps, start, -EINVAL, "the closing tag doesn't match the open one");
            if (open->children == 0) {  /* its text, ended */
                if (x->pool_length > text_start || text_solid) {
                    open->text = (uint32_t)text_start;
                    open->text_length = (uint32_t)(x->pool_length - text_start);
                    x->pool[x->pool_length++] = '\0';
                }
            }
            depth--;
            text_start = x->pool_length;
            text_solid = false;
            continue;
        }
        /* a start tag */
        if (depth == 0 && root_seen)
            return fail(&ps, "a second root element");
        if (depth > 0) {
            struct kui__xml_node *open = &x->nodes[stack[depth - 1]];
            if (open->children == 0) {
                if (text_solid)
                    return fail(&ps, "text and elements mixed in one element");
                x->pool_length = text_start;    /* its whitespace isn't kept */
            }
            open->children++;
        }
        uint32_t index = 0;
        int r = start_tag(&ps, depth > 0 ? stack[depth - 1] : UINT32_MAX, depth, &index);
        if (r < 0)
            return r;
        root_seen = true;
        text_start = x->pool_length;
        text_solid = false;
        if (!x->nodes[index].closed)
            stack[depth++] = index;
    }
    if (depth > 0) {
        struct kui__xml_node *open = &x->nodes[stack[depth - 1]];
        return fail_at(&ps, open->at, -EINVAL, "an element that is never closed");
    }
    if (!root_seen)
        return fail_at(&ps, 0, -EINVAL, "no root element");
    return 0;
}

void kui__xml_free(struct kui__xml *x)
{
    free(x->pool);
    free(x->nodes);
    free(x->attrs);
    memset(x, 0, sizeof *x);
}
