/*
 * query.c - what the words in the search box mean, and sorting the
 * results (search.h has the syntax).
 */
#include "search.h"

static int fold(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

int name_compare(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = fold((unsigned char)*a), y = fold((unsigned char)*b);
        if (x != y || x == 0)
            return x - y;
    }
}

/* Case-insensitive substring search (needle already lower case). */
static bool contains(const char *haystack, const char *needle)
{
    if (needle[0] == '\0')
        return true;
    int first = (unsigned char)needle[0];
    for (const char *h = haystack; *h; h++) {
        if (fold((unsigned char)*h) != first)
            continue;
        const char *a = h + 1, *b = needle + 1;
        while (*b && fold((unsigned char)*a) == (unsigned char)*b) {
            a++;
            b++;
        }
        if (*b == '\0')
            return true;
    }
    return false;
}

bool wild_match(const char *p, const char *t)
{
    /* Iterative, with one backtrack point for the last '*'. */
    const char *star = NULL, *mark = NULL;
    while (*t) {
        if (*p == '*') {
            star = p++;
            mark = t;
        } else if (*p == '?' || (*p && fold((unsigned char)*t) == (unsigned char)*p)) {
            p++;
            t++;
        } else if (star != NULL) {
            p = star + 1;
            t = ++mark;
        } else {
            return false;
        }
    }
    while (*p == '*')
        p++;
    return *p == '\0';
}

static bool starts_with(const char *s, const char *prefix, size_t *length)
{
    size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++)
        if (fold((unsigned char)s[i]) != (unsigned char)prefix[i])
            return false;
    *length = n;
    return true;
}

/* Split `word` on '|' (or ';' for ext:) into the term's alternatives. */
static void split_alts(struct term *t, const char *word, char separator)
{
    t->alt_count = 0;
    const char *p = word;
    while (t->alt_count < QUERY_MAX_ALTS) {
        const char *end = p;
        while (*end && *end != separator && *end != '|')
            end++;
        size_t n = (size_t)(end - p);
        if (n > 0) {
            if (n >= QUERY_TEXT_MAX)
                n = QUERY_TEXT_MAX - 1;
            char *out = t->alts[t->alt_count++];
            for (size_t i = 0; i < n; i++)
                out[i] = (char)fold((unsigned char)p[i]);
            out[n] = '\0';
            if (strchr(out, '*') || strchr(out, '?'))
                t->wildcard = true;
            if (strchr(out, '/'))
                t->path = true;
        }
        if (*end == '\0')
            break;
        p = end + 1;
    }
}

void query_parse(struct query *q, const char *text)
{
    memset(q, 0, sizeof *q);
    const char *p = text;
    while (*p && q->count < QUERY_MAX_TERMS) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0')
            break;
        /* One word: up to a space that is not inside quotes. */
        char word[QUERY_TEXT_MAX * 2];
        size_t n = 0;
        bool quoted = false;
        while (*p && (quoted || (*p != ' ' && *p != '\t'))) {
            if (*p == '"')
                quoted = !quoted;
            else if (n + 1 < sizeof word)
                word[n++] = *p;
            p++;
        }
        word[n] = '\0';
        const char *w = word;
        struct term *t = &q->terms[q->count];
        memset(t, 0, sizeof *t);
        while (*w == '!') {
            t->negate = !t->negate;
            w++;
        }
        size_t skip;
        if (starts_with(w, "file:", &skip) && w[skip] == '\0') {
            q->files_only = true;
            continue;
        }
        if (starts_with(w, "folder:", &skip) && w[skip] == '\0') {
            q->folders_only = true;
            continue;
        }
        if (starts_with(w, "file:", &skip)) {
            q->files_only = true;
            w += skip;
        } else if (starts_with(w, "folder:", &skip)) {
            q->folders_only = true;
            w += skip;
        }
        if (starts_with(w, "ext:", &skip)) {
            t->kind = TERM_EXT;
            w += skip;
            /* "ext:.txt" means the same as "ext:txt". */
            char clean[QUERY_TEXT_MAX * 2];
            size_t m = 0;
            for (const char *c = w; *c && m + 1 < sizeof clean; c++)
                if (*c != '.')
                    clean[m++] = *c;
            clean[m] = '\0';
            split_alts(t, clean, ';');
            t->wildcard = false;
            t->path = false;
            q->count++;                 /* "ext:" alone: files with no extension */
            continue;
        }
        if (starts_with(w, "path:", &skip)) {
            t->path = true;
            w += skip;
        }
        if (*w == '\0')
            continue;
        bool forced_path = t->path;
        split_alts(t, w, '|');
        t->path = t->path || forced_path;
        if (t->alt_count == 0)
            continue;
        if (t->path)
            q->needs_path = true;
        q->count++;
    }
}

static const char *extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && dot != name ? dot + 1 : "";
}

static bool term_match(const struct term *t, const char *name, const char *path, bool is_dir)
{
    if (t->kind == TERM_EXT) {
        if (is_dir)
            return false;
        const char *ext = extension(name);
        if (t->alt_count == 0)
            return ext[0] == '\0';
        for (int i = 0; i < t->alt_count; i++)
            if (name_compare(ext, t->alts[i]) == 0)
                return true;
        return false;
    }
    const char *subject = t->path && path != NULL ? path : name;
    for (int i = 0; i < t->alt_count; i++) {
        if (t->wildcard) {
            /* A wildcard matches the whole name - or, with a '/', the
             * whole path; "*" may be added at the start for that. */
            if (wild_match(t->alts[i], subject))
                return true;
        } else if (contains(subject, t->alts[i])) {
            return true;
        }
    }
    return false;
}

bool query_match(const struct query *q, const char *name, const char *path, bool is_dir)
{
    if ((q->files_only && is_dir) || (q->folders_only && !is_dir))
        return false;
    for (int i = 0; i < q->count; i++)
        if (term_match(&q->terms[i], name, path, is_dir) == q->terms[i].negate)
            return false;
    return true;
}

bool query_highlight(const struct query *q, const char *name, size_t *start, size_t *length)
{
    for (int i = 0; i < q->count; i++) {
        const struct term *t = &q->terms[i];
        if (t->negate || t->wildcard || t->path || t->kind != TERM_TEXT)
            continue;
        for (int a = 0; a < t->alt_count; a++) {
            const char *needle = t->alts[a];
            size_t n = strlen(needle);
            for (size_t k = 0; name[k]; k++) {
                size_t j = 0;
                while (j < n && fold((unsigned char)name[k + j]) == (unsigned char)needle[j])
                    j++;
                if (j == n && n > 0) {
                    *start = k;
                    *length = n;
                    return true;
                }
            }
        }
    }
    return false;
}

/* ---------------------------------------------------------- sorting -- */

static int compare(const struct index *ix, uint32_t a, uint32_t b, enum column column)
{
    const struct entry *x = &ix->entries[a], *y = &ix->entries[b];
    int c = 0;
    switch (column) {
    case COL_SIZE:
        c = x->size < y->size ? -1 : x->size > y->size;
        break;
    case COL_DATE:
        c = x->modified < y->modified ? -1 : x->modified > y->modified;
        break;
    case COL_PATH: {
        char p[SEARCH_PATH_MAX], r[SEARCH_PATH_MAX];
        index_folder(ix, a, p, sizeof p);
        index_folder(ix, b, r, sizeof r);
        c = name_compare(p, r);
        break;
    }
    default:
        break;
    }
    if (c == 0)
        c = name_compare(index_name(ix, a), index_name(ix, b));
    return c;
}

void sort_entries(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                  bool descending)
{
    if (count < 2)
        return;
    uint32_t *tmp = malloc(count * sizeof *tmp);
    if (tmp == NULL)
        return;
    /* Bottom-up merge sort (as music/library.c): stable, no recursion. */
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t lo = 0; lo < count; lo += 2 * width) {
            size_t mid = lo + width < count ? lo + width : count;
            size_t hi = lo + 2 * width < count ? lo + 2 * width : count;
            size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi) {
                int c = compare(ix, idx[i], idx[j], column);
                if (descending)
                    c = -c;
                tmp[o++] = c <= 0 ? idx[i++] : idx[j++];
            }
            while (i < mid)
                tmp[o++] = idx[i++];
            while (j < hi)
                tmp[o++] = idx[j++];
        }
        memcpy(idx, tmp, count * sizeof *idx);
    }
    free(tmp);
}

bool search_run(const struct index *ix, const struct query *q, enum column column,
                bool descending, uint32_t **out, size_t *count)
{
    *out = NULL;
    *count = 0;
    /* After a walk: name order for free. During one: the order found. */
    bool ordered = ix->by_name != NULL && !ix->walking;
    size_t total = ordered ? ix->by_name_count : ix->count;
    uint32_t *r = malloc((total + 1) * sizeof *r);
    if (r == NULL)
        return false;
    size_t n = 0;
    char path[SEARCH_PATH_MAX];
    for (size_t k = 0; k < total; k++) {
        uint32_t i = ordered ? ix->by_name[k] : (uint32_t)k;
        const struct entry *e = &ix->entries[i];
        if (e->parent == SEARCH_NO_PARENT)
            continue;
        const char *p = NULL;
        if (q->needs_path && index_path(ix, i, path, sizeof path))
            p = path;
        if (query_match(q, index_name(ix, i), p, e->is_dir))
            r[n++] = i;
    }
    /* While the walk goes on, a huge list is shown as found: sorting it
     * on every refresh would make typing slow. It is sorted at the end. */
    bool sort = ordered ? (column != COL_NAME || descending) : n <= 100000;
    if (sort)
        sort_entries(ix, r, n, column, descending);
    *out = r;
    *count = n;
    return true;
}
