/*
 * path.c - paths and names as text, for the file explorer.
 *
 * Nothing here calls the kernel: these are pure string functions, so the
 * self-test can check them exhaustively and the rest of the program can
 * trust them. They matter more than they look: the explorer deletes
 * folders recursively, and a path that is cut off or wrongly joined
 * names a DIFFERENT folder. So every function either produces the exact
 * path or fails; none truncates.
 *
 * Paths are canonical once they have been through path_resolve:
 * absolute, single '/' between parts, no "." or "..", no '/' at the end
 * (except "/" itself). The kernel normalises paths the same way
 * (vfs_normalize in src/fs/vfs.c), so a canonical path here names the
 * same file the kernel will use.
 */
#include "fileops/fileops.h"

/* -------------------------------------------------------- resolving -- */

int path_resolve(const char *base, const char *input, char *out)
{
    if (input == NULL || input[0] == '\0')
        return -EINVAL;
    /* Build into a local buffer: `out` may be `input` or `base`. */
    char result[FILE_PATH_MAX];
    size_t length = 0;
    result[0] = '\0';

    /* Start from the base for a relative path. Its parts are added the
     * same way as the input's, so a messy base is cleaned up too. */
    const char *sources[2] = { NULL, input };
    if (input[0] != '/') {
        if (base == NULL || base[0] != '/')
            return -EINVAL;
        sources[0] = base;
    }

    for (int s = 0; s < 2; s++) {
        const char *p = sources[s];
        if (p == NULL)
            continue;
        while (*p != '\0') {
            while (*p == '/')
                p++;
            const char *start = p;
            while (*p != '\0' && *p != '/')
                p++;
            size_t n = (size_t)(p - start);
            if (n == 0 || (n == 1 && start[0] == '.'))
                continue;                       /* "//" or "/./" */
            if (n == 2 && start[0] == '.' && start[1] == '.') {
                /* Back up to the previous '/'. At the root, ".." is the
                 * root (like everywhere else). */
                while (length > 0 && result[length - 1] != '/')
                    length--;
                if (length > 0)
                    length--;                   /* the '/' itself */
                result[length] = '\0';
                continue;
            }
            /* '/' + the part + the final '\0' must fit. */
            if (length + 1 + n + 1 > FILE_PATH_MAX)
                return -ENAMETOOLONG;
            result[length++] = '/';
            memcpy(result + length, start, n);
            length += n;
            result[length] = '\0';
        }
    }
    if (length == 0) {
        result[0] = '/';
        result[1] = '\0';
    }
    memcpy(out, result, strlen(result) + 1);
    return 0;
}

int path_join(const char *dir, const char *name, char *out)
{
    if (name[0] == '\0' || strchr(name, '/') != NULL)
        return -EINVAL;
    size_t d = strlen(dir), n = strlen(name);
    bool root = d == 1 && dir[0] == '/';
    size_t total = (root ? 1 : d + 1) + n;
    if (total + 1 > FILE_PATH_MAX)
        return -ENAMETOOLONG;
    char result[FILE_PATH_MAX];
    if (root) {
        result[0] = '/';
        memcpy(result + 1, name, n + 1);
    } else {
        memcpy(result, dir, d);
        result[d] = '/';
        memcpy(result + d + 1, name, n + 1);
    }
    memcpy(out, result, total + 1);
    return 0;
}

void path_parent(const char *path, char *out)
{
    char result[FILE_PATH_MAX];
    strlcpy(result, path, sizeof result);
    char *slash = strrchr(result, '/');
    if (slash == NULL || slash == result)
        strlcpy(result, "/", sizeof result);    /* "/a" or "/" (or garbage) */
    else
        *slash = '\0';
    strlcpy(out, result, FILE_PATH_MAX);
}

const char *path_name(const char *path)
{
    if (path[0] == '/' && path[1] == '\0')
        return path;
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

bool path_is_within(const char *path, const char *ancestor)
{
    if (strcmp(ancestor, "/") == 0)
        return path[0] == '/';
    size_t n = strlen(ancestor);
    /* "/a" contains "/a" and "/a/x", but not "/ab". */
    return strncmp(path, ancestor, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

bool path_is_root(const char *path)
{
    return path[0] == '/' && path[1] == '\0';
}

bool path_is_top_level(const char *path)
{
    return path[0] == '/' && path[1] != '\0' && strchr(path + 1, '/') == NULL;
}

int path_real(const char *path, char *out)
{
    char work[FILE_PATH_MAX];
    int err = path_resolve("/", path, work);
    if (err < 0)
        return err;
    unsigned followed = 0;
    size_t at = 1;                      /* work[0..at) is checked: no link */
    for (;;) {
        char *slash = strchr(work + at, '/');
        if (slash == NULL)
            break;                      /* the last part: not followed */
        size_t n = (size_t)(slash - work);
        char prefix[FILE_PATH_MAX];
        memcpy(prefix, work, n);
        prefix[n] = '\0';
        struct file_info info;
        err = file_lstat(prefix, &info);
        if (err == -ENOENT)
            break;                      /* the rest doesn't exist: as it is */
        if (err < 0)
            return err;
        if (info.type != FILE_TYPE_LINK) {
            at = n + 1;
            continue;
        }
        if (++followed > PATH_LINKS_MAX)
            return -ELOOP;
        char target[FILE_PATH_MAX], parent[FILE_PATH_MAX];
        long length = file_readlink(prefix, target, sizeof target);
        if (length < 0)
            return (int)length;
        target[sizeof target - 1] = '\0';
        /* The target in the link's place (relative to the link's folder;
         * ".." taken on the text, as the kernel takes it), then the rest,
         * checked again from the start. */
        char joined[2 * FILE_PATH_MAX];
        if ((size_t)snprintf(joined, sizeof joined, "%s/%s", target, slash + 1) >=
            sizeof joined)
            return -ENAMETOOLONG;
        if (strlen(joined) >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        path_parent(prefix, parent);
        err = path_resolve(parent, joined, work);
        if (err < 0)
            return err;
        at = 1;
    }
    strlcpy(out, work, FILE_PATH_MAX);
    return 0;
}

int path_holds_mount(const char *path, char *found)
{
    long count = volume_mounts(NULL, 0);
    if (count < 0)
        return (int)count;
    /* A few spare places: a mount may come between the two calls. */
    size_t room = (size_t)count + 4;
    struct volume_mount *m = calloc(room, sizeof *m);
    if (m == NULL)
        return -ENOMEM;
    long n = volume_mounts(m, room);
    /* More than it could list (the kernel's cap, or many new ones): some
     * were not seen - "none" can't be said. */
    int result = n < 0 ? (int)n : (size_t)n > room ? -ERANGE : 0;
    for (long i = 0; result == 0 && i < n && (size_t)i < room; i++) {
        m[i].path[sizeof m[i].path - 1] = '\0';
        m[i].shows[sizeof m[i].shows - 1] = '\0';
        /* Where it is shown; and for a bind mount the folder it shows (its
         * source, /vault/alice for /home/alice: review r3, finding 5). */
        const char *where = path_is_within(m[i].path, path) ? m[i].path
                          : (m[i].flags & VOLUME_MOUNT_BIND) && m[i].shows[0] == '/' &&
                            path_is_within(m[i].shows, path) ? m[i].shows : NULL;
        if (where != NULL) {
            strlcpy(found, where, FILE_PATH_MAX);
            result = 1;
        }
    }
    free(m);
    return result;
}

/* ------------------------------------------------------------ names -- */

const char *name_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL || dot == name || dot[1] == '\0')
        return "";
    return dot + 1;
}

/* Does `name` end in `suffix`, ignoring ASCII case (and is it longer)? */
static bool ends_with_nocase(const char *name, const char *suffix)
{
    size_t n = strlen(name), k = strlen(suffix);
    if (n <= k)
        return false;
    for (size_t i = 0; i < k; i++) {
        char a = name[n - k + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z')
            a = (char)(a + 32);
        if (a != b)
            return false;
    }
    return true;
}

/* An app package: "NAME.kapp", spelled so (`install` wants it so). */
bool name_is_app_package(const char *name)
{
    size_t n = strlen(name);
    return n > 5 && strcmp(name + n - 5, ".kapp") == 0;
}

bool name_is_archive(const char *name)
{
    /* ".tar.gz" ends in ".gz" too. */
    return ends_with_nocase(name, ".zip") || ends_with_nocase(name, ".tar") ||
           ends_with_nocase(name, ".tgz") || ends_with_nocase(name, ".gz");
}

unsigned archive_actions(const char *const *names, const bool *folders, size_t count,
                         bool in_trash)
{
    if (count == 0 || in_trash)
        return 0;
    unsigned actions = ARCHIVE_COMPRESS;
    if (count == 1 && !folders[0] && name_is_archive(names[0]))
        actions |= ARCHIVE_EXTRACT;
    if (count == 1 && !folders[0] && name_is_app_package(names[0]))
        actions |= ARCHIVE_INSTALL;
    return actions;
}

const char *name_problem(const char *name)
{
    size_t n = strlen(name);
    if (n == 0)
        return "Please type a name.";
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return "\".\" and \"..\" are reserved names.";
    if (n >= FILE_NAME_MAX)
        return "That name is too long (255 bytes at most).";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '/')
            return "A name can't contain /: it separates the folders of a path.";
        if (c < 0x20 || c == 0x7F)
            return "A name can't contain control characters.";
        if (strchr("\\:*?\"<>|", c) != NULL)
            return "A name can't contain any of these characters: \\ : * ? \" < > |";
    }
    if (name[n - 1] == ' ' || name[n - 1] == '.')
        return "A name can't end with a space or a dot.";
    if (name[0] == ' ')
        return "A name can't start with a space.";
    return NULL;
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

int name_compare(const char *a, const char *b)
{
    const char *p = a, *q = b;
    while (*p != '\0' && *q != '\0') {
        if (is_digit(*p) && is_digit(*q)) {
            /* Two numbers: skip leading zeros, then the longer number is
             * the bigger one; equal lengths compare digit by digit.
             * Works for numbers of any length (no overflow). */
            while (*p == '0' && is_digit(p[1]))
                p++;
            while (*q == '0' && is_digit(q[1]))
                q++;
            const char *p_end = p, *q_end = q;
            while (is_digit(*p_end))
                p_end++;
            while (is_digit(*q_end))
                q_end++;
            size_t pn = (size_t)(p_end - p), qn = (size_t)(q_end - q);
            if (pn != qn)
                return pn < qn ? -1 : 1;
            int c = strncmp(p, q, pn);
            if (c != 0)
                return c;
            p = p_end;
            q = q_end;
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
    /* Equal ignoring case and leading zeros: still a fixed order. */
    return strcmp(a, b);
}

bool name_starts_with(const char *name, const char *prefix, size_t prefix_length)
{
    for (size_t i = 0; i < prefix_length; i++) {
        if (name[i] == '\0' || lower(name[i]) != lower(prefix[i]))
            return false;
    }
    return true;
}

bool name_contains(const char *name, const char *query)
{
    size_t n = strlen(query);
    if (n == 0)
        return true;
    for (const char *p = name; *p != '\0'; p++)
        if (name_starts_with(p, query, n))
            return true;
    return false;
}
