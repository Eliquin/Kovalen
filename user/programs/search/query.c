/*
 * query.c - what the words in the search box mean, and running a search
 * and sorting its results (search.h has the syntax).
 *
 * A search goes through the index's name order (index.c) and keeps what
 * matches, so the results are in name order for nothing; most searches
 * only ever look at the names, never at an entry, whose fields are read
 * only for file:/folder:, ext: or a path. Sorting by path compares the
 * folders' places in the tree (two numbers), sorting by name the other
 * way round turns the list over, and typing more of a word looks only
 * through what the shorter word found (search_state).
 */
#include "search.h"

/* Upper-case ASCII to lower case; everything else as it is. */
static const uint8_t fold_table[256] = {
#define R(x) x, x + 1, x + 2, x + 3, x + 4, x + 5, x + 6, x + 7
    R(0), R(8), R(16), R(24), R(32), R(40), R(48), R(56),
    64, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
    'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 91, 92, 93, 94, 95,
    R(96), R(104), R(112), R(120), R(128), R(136), R(144), R(152), R(160), R(168), R(176),
    R(184), R(192), R(200), R(208), R(216), R(224), R(232), R(240), R(248),
#undef R
};

static inline int fold(int c)
{
    return fold_table[(uint8_t)c];
}

int search_name_compare(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = fold((unsigned char)*a), y = fold((unsigned char)*b);
        if (x != y || x == 0)
            return x - y;
    }
}

/* Case-insensitive substring search (needle already lower case). The
 * first letter is looked for in both cases at once: most of a name is
 * passed over by that one test. */
static bool contains(const char *haystack, const char *needle)
{
    int first = (unsigned char)needle[0];
    if (first == 0)
        return true;
    int other = first >= 'a' && first <= 'z' ? first - 32 : first;
    const char *rest = needle + 1;
    for (const unsigned char *h = (const unsigned char *)haystack; *h; h++) {
        if (*h != first && *h != other)
            continue;
        const unsigned char *a = h + 1;
        const unsigned char *b = (const unsigned char *)rest;
        while (*b && fold_table[*a] == *b) {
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
            if (search_name_compare(ext, t->alts[i]) == 0)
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

/* ---------------------------------------------------- narrowing down -- */

static bool same_term(const struct term *a, const struct term *b)
{
    if (a->kind != b->kind || a->negate != b->negate || a->path != b->path ||
        a->wildcard != b->wildcard || a->alt_count != b->alt_count)
        return false;
    for (int i = 0; i < a->alt_count; i++)
        if (strcmp(a->alts[i], b->alts[i]) != 0)
            return false;
    return true;
}

/* Plain words only (no wildcard, no ext:): does every alternative of
 * `narrow` contain one of `wide`'s? Then whatever narrow finds, wide
 * finds. */
static bool words_within(const struct term *narrow, const struct term *wide)
{
    if (narrow->kind != TERM_TEXT || wide->kind != TERM_TEXT || narrow->wildcard ||
        wide->wildcard || narrow->path != wide->path || narrow->alt_count == 0)
        return false;
    for (int i = 0; i < narrow->alt_count; i++) {
        bool found = false;
        for (int j = 0; j < wide->alt_count && !found; j++)
            found = strstr(narrow->alts[i], wide->alts[j]) != NULL;
        if (!found)
            return false;
    }
    return true;
}

static bool term_within(const struct term *narrow, const struct term *wide)
{
    if (same_term(narrow, wide))
        return true;
    if (narrow->negate != wide->negate)
        return false;
    /* "!ab" leaves out more than "!abc": the other way round. */
    return narrow->negate ? words_within(wide, narrow) : words_within(narrow, wide);
}

bool query_narrows(const struct query *narrow, const struct query *wide)
{
    if ((wide->files_only && !narrow->files_only) || (wide->folders_only && !narrow->folders_only))
        return false;
    if (narrow->count < wide->count)
        return false;
    /* Typing more keeps the old words where they were; new words only
     * add conditions. */
    for (int i = 0; i < wide->count; i++)
        if (!term_within(&narrow->terms[i], &wide->terms[i]))
            return false;
    return true;
}

/* ---------------------------------------------------------- matching -- */

/*
 * A query made ready for one index. A path word without '/' and without
 * wildcards is in a path exactly when it is in one of the path's names,
 * so for those each folder gets a flag - "the word is somewhere in this
 * folder's path" - computed once, in the order of the entries (a folder
 * always comes before what is in it), and no path is ever built. Other
 * path words build the path, once per entry.
 */
struct prepared {
    const struct query *q;
    const struct index *ix;
    uint8_t *above[QUERY_MAX_TERMS];    /* per folder: the word is in its path */
    bool     needs_entry;               /* file:, folder:, ext:, a path word  */
};

static bool name_has_word(const struct term *t, const char *name)
{
    for (int a = 0; a < t->alt_count; a++)
        if (contains(name, t->alts[a]))
            return true;
    return false;
}

static bool simple_path_word(const struct term *t)
{
    if (t->kind != TERM_TEXT || !t->path || t->wildcard)
        return false;
    for (int a = 0; a < t->alt_count; a++)
        if (strchr(t->alts[a], '/') != NULL)
            return false;
    return true;
}

static void prepare_free(struct prepared *p)
{
    for (int i = 0; i < QUERY_MAX_TERMS; i++)
        free(p->above[i]);
}

static void prepare(struct prepared *p, const struct index *ix, const struct query *q)
{
    memset(p, 0, sizeof *p);
    p->q = q;
    p->ix = ix;
    p->needs_entry = q->files_only || q->folders_only || q->needs_path;
    for (int i = 0; i < q->count; i++) {
        const struct term *t = &q->terms[i];
        if (t->kind == TERM_EXT)
            p->needs_entry = true;
        if (!simple_path_word(t))
            continue;
        uint8_t *above = malloc(ix->count + 1);
        if (above == NULL)
            continue;                           /* the slow way, then */
        char path[SEARCH_PATH_MAX];
        for (size_t k = 0; k < ix->count; k++) {
            const struct entry *e = &ix->entries[k];
            if (!entry_is_dir(e))
                above[k] = 0;
            else if (e->parent == SEARCH_NO_PARENT || e->parent >= k)
                /* A root (named by its path), or out of order. */
                above[k] = index_path(ix, (uint32_t)k, path, sizeof path) &&
                           name_has_word(t, path);
            else
                above[k] = above[e->parent] || name_has_word(t, index_name(ix, (uint32_t)k));
        }
        p->above[i] = above;
    }
}

static bool prepared_match(const struct prepared *p, uint32_t i)
{
    const struct query *q = p->q;
    const struct index *ix = p->ix;
    const char *name = index_name(ix, i);
    bool is_dir = false;
    uint32_t parent = SEARCH_NO_PARENT;
    if (p->needs_entry) {
        const struct entry *e = &ix->entries[i];
        is_dir = entry_is_dir(e);
        parent = e->parent;
        if ((q->files_only && is_dir) || (q->folders_only && !is_dir))
            return false;
    }
    char path[SEARCH_PATH_MAX];
    int have_path = 0;                          /* 1 built, 2 too long */
    for (int k = 0; k < q->count; k++) {
        const struct term *t = &q->terms[k];
        bool m;
        if (t->path && p->above[k] != NULL) {
            m = (parent != SEARCH_NO_PARENT && p->above[k][parent]) || name_has_word(t, name);
        } else if (t->path) {
            if (have_path == 0)
                have_path = index_path(ix, i, path, sizeof path) ? 1 : 2;
            m = term_match(t, name, have_path == 1 ? path : NULL, is_dir);
        } else {
            m = term_match(t, name, NULL, is_dir);
        }
        if (m == t->negate)
            return false;
    }
    return true;
}

/* ---------------------------------------------------------- sorting -- */

static int compare_slow(const struct index *ix, uint32_t a, uint32_t b, enum column column)
{
    const struct entry *x = &ix->entries[a], *y = &ix->entries[b];
    int c = 0;
    switch (column) {
    case COL_SIZE: {
        uint64_t sx = entry_is_dir(x) ? 0 : x->size, sy = entry_is_dir(y) ? 0 : y->size;
        c = sx < sy ? -1 : sx > sy;
        break;
    }
    case COL_DATE:
        c = x->modified < y->modified ? -1 : x->modified > y->modified;
        break;
    case COL_PATH: {
        char p[SEARCH_PATH_MAX], r[SEARCH_PATH_MAX];
        index_folder(ix, a, p, sizeof p);
        index_folder(ix, b, r, sizeof r);
        c = search_name_compare(p, r);
        break;
    }
    default:
        break;
    }
    if (c == 0)
        c = search_name_compare(index_name(ix, a), index_name(ix, b));
    return c;
}

/* The number an entry sorts by in a finished index. */
static uint64_t sort_key(const struct index *ix, uint32_t i, enum column column)
{
    const struct entry *e = &ix->entries[i];
    switch (column) {
    case COL_SIZE: return entry_is_dir(e) ? 0 : e->size;
    case COL_DATE: return e->modified;
    case COL_PATH: return e->parent != SEARCH_NO_PARENT ? ix->entries[e->parent].size : 0;
    default:       return e->name;  /* the names pool is in name order */
    }
}

struct keyed {
    uint64_t key;
    uint32_t i;
};

/* Stable merge sort of the keys: equal keys keep the order they came in -
 * the name order, for a search's results. */
static bool sort_keyed(struct keyed *k, size_t n)
{
    struct keyed *tmp = malloc(n * sizeof *tmp);
    if (tmp == NULL)
        return false;
    struct keyed *from = k, *to = tmp;
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi)
                to[o++] = from[j].key < from[i].key ? from[j++] : from[i++];
            while (i < mid)
                to[o++] = from[i++];
            while (j < hi)
                to[o++] = from[j++];
        }
        struct keyed *t = from;
        from = to;
        to = t;
    }
    if (from != k)
        memcpy(k, from, n * sizeof *k);
    free(tmp);
    return true;
}

static void reverse(uint32_t *idx, size_t count)
{
    for (size_t a = 0, b = count; a + 1 < b; a++, b--) {
        uint32_t t = idx[a];
        idx[a] = idx[b - 1];
        idx[b - 1] = t;
    }
}

/* Sort by one number per entry (descending: the number turned over, so
 * equal ones stay in the order they came). */
static bool sort_by_key(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                        bool descending)
{
    struct keyed *k = malloc(count * sizeof *k);
    if (k == NULL)
        return false;
    for (size_t i = 0; i < count; i++) {
        uint64_t key = sort_key(ix, idx[i], column);
        k[i].key = descending ? ~key : key;
        k[i].i = idx[i];
    }
    bool ok = sort_keyed(k, count);
    if (ok)
        for (size_t i = 0; i < count; i++)
            idx[i] = k[i].i;
    free(k);
    return ok;
}

/* idx is in name order (a search of a finished index). */
static bool sort_ordered(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                         bool descending)
{
    if (column == COL_NAME) {
        if (descending)
            reverse(idx, count);
        return true;
    }
    return sort_by_key(ix, idx, count, column, descending);
}

void sort_entries(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                  bool descending)
{
    if (count < 2)
        return;
    /* A finished index: into name order (a name's offset in the pool is
     * its place in that order), then by the column's number. */
    if (ix->ordered && !ix->walking && sort_by_key(ix, idx, count, COL_NAME, false) &&
        sort_ordered(ix, idx, count, column, descending))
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
                int c = compare_slow(ix, idx[i], idx[j], column);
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

/* ------------------------------------------------------------ search -- */

bool search_run(const struct index *ix, const struct query *q, enum column column,
                bool descending, uint32_t **out, size_t *count)
{
    *out = NULL;
    *count = 0;
    /* After a walk: name order for free. During one: the order found. */
    bool ordered = ix->ordered && ix->by_name != NULL && !ix->walking;
    size_t total = ordered ? ix->by_name_count : ix->count;
    uint32_t *r = malloc((total + 1) * sizeof *r);
    if (r == NULL)
        return false;
    struct prepared p;
    prepare(&p, ix, q);
    size_t n = 0;
    if (ordered && q->count == 0 && !p.needs_entry) {
        memcpy(r, ix->by_name, total * sizeof *r);      /* everything */
        n = total;
    } else {
        for (size_t k = 0; k < total; k++) {
            uint32_t i = ordered ? ix->by_name[k] : (uint32_t)k;
            if (!ordered && ix->entries[i].parent == SEARCH_NO_PARENT)
                continue;
            if (prepared_match(&p, i))
                r[n++] = i;
        }
    }
    prepare_free(&p);
    if (ordered) {
        sort_ordered(ix, r, n, column, descending);
    } else if (n <= (column == COL_PATH ? 20000u : 100000u)) {
        /* While the walk goes on, a huge list is shown as found: sorting
         * it on every refresh would make typing slow. It is sorted at the
         * end. */
        sort_entries(ix, r, n, column, descending);
    }
    *out = r;
    *count = n;
    return true;
}

void search_state_init(struct search_state *st)
{
    memset(st, 0, sizeof *st);
}

void search_state_free(struct search_state *st)
{
    free(st->results);
    search_state_init(st);
}

void search_state_reset(struct search_state *st)
{
    st->valid = false;
}

bool search_state_run(struct search_state *st, const struct index *ix, const char *text,
                      enum column column, bool descending)
{
    struct query q;
    query_parse(&q, text);
    st->narrowed = false;
    bool same_index = st->valid && st->ix == ix && st->version == ix->version;
    if (same_index && query_narrows(&q, &st->query)) {
        /* Only what the last search found can match: look through that,
         * keeping its order. */
        struct prepared p;
        prepare(&p, ix, &q);
        size_t n = 0;
        for (size_t k = 0; k < st->count; k++)
            if (prepared_match(&p, st->results[k]))
                st->results[n++] = st->results[k];
        prepare_free(&p);
        st->count = n;
        st->narrowed = true;
        if (column != st->column || descending != st->descending) {
            if (column == st->column && column == COL_NAME && ix->ordered && !ix->walking)
                reverse(st->results, st->count);    /* the other way round */
            else
                sort_entries(ix, st->results, st->count, column, descending);
        }
    } else {
        uint32_t *r;
        size_t n;
        if (!search_run(ix, &q, column, descending, &r, &n))
            return false;
        free(st->results);
        st->results = r;
        st->count = n;
    }
    strlcpy(st->text, text, sizeof st->text);
    st->query = q;
    st->column = column;
    st->descending = descending;
    st->ix = ix;
    st->version = ix->version;
    st->valid = true;
    return true;
}
