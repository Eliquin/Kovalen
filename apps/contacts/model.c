/*
 * model.c - Contacts' list and its file (contacts.h): reading it as the
 * hostile input it is, writing it, keeping it in order of name, finding
 * in it. Plain C: the build machine tests and fuzzes exactly this file.
 */
#include "contacts.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

void contacts_init(struct contacts *c)
{
    memset(c, 0, sizeof *c);
}

void contacts_free(struct contacts *c)
{
    free(c->items);
    contacts_init(c);
}

/* ----------------------------------------------------------- checking -- */

static int lower(int ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch;
}

/* Order of name, letters without regard to case, then byte by byte so two
 * names never tie unless they are the same. */
static int name_order(const char *a, const char *b)
{
    for (size_t i = 0;; i++) {
        int x = lower((unsigned char)a[i]), y = lower((unsigned char)b[i]);
        if (x != y)
            return x < y ? -1 : 1;
        if (x == 0)
            break;
    }
    return strcmp(a, b);
}

/* Valid UTF-8 (no overlong forms, no surrogates, at most U+10FFFF) with
 * no control character but those a field may hold (tab, line break). */
static bool field_ok(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p != 0) {
        unsigned c = *p;
        if (c < 0x80) {
            if ((c < 0x20 && c != '\t' && c != '\n') || c == 0x7F)
                return false;
            p++;
            continue;
        }
        int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : -1;
        if (n < 0 || c > 0xF4)
            return false;
        uint32_t cp = c & (0x3Fu >> n);
        for (int k = 1; k <= n; k++) {
            if ((p[k] & 0xC0) != 0x80)
                return false;
            cp = cp << 6 | (p[k] & 0x3Fu);
        }
        if ((n == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
            (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)))
            return false;
        p += n + 1;
    }
    return true;
}

const char *contacts_problem(const struct contact *x)
{
    const char *fields[3] = { x->name, x->phone, x->email };
    for (int i = 0; i < 3; i++) {
        if (memchr(fields[i], 0, CONTACT_FIELD_MAX + 1) == NULL)
            return "a field is too long";
        if (!field_ok(fields[i]))
            return "a field holds a character that can't be kept";
    }
    if (x->name[0] == 0)
        return "a contact needs a name";
    for (const char *p = x->name; *p != 0; p++)
        if (*p == '\n' || *p == '\t')
            return "a name is one line";
    size_t e = strlen(x->email);
    if (e > 0) {
        const char *at = strchr(x->email, '@');
        if (at == NULL || at == x->email || at == x->email + e - 1 || strchr(at + 1, '@') != NULL)
            return "an e-mail address has one @ with something on each side";
        for (const char *p = x->email; *p != 0; p++)
            if (*p == ' ' || *p == '\t' || *p == '\n')
                return "an e-mail address has no spaces";
    }
    return NULL;
}

/* ------------------------------------------------------------ the list -- */

static int grow(struct contacts *c)
{
    if (c->count < c->capacity)
        return 0;
    if (c->capacity >= CONTACTS_MAX)
        return -E2BIG;
    uint32_t want = c->capacity == 0 ? 16 : c->capacity * 2;
    if (want > CONTACTS_MAX)
        want = CONTACTS_MAX;
    struct contact *items = realloc(c->items, (size_t)want * sizeof *items);
    if (items == NULL)
        return -ENOMEM;
    c->items = items;
    c->capacity = want;
    return 0;
}

int contacts_remove(struct contacts *c, uint32_t i)
{
    if (i >= c->count)
        return -ERANGE;
    memmove(&c->items[i], &c->items[i + 1], (size_t)(c->count - i - 1) * sizeof c->items[0]);
    c->count--;
    return 0;
}

int contacts_put(struct contacts *c, const struct contact *x, int32_t replace, uint32_t *at)
{
    if (contacts_problem(x) != NULL)
        return -EINVAL;
    if (replace >= 0 && (uint32_t)replace >= c->count)
        return -ERANGE;
    if (replace < 0) {
        int r = grow(c);
        if (r < 0)
            return r;
    }
    struct contact copy = *x;           /* x may be one of the items */
    if (replace >= 0)
        contacts_remove(c, (uint32_t)replace);
    uint32_t lo = 0, hi = c->count;     /* the first item after it */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (name_order(c->items[mid].name, copy.name) <= 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    memmove(&c->items[lo + 1], &c->items[lo], (size_t)(c->count - lo) * sizeof c->items[0]);
    c->items[lo] = copy;
    c->count++;
    if (at != NULL)
        *at = lo;
    return 0;
}

bool contacts_match(const struct contact *x, const char *query)
{
    size_t q = strlen(query);
    if (q == 0)
        return true;
    const char *fields[3] = { x->name, x->phone, x->email };
    for (int f = 0; f < 3; f++) {
        size_t n = strlen(fields[f]);
        for (size_t i = 0; i + q <= n; i++) {
            size_t k = 0;
            while (k < q && lower((unsigned char)fields[f][i + k]) == lower((unsigned char)query[k]))
                k++;
            if (k == q)
                return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------- the file -- */

/* One field from [p, end) up to a tab or the line's end, unescaped into
 * out: the bytes used, or -1 (too long, a bad escape, a raw control). */
static long field_in(const char *p, const char *end, char *out)
{
    size_t n = 0;
    const char *start = p;
    while (p < end && *p != '\t') {
        char ch = *p++;
        if (ch == '\\') {
            if (p == end)
                return -1;
            char e = *p++;
            ch = e == 't' ? '\t' : e == 'n' ? '\n' : e == '\\' ? '\\' : 0;
            if (ch == 0)
                return -1;
        } else if (ch == 0 || ch == '\r') {
            return -1;
        }
        if (n == CONTACT_FIELD_MAX)
            return -1;
        out[n++] = ch;
    }
    out[n] = 0;
    return (long)(p - start);
}

int contacts_parse(const char *text, size_t length, struct contacts *out, uint32_t *bad_line)
{
    contacts_init(out);
    if (bad_line != NULL)
        *bad_line = 0;
    if (length > CONTACTS_FILE_MAX)
        return -E2BIG;
    if (length == 0)
        return 0;
    const char *p = text, *end = text + length;
    uint32_t line = 0;
    const char *prev = NULL;            /* the last name, for the order */
    while (p < end) {
        line++;
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == NULL)
            goto bad;                   /* every line ends with a line break */
        if (line == 1) {
            size_t h = strlen(CONTACTS_HEADER);
            if ((size_t)(eol - p) != h || memcmp(p, CONTACTS_HEADER, h) != 0)
                goto bad;
            p = eol + 1;
            continue;
        }
        if (out->count == CONTACTS_MAX) {
            contacts_free(out);
            return -E2BIG;
        }
        int r = grow(out);
        if (r < 0) {
            contacts_free(out);
            return r;
        }
        struct contact *x = &out->items[out->count];
        char *fields[3] = { x->name, x->phone, x->email };
        for (int f = 0; f < 3; f++) {
            long used = field_in(p, eol, fields[f]);
            if (used < 0)
                goto bad;
            p += used;
            if (f < 2) {
                if (p == eol || *p != '\t')
                    goto bad;
                p++;
            }
        }
        if (p != eol || contacts_problem(x) != NULL)
            goto bad;
        if (prev != NULL && name_order(prev, x->name) > 0)
            goto bad;                   /* out of order: not a file we wrote */
        out->count++;
        prev = out->items[out->count - 1].name;
        p = eol + 1;
    }
    return 0;
bad:
    contacts_free(out);
    if (bad_line != NULL)
        *bad_line = line;
    return -EINVAL;
}

static size_t escaped_length(const char *s)
{
    size_t n = 0;
    for (; *s != 0; s++)
        n += (*s == '\t' || *s == '\n' || *s == '\\') ? 2 : 1;
    return n;
}

static char *escape_into(char *o, const char *s)
{
    for (; *s != 0; s++) {
        if (*s == '\t' || *s == '\n' || *s == '\\') {
            *o++ = '\\';
            *o++ = *s == '\t' ? 't' : *s == '\n' ? 'n' : '\\';
        } else {
            *o++ = *s;
        }
    }
    return o;
}

int contacts_format(const struct contacts *c, char **out, size_t *length)
{
    size_t total = strlen(CONTACTS_HEADER) + 1;
    for (uint32_t i = 0; i < c->count; i++) {
        const struct contact *x = &c->items[i];
        total += escaped_length(x->name) + escaped_length(x->phone) +
                 escaped_length(x->email) + 3;
    }
    char *buf = malloc(total + 1);
    if (buf == NULL)
        return -ENOMEM;
    char *o = buf;
    memcpy(o, CONTACTS_HEADER "\n", strlen(CONTACTS_HEADER) + 1);
    o += strlen(CONTACTS_HEADER) + 1;
    for (uint32_t i = 0; i < c->count; i++) {
        const struct contact *x = &c->items[i];
        o = escape_into(o, x->name);
        *o++ = '\t';
        o = escape_into(o, x->phone);
        *o++ = '\t';
        o = escape_into(o, x->email);
        *o++ = '\n';
    }
    *o = 0;
    *out = buf;
    *length = (size_t)(o - buf);
    return 0;
}
