/*
 * folder.c - the pictures of a folder, and how to step through them.
 *
 * Photos shows one folder's pictures in the order Files lists them by
 * name: "natural" order, so img2.jpg comes before img10.jpg, and upper
 * and lower case are the same. Only the files Photos can open are in the
 * list (by extension: .bmp .png .jpg .jpeg .gif).
 *
 * The list is an array of separately allocated names: deleting one only
 * moves pointers. A folder with more than FOLDER_MAX_FILES pictures shows
 * the first ones read.
 */
#include "photos.h"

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

const char *path_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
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
    f->names = NULL;
    f->count = f->capacity = 0;
}

static bool folder_grow(struct folder *f)
{
    if (f->count < f->capacity)
        return true;
    int capacity = f->capacity == 0 ? 64 : f->capacity * 2;
    char **names = realloc(f->names, (size_t)capacity * sizeof *names);
    if (names == NULL)
        return false;
    f->names = names;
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

/* Sort the names (a merge sort: stable, n log n for big folders). */
static void sort_names(char **names, char **tmp, int n)
{
    if (n < 2)
        return;
    int half = n / 2;
    sort_names(names, tmp, half);
    sort_names(names + half, tmp, n - half);
    int i = 0, j = half, k = 0;
    while (i < half && j < n)
        tmp[k++] = photo_name_compare(names[i], names[j]) <= 0 ? names[i++] : names[j++];
    while (i < half)
        tmp[k++] = names[i++];
    while (j < n)
        tmp[k++] = names[j++];
    memcpy(names, tmp, (size_t)n * sizeof *names);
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
    while (f->count < FOLDER_MAX_FILES && dir_read(dir, &entry) == 1) {
        if (entry.type == FILE_TYPE_DIR || !photo_extension(entry.name))
            continue;
        char *name = copy_name(entry.name);
        if (name == NULL || !folder_grow(f)) {
            free(name);
            err = -ENOMEM;
            break;
        }
        f->names[f->count++] = name;
    }
    handle_close(dir);
    if (f->count > 1) {
        char **tmp = malloc((size_t)f->count * sizeof *tmp);
        if (tmp == NULL) {
            folder_free(f);
            return -ENOMEM;
        }
        sort_names(f->names, tmp, f->count);
        free(tmp);
    }
    return err;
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
    memmove(&f->names[i], &f->names[i + 1], (size_t)(f->count - i - 1) * sizeof *f->names);
    f->count--;
}

int folder_insert(struct folder *f, const char *name)
{
    char *copy = copy_name(name);
    if (copy == NULL || !folder_grow(f)) {
        free(copy);
        return -1;
    }
    int at = 0;
    while (at < f->count && photo_name_compare(f->names[at], name) < 0)
        at++;
    memmove(&f->names[at + 1], &f->names[at], (size_t)(f->count - at) * sizeof *f->names);
    f->names[at] = copy;
    f->count++;
    return at;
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
