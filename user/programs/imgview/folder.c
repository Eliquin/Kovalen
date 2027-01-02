/*
 * folder.c - the pictures of a folder, and how to step through them.
 *
 * Photos shows one folder's pictures in the order Files lists them by
 * name: "natural" order, so img2.jpg comes before img10.jpg, and upper
 * and lower case are the same. Only the files Photos can open are in the
 * list (by extension: .bmp .png .jpg .jpeg .gif).
 *
 * The list is an array of separately allocated names (with each one's
 * time and size, as the folder listing gave them, in two arrays beside
 * it): deleting one only moves pointers. A folder with more than
 * FOLDER_MAX_FILES pictures shows the first ones read, and the window
 * says so (as it says when the listing failed part way). The grid can put
 * them in another order (folder_sort: by time or size); the arrows then
 * follow that order.
 *
 * folder_rescan reads the folder again and tells whether anything changed
 * (a name, a time or a size): the window does it when it comes to the
 * front, so pictures added or removed meanwhile show up - and nothing
 * happens, not even a redraw, when the folder is as it was.
 */
#include "photos.h"

int folder_max_files = FOLDER_MAX_FILES;

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/* The same rules as Files' name_compare (files/path.c). */
int photo_name_compare(const char *a, const char *b)
{
    const char *p = a, *q = b;
    while (*p != '\0' && *q != '\0') {
        if (is_digit(*p) && is_digit(*q)) {
            /* Two numbers: without leading zeros, the longer is bigger;
             * equal lengths compare digit by digit (any length). */
            while (*p == '0' && is_digit(p[1]))
                p++;
            while (*q == '0' && is_digit(q[1]))
                q++;
            const char *pe = p, *qe = q;
            while (is_digit(*pe))
                pe++;
            while (is_digit(*qe))
                qe++;
            size_t pn = (size_t)(pe - p), qn = (size_t)(qe - q);
            if (pn != qn)
                return pn < qn ? -1 : 1;
            int c = strncmp(p, q, pn);
            if (c != 0)
                return c;
            p = pe;
            q = qe;
            continue;
        }
        char x = lower(*p), y = lower(*q);
        if (x != y)
            return (unsigned char)x < (unsigned char)y ? -1 : 1;
        p++;
        q++;
    }
    if (*p != *q)
        return *p == '\0' ? -1 : 1;
    return strcmp(a, b);
}

bool photo_extension(const char *name)
{
    static const char *const known[] = { "bmp", "png", "jpg", "jpeg", "gif" };
    const char *dot = strrchr(name, '.');
    if (dot == NULL || dot == name)
        return false;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        const char *a = dot + 1, *b = known[i];
        while (*a != '\0' && *b != '\0' && lower(*a) == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

bool path_split(const char *path, char *folder, size_t folder_size, const char **name)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        strlcpy(folder, ".", folder_size);
        *name = path;
        return path[0] != '\0';
    }
    size_t n = (size_t)(slash - path);
    if (n == 0)
        n = 1;                              /* "/x.png": the root */
    if (n >= folder_size)
        return false;
    memcpy(folder, path, n);
    folder[n] = '\0';
    *name = slash + 1;
    return slash[1] != '\0';
}

void folder_free(struct folder *f)
{
    for (int i = 0; i < f->count; i++)
        free(f->names[i]);
    free(f->names);
    free(f->modified);
    free(f->bytes);
    f->names = NULL;
    f->modified = NULL;
    f->bytes = NULL;
    f->count = f->capacity = 0;
    f->truncated = false;
    f->read_error = 0;
}

static bool folder_grow(struct folder *f)
{
    if (f->count < f->capacity)
        return true;
    int capacity = f->capacity == 0 ? 64 : f->capacity * 2;
    /* Each array is grown on its own; one that grew and one that didn't
     * still leaves a consistent folder (capacity changes last). */
    char **names = realloc(f->names, (size_t)capacity * sizeof *names);
    if (names == NULL)
        return false;
    f->names = names;
    int64_t *modified = realloc(f->modified, (size_t)capacity * sizeof *modified);
    if (modified == NULL)
        return false;
    f->modified = modified;
    uint64_t *bytes = realloc(f->bytes, (size_t)capacity * sizeof *bytes);
    if (bytes == NULL)
        return false;
    f->bytes = bytes;
    f->capacity = capacity;
    return true;
}

static char *copy_name(const char *name)
{
    size_t n = strlen(name) + 1;
    char *copy = malloc(n);
    if (copy != NULL)
        memcpy(copy, name, n);
    return copy;
}

/* How two pictures compare under `key` (by name when equal). */
static int entry_compare(const struct folder *f, int a, int b, int key, bool descending)
{
    int c;
    if (key == PHOTO_SORT_DATE && f->modified[a] != f->modified[b])
        c = f->modified[a] < f->modified[b] ? -1 : 1;
    else if (key == PHOTO_SORT_SIZE && f->bytes[a] != f->bytes[b])
        c = f->bytes[a] < f->bytes[b] ? -1 : 1;
    else if (key == PHOTO_SORT_NAME)
        c = photo_name_compare(f->names[a], f->names[b]);
    else
        return photo_name_compare(f->names[a], f->names[b]);  /* a tie: A to Z, either way */
    return descending ? -c : c;
}

/* Sort the indexes in `order` (a merge sort: stable, n log n for big
 * folders; `tmp` is as long). */
static void sort_order(const struct folder *f, int *order, int *tmp, int n, int key,
                       bool descending)
{
    if (n < 2)
        return;
    int half = n / 2;
    sort_order(f, order, tmp, half, key, descending);
    sort_order(f, order + half, tmp, n - half, key, descending);
    int i = 0, j = half, k = 0;
    while (i < half && j < n)
        tmp[k++] = entry_compare(f, order[i], order[j], key, descending) <= 0 ? order[i++]
                                                                              : order[j++];
    while (i < half)
        tmp[k++] = order[i++];
    while (j < n)
        tmp[k++] = order[j++];
    memcpy(order, tmp, (size_t)n * sizeof *order);
}

int folder_sort(struct folder *f, int key, bool descending)
{
    if (key < 0 || key >= PHOTO_SORT_COUNT)
        return -EINVAL;
    if (f->count < 2)
        return 0;
    size_t n = (size_t)f->count;
    int *order = malloc(n * sizeof *order), *tmp = malloc(n * sizeof *tmp);
    char **names = malloc(n * sizeof *names);
    int64_t *modified = malloc(n * sizeof *modified);
    uint64_t *bytes = malloc(n * sizeof *bytes);
    if (order == NULL || tmp == NULL || names == NULL || modified == NULL || bytes == NULL) {
        free(order);
        free(tmp);
        free(names);
        free(modified);
        free(bytes);
        return -ENOMEM;
    }
    for (int i = 0; i < f->count; i++)
        order[i] = i;
    sort_order(f, order, tmp, f->count, key, descending);
    for (int i = 0; i < f->count; i++) {
        names[i] = f->names[order[i]];
        modified[i] = f->modified[order[i]];
        bytes[i] = f->bytes[order[i]];
    }
    memcpy(f->names, names, n * sizeof *names);
    memcpy(f->modified, modified, n * sizeof *modified);
    memcpy(f->bytes, bytes, n * sizeof *bytes);
    free(order);
    free(tmp);
    free(names);
    free(modified);
    free(bytes);
    return 0;
}

int folder_read(struct folder *f, const char *path)
{
    folder_free(f);
    strlcpy(f->path, path, sizeof f->path);
    size_t n = strlen(f->path);
    while (n > 1 && f->path[n - 1] == '/')
        f->path[--n] = '\0';
    int dir = file_open(f->path, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return dir;
    struct file_entry entry;
    int err = 0;
    for (;;) {
        int got = dir_read(dir, &entry);
        if (got < 0)
            f->read_error = got;
        if (got != 1)
            break;
        if (entry.type == FILE_TYPE_DIR || !photo_extension(entry.name))
            continue;
        if (f->count >= folder_max_files) {
            f->truncated = true;        /* one more picture than we list */
            break;
        }
        char *name = copy_name(entry.name);
        if (name == NULL || !folder_grow(f)) {
            free(name);
            err = -ENOMEM;
            break;
        }
        f->names[f->count] = name;
        f->modified[f->count] = entry.modified;
        f->bytes[f->count] = entry.size;
        f->count++;
    }
    handle_close(dir);
    if (folder_sort(f, PHOTO_SORT_NAME, false) < 0) {
        folder_free(f);
        return -ENOMEM;
    }
    return err;
}

static bool folder_same(const struct folder *a, const struct folder *b)
{
    if (a->count != b->count || a->truncated != b->truncated)
        return false;
    for (int i = 0; i < a->count; i++)
        if (strcmp(a->names[i], b->names[i]) != 0 || a->modified[i] != b->modified[i] ||
            a->bytes[i] != b->bytes[i])
            return false;
    return true;
}

int folder_rescan(const struct folder *old, struct folder *fresh, int sort, bool descending)
{
    memset(fresh, 0, sizeof *fresh);
    int err = folder_read(fresh, old->path);
    if (err == 0 && fresh->read_error < 0)
        err = fresh->read_error;        /* half a listing is no answer */
    if (err == 0)
        err = folder_sort(fresh, sort, descending);
    if (err < 0 || folder_same(old, fresh)) {
        folder_free(fresh);
        return err < 0 ? err : 0;
    }
    return 1;
}

int folder_find(const struct folder *f, const char *name)
{
    /* Binary search in the sorted list, then a plain look (a name that
     * compares equal ignoring case still has its own place). */
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int c = photo_name_compare(f->names[mid], name);
        if (c == 0)
            return mid;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    for (int i = 0; i < f->count; i++)
        if (strcmp(f->names[i], name) == 0)
            return i;
    return -1;
}

void folder_path(const struct folder *f, int i, char *out, size_t size)
{
    if (i < 0 || i >= f->count) {
        strlcpy(out, f->path, size);
        return;
    }
    bool root = strcmp(f->path, "/") == 0;
    snprintf(out, size, "%s%s%s", f->path, root ? "" : "/", f->names[i]);
}

void folder_remove(struct folder *f, int i)
{
    if (i < 0 || i >= f->count)
        return;
    free(f->names[i]);
    size_t after = (size_t)(f->count - i - 1);
    memmove(&f->names[i], &f->names[i + 1], after * sizeof *f->names);
    memmove(&f->modified[i], &f->modified[i + 1], after * sizeof *f->modified);
    memmove(&f->bytes[i], &f->bytes[i + 1], after * sizeof *f->bytes);
    f->count--;
}

int folder_insert_entry(struct folder *f, const char *name, int64_t modified, uint64_t bytes)
{
    char *copy = copy_name(name);
    if (copy == NULL || !folder_grow(f)) {
        free(copy);
        return -1;
    }
    int at = 0;
    while (at < f->count && photo_name_compare(f->names[at], name) < 0)
        at++;
    size_t after = (size_t)(f->count - at);
    memmove(&f->names[at + 1], &f->names[at], after * sizeof *f->names);
    memmove(&f->modified[at + 1], &f->modified[at], after * sizeof *f->modified);
    memmove(&f->bytes[at + 1], &f->bytes[at], after * sizeof *f->bytes);
    f->names[at] = copy;
    f->modified[at] = modified;
    f->bytes[at] = bytes;
    f->count++;
    return at;
}

int folder_insert(struct folder *f, const char *name)
{
    return folder_insert_entry(f, name, 0, 0);
}

int nav_step(int current, int count, int by, bool wrap)
{
    if (count <= 0)
        return -1;
    if (current < 0 || current >= count)
        return 0;
    int64_t to = (int64_t)current + by;
    if (wrap) {
        to %= count;
        if (to < 0)
            to += count;
    } else if (to < 0 || to >= count) {
        return -1;
    }
    return (int)to;
}
