/*
 * listing.c - a folder's contents in memory: reading, sorting, and the
 * text the details view shows for each entry.
 *
 * READING
 * The kernel hands out a folder one entry per dir_read call. We keep
 * them all: the explorer needs to sort, count and scroll through them,
 * which needs random access. Memory is two growing blocks (the items and
 * all the names one after the other), doubled when full - so reading n
 * entries costs O(n) time and O(log n) allocations. If memory runs out,
 * listing_load fails cleanly with -ENOMEM and the caller keeps showing
 * the folder it had.
 *
 * SORTING
 * Heapsort: O(n log n) in the worst case (no quicksort-style bad cases
 * an unlucky folder could trigger) and in place, so sorting can never
 * fail for lack of memory. It isn't "stable", but it doesn't need to be:
 * the comparison always ends with the name, and names are unique within
 * a folder, so there are never two equal items.
 */
#include "fileops/fileops.h"
#include "lib/time.h"

/* ---------------------------------------------------------- reading -- */

void listing_free(struct listing *l)
{
    free(l->items);
    if (!l->borrowed_names)
        free(l->names);
    memset(l, 0, sizeof *l);
}

/* Extensions shown as text (they open in Notepad either way; this just
 * gives them the "Text document" type and the right icon). */
static bool is_text_extension(const char *ext)
{
    static const char *const text[] = {
        "txt", "md", "c", "h", "asm", "s", "cfg", "conf", "ini", "log", "csv",
        "json", "xml", "html", "htm", "sh", "py", "mk", "ld",
    };
    for (size_t i = 0; i < sizeof text / sizeof text[0]; i++) {
        const char *a = ext, *b = text[i];
        while (*a != '\0' && *b != '\0' && (*a | 0x20) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

/* The sound files Music plays. */
static bool is_audio_extension(const char *ext)
{
    static const char *const audio[] = { "mp3", "flac", "wav" };
    for (size_t i = 0; i < sizeof audio / sizeof audio[0]; i++) {
        const char *a = ext, *b = audio[i];
        while (*a != '\0' && *b != '\0' && (*a | 0x20) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

/* The films and series the Video Player plays (Kovalen-apps, video/): the
 * containers of its FFmpeg (docs/MUSL.md 8.5). ".ts" is not here: kind_for
 * looks at such a file's bytes (mpeg_ts_file). */
static bool is_video_extension(const char *ext)
{
    static const char *const video[] = { "mkv", "mp4", "m4v", "mov", "avi", "webm",
                                         "m2ts", "mts", "mpg", "mpeg", "ogv", "flv" };
    for (size_t i = 0; i < sizeof video / sizeof video[0]; i++) {
        const char *a = ext, *b = video[i];
        while (*a != '\0' && *b != '\0' && (*a | 0x20) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

/* The pictures Kovalen reads (gfx/image.h), by extension: "PNG image" for
 * "png", NULL for anything else. */
static const char *image_type_name(const char *ext)
{
    static const char *const names[][2] = {
        { "bmp", "BMP image" }, { "png", "PNG image" }, { "jpg", "JPEG image" },
        { "jpeg", "JPEG image" }, { "gif", "GIF image" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *a = ext, *b = names[i][0];
        while (*a != '\0' && *b != '\0' && (*a | 0x20) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return names[i][1];
    }
    return NULL;
}

static bool is_ts_extension(const char *ext)
{
    return (ext[0] | 0x20) == 't' && (ext[1] | 0x20) == 's' && ext[2] == '\0';
}

enum item_kind kind_for(const char *folder, const char *name, uint32_t type)
{
    if (type == FILE_TYPE_DIR)
        return KIND_FOLDER;
    if (type == FILE_TYPE_FILE && name_is_shortcut(name))
        return KIND_SHORTCUT;
    /* Everything in /bin is a program the kernel can start by name. */
    if (strcmp(folder, "/bin") == 0)
        return KIND_PROGRAM;
    const char *ext = name_extension(name);
    if (image_type_name(ext) != NULL)
        return KIND_IMAGE;
    if (is_audio_extension(ext))
        return KIND_AUDIO;
    /* ".ts" is both an MPEG transport stream and a TypeScript source
     * (K346): the file's first bytes decide. Only for this one extension,
     * so a listing reads nothing for any other file; a .ts that can't be
     * read is taken as text (Notepad says why it can't open it). */
    if (is_ts_extension(ext)) {
        char path[FILE_PATH_MAX];
        if (type == FILE_TYPE_FILE && path_join(folder, name, path) == 0 && mpeg_ts_file(path))
            return KIND_VIDEO;
        return KIND_TEXT;
    }
    if (is_video_extension(ext))
        return KIND_VIDEO;
    return is_text_extension(ext) ? KIND_TEXT : KIND_FILE;
}

/* Make room for one more item and `name_bytes` more name bytes. */
static bool grow(struct listing *l, size_t name_bytes)
{
    if (l->count == l->capacity) {
        size_t capacity = l->capacity == 0 ? 64 : l->capacity * 2;
        struct item *items = realloc(l->items, capacity * sizeof *items);
        if (items == NULL)
            return false;
        l->items = items;
        l->capacity = capacity;
    }
    if (l->names_used + name_bytes > l->names_capacity) {
        size_t capacity = l->names_capacity == 0 ? 4096 : l->names_capacity;
        while (capacity < l->names_used + name_bytes)
            capacity *= 2;
        /* Offsets are 32-bit: 4 GB of names is far beyond any folder. */
        if (capacity > UINT32_MAX)
            return false;
        char *names = realloc(l->names, capacity);
        if (names == NULL)
            return false;
        l->names = names;
        l->names_capacity = capacity;
    }
    return true;
}

/* The coarsest clock of a file system Kovalen writes: FAT's 2 seconds. */
#define FOLDER_TIME_STEP 2

bool folder_time_unsure(int64_t modified, int64_t read_at, int64_t now)
{
    return modified != 0 && modified <= read_at && read_at - modified <= FOLDER_TIME_STEP &&
           now > read_at;
}

int listing_load(struct listing *out, const char *path)
{
    return listing_load_ex(out, path, NULL, NULL);
}

int listing_load_ex(struct listing *out, const char *path, const volatile uint32_t *cancel,
                    volatile uint32_t *progress)
{
    memset(out, 0, sizeof *out);
    if (strlen(path) >= sizeof out->path)
        return -ENAMETOOLONG;
    strlcpy(out->path, path, sizeof out->path);
    int dir = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return dir;

    /* One entry buffer, reused (it is 280 bytes). */
    struct file_entry entry;
    int r;
    while ((r = dir_read(dir, &entry)) == 1) {
        if (cancel != NULL && *cancel != 0) {
            r = -ECANCELED;
            break;
        }
        if (progress != NULL)
            *progress = (uint32_t)out->count;
        /* The kernel guarantees a terminated name; don't rely on it. */
        entry.name[FILE_NAME_MAX - 1] = '\0';
        size_t n = strlen(entry.name);
        if (n == 0)
            continue;
        if (out->count >= UINT32_MAX - 1) {
            r = -ENOMEM;                /* `origin` is 32-bit: never near */
            break;
        }
        if (!grow(out, n + 1)) {
            r = -ENOMEM;
            break;
        }
        struct item *it = &out->items[out->count++];
        memset(it, 0, sizeof *it);
        it->name = (uint32_t)out->names_used;
        it->name_length = (uint16_t)n;
        memcpy(out->names + out->names_used, entry.name, n + 1);
        out->names_used += n + 1;
        it->kind = (uint8_t)kind_for(path, entry.name, entry.type);
        it->attributes = entry.attributes & ~(0xFFu << ITEM_SHORTCUT_SHIFT);
        if (it->kind == KIND_SHORTCUT) {
            /* Its target's kind, for its picture: one small read (and a
             * stat) per shortcut - none for any other entry. */
            char full[FILE_PATH_MAX];
            if (path_join(path, entry.name, full) == 0)
                it->attributes |= shortcut_target_bits(full);
        }
        it->modified = entry.modified;
        if (it->kind == KIND_FOLDER) {
            out->folders++;
        } else {
            it->size = entry.size;
            out->files++;
            out->bytes += entry.size;
        }
    }
    handle_close(dir);
    if (r < 0) {
        listing_free(out);
        return r;
    }
    return 0;
}

/* ---------------------------------------------------------- sorting -- */

/* Compare two extensions, ignoring ASCII case. */
static int extension_compare(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y)
            return (unsigned char)x < (unsigned char)y ? -1 : 1;
        if (x == '\0')
            return 0;
    }
}

struct sort_state {
    const struct listing *l;
    enum sort_key         key;
    bool                  descending;
};

/* <0: a before b. Folders first whatever the key and direction (as in
 * Explorer's default views); the key; then the name. */
static int compare(const struct sort_state *s, const struct item *a, const struct item *b)
{
    bool fa = a->kind == KIND_FOLDER, fb = b->kind == KIND_FOLDER;
    if (fa != fb)
        return fa ? -1 : 1;
    int c = 0;
    switch (s->key) {
    case SORT_DATE:
        c = a->modified < b->modified ? -1 : a->modified > b->modified;
        break;
    case SORT_SIZE:
        c = a->size < b->size ? -1 : a->size > b->size;
        break;
    case SORT_TYPE:
        /* The type text follows the kind, then the extension. */
        c = (int)a->kind - (int)b->kind;
        if (c == 0)
            c = extension_compare(name_extension(item_name(s->l, a)),
                                  name_extension(item_name(s->l, b)));
        break;
    case SORT_NAME:
        break;
    }
    if (c == 0)
        c = name_compare(item_name(s->l, a), item_name(s->l, b));
    return s->descending ? -c : c;
}

static void swap(struct item *a, struct item *b)
{
    struct item t = *a;
    *a = *b;
    *b = t;
}

/* Restore the heap property below `root` (a "max-heap": every parent
 * sorts after its children, so the root is the last item). */
static void sift_down(const struct sort_state *s, struct item *items, size_t root, size_t count)
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= count)
            return;
        if (child + 1 < count && compare(s, &items[child], &items[child + 1]) < 0)
            child++;
        if (compare(s, &items[root], &items[child]) >= 0)
            return;
        swap(&items[root], &items[child]);
        root = child;
    }
}

void listing_sort(struct listing *l, enum sort_key key, bool descending)
{
    struct sort_state s = { l, key, descending };
    size_t n = l->count;
    if (n < 2)
        return;
    /* Build the heap, then repeatedly move its root (the last item in
     * sorted order) to the end. */
    for (size_t i = n / 2; i-- > 0;)
        sift_down(&s, l->items, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        swap(&l->items[0], &l->items[end]);
        sift_down(&s, l->items, 0, end);
    }
}

/* ------------------------------------------------------- describing -- */

void item_type_text(const struct listing *l, const struct item *it, char *out, size_t size)
{
    type_text_for((enum item_kind)it->kind, item_name(l, it), out, size);
}

void type_text_for(enum item_kind kind, const char *name, char *out, size_t size)
{
    const char *ext = name_extension(name);
    switch (kind) {
    case KIND_FOLDER:  strlcpy(out, "File folder", size); return;
    case KIND_SHORTCUT: strlcpy(out, "Shortcut", size); return;
    case KIND_PROGRAM: strlcpy(out, "Application", size); return;
    case KIND_IMAGE:
        strlcpy(out, image_type_name(ext) != NULL ? image_type_name(ext) : "Image", size);
        return;
    case KIND_TEXT:
        if ((ext[0] | 0x20) == 't' && (ext[1] | 0x20) == 'x' && (ext[2] | 0x20) == 't' &&
            ext[3] == '\0') {
            strlcpy(out, "Text document", size);
            return;
        }
        break;
    case KIND_AUDIO: {
        /* "MP3 audio", "FLAC audio", "WAV audio". */
        size_t n = 0;
        for (; ext[n] != '\0' && n < 8 && n + 1 < size; n++)
            out[n] = (char)(ext[n] >= 'a' && ext[n] <= 'z' ? ext[n] - 32 : ext[n]);
        out[n] = '\0';
        if (n + 1 < size)
            strlcpy(out + n, " audio", size - n);
        return;
    }
    case KIND_VIDEO: {
        /* "MKV video", "MP4 video". */
        size_t n = 0;
        for (; ext[n] != '\0' && n < 8 && n + 1 < size; n++)
            out[n] = (char)(ext[n] >= 'a' && ext[n] <= 'z' ? ext[n] - 32 : ext[n]);
        out[n] = '\0';
        if (n + 1 < size)
            strlcpy(out + n, " video", size - n);
        return;
    }
    case KIND_FILE:
    case KIND_COUNT:
        break;
    }
    if (ext[0] == '\0') {
        strlcpy(out, "File", size);
        return;
    }
    /* "ZIP file": the extension in capitals (at most 12 characters). */
    char upper[16];
    size_t i = 0;
    for (; ext[i] != '\0' && i < sizeof upper - 1 && i < 12; i++)
        upper[i] = ext[i] >= 'a' && ext[i] <= 'z' ? (char)(ext[i] - 32) : ext[i];
    upper[i] = '\0';
    snprintf(out, size, "%s file", upper);
}

/* value / unit with one decimal, rounded, without floating point:
 * "1.4 MB". Under 100 units one decimal, from 100 on whole numbers. */
static void format_units(uint64_t bytes, char *out, size_t size)
{
    static const char *const names[] = { "KB", "MB", "GB", "TB" };
    uint64_t unit = 1024;
    int i = 0;
    while (i < 3 && bytes >= unit * 1024) {
        unit *= 1024;
        i++;
    }
    /* Tenths of a unit, rounded to nearest (unit / 10 is exact enough
     * for display, and this can't overflow). */
    uint64_t tenths = (bytes + unit / 20) / (unit / 10);
    if (tenths >= 1000)
        snprintf(out, size, "%lu %s", (unsigned long)((tenths + 5) / 10), names[i]);
    else
        snprintf(out, size, "%lu.%lu %s", (unsigned long)(tenths / 10),
                 (unsigned long)(tenths % 10), names[i]);
}

void format_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024) {
        snprintf(out, size, "%lu bytes", (unsigned long)bytes);
    } else if (bytes < 1024 * 1024) {
        /* Rounded up, like Explorer: 1025 bytes is "2 KB". */
        snprintf(out, size, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    } else {
        format_units(bytes, out, size);
    }
}

void format_bytes_short(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%lu bytes", (unsigned long)bytes);
    else
        format_units(bytes, out, size);
}

void format_date(int64_t seconds, char *out, size_t size)
{
    if (seconds <= 0) {
        if (size > 0)
            out[0] = '\0';
        return;
    }
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

/* -------------------------------------------------- lists of paths -- */

/*
 * A listing that is not one folder: Recent and Starred show files from
 * anywhere. Each entry keeps TWO strings in `names`, one after the
 * other: the name shown ("notes.txt") and then the full path
 * ("/home/alice/notes.txt"). item_name() finds the first, as for any
 * listing, so sorting, type-to-find and drawing need no special case;
 * item_path() knows to take the second.
 */
int listing_load_paths(struct listing *out, const char *tag, const char *const *paths,
                       size_t count)
{
    memset(out, 0, sizeof *out);
    strlcpy(out->path, tag, sizeof out->path);
    out->virtual_view = true;
    for (size_t i = 0; i < count; i++) {
        struct file_info info;
        if (paths[i][0] != '/' || path_is_root(paths[i]) || file_stat(paths[i], &info) < 0)
            continue;                   /* gone since: just not shown */
        const char *name = path_name(paths[i]);
        size_t n = strlen(name), full = strlen(paths[i]);
        if (!grow(out, n + 1 + full + 1)) {
            listing_free(out);
            return -ENOMEM;
        }
        char parent[FILE_PATH_MAX];
        path_parent(paths[i], parent);
        struct item *it = &out->items[out->count++];
        memset(it, 0, sizeof *it);
        it->name = (uint32_t)out->names_used;
        it->name_length = (uint16_t)n;
        memcpy(out->names + out->names_used, name, n + 1);
        memcpy(out->names + out->names_used + n + 1, paths[i], full + 1);
        out->names_used += n + 1 + full + 1;
        it->kind = (uint8_t)kind_for(parent, name, info.type);
        it->attributes = info.attributes & ~(0xFFu << ITEM_SHORTCUT_SHIFT);
        if (it->kind == KIND_SHORTCUT)
            it->attributes |= shortcut_target_bits(paths[i]);
        it->modified = info.modified;
        if (it->kind == KIND_FOLDER) {
            out->folders++;
        } else {
            it->size = info.size;
            out->files++;
            out->bytes += info.size;
        }
    }
    return 0;
}

int item_path(const struct listing *l, const struct item *it, char *out)
{
    if (l->virtual_view) {
        const char *full = l->names + it->name + it->name_length + 1;
        if (strlen(full) >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        strlcpy(out, full, FILE_PATH_MAX);
        return 0;
    }
    return path_join(l->path, item_name(l, it), out);
}

int listing_filter(struct listing *out, const struct listing *full, listing_keep_fn keep,
                   const void *context)
{
    memset(out, 0, sizeof *out);
    strlcpy(out->path, full->path, sizeof out->path);
    out->virtual_view = full->virtual_view;
    out->borrowed_names = true;
    out->names = full->names;
    out->names_used = out->names_capacity = full->names_used;
    if (full->count == 0)
        return 0;
    out->items = malloc(full->count * sizeof *out->items);
    if (out->items == NULL) {
        out->names = NULL;
        return -ENOMEM;
    }
    out->capacity = full->count;
    for (size_t i = 0; i < full->count; i++) {
        const struct item *it = &full->items[i];
        if (keep != NULL && !keep(full, it, context))
            continue;
        struct item *copy = &out->items[out->count++];
        *copy = *it;
        copy->origin = (uint32_t)i;
        if (it->kind == KIND_FOLDER) {
            out->folders++;
        } else {
            out->files++;
            out->bytes += it->size;
        }
    }
    return 0;
}

size_t list_fit(const char *const *items, size_t count, size_t budget, const char **out)
{
    size_t bytes = 0, kept = 0;
    for (size_t i = 0; i < count; i++) {
        size_t cost = strlen(items[i]) + 4;     /* quotes, comma, space */
        if (bytes + cost >= budget)
            continue;                   /* too long here: the next may fit */
        bytes += cost;
        out[kept++] = items[i];
    }
    return kept;
}

void listing_keep(struct listing *l, listing_keep_fn keep, const void *context)
{
    size_t kept = 0;
    l->folders = l->files = 0;
    l->bytes = 0;
    for (size_t i = 0; i < l->count; i++) {
        if (!keep(l, &l->items[i], context))
            continue;
        l->items[kept] = l->items[i];
        if (l->items[kept].kind == KIND_FOLDER) {
            l->folders++;
        } else {
            l->files++;
            l->bytes += l->items[kept].size;
        }
        kept++;
    }
    l->count = kept;
}
