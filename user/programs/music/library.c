/*
 * library.c - the songs Music knows: scanning folders a little at a time,
 * the cache that makes the next start instant, and the views (sorting,
 * searching, albums, artists, folders).
 *
 * SCANNING never blocks the window: library_scan_step() reads directory
 * entries and probes files only until its time budget is spent, then
 * returns; the event loop calls it again between frames. The walk is
 * depth first with an explicit stack of open directories. A file whose
 * size and date match the cache isn't opened at all, so a rescan of an
 * unchanged library costs one directory listing per folder. Songs whose
 * files are gone are removed when the walk ends - unless their library
 * folder could not be read at all (an unplugged disk): those are kept.
 *
 * THE CACHE (/config/music-library.txt) is plain text, one line per song,
 * fields separated by tabs (tabs, newlines and backslashes inside a
 * field are escaped as \t \n \\). It is saved atomically: written to
 * .new, synced, the old file renamed to .old, .new renamed into place,
 * .old deleted - a crash at any point leaves one whole file, and loading
 * finishes an interrupted save.
 */
#include "core.h"

#define CACHE_MAGIC     "kovalen-music-library 2"   /* 2: PNG/JPEG/GIF covers */
#define CACHE_MAX       (32u << 20)
#define SONG_FIELDS     20

/* ------------------------------------------------------------- text -- */

char *text_dup(const char *s)
{
    if (s == NULL || s[0] == '\0')
        return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p != NULL)
        memcpy(p, s, n);
    return p;
}

static int fold(int c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

int text_compare(const char *a, const char *b)
{
    a = a ? a : "";
    b = b ? b : "";
    /* Empty last: an untitled album doesn't head the list. */
    if (!*a || !*b)
        return (*a == '\0') - (*b == '\0');
    for (;; a++, b++) {
        int x = fold((unsigned char)*a), y = fold((unsigned char)*b);
        if (x != y || x == 0)
            return x - y;
    }
}

bool text_contains(const char *haystack, const char *needle)
{
    if (needle == NULL || needle[0] == '\0')
        return true;
    if (haystack == NULL)
        return false;
    size_t n = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < n && h[i] && fold((unsigned char)h[i]) == fold((unsigned char)needle[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

const char *song_title(const struct song *s)
{
    return s->title ? s->title : base_name(s->path);
}

const char *song_artist(const struct song *s)
{
    return s->artist ? s->artist : s->album_artist ? s->album_artist : "Unknown artist";
}

const char *song_album(const struct song *s)
{
    return s->album ? s->album : "Unknown album";
}

void format_duration(uint32_t ms, char *out, size_t size)
{
    uint32_t s = ms / 1000;
    if (s >= 3600)
        snprintf(out, size, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, size, "%u:%02u", s / 60, s % 60);
}

bool song_matches(const struct song *s, const char *search)
{
    if (search == NULL || search[0] == '\0')
        return true;
    return text_contains(song_title(s), search) || text_contains(s->artist, search) ||
           text_contains(s->album, search) || text_contains(s->album_artist, search) ||
           text_contains(s->genre, search) || text_contains(base_name(s->path), search);
}

/* ------------------------------------------------------------ songs -- */

void library_init(struct library *lib)
{
    memset(lib, 0, sizeof *lib);
    lib->next_id = 1;
}

static void song_free(struct song *s)
{
    free(s->path);
    free(s->title);
    free(s->artist);
    free(s->album);
    free(s->album_artist);
    free(s->genre);
    memset(s, 0, sizeof *s);
}

void library_scan_cancel(struct library *lib)
{
    for (int i = 0; i < lib->depth; i++)
        handle_close(lib->stack[i].handle);
    lib->depth = 0;
    lib->scanning = false;
}

void library_free(struct library *lib)
{
    library_scan_cancel(lib);
    for (size_t i = 0; i < lib->count; i++)
        song_free(&lib->songs[i]);
    free(lib->songs);
    for (size_t i = 0; i < lib->folder_count; i++)
        free(lib->folders[i]);
    free(lib->hash);
    memset(lib, 0, sizeof *lib);
}

static uint32_t hash_path(const char *s)
{
    uint32_t h = 2166136261u;                       /* FNV-1a */
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

/* Slots hold index + 1 (0 = empty). */
static void hash_insert(struct library *lib, size_t index)
{
    size_t mask = lib->hash_cap - 1;
    size_t at = hash_path(lib->songs[index].path) & mask;
    while (lib->hash[at] != 0)
        at = (at + 1) & mask;
    lib->hash[at] = (uint32_t)index + 1;
}

static bool hash_rebuild(struct library *lib, size_t want)
{
    size_t cap = 1024;
    while (cap < want * 2)
        cap *= 2;
    if (cap != lib->hash_cap) {
        uint32_t *h = malloc(cap * sizeof *h);
        if (h == NULL)
            return false;
        free(lib->hash);
        lib->hash = h;
        lib->hash_cap = cap;
    }
    memset(lib->hash, 0, lib->hash_cap * sizeof *lib->hash);
    for (size_t i = 0; i < lib->count; i++)
        hash_insert(lib, i);
    return true;
}

long library_find_path(const struct library *lib, const char *path)
{
    if (lib->hash_cap == 0)
        return -1;
    size_t mask = lib->hash_cap - 1;
    for (size_t at = hash_path(path) & mask; lib->hash[at] != 0; at = (at + 1) & mask) {
        size_t i = lib->hash[at] - 1;
        if (strcmp(lib->songs[i].path, path) == 0)
            return (long)i;
    }
    return -1;
}

long library_find_id(const struct library *lib, uint32_t id)
{
    /* Ids only grow and songs keep their order: a binary search. */
    size_t lo = 0, hi = lib->count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (lib->songs[mid].id < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < lib->count && lib->songs[lo].id == id ? (long)lo : -1;
}

void library_song_from_meta(struct song *s, const char *path, const struct track_meta *m)
{
    uint32_t id = s->id;
    bool transient = s->transient;
    song_free(s);
    s->id = id;
    s->transient = transient;
    s->path = text_dup(path);
    s->title = text_dup(m->tags.title);
    s->artist = text_dup(m->tags.artist);
    s->album = text_dup(m->tags.album);
    s->album_artist = text_dup(m->tags.album_artist);
    s->genre = text_dup(m->tags.genre);
    s->track = m->tags.track;
    s->disc = m->tags.disc;
    s->year = m->tags.year;
    s->duration_ms = m->duration_ms;
    s->rate = m->info.rate;
    s->bitrate = m->info.bitrate;
    s->channels = m->info.channels;
    s->bits = m->info.bits;
    s->format = (uint8_t)m->info.format;
    s->error = (int16_t)(m->error < -32000 ? -32000 : m->error);
    s->file_size = m->file_size;
    s->modified = m->modified;
    s->cover_offset = m->tags.cover_offset;
    s->cover_size = m->tags.cover_size;
}

/* A new song slot at the end (id given), or NULL. */
static struct song *append_song(struct library *lib)
{
    if (lib->count >= LIBRARY_MAX_SONGS)
        return NULL;
    if (lib->count == lib->capacity) {
        size_t cap = lib->capacity ? lib->capacity * 2 : 256;
        struct song *p = realloc(lib->songs, cap * sizeof *p);
        if (p == NULL)
            return NULL;
        lib->songs = p;
        lib->capacity = cap;
    }
    if (lib->count * 2 + 2 > lib->hash_cap && !hash_rebuild(lib, lib->count + 1))
        return NULL;
    struct song *s = &lib->songs[lib->count];
    memset(s, 0, sizeof *s);
    s->id = lib->next_id++;
    return s;
}

/* The new song at the end is complete: index it. */
static void commit_song(struct library *lib)
{
    lib->count++;
    hash_insert(lib, lib->count - 1);
    lib->version++;
}

long library_add_file(struct library *lib, const char *path, bool transient)
{
    long found = library_find_path(lib, path);
    if (found >= 0) {
        if (!transient)
            lib->songs[found].transient = false;
        return found;
    }
    struct track_meta m;
    probe_file(path, &m);
    if (m.error == -ENOENT || m.error == -EISDIR || m.error == -EACCES)
        return m.error;
    struct song *s = append_song(lib);
    if (s == NULL)
        return -ENOMEM;
    s->transient = transient;
    library_song_from_meta(s, path, &m);
    if (s->path == NULL) {
        song_free(s);
        return -ENOMEM;
    }
    commit_song(lib);
    if (!transient)
        lib->dirty = true;
    return (long)lib->count - 1;
}

/* Remove the songs for which keep[i] is false. */
static void remove_songs(struct library *lib, const bool *keep)
{
    size_t o = 0;
    for (size_t i = 0; i < lib->count; i++) {
        if (keep[i])
            lib->songs[o++] = lib->songs[i];
        else
            song_free(&lib->songs[i]);
    }
    if (o != lib->count) {
        lib->count = o;
        hash_rebuild(lib, o);
        lib->version++;
        lib->dirty = true;
    }
}

/* ---------------------------------------------------------- folders -- */

/* Is `path` the folder `dir` or inside it? */
static bool path_inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 0 && dir[n - 1] == '/')
        n--;
    return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

bool library_in_folders(const struct library *lib, const char *path)
{
    for (size_t i = 0; i < lib->folder_count; i++)
        if (path_inside(path, lib->folders[i]))
            return true;
    return false;
}

int library_add_folder(struct library *lib, const char *path)
{
    if (path == NULL || path[0] != '/')
        return -EINVAL;
    char clean[MUSIC_PATH_MAX];
    if (strlcpy(clean, path, sizeof clean) >= sizeof clean)
        return -ENAMETOOLONG;
    size_t n = strlen(clean);
    while (n > 1 && clean[n - 1] == '/')
        clean[--n] = '\0';
    for (size_t i = 0; i < lib->folder_count; i++)
        if (strcmp(lib->folders[i], clean) == 0)
            return -EEXIST;
    if (lib->folder_count == LIBRARY_MAX_FOLDERS)
        return -ENOSPC;
    char *copy = text_dup(clean);
    if (copy == NULL)
        return -ENOMEM;
    lib->folders[lib->folder_count++] = copy;
    lib->dirty = true;
    /* Songs opened directly from there now belong to the library. */
    for (size_t i = 0; i < lib->count; i++)
        if (lib->songs[i].transient && path_inside(lib->songs[i].path, clean))
            lib->songs[i].transient = false;
    return 0;
}

bool library_remove_folder(struct library *lib, size_t index)
{
    if (index >= lib->folder_count)
        return false;
    library_scan_cancel(lib);
    free(lib->folders[index]);
    memmove(lib->folders + index, lib->folders + index + 1,
            (lib->folder_count - index - 1) * sizeof lib->folders[0]);
    lib->folder_count--;
    bool *keep = malloc(lib->count * sizeof *keep + 1);
    if (keep != NULL) {
        for (size_t i = 0; i < lib->count; i++)
            keep[i] = lib->songs[i].transient || library_in_folders(lib, lib->songs[i].path);
        remove_songs(lib, keep);
        free(keep);
    }
    lib->dirty = true;
    return true;
}

/* --------------------------------------------------------- scanning -- */

static bool push_dir(struct library *lib, const char *path)
{
    if (lib->depth >= SCAN_MAX_DEPTH)
        return false;
    int handle = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (handle < 0)
        return false;
    struct scan_dir *d = &lib->stack[lib->depth++];
    d->handle = handle;
    strlcpy(d->path, path, sizeof d->path);
    strlcpy(lib->scan_now, path, sizeof lib->scan_now);
    return true;
}

static void pop_dir(struct library *lib)
{
    handle_close(lib->stack[--lib->depth].handle);
}

void library_scan_start(struct library *lib)
{
    library_scan_cancel(lib);
    for (size_t i = 0; i < lib->count; i++)
        lib->songs[i].seen = false;
    lib->scanning = true;
    lib->scan_folder = 0;
    lib->scan_found = lib->scan_probed = lib->scan_removed = 0;
    lib->scan_now[0] = '\0';
}

/* The walk is over: drop what wasn't found. */
static void scan_finish(struct library *lib)
{
    lib->scanning = false;
    lib->scan_now[0] = '\0';
    bool *keep = malloc(lib->count * sizeof *keep + 1);
    if (keep == NULL)
        return;
    size_t before = lib->count;
    for (size_t i = 0; i < lib->count; i++) {
        const struct song *s = &lib->songs[i];
        keep[i] = s->seen || s->transient || !library_in_folders(lib, s->path);
    }
    remove_songs(lib, keep);
    free(keep);
    lib->scan_removed = (uint32_t)(before - lib->count);
}

/* One directory entry found by the walk. */
static void scan_entry(struct library *lib, const char *dir, const struct file_entry *e)
{
    if (e->name[0] == '.' )
        return;                             /* ".", "..", and hidden ones */
    char path[MUSIC_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", e->name);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    if (e->type == FILE_TYPE_DIR) {
        push_dir(lib, path);
        return;
    }
    if (e->type != FILE_TYPE_FILE || !format_audio_name(e->name))
        return;
    lib->scan_found++;
    long i = library_find_path(lib, path);
    if (i >= 0) {
        struct song *s = &lib->songs[i];
        s->seen = true;
        s->transient = false;
        if (s->file_size == e->size && s->modified == e->modified)
            return;                         /* unchanged since the cache */
        struct track_meta m;
        probe_file(path, &m);
        lib->scan_probed++;
        library_song_from_meta(s, path, &m);
        s->seen = true;
        lib->version++;
        lib->dirty = true;
        return;
    }
    lib->scan_probed++;
    i = library_add_file(lib, path, false);
    if (i >= 0)
        lib->songs[i].seen = true;
}

bool library_scan_step(struct library *lib, uint32_t budget_ms)
{
    if (!lib->scanning)
        return false;
    uint64_t start = uptime_ms();
    do {
        if (lib->depth == 0) {
            if (lib->scan_folder >= lib->folder_count) {
                scan_finish(lib);
                return false;
            }
            const char *root = lib->folders[lib->scan_folder++];
            if (!push_dir(lib, root)) {
                /* Can't be read now (a disk not there?): keep its songs. */
                for (size_t i = 0; i < lib->count; i++)
                    if (path_inside(lib->songs[i].path, root))
                        lib->songs[i].seen = true;
            }
            continue;
        }
        struct scan_dir *d = &lib->stack[lib->depth - 1];
        struct file_entry e;
        int r = dir_read(d->handle, &e);
        if (r <= 0) {
            pop_dir(lib);
            continue;
        }
        e.name[sizeof e.name - 1] = '\0';
        char dir[MUSIC_PATH_MAX];
        strlcpy(dir, d->path, sizeof dir);      /* push_dir may move on */
        scan_entry(lib, dir, &e);
    } while (uptime_ms() - start < budget_ms);
    return true;
}

/* ------------------------------------------------------------- views -- */

/* Three-way comparisons of numbers. */
#define CMP(a, b) ((a) < (b) ? -1 : (a) > (b) ? 1 : 0)

static int compare_songs(const struct song *a, const struct song *b, enum sort_column column)
{
    int c = 0;
    switch (column) {
    case SORT_TITLE:
        c = text_compare(song_title(a), song_title(b));
        break;
    case SORT_ARTIST:
        c = text_compare(a->artist, b->artist);
        if (c == 0)
            c = text_compare(a->album, b->album);
        if (c == 0)
            c = CMP(a->disc, b->disc);
        if (c == 0)
            c = CMP(a->track, b->track);
        break;
    case SORT_TRACK:
    case SORT_ALBUM:
        c = text_compare(a->album, b->album);
        if (c == 0)
            c = CMP(a->disc, b->disc);
        if (c == 0)
            c = CMP(a->track, b->track);
        break;
    case SORT_YEAR:
        c = CMP(a->year, b->year);
        if (c == 0)
            c = text_compare(a->album, b->album);
        if (c == 0)
            c = CMP(a->track, b->track);
        break;
    case SORT_TIME:
        c = CMP(a->duration_ms, b->duration_ms);
        break;
    case SORT_FORMAT:
        c = text_compare(format_name(a->format), format_name(b->format));
        break;
    default:
        break;
    }
    if (c == 0)
        c = text_compare(song_title(a), song_title(b));
    if (c == 0)
        c = strcmp(a->path, b->path);
    return c;
}

void library_sort(const struct library *lib, uint32_t *idx, size_t count,
                  enum sort_column column, bool descending)
{
    if (count < 2)
        return;
    uint32_t *tmp = malloc(count * sizeof *tmp);
    if (tmp == NULL)
        return;
    /* Bottom-up merge sort: stable, n log n, no recursion. */
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t lo = 0; lo < count; lo += 2 * width) {
            size_t mid = lo + width < count ? lo + width : count;
            size_t hi = lo + 2 * width < count ? lo + 2 * width : count;
            size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi) {
                int c = compare_songs(&lib->songs[idx[i]], &lib->songs[idx[j]], column);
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

/* The folder part of a path, into out. */
static void folder_of(const char *path, char *out, size_t size)
{
    strlcpy(out, path, size);
    char *slash = strrchr(out, '/');
    if (slash == out)
        slash[1] = '\0';
    else if (slash != NULL)
        *slash = '\0';
}

/* The key a song has in a kind of group: name and sub. */
static void group_key(const struct song *s, enum group_kind kind, char *name, size_t nsize,
                      char *sub, size_t ssize)
{
    sub[0] = '\0';
    switch (kind) {
    case GROUP_ALBUM:
        strlcpy(name, song_album(s), nsize);
        strlcpy(sub, s->album_artist ? s->album_artist : song_artist(s), ssize);
        break;
    case GROUP_ARTIST:
        strlcpy(name, s->album_artist && !s->artist ? s->album_artist : song_artist(s), nsize);
        break;
    case GROUP_FOLDER:
        folder_of(s->path, sub, ssize);
        strlcpy(name, base_name(sub), nsize);
        if (name[0] == '\0')
            strlcpy(name, "/", nsize);
        break;
    }
}

bool song_in_group(const struct song *s, enum group_kind kind, const struct group *g)
{
    char name[TAG_TEXT_MAX], sub[MUSIC_PATH_MAX];
    group_key(s, kind, name, sizeof name, sub, sizeof sub);
    if (kind == GROUP_FOLDER)
        return strcmp(sub, g->sub ? g->sub : "") == 0;
    if (text_compare(name, g->name) != 0)
        return false;
    return kind != GROUP_ALBUM || text_compare(sub, g->sub ? g->sub : "") == 0;
}

static int compare_for_group(const struct library *lib, enum group_kind kind, uint32_t a, uint32_t b)
{
    char na[TAG_TEXT_MAX], nb[TAG_TEXT_MAX], sa[MUSIC_PATH_MAX], sb[MUSIC_PATH_MAX];
    group_key(&lib->songs[a], kind, na, sizeof na, sa, sizeof sa);
    group_key(&lib->songs[b], kind, nb, sizeof nb, sb, sizeof sb);
    int c = kind == GROUP_FOLDER ? 0 : text_compare(na, nb);
    if (c == 0)
        c = kind == GROUP_FOLDER ? strcmp(sa, sb) : text_compare(sa, sb);
    return c;
}

size_t library_groups(const struct library *lib, enum group_kind kind, struct group **out)
{
    *out = NULL;
    uint32_t *idx = malloc(lib->count * sizeof *idx + 1);
    uint32_t *tmp = malloc(lib->count * sizeof *tmp + 1);
    if (idx == NULL || tmp == NULL) {
        free(idx);
        free(tmp);
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < lib->count; i++)
        if (lib->songs[i].error == 0)
            idx[n++] = (uint32_t)i;
    /* Merge sort by the group key, as in library_sort. */
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi)
                tmp[o++] = compare_for_group(lib, kind, idx[i], idx[j]) <= 0 ? idx[i++] : idx[j++];
            while (i < mid)
                tmp[o++] = idx[i++];
            while (j < hi)
                tmp[o++] = idx[j++];
        }
        memcpy(idx, tmp, n * sizeof *idx);
    }
    free(tmp);
    struct group *groups = NULL;
    size_t count = 0, capacity = 0;
    for (size_t i = 0; i < n; i++) {
        const struct song *s = &lib->songs[idx[i]];
        if (count > 0 && compare_for_group(lib, kind, groups[count - 1].first_song, idx[i]) == 0) {
            struct group *g = &groups[count - 1];
            g->songs++;
            g->duration_ms += s->duration_ms;
            if (s->year > g->year)
                g->year = s->year;
            /* The cover: prefer a song that has a picture. */
            if (lib->songs[g->first_song].cover_size == 0 && s->cover_size != 0)
                g->first_song = idx[i];
            continue;
        }
        if (count == capacity) {
            size_t cap = capacity ? capacity * 2 : 64;
            struct group *p = realloc(groups, cap * sizeof *p);
            if (p == NULL)
                break;
            groups = p;
            capacity = cap;
        }
        char name[TAG_TEXT_MAX], sub[MUSIC_PATH_MAX];
        group_key(s, kind, name, sizeof name, sub, sizeof sub);
        struct group *g = &groups[count];
        memset(g, 0, sizeof *g);
        g->name = text_dup(name);
        g->sub = text_dup(sub);
        if (g->name == NULL)
            g->name = text_dup("?");
        g->first_song = idx[i];
        g->songs = 1;
        g->duration_ms = s->duration_ms;
        g->year = s->year;
        count++;
    }
    free(idx);
    *out = groups;
    return count;
}

void library_groups_free(struct group *groups, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(groups[i].name);
        free(groups[i].sub);
    }
    free(groups);
}

/* ------------------------------------------------------------- cache -- */

struct text_buffer {
    char  *data;
    size_t len, cap;
    bool   failed;
};

static void tb_put(struct text_buffer *b, const char *s, size_t n)
{
    if (b->failed)
        return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *p = realloc(b->data, cap);
        if (p == NULL || cap > CACHE_MAX) {
            if (p != NULL)
                b->data = p;
            b->failed = true;
            return;
        }
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
}

static void tb_field(struct text_buffer *b, const char *s)
{
    tb_put(b, "\t", 1);
    for (; s != NULL && *s; s++) {
        if (*s == '\t')
            tb_put(b, "\\t", 2);
        else if (*s == '\n')
            tb_put(b, "\\n", 2);
        else if (*s == '\\')
            tb_put(b, "\\\\", 2);
        else if (*s == '\r')
            tb_put(b, "\\r", 2);
        else
            tb_put(b, s, 1);
    }
}

static void tb_number(struct text_buffer *b, int64_t v)
{
    char n[24];
    snprintf(n, sizeof n, "%lld", (long long)v);
    tb_field(b, n);
}

static void path_with(const char *path, const char *suffix, char *out, size_t size)
{
    snprintf(out, size, "%s%s", path, suffix);
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

static int write_whole(const char *path, const char *data, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    int err = 0;
    size_t done = 0;
    while (done < size) {
        long n = file_write(h, data + done, size - done);
        if (n <= 0) {
            err = n < 0 ? (int)n : -ENOSPC;
            break;
        }
        done += (size_t)n;
    }
    int close_err = handle_close(h);
    return err ? err : close_err;
}

int library_save(struct library *lib, const char *path)
{
    struct text_buffer b = { 0 };
    tb_put(&b, CACHE_MAGIC "\n", strlen(CACHE_MAGIC) + 1);
    for (size_t i = 0; i < lib->folder_count; i++) {
        tb_put(&b, "folder", 6);
        tb_field(&b, lib->folders[i]);
        tb_put(&b, "\n", 1);
    }
    for (size_t i = 0; i < lib->count; i++) {
        const struct song *s = &lib->songs[i];
        if (s->transient)
            continue;
        tb_put(&b, "song", 4);
        tb_field(&b, s->path);
        tb_number(&b, (int64_t)s->file_size);
        tb_number(&b, s->modified);
        tb_number(&b, s->format);
        tb_number(&b, s->rate);
        tb_number(&b, s->channels);
        tb_number(&b, s->bits);
        tb_number(&b, s->bitrate);
        tb_number(&b, s->duration_ms);
        tb_number(&b, s->error);
        tb_number(&b, s->track);
        tb_number(&b, s->disc);
        tb_number(&b, s->year);
        tb_number(&b, (int64_t)s->cover_offset);
        tb_number(&b, s->cover_size);
        tb_field(&b, s->title);
        tb_field(&b, s->artist);
        tb_field(&b, s->album);
        tb_field(&b, s->album_artist);
        tb_field(&b, s->genre);
        tb_put(&b, "\n", 1);
    }
    if (b.failed) {
        free(b.data);
        return -ENOMEM;
    }
    char new_path[MUSIC_PATH_MAX + 8], old_path[MUSIC_PATH_MAX + 8];
    path_with(path, ".new", new_path, sizeof new_path);
    path_with(path, ".old", old_path, sizeof old_path);
    int err = write_whole(new_path, b.data, b.len);
    free(b.data);
    if (err == 0)
        err = fs_sync_path(new_path);
    if (err < 0) {
        file_delete(new_path);
        return err;
    }
    bool had = exists(path);
    if (had && (err = file_rename(path, old_path)) < 0) {
        file_delete(new_path);
        return err;
    }
    if ((err = file_rename(new_path, path)) < 0) {
        if (had)
            file_rename(old_path, path);
        file_delete(new_path);
        return err;
    }
    /* The new name on the disk before the old file's space is given back
     * (FAT frees clusters in a sector written before the directory's). */
    fs_sync();
    if (had)
        file_delete(old_path);
    lib->dirty = false;
    return 0;
}

/* Split a line at tabs, unescaping in place. Returns the field count. */
static size_t split_fields(char *line, char **fields, size_t max)
{
    size_t n = 0;
    char *o = line;
    fields[n++] = o;
    for (char *p = line; *p; p++) {
        if (*p == '\t') {
            *o++ = '\0';
            if (n == max)
                return n;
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

static int64_t number(const char *s)
{
    int64_t v = 0;
    return parse_int(s, &v) ? v : 0;
}

int library_load(struct library *lib, const char *path)
{
    /* An interrupted save: finish it (the new file is complete if it is
     * there with the old one but the main file is gone). */
    char new_path[MUSIC_PATH_MAX + 8], old_path[MUSIC_PATH_MAX + 8];
    path_with(path, ".new", new_path, sizeof new_path);
    path_with(path, ".old", old_path, sizeof old_path);
    if (!exists(path) && exists(old_path))
        file_rename(exists(new_path) ? new_path : old_path, path);
    file_delete(new_path);
    file_delete(old_path);

    struct mreader r;
    int err = mr_open_file(&r, path);
    if (err < 0)
        return err;
    if (r.size > CACHE_MAX) {
        mr_close(&r);
        return -EFBIG;
    }
    char *text = malloc((size_t)r.size + 1);
    if (text == NULL) {
        mr_close(&r);
        return -ENOMEM;
    }
    size_t size = mr_read(&r, text, (size_t)r.size);
    mr_close(&r);
    text[size] = '\0';
    char *line = text, *end = text + size;
    char *nl = memchr(line, '\n', size);
    if (nl == NULL || (size_t)(nl - line) != strlen(CACHE_MAGIC) ||
        memcmp(line, CACHE_MAGIC, strlen(CACHE_MAGIC)) != 0) {
        free(text);
        return -EINVAL;                     /* not ours, or another version */
    }
    line = nl + 1;
    while (line < end) {
        nl = memchr(line, '\n', (size_t)(end - line));
        if (nl == NULL)
            break;                          /* a cut-off last line: ignored */
        *nl = '\0';
        if (nl > line && nl[-1] == '\r')
            nl[-1] = '\0';
        char *f[SONG_FIELDS + 1];
        size_t n = split_fields(line, f, SONG_FIELDS + 1);
        if (n == 2 && strcmp(f[0], "folder") == 0) {
            library_add_folder(lib, f[1]);
        } else if (n == SONG_FIELDS + 1 && strcmp(f[0], "song") == 0 && f[1][0] == '/' &&
                   library_find_path(lib, f[1]) < 0) {
            struct song *s = append_song(lib);
            if (s == NULL)
                break;
            s->path = text_dup(f[1]);
            s->file_size = (uint64_t)number(f[2]);
            s->modified = number(f[3]);
            int64_t format = number(f[4]);
            s->format = (uint8_t)(format >= 0 && format < FMT_COUNT ? format : FMT_UNKNOWN);
            s->rate = (uint32_t)number(f[5]);
            s->channels = (uint16_t)number(f[6]);
            s->bits = (uint16_t)number(f[7]);
            s->bitrate = (uint32_t)number(f[8]);
            s->duration_ms = (uint32_t)number(f[9]);
            s->error = (int16_t)number(f[10]);
            s->track = (uint16_t)number(f[11]);
            s->disc = (uint16_t)number(f[12]);
            s->year = (uint16_t)number(f[13]);
            s->cover_offset = (uint64_t)number(f[14]);
            s->cover_size = (uint32_t)number(f[15]);
            s->title = text_dup(f[16]);
            s->artist = text_dup(f[17]);
            s->album = text_dup(f[18]);
            s->album_artist = text_dup(f[19]);
            s->genre = text_dup(f[20]);
            if (s->path == NULL) {
                song_free(s);
                break;
            }
            commit_song(lib);
        }
        line = nl + 1;
    }
    free(text);
    lib->dirty = false;
    return 0;
}
