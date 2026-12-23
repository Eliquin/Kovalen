/*
 * playlist.c - Music's playlists and its saved queue: named lists of song
 * paths, kept in one text file (/config/music-playlists.txt).
 *
 * WHY PATHS. A song's id is given out again on every start (library.c),
 * its path is what stays; a playlist keeps paths and the window finds the
 * songs by path. A song that is gone keeps its place (it may come back
 * with its disk) and is shown as missing; nothing is thrown away unasked.
 *
 * THE FILE is the library cache's kind of text: a first line naming the
 * format, then one line a record, fields split by tabs, with \t \n \r and
 * \\ escaped:
 *
 *   kovalen-music-playlists 1
 *   playlist <TAB> name
 *   song <TAB> /path
 *   queue <TAB> current index (-1: none)
 *   song <TAB> /path            (songs after "queue" are the queue's)
 *
 * It is outside data (a person can edit it, a disk can damage it), so the
 * reader trusts nothing: the file's size, the line's length, the number
 * of playlists and of songs in each, the name's bytes and the path's form
 * all have limits, and a line that breaks one is skipped and counted (the
 * window says how many) - never a crash, never a list without bounds. The
 * writer saves with file_save_atomic: a power cut leaves the old file or
 * the new one, never half of one.
 */
#include "core.h"

#define PLAYLISTS_MAGIC "kovalen-music-playlists 1"

/* --------------------------------------------------------------- names -- */

int playlist_name_check(const char *name, char *out, size_t size)
{
    if (name == NULL)
        return -EINVAL;
    while (*name == ' ')
        name++;
    size_t n = strlen(name);
    while (n > 0 && name[n - 1] == ' ')
        n--;
    if (n == 0)
        return -EINVAL;
    if (n >= PLAYLIST_NAME_MAX || n >= size)
        return -ENAMETOOLONG;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7F)
            return -EINVAL;                 /* no tabs, newlines or controls */
    }
    memcpy(out, name, n);
    out[n] = '\0';
    return 0;
}

long playlist_find(const struct playlists *pl, const char *name)
{
    for (size_t i = 0; i < pl->count; i++)
        if (strcmp(pl->lists[i].name, name) == 0)
            return (long)i;
    return -1;
}

/* ------------------------------------------------------------- editing -- */

static void list_free(struct playlist *p)
{
    for (size_t i = 0; i < p->count; i++)
        free(p->paths[i]);
    free(p->paths);
    p->paths = NULL;
    p->count = p->capacity = 0;
}

void playlists_free(struct playlists *pl)
{
    for (size_t i = 0; i < pl->count; i++)
        list_free(&pl->lists[i]);
    free(pl->lists);
    list_free(&pl->queue);
    uint32_t version = pl->version;
    memset(pl, 0, sizeof *pl);
    pl->version = version + 1;
    pl->queue_current = -1;
}

long playlist_create(struct playlists *pl, const char *name)
{
    char clean[PLAYLIST_NAME_MAX];
    int err = playlist_name_check(name, clean, sizeof clean);
    if (err < 0)
        return err;
    if (playlist_find(pl, clean) >= 0)
        return -EEXIST;
    if (pl->count >= PLAYLISTS_MAX)
        return -ENOSPC;
    if (pl->count == pl->capacity) {
        size_t cap = pl->capacity ? pl->capacity * 2 : 8;
        if (cap > PLAYLISTS_MAX)
            cap = PLAYLISTS_MAX;
        struct playlist *l = realloc(pl->lists, cap * sizeof *l);
        if (l == NULL)
            return -ENOMEM;
        pl->lists = l;
        pl->capacity = cap;
    }
    struct playlist *p = &pl->lists[pl->count];
    memset(p, 0, sizeof *p);
    memcpy(p->name, clean, strlen(clean) + 1);
    pl->version++;
    return (long)pl->count++;
}

int playlist_rename(struct playlists *pl, size_t index, const char *name)
{
    if (index >= pl->count)
        return -ENOENT;
    char clean[PLAYLIST_NAME_MAX];
    int err = playlist_name_check(name, clean, sizeof clean);
    if (err < 0)
        return err;
    long other = playlist_find(pl, clean);
    if (other >= 0 && (size_t)other != index)
        return -EEXIST;
    memcpy(pl->lists[index].name, clean, strlen(clean) + 1);
    pl->version++;
    return 0;
}

int playlist_delete(struct playlists *pl, size_t index)
{
    if (index >= pl->count)
        return -ENOENT;
    list_free(&pl->lists[index]);
    memmove(&pl->lists[index], &pl->lists[index + 1],
            (pl->count - index - 1) * sizeof pl->lists[0]);
    pl->count--;
    pl->version++;
    return 0;
}

static int path_check(const char *path)
{
    if (path == NULL || path[0] != '/')
        return -EINVAL;
    size_t n = strnlen(path, MUSIC_PATH_MAX);
    if (n >= MUSIC_PATH_MAX)
        return -ENAMETOOLONG;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)path[i] < 0x20)
            return -EINVAL;
    return 0;
}

int playlist_add_path(struct playlist *p, const char *path)
{
    int err = path_check(path);
    if (err < 0)
        return err;
    if (p->count >= PLAYLIST_SONGS_MAX)
        return -ENOSPC;
    if (p->count == p->capacity) {
        size_t cap = p->capacity ? p->capacity * 2 : 32;
        if (cap > PLAYLIST_SONGS_MAX)
            cap = PLAYLIST_SONGS_MAX;
        char **n = realloc(p->paths, cap * sizeof *n);
        if (n == NULL)
            return -ENOMEM;
        p->paths = n;
        p->capacity = cap;
    }
    size_t n = strlen(path) + 1;
    char *copy = malloc(n);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, path, n);
    p->paths[p->count++] = copy;
    return 0;
}

bool playlist_remove_at(struct playlist *p, size_t at)
{
    if (at >= p->count)
        return false;
    free(p->paths[at]);
    memmove(&p->paths[at], &p->paths[at + 1], (p->count - at - 1) * sizeof p->paths[0]);
    p->count--;
    return true;
}

bool playlist_move(struct playlist *p, size_t from, size_t to)
{
    if (from >= p->count || to >= p->count || from == to)
        return false;
    char *moving = p->paths[from];
    if (from < to)
        memmove(&p->paths[from], &p->paths[from + 1], (to - from) * sizeof p->paths[0]);
    else
        memmove(&p->paths[to + 1], &p->paths[to], (from - to) * sizeof p->paths[0]);
    p->paths[to] = moving;
    return true;
}

/* ------------------------------------------------------------- reading -- */

/* One line's fields, unescaped in place; at most `max`. A field past
 * `max` makes the line bad (-1). */
static int split(char *line, char **fields, int max)
{
    int n = 0;
    char *o = line;
    fields[n++] = o;
    for (char *p = line; *p; p++) {
        if (*p == '\t') {
            *o++ = '\0';
            if (n == max)
                return -1;
            fields[n++] = o;
        } else if (*p == '\\' && p[1] != '\0') {
            p++;
            *o++ = *p == 't' ? '\t' : *p == 'n' ? '\n' : *p == 'r' ? '\r' : *p;
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
    return n;
}

int playlists_parse(struct playlists *pl, char *text, size_t size, size_t *skipped)
{
    *skipped = 0;
    playlists_free(pl);
    if (size > PLAYLISTS_FILE_MAX)
        return -EFBIG;
    char *end = text + size;
    char *nl = memchr(text, '\n', size);
    size_t magic = strlen(PLAYLISTS_MAGIC);
    size_t first = nl != NULL ? (size_t)(nl - text) : 0;
    if (first > 0 && text[first - 1] == '\r')
        first--;                            /* a file edited elsewhere */
    if (nl == NULL || first != magic || memcmp(text, PLAYLISTS_MAGIC, magic) != 0)
        return -EINVAL;                     /* not ours, or a newer format */
    /* where "song" lines go: a playlist, the queue, or nowhere (after a
     * playlist that was refused: its songs are skipped with it) */
    struct playlist *into = NULL;
    for (char *line = nl + 1; line < end;) {
        char *stop = memchr(line, '\n', (size_t)(end - line));
        if (stop == NULL) {
            /* The writer ends every line with \n (and saves atomically),
             * so a last line without one was cut: "song\t/disk0/Mus"
             * would be a wrong path. Left out and counted. */
            if (skipped != NULL)
                (*skipped)++;
            break;
        }
        *stop = '\0';
        size_t length = (size_t)(stop - line);
        char *next = stop + 1;
        if (length > 0 && line[length - 1] == '\r')
            line[--length] = '\0';
        if (length == 0) {
            line = next;
            continue;
        }
        if (memchr(line, '\0', length) != NULL || length > PLAYLIST_LINE_MAX) {
            (*skipped)++;
            line = next;
            continue;
        }
        char *f[3];
        int n = split(line, f, 3);
        bool ok = false;
        if (n == 2 && strcmp(f[0], "playlist") == 0) {
            long at = playlist_create(pl, f[1]);
            into = at >= 0 ? &pl->lists[at] : NULL;
            ok = at >= 0;
        } else if (n == 2 && strcmp(f[0], "queue") == 0) {
            int64_t current = 0;
            ok = parse_int(f[1], &current) && current >= -1 && current < PLAYLIST_SONGS_MAX &&
                 !pl->has_queue;
            if (ok) {
                pl->has_queue = true;
                pl->queue_current = (long)current;
                into = &pl->queue;
            } else {
                into = NULL;
            }
        } else if (n == 2 && strcmp(f[0], "song") == 0 && into != NULL) {
            ok = playlist_add_path(into, f[1]) == 0;
        }
        if (!ok)
            (*skipped)++;
        line = next;
    }
    if (pl->has_queue && pl->queue_current >= (long)pl->queue.count)
        pl->queue_current = pl->queue.count > 0 ? 0 : -1;
    pl->version++;
    return 0;
}

int playlists_load(struct playlists *pl, const char *path, size_t *skipped)
{
    *skipped = 0;
    struct mreader r;
    int err = mr_open_file(&r, path);
    if (err < 0)
        return err;
    if (r.size > PLAYLISTS_FILE_MAX) {
        mr_close(&r);
        return -EFBIG;
    }
    char *text = malloc((size_t)r.size + 1);
    if (text == NULL) {
        mr_close(&r);
        return -ENOMEM;
    }
    size_t size = mr_read(&r, text, (size_t)r.size);
    int read_error = r.error;
    uint64_t expected = r.size;             /* mr_close clears the reader */
    mr_close(&r);
    if (read_error < 0 || size != expected) {
        /* Half a file parsed as a whole would be saved back without the
         * rest: refused, and the file is kept (playlists_start). */
        free(text);
        return read_error < 0 ? read_error : -EIO;
    }
    text[size] = '\0';
    err = playlists_parse(pl, text, size, skipped);
    free(text);
    return err;
}

/* ------------------------------------------------------------- writing -- */

struct out {
    char  *data;
    size_t len, cap;
    bool   failed;
};

static void put(struct out *o, const char *s, size_t n)
{
    if (o->failed)
        return;
    if (o->len + n + 1 > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 4096;
        while (cap < o->len + n + 1)
            cap *= 2;
        char *p = cap > PLAYLISTS_FILE_MAX ? NULL : realloc(o->data, cap);
        if (p == NULL) {
            o->failed = true;
            return;
        }
        o->data = p;
        o->cap = cap;
    }
    memcpy(o->data + o->len, s, n);
    o->len += n;
}

static void put_record(struct out *o, const char *kind, const char *value)
{
    put(o, kind, strlen(kind));
    put(o, "\t", 1);
    for (const char *s = value; *s; s++) {
        const char *e = *s == '\t' ? "\\t" : *s == '\n' ? "\\n" : *s == '\r' ? "\\r"
                      : *s == '\\' ? "\\\\" : NULL;
        if (e != NULL)
            put(o, e, 2);
        else
            put(o, s, 1);
    }
    put(o, "\n", 1);
}

int playlists_text(const struct playlists *pl, char **text, size_t *size)
{
    struct out o = { 0 };
    put(&o, PLAYLISTS_MAGIC "\n", strlen(PLAYLISTS_MAGIC) + 1);
    for (size_t i = 0; i < pl->count; i++) {
        put_record(&o, "playlist", pl->lists[i].name);
        for (size_t k = 0; k < pl->lists[i].count; k++)
            put_record(&o, "song", pl->lists[i].paths[k]);
    }
    if (pl->has_queue) {
        char n[24];
        snprintf(n, sizeof n, "%ld", pl->queue_current);
        put_record(&o, "queue", n);
        for (size_t k = 0; k < pl->queue.count; k++)
            put_record(&o, "song", pl->queue.paths[k]);
    }
    if (o.failed) {
        free(o.data);
        return -ENOMEM;
    }
    *text = o.data;
    *size = o.len;
    return 0;
}

int playlists_save(const struct playlists *pl, const char *path)
{
    char *text;
    size_t size;
    int err = playlists_text(pl, &text, &size);
    if (err < 0)
        return err;
    err = file_save_atomic(path, text, size);
    free(text);
    return err;
}
