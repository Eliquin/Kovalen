/*
 * core.c - the parts of the Kondensar window that never draw: the
 * command line, paths and names, the tree built from the archive's
 * entries, and the dry run's summary. The self-test (selftest.c) checks
 * all of it without a screen.
 */
#include "kzapp.h"
#include "lib/time.h"

/* ------------------------------------------------------------- paths -- */

bool path_absolute(const char *cwd, const char *in, char *out, size_t size)
{
    if (in == NULL || in[0] == '\0' || size < 2)
        return false;
    char joined[FILE_PATH_MAX * 2];
    size_t n;
    if (in[0] == '/')
        n = strlcpy(joined, in, sizeof joined);
    else
        n = (size_t)snprintf(joined, sizeof joined, "%s/%s", cwd != NULL && cwd[0] ? cwd : "/",
                             in);
    if (n >= sizeof joined)
        return false;
    /* Walk the parts: "." and "" vanish, ".." takes one back. */
    char result[FILE_PATH_MAX * 2];
    size_t length = 0;
    const char *p = joined;
    while (*p != '\0') {
        while (*p == '/')
            p++;
        const char *start = p;
        while (*p != '\0' && *p != '/')
            p++;
        size_t part = (size_t)(p - start);
        if (part == 0 || (part == 1 && start[0] == '.'))
            continue;
        if (part == 2 && start[0] == '.' && start[1] == '.') {
            while (length > 0 && result[length - 1] != '/')
                length--;
            if (length > 0)
                length--;                   /* the '/' before it */
            continue;
        }
        if (length + 1 + part >= sizeof result)
            return false;
        result[length++] = '/';
        memcpy(result + length, start, part);
        length += part;
    }
    if (length == 0)
        result[length++] = '/';
    result[length] = '\0';
    if (length >= size || length >= FILE_PATH_MAX)
        return false;
    memcpy(out, result, length + 1);
    return true;
}

const char *path_last(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return path;
    if (slash[1] == '\0' && slash == path)
        return path;                        /* "/" */
    return slash + 1;
}

void path_folder(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash == path) {
        strlcpy(out, slash == NULL ? "." : "/", size);
        return;
    }
    size_t n = (size_t)(slash - path);
    if (n >= size)
        n = size - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* Does `name` end in `suffix` (lower case), with something before it? */
static bool ends_with(const char *name, size_t n, const char *suffix)
{
    size_t k = strlen(suffix);
    if (n <= k)
        return false;
    for (size_t i = 0; i < k; i++)
        if (lower(name[n - k + i]) != suffix[i])
            return false;
    return true;
}

/* How long the archive extension at the end of `name` is (0: none). */
static size_t archive_extension(const char *name, size_t n)
{
    static const char *const known[] = { ".tar.gz", ".tgz", ".tar", ".zip", ".gz" };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (ends_with(name, n, known[i]))
            return strlen(known[i]);
    return 0;
}

void archive_stem(const char *name, char *out, size_t size)
{
    size_t n = strlen(name);
    n -= archive_extension(name, n);
    if (n >= size)
        n = size - 1;
    memcpy(out, name, n);
    out[n] = '\0';
}

static const char *format_extension(enum kz_format format)
{
    switch (format) {
    case KZ_FORMAT_TAR:    return ".tar";
    case KZ_FORMAT_TAR_GZ: return ".tar.gz";
    case KZ_FORMAT_GZIP:   return ".gz";
    case KZ_FORMAT_ZIP:
    case KZ_FORMAT_UNKNOWN:
    default:               return ".zip";
    }
}

void path_with_format(const char *path, enum kz_format format, char *out, size_t size)
{
    const char *base = path_last(path);
    size_t n = strlen(path);
    size_t ext = archive_extension(base, strlen(base));
    /* "notes.txt.gz" -> tar.gz keeps "notes.txt": only the archive part
     * changes. */
    snprintf(out, size, "%.*s%s", (int)(n - ext), path, format_extension(format));
}

void suggest_archive(const char *const *sources, size_t count, enum kz_format format,
                     char *out, size_t size)
{
    char folder[FILE_PATH_MAX], name[FILE_NAME_MAX];
    if (count == 0) {
        strlcpy(folder, "/tmp", sizeof folder);
        strlcpy(name, "Archive", sizeof name);
    } else {
        path_folder(sources[0], folder, sizeof folder);
        strlcpy(name, count == 1 ? path_last(sources[0]) : "Archive", sizeof name);
    }
    /* "/a/Trip" -> "/a/Trip.zip"; "/" as the folder adds no second '/'. */
    snprintf(out, size, "%s/%s%s", strcmp(folder, "/") == 0 ? "" : folder, name,
             format_extension(format));
}

bool path_exists(const char *path, void *unused)
{
    (void)unused;
    struct file_info info;
    return file_lstat(path, &info) == 0;
}

bool free_path(const char *path, bool (*exists)(const char *path, void *context),
               void *context, char *out, size_t size)
{
    if (strlen(path) >= size)
        return false;
    if (!exists(path, context)) {
        strlcpy(out, path, size);
        return true;
    }
    for (unsigned k = 2; k < 1000; k++) {
        if ((size_t)snprintf(out, size, "%s (%u)", path, k) >= size)
            return false;
        if (!exists(out, context))
            return true;
    }
    return false;
}

void extract_here_target(const char *archive, size_t top_level_count,
                         bool (*exists)(const char *path, void *context), void *context,
                         char *out, size_t size, bool *make)
{
    char folder[FILE_PATH_MAX];
    path_folder(archive, folder, sizeof folder);
    *make = false;
    if (top_level_count == 1) {
        strlcpy(out, folder, size);
        return;
    }
    char stem[FILE_NAME_MAX], wanted[FILE_PATH_MAX];
    archive_stem(path_last(archive), stem, sizeof stem);
    if (stem[0] == '\0')
        strlcpy(stem, "Extracted", sizeof stem);
    snprintf(wanted, sizeof wanted, "%s/%s", strcmp(folder, "/") == 0 ? "" : folder, stem);
    if (free_path(wanted, exists, context, out, size))
        *make = true;
    else
        strlcpy(out, folder, size);
}

void format_size(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "KB", "MB", "GB", "TB" };
    if (bytes < 1024) {
        snprintf(out, size, "%lu B", (unsigned long)bytes);
        return;
    }
    uint64_t tenths = bytes * 10 / 1024;
    int unit = 0;
    while (tenths >= 10240 && unit < 3) {
        tenths /= 1024;
        unit++;
    }
    snprintf(out, size, "%lu.%lu %s", (unsigned long)(tenths / 10), (unsigned long)(tenths % 10),
             units[unit]);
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

/* ----------------------------------------------------- the command line -- */

static bool add_source(struct start_args *a, const char *cwd, const char *path)
{
    if (a->source_count == MAX_SOURCES)
        return false;
    if (a->sources == NULL) {
        a->sources = malloc(MAX_SOURCES * sizeof *a->sources);
        if (a->sources == NULL)
            return false;
    }
    if (!path_absolute(cwd, path, a->sources[a->source_count], FILE_PATH_MAX))
        return false;
    a->source_count++;
    return true;
}

int args_parse(int argc, const char *const *argv, const char *cwd, struct start_args *out,
               char *why, size_t why_size)
{
    memset(out, 0, sizeof *out);
    out->mode = START_EMPTY;
    if (argc <= 1)
        return 0;
    const char *first = argv[1];
    if (strcmp(first, "--selftest") == 0 && argc == 2) {
        out->mode = START_SELFTEST;
        return 0;
    }
    if (strcmp(first, "--selftest") == 0 && argc == 4 && strcmp(argv[2], "--golden-out") == 0) {
        if (!path_absolute(cwd, argv[3], out->golden_out, sizeof out->golden_out)) {
            snprintf(why, why_size, "%s: not a valid path", argv[3]);
            return EXIT_USAGE;
        }
        out->mode = START_SELFTEST;
        return 0;
    }
    if (strcmp(first, "--extract-here") == 0 || strcmp(first, "--extract-to") == 0) {
        if (argc != 3 || argv[2][0] == '\0') {
            snprintf(why, why_size, "%s takes one archive", first);
            return EXIT_USAGE;
        }
        out->mode = first[10] == 'h' ? START_EXTRACT_HERE : START_EXTRACT_TO;
        if (!path_absolute(cwd, argv[2], out->archive, sizeof out->archive)) {
            snprintf(why, why_size, "%s: not a valid path", argv[2]);
            return EXIT_USAGE;
        }
        return 0;
    }
    if (strcmp(first, "--compress") == 0) {
        if (argc < 3) {
            snprintf(why, why_size, "--compress takes the files and folders to compress");
            return EXIT_USAGE;
        }
        out->mode = START_COMPRESS;
        for (int i = 2; i < argc; i++) {
            if (!add_source(out, cwd, argv[i])) {
                if (out->source_count == MAX_SOURCES)
                    snprintf(why, why_size, "too many paths (at most %d)", MAX_SOURCES);
                else
                    snprintf(why, why_size, "%s: not a valid path", argv[i]);
                args_free(out);
                return EXIT_USAGE;
            }
        }
        return 0;
    }
    if (strcmp(first, "--compress-list") == 0) {
        if (argc != 3 || !path_absolute(cwd, argv[2], out->list_file, sizeof out->list_file)) {
            snprintf(why, why_size, "--compress-list takes one file");
            return EXIT_USAGE;
        }
        out->mode = START_COMPRESS;
        return 0;
    }
    if (first[0] == '-') {
        snprintf(why, why_size, "unknown option %s", first);
        return EXIT_USAGE;
    }
    if (argc != 2) {
        snprintf(why, why_size, "one archive at a time");
        return EXIT_USAGE;
    }
    if (!path_absolute(cwd, first, out->archive, sizeof out->archive)) {
        snprintf(why, why_size, "%s: not a valid path", first);
        return EXIT_USAGE;
    }
    out->mode = START_OPEN;
    return 0;
}

int args_read_list(struct start_args *a, const char *path, const char *cwd)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    struct file_info info;
    int err = file_fstat(h, &info);
    if (err == 0 && info.size > (uint64_t)MAX_SOURCES * FILE_PATH_MAX)
        err = -EFBIG;
    char *text = err == 0 ? malloc(info.size + 1) : NULL;
    if (err == 0 && text == NULL)
        err = -ENOMEM;
    long got = 0;
    while (err == 0 && (uint64_t)got < info.size) {
        long n = file_read(h, text + got, info.size - (uint64_t)got);
        if (n < 0)
            err = (int)n;
        if (n <= 0)
            break;
        got += n;
    }
    handle_close(h);
    if (err < 0) {
        free(text);
        return err;
    }
    text[got] = '\0';
    char *line = text;
    while (*line != '\0' && err == 0) {
        char *end = strchr(line, '\n');
        char *next = end != NULL ? end + 1 : line + strlen(line);
        if (end != NULL)
            *end = '\0';
        size_t n = strlen(line);
        if (n > 0 && line[n - 1] == '\r')
            line[--n] = '\0';
        if (n > 0 && !add_source(a, cwd, line))
            err = a->source_count == MAX_SOURCES ? -E2BIG : -EINVAL;
        line = next;
    }
    free(text);
    return err;
}

void args_free(struct start_args *a)
{
    free(a->sources);
    a->sources = NULL;
    a->source_count = 0;
}

/* -------------------------------------------------- the dry run's summary -- */

void summary_init(struct summary *s)
{
    memset(s, 0, sizeof *s);
}

void summary_free(struct summary *s)
{
    for (size_t i = 0; i < s->left_out_count; i++)
        free(s->left_out[i]);
    free(s->left_out);
    free(s->lines);
    memset(s, 0, sizeof *s);
}

static void add_line(struct summary *s, enum summary_kind kind, const char *format, ...)
    PRINTF_FORMAT(3, 4);
static void add_line(struct summary *s, enum summary_kind kind, const char *format, ...)
{
    if (s->line_count == SUMMARY_LINES_MAX) {
        s->lines_left_out++;
        return;
    }
    if (s->line_count == s->line_capacity) {
        size_t capacity = s->line_capacity ? s->line_capacity * 2 : 16;
        if (capacity > SUMMARY_LINES_MAX)
            capacity = SUMMARY_LINES_MAX;
        struct summary_line *lines = realloc(s->lines, capacity * sizeof *lines);
        if (lines == NULL) {
            s->lines_left_out++;
            return;
        }
        s->lines = lines;
        s->line_capacity = capacity;
    }
    struct summary_line *l = &s->lines[s->line_count++];
    l->kind = (uint8_t)kind;
    va_list args;
    va_start(args, format);
    vsnprintf(l->text, sizeof l->text, format, args);
    va_end(args);
}

static void remember_left_out(struct summary *s, const char *name)
{
    if (s->left_out_count == s->left_out_capacity) {
        size_t capacity = s->left_out_capacity ? s->left_out_capacity * 2 : 16;
        char **list = realloc(s->left_out, capacity * sizeof *list);
        if (list == NULL)
            return;
        s->left_out = list;
        s->left_out_capacity = capacity;
    }
    size_t n = strlen(name);
    char *copy = malloc(n + 1);
    if (copy == NULL)
        return;
    memcpy(copy, name, n + 1);
    s->left_out[s->left_out_count++] = copy;
}

void summary_report(struct summary *s, enum kz_severity severity, const char *name,
                    int status, const char *message)
{
    const char *shown = name != NULL ? name : "";
    switch (severity) {
    case KZ_PROBLEM:
        s->refused++;
        add_line(s, SUM_REFUSED, "Refused: %s - %s", shown, message);
        remember_left_out(s, shown);
        break;
    case KZ_WARNING:
        s->skipped++;
        add_line(s, SUM_SKIPPED, "Skipped: %s - %s", shown, message);
        remember_left_out(s, shown);
        break;
    case KZ_NOTE:
    default:
        if (status == KZ_ERR_BAD_NAME || status == KZ_ERR_EXISTS) {
            s->renamed++;
            add_line(s, SUM_RENAMED, "Renamed: %s - %s", shown, message);
        } else {
            add_line(s, SUM_OTHER, "%s - %s", shown, message);
        }
        break;
    }
}

static bool was_left_out(const struct summary *s, const char *name)
{
    for (size_t i = 0; i < s->left_out_count; i++)
        if (strcmp(s->left_out[i], name) == 0)
            return true;
    return false;
}

void summary_count(struct summary *s, const struct kz_entry *const *entries, size_t entry_count,
                   const size_t *indices, size_t count, const char *target,
                   bool (*exists)(const char *path, void *context), void *context)
{
    size_t n = indices != NULL ? count : entry_count;
    for (size_t k = 0; k < n; k++) {
        size_t i = indices != NULL ? indices[k] : k;
        if (i >= entry_count)
            continue;
        const struct kz_entry *e = entries[i];
        if (e->type != KZ_ENTRY_FILE && e->type != KZ_ENTRY_FOLDER)
            continue;
        if (s->left_out_count > 0 && was_left_out(s, e->name))
            continue;
        if (e->type == KZ_ENTRY_FOLDER) {
            s->folders++;
            continue;
        }
        s->files++;
        s->bytes += e->size;
        if (exists == NULL || target == NULL)
            continue;
        /* Where it would go: the name without "./" and doubled '/'.
         * (A name changed for the disk would land elsewhere: those are
         * few, and kz_extract asks about them anyway.) */
        char path[FILE_PATH_MAX];
        if (!path_absolute(target, e->name[0] == '/' ? e->name + 1 : e->name, path, sizeof path))
            continue;
        if (exists(path, context)) {
            s->existing++;
            add_line(s, SUM_EXISTS, "Already there: %s - you will be asked", e->name);
        }
    }
}

static size_t append(char *out, size_t size, size_t at, const char *format, ...)
    PRINTF_FORMAT(4, 5);
static size_t append(char *out, size_t size, size_t at, const char *format, ...)
{
    if (at >= size)
        return at;
    va_list args;
    va_start(args, format);
    size_t n = vsnprintf(out + at, size - at, format, args);
    va_end(args);
    return at + n;
}

static const char *plural(uint64_t n, const char *one, const char *many)
{
    return n == 1 ? one : many;
}

void summary_text(const struct summary *s, const char *target, char *out, size_t size)
{
    char bytes[32];
    format_size(s->bytes, bytes, sizeof bytes);
    size_t at = 0;
    out[0] = '\0';
    if (!summary_has_work(s))
        at = append(out, size, at, "Nothing would be written to %s.", target);
    else if (s->folders == 0)
        at = append(out, size, at, "%lu %s (%s) will be written to %s.",
                    (unsigned long)s->files, plural(s->files, "file", "files"), bytes, target);
    else
        at = append(out, size, at, "%lu %s (%s) and %lu %s will be written to %s.",
                    (unsigned long)s->files, plural(s->files, "file", "files"), bytes,
                    (unsigned long)s->folders, plural(s->folders, "folder", "folders"), target);
    if (s->existing > 0)
        at = append(out, size, at, " %lu %s already there: you will be asked about %s.",
                    (unsigned long)s->existing, plural(s->existing, "file is", "files are"),
                    plural(s->existing, "it", "each"));
    if (s->skipped > 0)
        at = append(out, size, at, " %lu %s skipped (links, special files).",
                    (unsigned long)s->skipped, plural(s->skipped, "entry is", "entries are"));
    if (s->refused > 0)
        at = append(out, size, at, " %lu %s refused as unsafe or unreadable, and left out.",
                    (unsigned long)s->refused, plural(s->refused, "entry is", "entries are"));
    if (s->renamed > 0)
        at = append(out, size, at, " %lu %s renamed for the disk.",
                    (unsigned long)s->renamed, plural(s->renamed, "name is", "names are"));
    (void)at;
}

bool summary_has_work(const struct summary *s)
{
    return s->files + s->folders > 0;
}

const char *status_title(int status)
{
    switch (status) {
    case KZ_OK:                 return "Done";
    case KZ_SKIPPED:            return "Done, with entries skipped";
    case KZ_ERR_IO:             return "Couldn't read or write";
    case KZ_ERR_NO_MEMORY:      return "Not enough memory";
    case KZ_ERR_NOT_FOUND:      return "Not found";
    case KZ_ERR_ARGUMENT:       return "Can't do that";
    case KZ_ERR_FORMAT:         return "Not an archive Kondensar knows";
    case KZ_ERR_CORRUPT:        return "Damaged archive";
    case KZ_ERR_CRC:            return "Checksum error";
    case KZ_ERR_UNSUPPORTED:    return "Not supported";
    case KZ_ERR_ENCRYPTED:      return "Encrypted";
    case KZ_ERR_UNSAFE_PATH:    return "Unsafe names";
    case KZ_ERR_LINK:           return "A link is in the way";
    case KZ_ERR_BAD_NAME:       return "Names the disk can't hold";
    case KZ_ERR_NAME_TOO_LONG:  return "Name too long";
    case KZ_ERR_EXISTS:         return "Already there";
    case KZ_ERR_LIMIT:          return "Too big (a zip bomb?)";
    case KZ_ERR_NO_SPACE:       return "Not enough space";
    case KZ_ERR_TOO_BIG_FOR_FS: return "Too big for FAT32";
    case KZ_ERR_CANCELLED:      return "Cancelled";
    default:                    return "Something went wrong";
    }
}
